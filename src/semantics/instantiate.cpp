#include "overload.h"
#include "semantics/scope_predicates.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"

#include <cstdio>
#include <cstdlib>

#include "diagnostics/diagnostics.h"
#include "semantics/adl.h"
#include "semantics/abbreviated_templates.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/bind_capture_types.h"
#include "semantics/canonical_name.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/default_args.h"
#include "semantics/desugar_range_for.h"
#include "semantics/fold_constants.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/intrinsics.h"
#include "semantics/lookup.h"
#include "semantics/lower_lambdas.h"
#include "semantics/merge_out_of_line_template_members.h"
#include "semantics/resolve_auto.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <ostream>
#include <unordered_map>
#include <unordered_set>
#include <optional>
#include <utility>
#include <vector>

// CB-212: forward decl of the exported reducer. Defined further
// below at file scope (after `build_mapping`). Re-declared at
// file scope here so the spell helpers inside the anonymous
// namespace can reach it via `::try_reduce_alias_template_id`.
NodePtr try_reduce_alias_template_id(const Node& tid, SymbolTable& st);
NodePtr try_reduce_alias_nameref_arg(const Node& a, SymbolTable& st);
// object_class.cpp: the scope holding a class's members — a class
// TEMPLATE's Declaration introduces its parameter scope, the members
// live one level in (c6f1p-k2 reads it in the member-alias reducer).
const Scope* class_scope_of(const Declaration& cls);

// #1701 — see instantiate.h `EnclosingInstanceDepth` /
// `set_instantiation_depth_cap`; read by `materialize_one`.
namespace {
thread_local int g_enclosing_instance_depth = 0;
thread_local int g_instantiation_depth_cap = 1024;
thread_local bool g_instantiation_depth_exceeded = false;
}  // namespace

void set_instantiation_depth_cap(int cap) {
    g_instantiation_depth_cap = cap > 0 ? cap : 1024;
    g_instantiation_depth_exceeded = false;
}

bool instantiation_depth_exceeded() { return g_instantiation_depth_exceeded; }

int enclosing_instance_depth() { return g_enclosing_instance_depth; }

EnclosingInstanceDepth::EnclosingInstanceDepth(int depth)
    : prev_(g_enclosing_instance_depth) {
    if (depth > g_enclosing_instance_depth) g_enclosing_instance_depth = depth;
}

EnclosingInstanceDepth::~EnclosingInstanceDepth() {
    g_enclosing_instance_depth = prev_;
}

// #1496 family 2 — "is this argument, bound to a TYPE parameter, the
// injected-class-name of a class template seen from inside that
// template's own definition?" [temp.local]/1: a class template's name
// used WITHOUT an argument list is the template itself only as the
// argument of a template TEMPLATE parameter; everywhere else it is the
// injected-class-name and means the CURRENT specialisation —
// `basic_format_context<Out, CharT>` inside `basic_format_context`'s
// own body. Nowhere else is a bare class-template name a well-formed
// TYPE argument (a template argument is never a CTAD placeholder), so
// the pin alone decides: a `Type` Declaration that `is_template` (the
// primary or a partial specialisation — both carry their own
// parameters, so the current specialisation is DEPENDENT) at a type
// parameter's slot is that current specialisation. An instance body
// never reaches here with the bare name: `materialize_one`'s
// `InjectedClassNameMap` rewrites it into the synth TemplateId
// (`Ctx<void*, int>`) before any scan sees it. Binding it as it stands
// filed `Arg<Ctx>` under a key naming no specialisation at all, and
// that decoy's body spelled `typename Ctx::char_type` as the primary's
// unbound alias — `basic_format_arg<basic_format_context>` →
// `basic_format_parse_context<basic_format_context::char_type>` →
// `basic_string_view<basic_format_context::char_type, …>`, the 168
// untyped operands per <format> TU. A full explicit specialisation's
// Declaration does not `is_template`, so its concrete injected name is
// left alone. (A bare ALIAS-template name is no type argument either.)
bool is_dependent_injected_class_name_arg(const Node& param,
                                          const Node* arg) {
    if (param.kind != NodeKind::TemplateTypeParam || !arg) return false;
    const Declaration* d = nullptr;
    if (arg->kind == NodeKind::NameRef) {
        d = arg->resolved_decl;
    } else if (arg->kind == NodeKind::QualifiedName
               && !arg->children.empty() && arg->children.back()
               && arg->children.back()->kind == NodeKind::NameRef) {
        d = arg->resolved_decl ? arg->resolved_decl
                               : arg->children.back()->resolved_decl;
    }
    return d && d->kind == DeclKind::Type && d->is_template;
}

namespace {

// CB-212: build a PreSpellHook over `st` that reduces alias-template
// TIDs (`remove_cvref_t<vector<int>>` → `vector<int>`). The hook
// captures `st` by reference; the caller's stack frame owns the
// `std::function` while spelling happens. Spell uses returning a
// null replacement as the "spell verbatim" signal, so the hook
// safely no-ops on non-alias-template nodes — `try_reduce_alias_
// template_id` already returns null for those.
canonical::PreSpellHook make_alias_reduce_hook(SymbolTable& st) {
    return ::alias_reduce_hook(st);
}

// CB-212: ST-aware variant of `spell` that routes through the alias-
// reduction hook. Use this for canonical-name spelling whenever a
// SymbolTable is available, so two-different-spellings-same-type
// pairs (e.g. `ref_view<remove_cvref_t<vector<int>>>` from a
// substituted pipe body and `ref_view<vector<int>>` from explicit
// user code) collapse to the same registry key.
//
// The hook is applied to the TOP-LEVEL node first (the
// `remove_cvref_t<vector<int>>` arg of `ref_view`) and then,
// recursively, to every nested template-arg position. This is the
// natural composition: the canonical key for `ref_view<X>` where
// `X` is an alias-template should be the canonical key for
// `ref_view<reduce(X)>`.
//
// #1228 — what an UNSPELLABLE argument was, for the refusal's
// diagnostic. `hit` is the refusal itself; `desc` names the offending
// node (#979 shape: AST kind + location) so the `reject no-identity`
// line and the Placeholder that follows it are attributable.
struct NoIdentityArg {
    bool hit = false;
    std::string desc;
};

// #1228 — the fallback that used to fill an unspellable argument
// position with the BARE string `<expr>` is RETIRED. It was the same
// string for EVERY unspellable argument in the TU, so `Box<decltype(
// p.i)>` and `Box<decltype(q.j)>` were both filed as `Box<<expr>>`:
// one body, one `static`, one set of members, and the second request
// silently reused the first's instance. That is exactly the key C-4
// rule (a) of docs/design/consolidation/instance-aliases.md forbids —
// a key is NEVER filed holding a name with no identity — and no
// CONSUMER-side speller (lower_type.cpp, overload.cpp's scope walk,
// deduce.cpp's as-registered) ever produced `<expr>` at all, so such an
// instance could only ever be found again by this file's own two
// lookups.
//
// The answer is now FALSE and `out` is left exactly as it was, so the
// caller DECLINES: `materialize_one` turns it into a loud refusal
// (`materialize_one reject no-identity <key>` under
// CPPLET_DBG_CHAIN=1, the reason the request-scan path already prints)
// and the use site becomes a Placeholder with a location, never a
// shared body; the two LOOKUP callers treat it as a miss, which is what
// an unfindable key already meant.
bool spell_with_st(const Node& n, std::string& out, SymbolTable& st,
                   NoIdentityArg* noid = nullptr) {
    auto hook = make_alias_reduce_hook(st);
    const std::size_t pre = out.size();
    if (NodePtr reduced = hook(n)) {
        if (canonical::spell(*reduced, out, st.target_info()) && out.size() > pre) {
            return true;
        }
        out.resize(pre);
    }
    if (canonical::spell(n, out, st.target_info())) return true;
    out.resize(pre);
    std::string desc(node_kind_name(n.kind));
    desc += " at ";
    desc += std::to_string(n.start_loc.line);
    desc += ':';
    desc += std::to_string(n.start_loc.column);
    if (std::getenv("CPPLET_DBG_KEYS")) {
        std::fprintf(stderr, "[key-noid] %s\n", desc.c_str());
    }
    if (noid && !noid->hit) {
        noid->hit = true;
        noid->desc = std::move(desc);
    }
    return false;
}

// True if any node in `subtree` carries the `is_dependent` flag. Used
// to skip TemplateIds whose args are still dependent on an enclosing
// template — those must wait until the outer template is itself
// instantiated.
bool has_dependent(const Node& subtree) {
    if (subtree.is_dependent) return true;
    for (const auto& c : subtree.children) {
        if (has_dependent(*c)) return true;
    }
    return false;
}

// True when `t` still contains the bare `auto` placeholder anywhere
// (`auto`, `auto&&`, `const auto&`, `decltype(auto)`).
bool type_contains_auto_placeholder(const Node& t) {
    if (ast_helpers::is_auto_builtin(t)) return true;
    for (const auto& c : t.children) {
        if (c && type_contains_auto_placeholder(*c)) return true;
    }
    return false;
}

// `decltype(x)` whose `x` is declared with a type that still contains
// the `auto` placeholder has no type to denote yet: the id-expression is
// type-dependent ([temp.dep.expr]/3 — "a placeholder type"). The two
// shapes that reach a request with it: a generic lambda's parameter
// read in the ORIGINAL LambdaExpr body (`[](auto&& x){ … forward<
// decltype(x)>(x) … }` — that body is the pattern; the closure's
// `operator()` template carries its own invented parameter), and an
// `auto` local before `resolve_auto_types` spliced its deduced type.
// Neither is a type any more than the bare `auto` rule below admits,
// and the key speller spells the declared placeholder verbatim
// (`forward<auto&&>`, a decoy whose body cannot lower).
bool decltype_of_placeholder_typed_name(const Node& dt) {
    if (dt.kind != NodeKind::DecltypeExpr || dt.children.size() != 1
        || !dt.children[0]) {
        return false;
    }
    const Node& e = *dt.children[0];
    if (e.kind != NodeKind::NameRef || !e.resolved_decl) return false;
    const Declaration* d = e.resolved_decl;
    if (d->kind != DeclKind::Variable) return false;
    if (d->synthesized_type) {
        return type_contains_auto_placeholder(*d->synthesized_type);
    }
    if (!d->ast_node
        || (d->ast_node->kind != NodeKind::ParamDecl
            && d->ast_node->kind != NodeKind::VarDecl)
        || d->ast_node->children.empty() || !d->ast_node->children[0]) {
        return false;
    }
    return type_contains_auto_placeholder(*d->ast_node->children[0]);
}

// True when every leaf NameRef in `subtree` resolves to a CONCRETE
// (non-`TemplateParam`) Declaration. Unlike `has_dependent`'s cached
// flag (which `substitute` inherits verbatim from the dependent
// primary source — and so stays TRUE even after every NameRef has
// been substituted), this re-derives dependency from the live
// `resolved_decl` pin. An UNRESOLVED NameRef (no pin, no
// `is_dependent` flag) reads as CONCRETE by DEFAULT and as a REFUSAL
// under `unresolved_is_concrete=false`: C-4 rule (a) of
// docs/design/consolidation/instance-aliases.md, which the KEY gate
// asks (`mapping_binds_unresolved_name`) and which
// `arg_has_no_identity` asks at a non-type position. The default
// stays permissive because this same walk also answers what may be
// BUILT, not only what may be KEYED: a post-instantiate scan on a
// substituted body must still queue the inner instantiation. #1179
// found the comment here claiming the walk already refused an
// unpinned name while the code returned true unconditionally; #1192
// made the claim real, and made it explicit at each call site.
// Critical for post-instantiate scans on substituted bodies: a TemplateId like
// `alloc_size_type<allocator<int>>` materialised inside the
// `allocator_traits<allocator<int>>` instance still carries the
// stale `is_dependent` flag, but its NameRef leaves all resolve
// to concrete classes — so this check queues the inner
// instantiation correctly.
// Which names may be without a pin: none, the components of a qualified name, all.
enum class Unpinned { None, Components, All };
bool args_are_concrete_at(const Node& subtree,
                          bool unresolved_is_concrete = true,
                          Unpinned unpinned_ok = Unpinned::None,
                          std::vector<const Declaration*>* active_aliases = nullptr) {
    if (decltype_of_placeholder_typed_name(subtree)) return false;
    // #2729 — `decltype(e)` with a type-dependent `e` is a dependent
    // type ([temp.dep.type]/10; stamped by `mark_dependent_names`). In
    // a freshly substituted instance body the stamp is still the
    // pattern's until the instance is re-marked, and so is the
    // operand's pin: a reduction run then (`reduce_typename_member_
    // aliases_in_template_args`) read `Rc<decltype(y)>::type` through
    // the PATTERN's `y` and committed the primary's `type`.
    if (subtree.kind == NodeKind::DecltypeExpr && subtree.is_dependent) {
        return false;
    }
    // A `BuiltinType auto` anchor is a PLACEHOLDER, not a type: it has
    // no identity until `resolve_auto_types` replaces it with the
    // deduced one ([dcl.spec.auto]/1 — a placeholder "is replaced" by
    // deduction; a template argument may not be one). It reaches here
    // when a call deduces against a local whose declared type still
    // spells `const auto` — the deduction runs in the resolve fixpoint
    // BEFORE the auto is pinned — and until now the walk read it as
    // concrete because the node is neither a NameRef nor has children.
    // The request was filed, and the decoy `make<const auto&, int&>`
    // got a body whose `args_0` parameter type does not lower: the
    // family-H census sites (`emplace_back<const auto&, std::size_t&>`,
    // `allocator_traits<…>::construct<…, const auto&, std::size_t&>`).
    // The same rule #1192 armed for an unresolved NAME, for the one
    // placeholder that is not a name. The REAL instance is filed by the
    // next resolve round, once the auto is pinned, so nothing is lost
    // by refusing now. `decltype(auto)` is a `DecltypeExpr` over this
    // same anchor and is refused through it — note the `DecltypeExpr`
    // arm below only relaxes the UNPINNED-NAME rule, not this one.
    // The refusal fires in the DEFAULT permissive mode too, so it
    // reaches the non-gate callers that ask "may this be BUILT" (the
    // instantiate.cpp sites around 653 / 676 / 832 / 1852 / 1949 /
    // 2789 / 2833), not only `request_key_is_dependent` — right in
    // each: an `auto` placeholder is not a type in either question.
    if (ast_helpers::is_auto_builtin(subtree)) return false;
    if (semantics::names_class_pattern(subtree)) return false;
    if (subtree.kind == NodeKind::NameRef) {
        // `is_dependent` on a leaf NameRef is the reliable signal:
        // the resolver sets it at template-DEFINITION scope for
        // names that bind to template parameters, and `substitute`
        // REPLACES such leaves wholesale (deep-copying the mapping's
        // target, which carries `is_dependent=false`). Surviving
        // dependent leaves in a substituted subtree therefore
        // accurately mark unresolved template-param references.
        if (subtree.is_dependent) return false;
        const Declaration* d = subtree.resolved_decl;
        if (d && d->kind == DeclKind::TemplateParam) return false;
        // A local alias can hide a still-dependent lambda/function
        // parameter (using X = T*). Such an alias has no class-instance
        // remapping context: its target must itself be concrete before
        // a request may acquire an identity (#2200).
        if (d && !d->is_template && d->ast_node && d->owning_scope
            && (d->owning_scope->kind == ScopeKind::Block
                || d->owning_scope->kind == ScopeKind::Function)) {
            // `constexpr int n = sizeof(T);` has a value in an instance only.
            if (semantics::constant_of_dependent_value(subtree)) return false;
            if (const Node* target = ast_helpers::alias_target_of(*d->ast_node)) {
                std::vector<const Declaration*> local_aliases;
                auto* active = active_aliases ? active_aliases : &local_aliases;
                if (std::find(active->begin(), active->end(), d) != active->end())
                    return false;
                active->push_back(d);
                const bool concrete = args_are_concrete_at(
                    *target, unresolved_is_concrete, unpinned_ok, active);
                active->pop_back();
                return concrete;
            }
        }
        // C-4 rule (a), ARMED by #1192. Refusing an unpinned name here
        // was measured by C-4 and cost eight tree_interp tests
        // (run/local/991-appendix.md section 1), because phase 1 was
        // leaving three CONCRETE declaration kinds unpinned. #1192
        // fixed each at its own root: a lambda closure type (born in
        // `infer_type` after the resolver had walked the tree), an
        // enum type (pinned at the ENCLOSING class, or at nothing for
        // a scoped enum), and a class name that unqualified lookup
        // reached through a base class CONSTRUCTOR set (the ctors
        // stopped the scope walk before the class template). What
        // still reaches this refusal is a name with no identity to
        // have: #1194 cross-TU `using QT` conflict, whose two
        // conflicting aliases must not share one `Box<QT>` key.
        if (!d && !unresolved_is_concrete && unpinned_ok == Unpinned::None) return false;
        // NOTE (#1201): there used to be a second, WIDER mode here
        // (`peel_primary_aliases`, #1179 measurement only) that peeled
        // a class-scope alias of a template PRIMARY before answering,
        // so `reverse_iterator<iterator>` — `array<T, N>`'s `using
        // iterator = T*;` reached as the bare name — read dependent.
        // The GATE was never allowed to ask it (an instance that binds
        // the parameters resolves the same name concretely, and
        // refusing those keys costs real instances: cb74,
        // search_searcher, move_iterator_spaceship), so it existed only
        // to STAMP the residue the gate deliberately kept. With SCOPE 2
        // retired that residue is empty on every corpus we can measure
        // (0 stamped instances over 2 115 unit + 872 std inputs, the
        // two spellers probes and four self-interp TUs), so the mode
        // and the stamp went with it. If a `#991`-shaped decoy ever
        // comes back it is a FILED instance with an unresolvable body,
        // which the Placeholder census sees directly.
        return true;
    }
    // A NameRef only reads UNRESOLVED where phase 1 would have pinned
    // it. Three positions it deliberately never pins, and in which the
    // rule above must therefore stay silent:
    //  * every component of a QualifiedName - neither the namespace
    //    qualifier (`std` in `std::uint64_t`) nor the member tail
    //    (`iterator_traits<InputIt>::difference_type`). Measured:
    //    without this `array<std::uint64_t, 2>` and
    //    `is_execution_policy<execution::parallel_policy>` stop being
    //    filed and #991's repro gains three Placeholders in `main`;
    //  * a MemberAccess member slot, which `mark_walk` skips because
    //    ordinary lookup runs in the WRONG scope for it (the object
    //    class's scope is the right one, and `lower_member_access`
    //    does that at lower time);
    //  * the operand of a `decltype`, whose identity IS the type it
    //    computes and whose leaves are an EXPRESSION - member names,
    //    and overload sets, which phase 1 leaves unbound on purpose so
    //    the picker can narrow at the call site. Measured (#1192, the
    //    FULL std gate): without this, `visit`'s
    //    `using __R = decltype(vis(v.__store_.head_));` makes the
    //    deduced `R` of `__variant_detail::vrun<V, R, Head, Tail...>`
    //    read unresolved on `__store_` / `head_`, the whole variant
    //    visit chain stops being instantiated and tests/std/variant/
    //    visit_basic traps - the same shape C-4 round 3 hit and the
    //    reason the design doc says a request-gate change needs the
    //    full std in the author's own gate.
    // A position that really IS dependent still says so through
    // `is_dependent` and the TemplateParam pin, both still tested.
    // The arguments in `remove_cvref<I2>::type` are pinned like any others: `iterator_traits<typename
    // remove_cvref<I2>::type>` with an `I2` that nobody binds was filed as `iterator_traits<I2, void>`.
    if (subtree.kind == NodeKind::MemberAccess || subtree.kind == NodeKind::DecltypeExpr) {
        unpinned_ok = Unpinned::All;
    } else if (subtree.kind == NodeKind::QualifiedName && unpinned_ok == Unpinned::None) {
        unpinned_ok = Unpinned::Components;
    } else if (subtree.kind == NodeKind::TemplateArgList && unpinned_ok == Unpinned::Components) {
        unpinned_ok = Unpinned::None;
    }
    // A parameter inside a FUNCTION TYPE argument (`function<void(
    // string_view message)>`, `Fn<int(int x)>`) may carry a declarator
    // NAME: it declares, it does not refer, and the resolver rightly
    // pins nothing on it. Only the parameter's TYPE (child 0) is part
    // of the argument's identity — [temp.type]/1 compares function
    // types by parameter TYPES. Walking the name as if it were a use
    // made #1192's unresolved-name refusal drop `function<void(
    // string_view message)>` whole-program (the ladder: `callbacks_.
    // report_error(message)` in src/preprocessor lost `operator()` and
    // `operator bool`), while the same field without the name kept
    // its key. A default argument after the name is ill-formed here
    // ([dcl.fct.default]/3) and is not walked either.
    if (subtree.kind == NodeKind::ParamDecl) {
        if (subtree.children.empty() || !subtree.children[0]) return true;
        return args_are_concrete_at(*subtree.children[0],
                                    unresolved_is_concrete, unpinned_ok, active_aliases);
    }
    // #1496 — the injected-class-name one level down: `View<Arg<Ctx>>`
    // in `Ctx`'s own body binds `Arg`'s TYPE parameter to the current
    // (dependent) specialisation, so the WHOLE argument is dependent even
    // though every leaf is pinned. `build_mapping` refuses the top level
    // (it pairs the parameter with the argument); a nested TemplateId is
    // paired here, through the head's own parameter list, so a mapping
    // that CONTAINS one — a root-scan `View<Arg<Ctx>>`, a deduced
    // `T = Arg<Ctx>` — reads dependent in THE predicate too.
    if (subtree.kind == NodeKind::TemplateId && subtree.children.size() >= 2
        && subtree.children[0] && subtree.children[1]
        && subtree.children[1]->kind == NodeKind::TemplateArgList) {
        const Node& head = *subtree.children[0];
        const Declaration* hd = head.resolved_decl;
        if (!hd && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            hd = head.children.back()->resolved_decl;
        }
        const Node* td = hd ? hd->template_decl_node : nullptr;
        if (td && !td->children.empty() && td->children[0]
            && td->children[0]->kind == NodeKind::TemplateParamList) {
            const auto& params = td->children[0]->children;
            const auto& targs = subtree.children[1]->children;
            std::size_t pack_at = params.size();
            for (std::size_t k = 0; k < params.size(); ++k) {
                if (params[k] && params[k]->is_pack) { pack_at = k; break; }
            }
            for (std::size_t i = 0; i < targs.size(); ++i) {
                // From the pack on, every argument binds to the pack.
                const std::size_t pi = i < pack_at ? i : pack_at;
                if (pi >= params.size()) break;
                const Node* p = params[pi].get();
                if (p && is_dependent_injected_class_name_arg(
                             *p, targs[i].get())) {
                    return false;
                }
            }
        }
    }
    for (const auto& c : subtree.children) {
        if (c && !args_are_concrete_at(*c, unresolved_is_concrete, unpinned_ok, active_aliases)) {
            return false;
        }
    }
    return true;
}

bool args_are_concrete(const Node& subtree) {
    return args_are_concrete_at(subtree);
}

// Pull the template-name from a TemplateId's first child.
std::string_view template_name_of(const Node& template_id) {
    if (template_id.children.empty()) return {};
    const Node& head = *template_id.children[0];
    if (head.kind == NodeKind::NameRef) return head.text;
    if (head.kind == NodeKind::QualifiedName
        && !head.children.empty()
        && head.children.back()->kind == NodeKind::NameRef) {
        return head.children.back()->text;
    }
    return {};
}

// Walk `n`, indexing every TemplateDecl by the wrapped declaration's
// name. The map points at the TemplateDecl node so we can recover
// both the parameter list and the wrapped decl.
// True when a class-template's wrapped ClassDecl carries a definition
// (a ClassBody child). The forward-decl variant `template<class T>
// class X;` is body-less and only useful for breaking circular
// references; substituting it produces an empty ClassDecl with no
// methods, so the instance materialiser swaps in the body-bearing
// sibling at substitution time instead.
bool class_template_has_body(const Node& wrapped) {
    if (wrapped.kind != NodeKind::ClassDecl) return true;
    for (const auto& c : wrapped.children) {
        if (c && c->kind == NodeKind::ClassBody) return true;
    }
    return false;
}

// The name node of a class template's ClassDecl: its NameRef head,
// or — #1229 — the leaf of a QUALIFIED head (`template<class U> struct
// ns::Q { … };`) that scope building joined to the template its owner
// declares: the head is pinned to that Declaration, and this ClassDecl
// is its definition. Such a definition is filed, keyed and spelled by
// its leaf name, exactly as the unqualified redefinition inside the
// owner is, so the body-bearing definition beats the body-less forward
// declaration (CB-119). Null for any other shape.
const Node* class_template_name_node(const Node& wrapped) {
    if (wrapped.kind != NodeKind::ClassDecl || wrapped.children.empty()
        || !wrapped.children[0]) {
        return nullptr;
    }
    const Node& head = *wrapped.children[0];
    if (head.kind == NodeKind::NameRef) return &head;
    if (head.kind != NodeKind::QualifiedName || head.children.empty()) {
        return nullptr;
    }
    const Node* leaf = head.children.back().get();
    const Declaration* d = head.resolved_decl;
    if (leaf && leaf->kind == NodeKind::NameRef && d && d->is_template
        && d->ast_node == &wrapped && d->name == leaf->text) {
        return leaf;
    }
    return nullptr;
}

// Name of the declaration a TemplateDecl wraps — the key both
// `collect_templates` and the namespaced index below use.
std::string_view template_decl_name(const Node& wrapped) {
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 2
            && wrapped.children[1]->kind == NodeKind::NameRef) {
            return wrapped.children[1]->text;
        }
    } else if (const Node* name = class_template_name_node(wrapped)) {
        return name->text;
    }
    return {};
}

// `template <class U> friend class S;`
bool befriends_class_template(const Node& template_decl) {
    const Node* const wrapped = template_wrapped_decl(template_decl);
    if (!wrapped || wrapped->kind != NodeKind::ClassDecl || class_template_has_body(*wrapped)) return false;
    const Node* const list = template_decl.children[1].get();
    return list && list->kind == NodeKind::DeclModifierList
        && std::any_of(list->children.begin(), list->children.end(), [](const NodePtr& c) {
               return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Friend;
           });
}

// #742: every FUNCTION template declaration per bare name. `out` in
// `collect_templates` keeps ONE declaration per name, which is right
// for class templates but erases function-template overloads; the
// request scanner consults this index to follow the picker's pin to
// the arm it actually chose. Rebuilt at the start of every
// `instantiate_all` alongside `out`.
std::unordered_map<std::string_view, std::vector<const Node*>> g_fn_overloads;

void collect_templates(const Node& n,
                        std::unordered_map<std::string_view, const Node*>& out) {
    if (n.kind == NodeKind::TemplateDecl && n.children.size() >= 2) {
        const Node* wrapped_p = template_wrapped_decl(n);
        if (!wrapped_p) {
            for (const auto& c : n.children) collect_templates(*c, out);
            return;
        }
        const Node& wrapped = *wrapped_p;
        std::string_view nm = template_decl_name(wrapped);
        // `template <class U> friend class S;` declares no template of the class it stands in: an
        // `S<int>` of that class is one of the `S` around it.
        if (befriends_class_template(n)) nm = {};
        if (!nm.empty() && (wrapped.kind == NodeKind::FuncDef
                            || wrapped.kind == NodeKind::FuncDecl)) {
            auto& arms = g_fn_overloads[nm];
            if (std::find(arms.begin(), arms.end(), &n) == arms.end()) {
                arms.push_back(&n);
            }
        }
        // Prefer body-bearing class templates over forward declarations.
        // `template<class T, class A> class deque;` (forward decl)
        // shouldn't beat `template<class T, class A = allocator<T>>
        // class deque { ... };` (the definition) — the forward decl
        // has no ClassBody, so `materialize_one` would deep-copy an
        // empty class and downstream member-call lookups on
        // `deque<T>` would all miss. CB-119.
        if (!nm.empty()) {
            auto class_has_body = [](const Node* w) {
                if (!w || w->kind != NodeKind::ClassDecl) return false;
                for (const auto& c : w->children) {
                    if (c && c->kind == NodeKind::ClassBody) return true;
                }
                return false;
            };
            auto existing = out.find(nm);
            if (existing == out.end()) {
                out[nm] = &n;
            } else if (class_has_body(wrapped_p)
                       && !class_has_body(
                              template_wrapped_decl(*existing->second))) {
                out[nm] = &n;
            }
        }
    }
    for (const auto& c : n.children) collect_templates(*c, out);
}

// time3 — the namespace-scope shape of `n`: every declaration in its
// child list and, recursively, in each namespace's (`decls`), and the
// TemplateDecls among them (`template_decls`). A few thousand nodes on
// src/compiler.cpp, against the ~186 K a full `collect_templates` walks.
// It is a partial safety net, not the reason the cache is correct: it
// catches a namespace-scope ADDITION and nothing else (not a template
// inside an `extern "C++"` block, a class body or a function body, nor a
// same-count swap such as a forward declaration replaced by a definition).
// The cache is correct because nothing writes a TemplateDecl into the
// root between two drains of one lowering — the late loop's callers
// append to INSTANCE trees, and `set_root_ast` (the first statement of
// `instantiate_all`) drops the cache before every new lowering (time3
// review, 2026-09-26).
void root_template_shape(const Node& n, std::size_t& decls,
                                std::size_t& template_decls) {
    for (const auto& c : n.children) {
        if (!c) continue;
        ++decls;
        if (c->kind == NodeKind::TemplateDecl) ++template_decls;
        if (c->kind == NodeKind::NamespaceDecl
            || c->kind == NodeKind::NamespaceBody) {
            root_template_shape(*c, decls, template_decls);
        }
    }
}

// #357 — `collect_templates` above keys the whole TU by the BARE
// template name, so `A::X` and `B::X` collide and every request for
// either resolves to whichever was collected first (silently running
// the wrong body). This index keeps the enclosing namespace path
// alongside each class template so a qualified use site can pick its
// own namespace's declaration, and so the instance key can be
// namespace-qualified when — and only when — the bare name really is
// ambiguous. Function templates are deliberately excluded: two
// function-template overloads legitimately share one canonical name
// and are already disambiguated by `find_for_template`.
struct NamespacedTemplate {
    std::string_view name;
    std::string prefix;  // "A" / "N::M"; empty at global scope
    const Node* decl;
};

struct NsTemplateIndex {
    std::vector<NamespacedTemplate> entries;
    // Names carried by class templates in two DIFFERENT namespaces.
    // Everything below is gated on membership here, so a TU without a
    // clash behaves — and keys its registry — exactly as before.
    std::unordered_set<std::string_view> ambiguous;
};

void collect_namespaced_templates(const Node& n, const std::string& prefix,
                                   std::vector<NamespacedTemplate>& out) {
    if (n.kind == NodeKind::NamespaceDecl) {
        std::string inner = prefix;
        if (!n.children.empty() && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef
            && !n.children[0]->text.empty()) {
            if (!inner.empty()) inner += "::";
            inner.append(n.children[0]->text.data(), n.children[0]->text.size());
        }
        for (const auto& c : n.children) {
            if (c) collect_namespaced_templates(*c, inner, out);
        }
        return;
    }
    if (n.kind == NodeKind::TemplateDecl && n.children.size() >= 2) {
        const Node* wrapped = template_wrapped_decl(n);
        // A qualified head (#1229) is filed by its leaf name, but the
        // enclosing NamespaceDecls are not its namespace: leave it to
        // the head's pin (`pinned_namespace_template`).
        if (wrapped && wrapped->kind == NodeKind::ClassDecl
            && class_template_has_body(*wrapped)
            && !wrapped->children.empty() && wrapped->children[0]
            && wrapped->children[0]->kind == NodeKind::NameRef) {
            const std::string_view nm = template_decl_name(*wrapped);
            if (!nm.empty()) out.push_back({nm, prefix, &n});
        }
    }
    for (const auto& c : n.children) {
        if (c) collect_namespaced_templates(*c, prefix, out);
    }
}

NsTemplateIndex build_ns_template_index(const Node& root) {
    NsTemplateIndex idx;
    collect_namespaced_templates(root, std::string(), idx.entries);
    for (std::size_t i = 0; i < idx.entries.size(); ++i) {
        for (std::size_t j = i + 1; j < idx.entries.size(); ++j) {
            if (idx.entries[i].name == idx.entries[j].name
                && idx.entries[i].prefix != idx.entries[j].prefix) {
                idx.ambiguous.insert(idx.entries[i].name);
                break;
            }
        }
    }
    return idx;
}

// Set for the duration of `instantiate_all`. A parameter would have
// to thread through every recursive `scan_for_requests` call and
// every on-demand entry point; the pass is single-threaded per
// compilation and the pointer is restored on the way out.
thread_local const NsTemplateIndex* g_ns_templates = nullptr;

struct NsTemplateScope {
    const NsTemplateIndex* saved;
    explicit NsTemplateScope(const NsTemplateIndex* v)
        : saved(g_ns_templates) { g_ns_templates = v; }
    ~NsTemplateScope() { g_ns_templates = saved; }
};

bool template_name_is_ambiguous(std::string_view nm) {
    return g_ns_templates && g_ns_templates->ambiguous.count(nm) != 0;
}

// Namespace path a template was declared in, or empty when it is
// unknown / global.
std::string namespace_prefix_of(const Node* decl) {
    if (!g_ns_templates || !decl) return {};
    for (const auto& e : g_ns_templates->entries) {
        if (e.decl == decl) return e.prefix;
    }
    return {};
}

// The qualifier written at a use site: `B::X` -> "B", `N::M::X` ->
// "N::M". Empty when the head is unqualified or carries a shape
// (nested TemplateId) this cheap join can't spell.
bool use_site_qualifier(const Node& head, std::string& out) {
    if (head.kind != NodeKind::QualifiedName || head.children.size() < 2) {
        return false;
    }
    for (std::size_t i = 0; i + 1 < head.children.size(); ++i) {
        const Node* c = head.children[i].get();
        if (!c || c->kind != NodeKind::NameRef) return false;
        if (i) out += "::";
        out.append(c->text.data(), c->text.size());
    }
    return !out.empty();
}

// Pick the declaration a qualified TemplateId head names, when the
// bare name is ambiguous. Returns null to leave the existing
// bare-name behaviour untouched.
const Node* pick_namespaced_template(const Node& head, std::string_view nm) {
    if (!template_name_is_ambiguous(nm)) return nullptr;
    std::string qual;
    if (!use_site_qualifier(head, qual)) return nullptr;
    const Node* suffix_hit = nullptr;
    for (const auto& e : g_ns_templates->entries) {
        if (e.name != nm) continue;
        if (e.prefix == qual) return e.decl;
        // `B::X` written from inside namespace `N` names `N::B::X`.
        if (e.prefix.size() > qual.size() + 2
            && e.prefix.compare(e.prefix.size() - qual.size(), qual.size(),
                                 qual) == 0
            && e.prefix.compare(e.prefix.size() - qual.size() - 2, 2, "::")
                 == 0) {
            suffix_hit = e.decl;
        }
    }
    return suffix_hit;
}

// Collect alias-template declarations keyed by the alias name.
// Used by `scan_for_requests` to expand `bool_constant<false>` ->
// `integral_constant<bool, false>` so the underlying class instance
// gets queued for materialisation. Without this, alias chains that
// land on a class template (`true_type` / `false_type` /
// `unwrap_reference_t<…>`) end up with the class instance
// missing from the registry and lower-time member lookups
// (`false_type::value`) fail with "qualified-name: unresolved".
void collect_alias_templates(const Node& n,
                              std::unordered_map<std::string_view, const Node*>& out) {
    if (n.kind == NodeKind::TemplateDecl && n.children.size() >= 2) {
        const Node* wrapped_p = template_wrapped_decl(n);
        if (wrapped_p && wrapped_p->kind == NodeKind::UsingAliasDecl
            && !wrapped_p->children.empty()
            && wrapped_p->children[0]->kind == NodeKind::NameRef) {
            std::string_view nm = wrapped_p->children[0]->text;
            if (!nm.empty() && out.find(nm) == out.end()) {
                out[nm] = &n;
            }
        }
    }
    for (const auto& c : n.children) collect_alias_templates(*c, out);
}

// Per-`instantiate_all` set of TemplateId nodes whose default-arg
// fill has already happened. Kept as a function-scope static set
// because we need the membership check to survive across the queue
// loop AND across subsequent `instantiate_all` passes (the chain
// loop in compiler.cpp calls us twice). Marking via a Node flag
// doesn't work — `deep_copy` would propagate the marker into
// substituted body subtrees, which would then incorrectly skip
// THEIR own default-arg fill (vector<int>'s allocator default).
// Node-pointer membership avoids that since deep_copy gives the
// copy a fresh address. CB-120.
// CB-215: NodeKeySet (composite ptr+serial) — the previous
// `unordered_set<const Node*>` was vulnerable to Apple's libmalloc
// address reuse. A TemplateId freed during one instantiation phase
// left a stale entry; a fresh TemplateId at the same address tested
// as "already default-filled" and skipped a legitimate mutation.
NodeKeySet& default_filled_tids() {
    static NodeKeySet s;
    return s;
}

// Own the side-table entries created while probing a copied template-id.
bool build_mapping(const Node& template_decl, const Node& template_id,
                    SubstitutionMap& out, SubstitutionPackMap& out_packs,
                    SymbolTable& st);

// Gives the class template-ids in `n`, a default argument put in, the default arguments they leave
// out: `U = Pr<T>` of `S<int>` is `Pr<int, int>` where `Pr` has a default for its second parameter
// ([temp.arg]/4), and the key of `S<int>` says so from the start.
void complete_default_arguments(const Node& n, SymbolTable& st) {
    for (const auto& c : n.children) if (c) complete_default_arguments(*c, st);
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2 || !n.children[0] || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList || has_dependent(n)) return;
    const Node* const head = n.children[0].get();
    const Declaration* d = head->resolved_decl;
    if (!d && head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
        d = head->children.back()->resolved_decl;
    if (!d || !d->is_template || d->kind != DeclKind::Type || !d->template_decl_node
        || d->template_decl_node->children.empty() || !d->template_decl_node->children[0]) return;
    const auto& params = d->template_decl_node->children[0]->children;
    const auto& args = n.children[1]->children;
    if (args.size() >= params.size()
        || std::any_of(params.begin(), params.end(), [](const NodePtr& p) { return !p || p->is_pack; })) return;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    build_mapping(*d->template_decl_node, n, mapping, packs, st);
}

struct DefaultFillScratch {
    const Node* root;
    ~DefaultFillScratch() { if (root) erase(*root); }
    static void erase(const Node& n) {
        default_filled_tids().erase(NodeKey{&n});
        for (const auto& c : n.children) if (c) erase(*c);
    }
};

void mark_default_filled(const Node& n) {
    if (n.kind == NodeKind::TemplateId) {
        default_filled_tids().insert(NodeKey{&n});
    }
    for (const auto& c : n.children) {
        if (c) mark_default_filled(*c);
    }
}

bool is_default_filled(const Node& n) {
    return default_filled_tids().count(NodeKey{&n}) > 0;
}

// Reduce `typename Cls<args>::member` shapes within a substituted
// subtree by looking up `member` as a using-alias inside Cls<args>'s
// class body. Returns nullptr when the shape doesn't match or the
// reduction fails; otherwise returns a fresh substituted alias body.
//
// Necessary for default-arg filling at instantiation time: when a
// class template's default-arg spelling references a sibling param's
// nested type (`Compare = less<typename Container::value_type>`),
// `substitute` only rewrites Container → vector<int>. The remaining
// `typename vector<int>::value_type` keeps the canonical name from
// matching the registered `less<int>` instance, so a fresh
// `priority_queue<int>` materialisation can't find its Compare
// arg's canonical form in the registry and the surrounding class
// instance never lands. CB-74.
NodePtr try_reduce_qname_member(const Node& qname, SymbolTable& st);
bool tree_is_fully_reduced(const Node& n, SymbolTable* reducible_st);
bool names_type_of_instance(const Node& path, SymbolTable& st);

// `Seq<short>::It` with `It` a class or an enumeration in the one body `Seq` has: a type
// itself, there is no alias to replace.
bool names_member_class(const Node& qname) {
    const std::size_t n = qname.children.size();
    if (n < 2 || !qname.children[n - 2] || !qname.children[n - 1]
        || qname.children[n - 1]->kind != NodeKind::NameRef) return false;
    const Node& tid = *qname.children[n - 2];
    if (tid.kind != NodeKind::TemplateId || tid.children.empty() || !tid.children[0]) return false;
    const Node& head = *tid.children[0];   // `Seq` or `ns::Seq`
    const bool qualified = head.kind == NodeKind::QualifiedName;
    if (qualified ? head.children.empty() || !head.children.back() || head.children.back()->kind != NodeKind::NameRef
                  : head.kind != NodeKind::NameRef) return false;
    for (std::size_t i = 0; i + 2 < n; ++i)
        if (qname.children[i] && qname.children[i]->kind == NodeKind::TemplateId) return false;
    const Declaration* cls = head.resolved_decl || !qualified ? head.resolved_decl : head.children.back()->resolved_decl;
    if (qualified && cls && cls->owning_scope && cls->owning_scope->kind == ScopeKind::Class) return false;
    if (!cls || !cls->is_template || cls->has_specialization) return false;
    const Scope* const body = class_scope_of(*cls);
    const auto* const found = body ? body->find_direct(qname.children[n - 1]->text) : nullptr;
    return found && !found->empty()
        && std::all_of(found->begin(), found->end(), [](const Declaration* d) {
               return d && !d->is_template && d->kind == DeclKind::Type && d->ast_node
                   && (d->ast_node->kind == NodeKind::ClassDecl || d->ast_node->kind == NodeKind::EnumDecl);
           });
}

void reduce_typename_member_aliases(Node& n, SymbolTable& st) {
    for (auto& c : n.children) {
        if (!c) continue;
        reduce_typename_member_aliases(*c, st);
        if (NodePtr rep = try_reduce_qname_member(*c, st)) {
            c = std::move(rep);
        }
    }
}

// The same reduction, restricted to nodes in TEMPLATE-ARGUMENT
// position. Run over a freshly substituted instance body: a body
// spelling `Box<typename Trait<A>::type>` only gets `A → int`
// rewritten by `substitute`, leaving `Box<typename Trait<int>::type>`.
// That args-spelling keys the nested instance
// `Box<Trait<int>::type>` — a spelling no other site ever produces
// (the non-dependent form folds to `Box<int>` in
// `fold_variable_templates`), so the member's type never lowers and
// every use of it is a Placeholder.
//
// Deliberately NOT the whole-subtree `reduce_typename_member_aliases`:
// a qualified alias in ordinary type position (`typename
// vector<int>::iterator it;`) lowers fine as-is, and reducing it
// would rewrite instance bodies across std for no gain. Only the
// registry-key-bearing positions need the canonical spelling.
//
// Guarded by `args_are_concrete`: with a still-dependent argument the
// `select_specialization` call inside the reduction cannot pick the
// right specialisation, and the outer template's own instantiation
// will revisit this node with the substitution applied.
// #2033 — the TYPE operand slots of a non-type template argument's
// expression: `sizeof(T)` / `alignof(T)` (SizeofType / SizeofExpr —
// `sizeof(a)` with a type `a` parses as SizeofExpr) and a cast's target
// type (CastExpr / NamedCast child 0). A concrete alias-template id or
// `Head<args>::member` there is reduced with the SAME reducers
// `reduce_template_args_of` applies to a whole argument; nested
// template-argument lists are left to the caller's own walk.
//
// ONE-SIDED: the reducers pick a partial specialisation by matching
// the operand's arguments, and a non-type argument that is still an
// EXPRESSION (`__is_same(int, double)`, `N + 1`, `Tr<int>::value`) does
// not match a value pattern (`conditional<false, T, F>`), so the pick
// falls to the PRIMARY — a wrong type, silently (the same happens to a
// whole argument today; filed with this change). An operand whose
// value arguments are not ALL literals after the pipeline's own
// constant fold is therefore left as written: the argument then stays
// unfoldable, which is the loud `reject no-identity` it was before.
bool value_args_all_literal(const Node& n) {
    if (n.kind == NodeKind::TemplateArgList) {
        for (const auto& a : n.children) {
            if (!a) continue;
            switch (a->kind) {
                case NodeKind::IntegerLit:
                case NodeKind::BoolLit:
                case NodeKind::CharLit:
                case NodeKind::BuiltinType:
                case NodeKind::PointerType:
                case NodeKind::ReferenceType:
                case NodeKind::QualifiedType:
                case NodeKind::TemplateId:
                case NodeKind::PackExpansion:
                    break;
                case NodeKind::NameRef:
                case NodeKind::QualifiedName: {
                    // A name is a TYPE argument only when it is pinned
                    // to a type; an unpinned or value-pinned name may
                    // be an unfolded constant.
                    const Declaration* d = a->resolved_decl;
                    if (!d && a->kind == NodeKind::QualifiedName
                        && !a->children.empty() && a->children.back()) {
                        d = a->children.back()->resolved_decl;
                    }
                    if (!d || (d->kind != DeclKind::Type
                               && d->kind != DeclKind::TypeAlias)) {
                        return false;
                    }
                    break;
                }
                default:
                    return false;
            }
            if (a->kind == NodeKind::TemplateId && !a->children.empty()
                && a->children[0] && a->children[0]->resolved_decl
                && a->children[0]->resolved_decl->kind
                       == DeclKind::Variable) {
                return false;   // a variable template: a value
            }
        }
    }
    for (const auto& c : n.children) {
        if (c && !value_args_all_literal(*c)) return false;
    }
    return true;
}

void reduce_type_operand_slot(NodePtr& slot, SymbolTable& st) {
    if (!slot) return;
    if (slot->kind != NodeKind::TemplateId
        && slot->kind != NodeKind::QualifiedName) {
        return;
    }
    semantics::fold_template_arg_constants(*slot, st);
    if (!value_args_all_literal(*slot)) return;
    NodePtr rep;
    if (slot->kind == NodeKind::TemplateId && args_are_concrete(*slot)) {
        rep = try_reduce_alias_template_id(*slot, st);
    } else if (slot->kind == NodeKind::QualifiedName
               && args_are_concrete(*slot)) {
        rep = try_reduce_qname_member(*slot, st);
    }
    if (rep) {
        rep->start_loc = slot->start_loc;
        rep->end_loc = slot->end_loc;
        slot = std::move(rep);
    }
}

void reduce_type_operands_in_nttp_expr(Node& e, SymbolTable& st) {
    // A nested template-id's own argument list is reached by the
    // caller's walk (`reduce_typename_member_aliases_in_template_args`
    // visits every TemplateArgList), so stop there.
    if (e.kind == NodeKind::TemplateArgList) return;
    switch (e.kind) {
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr:
            if (e.children.size() == 1) reduce_type_operand_slot(e.children[0], st);
            break;
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
            if (e.children.size() == 2) reduce_type_operand_slot(e.children[0], st);
            break;
        default:
            break;
    }
    for (auto& c : e.children) {
        if (c) reduce_type_operands_in_nttp_expr(*c, st);
    }
}

void reduce_template_args_of(Node& n, SymbolTable& st) {
    // Intrinsic type-trait calls (`__is_convertible_to(From, To)`)
    // carry TYPE arguments in their ArgList — the same alias shapes
    // in the same "must match structurally" role, read by
    // fold_intrinsics' peels which don't know alias templates.
    // Restricted to `__`-prefixed callees so ordinary call args are
    // never rewritten (#494 concepts cluster).
    bool intrinsic_args = false;
    if (n.kind == NodeKind::CallExpr
        && n.children.size() >= 2
        && n.children[0]
        && n.children[0]->kind == NodeKind::NameRef
        && n.children[0]->text.size() >= 2
        && n.children[0]->text[0] == '_'
        && n.children[0]->text[1] == '_'
        && n.children[1]
        && n.children[1]->kind == NodeKind::ArgList) {
        intrinsic_args = true;
    }
    if (n.kind != NodeKind::TemplateArgList && !intrinsic_args) return;
    Node& arg_holder = intrinsic_args ? *n.children[1] : n;
    // `R<A<int>::v, int>::type` read from the primary template because `A<int>::v`
    // is not a value yet: the argument stays as written for the fold that decides.
    auto put = [&](NodePtr& slot, NodePtr rep, long guesses) {
        if (!rep || undecided_alias_pick_count() != guesses) return;
        rep->start_loc = slot->start_loc;
        rep->end_loc = slot->end_loc;
        slot = std::move(rep);
    };
    for (auto& a : arg_holder.children) {
        if (!a) continue;
        // #2033 — a NON-TYPE argument written as an EXPRESSION
        // (`Mx<sizeof(a) == sizeof(B) ? 5 : 1, …>`, which is what the
        // pre-instantiation `fold_variable_templates` STEP leaves in a
        // PATTERN when it lifts a dependent `Rk<T, H>::value` whose
        // initializer names a class-scope alias or a defaulted
        // parameter: `sizeof(typename Id<T>::type)`, `sizeof(id_t<T>)`)
        // carries TYPES in its operands, and after substitution they
        // are the same `Trait<int>::type` / `alias_t<int>` shapes this
        // function reduces when they stand as a whole argument. The
        // argument's identity is its VALUE ([temp.type]/1), and both
        // the folder (`fold_template_arg_constants`) and the key
        // speller size a type from the AST alone (`sizeof_of_type_ast`
        // has no alias peel), so an unreduced operand left the value
        // unfoldable and the instance was REFUSED (`reject no-identity`)
        // — the direct use from a non-template context folds because
        // the STEP's own type-alias inlining reached it there. Same
        // reduction, one level down: the type OPERANDS of the
        // expression (sizeof / alignof, cast targets), nothing else.
        if (a->kind != NodeKind::TemplateId
            && a->kind != NodeKind::NameRef
            && a->kind != NodeKind::QualifiedName) {
            reduce_type_operands_in_nttp_expr(*a, st);
            continue;
        }
        // Alias-template TID in arg position
        // (`is_same_v<common_reference_t<X, Y>, Z>`): the spelling
        // hook reduces it for registry KEYS, but the var-template
        // fold matches specializations against the arg NODES —
        // reduce in place so both agree (#494 concepts cluster).
        if (a->kind == NodeKind::TemplateId && args_are_concrete(*a)) {
            const long guesses = undecided_alias_pick_count();
            put(a, try_reduce_alias_template_id(*a, st), guesses);
            continue;
        }
        // Plain NameRef naming an alias whose chain ends in a
        // `TID::member` shape (`using CR = common_reference<…>::type;
        // is_same_v<CR, …>`): same reduction, one indirection away.
        // NOT a spelling — this REWRITES the arg node the var-template
        // fold matches specializations against (#494), which the
        // engine's C-5a leg cannot do for it.
        if (a->kind == NodeKind::NameRef) {
            const long guesses = undecided_alias_pick_count();
            put(a, try_reduce_alias_nameref_arg(*a, st), guesses);
            continue;
        }
        if (a->kind != NodeKind::QualifiedName) continue;
        if (!args_are_concrete(*a)) continue;
        const long guesses = undecided_alias_pick_count();
        put(a, try_reduce_qname_member(*a, st), guesses);
    }
}

void reduce_typename_member_aliases_in_template_args(Node& n,
                                                     SymbolTable& st) {
    for (auto& c : n.children) {
        if (!c) continue;
        reduce_typename_member_aliases_in_template_args(*c, st);
    }
    reduce_template_args_of(n, st);
}

// A class-scope alias used as a TEMPLATE ARGUMENT by a SIBLING member
// of the same class template survives substitution verbatim:
//
//   template<class T> struct Box {
//       using iterator     = It<T>;
//       using rev_iterator = Rev<iterator>;   // <- `iterator` is not
//   };                                        //    a template param
//
// `substitute` rewrites template PARAMETERS only, so `Box<int>`'s body
// still spells `Rev<iterator>`. `instantiate_all` then files that as a
// REAL registry entry — a decoy beside the genuine `Rev<It<int>>` —
// whose members carry the primary's dependent spelling. Every consumer
// keying a receiver by that spelling gets a HIT on the decoy (not a
// miss, so the "retry with a fuller spelling" fallbacks never run), and
// `auto i = r.base()` deduces nothing: the local lowers untyped and
// traps at run time. std/list hits this through `using
// const_reverse_iterator = std::reverse_iterator<const_iterator>;`
// (#517 item 3).
//
// Splice the alias's own — already substituted — target in instead, so
// the argument names the same type the alias does. Bounded to keep the
// rewrite from changing any spelling the primary didn't already imply:
// only aliases declared directly in THIS class body are collected, only
// bare-NameRef arguments are rewritten, and only a fully concrete
// target is spliced (a still-dependent one would bake an unbound
// parameter into the key). Nested class bodies are skipped so a
// redeclaration inside one keeps its own meaning.
using ClassScopeAliasMap =
    std::unordered_map<std::string_view, const Node*>;

void collect_class_scope_alias_targets(const Node& body,
                                       ClassScopeAliasMap& out) {
    for (const auto& c : body.children) {
        if (!c) continue;
        // `static` / access wrappers keep the declaration one level
        // down; an alias never carries one, but a DeclModifierList is
        // cheap to look through.
        const Node* d = c.get();
        if (d->kind == NodeKind::DeclModifierList
            && !d->children.empty() && d->children.back()) {
            d = d->children.back().get();
        }
        if (d->kind == NodeKind::UsingAliasDecl
            && d->children.size() >= 2
            && d->children[0] && d->children[1]
            && d->children[0]->kind == NodeKind::NameRef) {
            out[d->children[0]->text] = d->children[1].get();
        } else if (d->kind == NodeKind::TypedefDecl
                   && d->children.size() >= 2
                   && d->children[0] && d->children[1]
                   && d->children[1]->kind == NodeKind::NameRef) {
            out[d->children[1]->text] = d->children[0].get();
        }
    }
}

// True when a TemplateId's head resolves to an ALIAS TEMPLATE
// (`iterator_t<V>`). Such a spelling is not self-contained — it has to
// stay routed through `try_reduce_alias_template_id` / the spelling
// hook, and splicing it into a sibling's argument list re-creates the
// "alias-template-id leaks into IR without a fully-substituted
// underlying type" shape std/ranges' `reverse_view` documents in place
// (tests/std/ranges/reverse_view).
}  // namespace

bool template_id_names_alias_template(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.empty()) {
        return false;
    }
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    return d && d->ast_node
           && d->ast_node->kind == NodeKind::UsingAliasDecl
           && d->template_decl_node;
}

namespace {
void type_member_expressions(NodePtr& slot, const Node& qname, const Declaration& cls,
                             const SubstitutionMap& mapping,
                             const SubstitutionPackMap& pack_mapping, SymbolTable& st);
bool nested_class_member_specialized(SymbolTable& st, const Declaration* owner, std::string_view name,
                                     bool in_plain_class);
// The alias template `name` declared in the class body `cls`, or null.
const Declaration* alias_template_in(const Node* cls, std::string_view name, const SymbolTable& st) {
    const Scope* members = cls ? st.scope_for(cls) : nullptr;
    const auto* found = members && members->kind == ScopeKind::Class ? members->find_direct(name) : nullptr;
    if (!found) return nullptr;
    for (const Declaration* d : *found) {
        if (d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl && d->template_decl_node)
            return d;
    }
    return nullptr;
}

const Scope* class_scope_around(const Scope* s) {
    while (s && s->kind == ScopeKind::TemplateParams) s = s->parent;
    return s && s->kind == ScopeKind::Class ? s : nullptr;
}

// A class around a member alias template, and the path that names it outside.
struct ClassAround {
    const Scope* members;
    const Node* path;
};

// The type `n`, written in the classes `around` (the innermost first), as it is written
// outside: a member's name becomes `path::name`, the class's own `path`.
void qualify_member_names(NodePtr& n, const std::vector<ClassAround>& around,
                          const SubstitutionMap& params, const SubstitutionPackMap& packs) {
    if (!n) return;
    if (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::MemberAccess) {
        if (!n->children.empty()) qualify_member_names(n->children[0], around, params, packs);
        return;
    }
    if (n->kind != NodeKind::NameRef) {
        // `at<U>` names the template, not this class.
        const bool id = n->kind == NodeKind::TemplateId && !n->children.empty() && n->children[0]
            && n->children[0]->kind == NodeKind::NameRef
            && std::none_of(around.begin(), around.end(), [&](const ClassAround& c) {
                   return c.members->find_direct(n->children[0]->text);
               });
        for (std::size_t i = id ? 1 : 0; i < n->children.size(); ++i)
            qualify_member_names(n->children[i], around, params, packs);
        return;
    }
    if (params.count(n->text) || packs.count(n->text)) return;
    for (const ClassAround& c : around) {
        if (c.members->owning_decl && n->text == c.members->owning_decl->name) {
            n = deep_copy(*c.path);
            return;
        }
        const auto* found = c.members->find_direct(n->text);
        if (!found || found->empty()) continue;
        auto path = std::make_unique<Node>();
        path->kind = NodeKind::QualifiedName;
        path->start_loc = n->start_loc;
        path->end_loc = n->end_loc;
        if (c.path->kind == NodeKind::QualifiedName) {
            for (const auto& part : c.path->children) path->children.push_back(deep_copy(*part));
        } else {
            path->children.push_back(deep_copy(*c.path));
        }
        // A constant has its value by its declaration.
        const Declaration* const value = found->size() == 1 && found->front()
                && (found->front()->kind == DeclKind::Enumerator || found->front()->kind == DeclKind::Variable)
            ? found->front() : nullptr;
        path->resolved_decl = n->resolved_decl = const_cast<Declaration*>(value);
        n->is_dependent = false;
        path->children.push_back(std::move(n));
        n = std::move(path);
        return;
    }
}
}  // namespace

namespace {
// The class template-id before `::name` of a head, through plain aliases
// (`using T = H<int>;`, `T::ptr<long>`), and the classes nested in it that stand between
// (`V<int>::N::ptr<long>`); no template-id for anything else.
struct AliasOwner {
    const Node* id = nullptr;
    std::vector<const Node*> nested;   // the outermost first: a name, or `R<char>`
    std::vector<NodePtr> made;
};

AliasOwner alias_owner(const Node& head) {
    std::vector<const Node*> path;
    const std::function<void(const Node&)> flatten = [&](const Node& n) {
        for (const auto& c : n.children) {
            if (c && c->kind == NodeKind::QualifiedName) flatten(*c);
            else path.push_back(c.get());
        }
    };
    flatten(head);
    AliasOwner owner;
    if (!path.empty()) path.pop_back();
    while (!path.empty()) {
        const Node* c = path.back();
        path.pop_back();
        if (!c) return {};
        const Node* id = c;
        for (int hop = 0; hop < 16 && id && id->kind == NodeKind::NameRef; ++hop)
            id = canonical::peel_alias_target(*id);
        if (id && id->kind == NodeKind::TemplateId) {
            if (id->children.size() < 2 || !id->children[0] || !id->children[1]) return {};
            // `V<int>::R<char>::ptr<long>` with a member class template `R`.
            const Node& name = *id->children[0];
            const bool of_class = name.kind == NodeKind::QualifiedName ? !name.children.empty() : !path.empty();
            const Declaration* const primary = class_template_primary(name);
            if (of_class && (!primary || (primary->owning_scope && class_scope_around(primary->owning_scope)))) {
                const Node* const leaf = name.kind == NodeKind::QualifiedName ? name.children.back().get() : &name;
                if (!leaf || leaf->kind != NodeKind::NameRef) return {};
                auto member = std::make_unique<Node>();
                member->kind = NodeKind::TemplateId;
                member->start_loc = id->start_loc;
                member->end_loc = id->end_loc;
                member->children.push_back(deep_copy(*leaf));
                member->children.push_back(deep_copy(*id->children[1]));
                if (id != c) path.clear();
                if (name.kind == NodeKind::QualifiedName) {
                    flatten(name);
                    path.pop_back();
                }
                owner.nested.insert(owner.nested.begin(), member.get());
                owner.made.push_back(std::move(member));
                continue;
            }
            owner.id = id;
            return owner;
        }
        // `using NI = V<int>::N;`, `NI::ptr<long>`
        if (id && id->kind == NodeKind::QualifiedName) {
            path.clear();
            flatten(*id);
            continue;
        }
        if (id || c->kind != NodeKind::NameRef) return {};
        owner.nested.insert(owner.nested.begin(), c);
    }
    return {};
}

std::string_view name_of_nested(const Node& nested) {
    return nested.kind == NodeKind::TemplateId ? nested.children[0]->text : nested.text;
}

// The member class `nested`, a name or `R<char>`, of the class `cls`, or null.
const Declaration* member_class_named(const Node* cls, const Node& nested, const SymbolTable& st) {
    const Scope* const members = cls ? st.scope_for(cls) : nullptr;
    const auto* const found = members ? members->find_direct(name_of_nested(nested)) : nullptr;
    if (!found || found->size() != 1 || !found->front()) return nullptr;
    const Declaration& d = *found->front();
    if (d.is_template != (nested.kind == NodeKind::TemplateId) || !d.ast_node
        || d.ast_node->kind != NodeKind::ClassDecl) return nullptr;
    // The choice among its specializations is not made here.
    if (d.is_template && (!d.template_decl_node || !st.specializations_of(&d).empty()
                          || !d.member_specializations.empty())) return nullptr;
    return &d;
}

// The class that `nested` names inside the class `cls`, or null.
const Node* class_nested_in(const Node* cls, const std::vector<const Node*>& nested, const SymbolTable& st) {
    for (const Node* name : nested) {
        const Declaration* const member = member_class_named(cls, *name, st);
        cls = member ? member->ast_node : nullptr;
    }
    return cls;
}

// The types of the bases of the class `cls`.
std::vector<const Node*> types_of_bases(const Node& cls) {
    std::vector<const Node*> types;
    const auto add = [&](const NodePtr& spec) {
        if (spec && spec->kind == NodeKind::BaseSpec && !spec->children.empty() && spec->children[0])
            types.push_back(spec->children[0].get());
    };
    for (const auto& c : cls.children) {
        add(c);
        if (c && c->kind == NodeKind::BaseSpecList)
            for (const auto& spec : c->children) add(spec);
    }
    return types;
}

// `C<int>::s<char>` as the member of `base`, a base of `C<int>`.
NodePtr member_id_in_base(const Node& tid, NodePtr base) {
    auto path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = tid.start_loc;
    path->end_loc = tid.end_loc;
    path->children.push_back(std::move(base));
    path->children.push_back(deep_copy(*tid.children[0]->children.back()));
    path->children.back()->resolved_decl = nullptr;
    auto id = std::make_unique<Node>();
    id->kind = NodeKind::TemplateId;
    id->start_loc = tid.start_loc;
    id->end_loc = tid.end_loc;
    id->children.push_back(std::move(path));
    id->children.push_back(deep_copy(*tid.children[1]));
    return id;
}
}  // namespace

// The class that the specialization or the template `d` declares.
static const Node* class_of_specialization(const Declaration& d) {
    const Node* const n = d.ast_node;
    return n && n->kind == NodeKind::TemplateDecl ? template_wrapped_decl(*n) : n;
}

namespace {
// `asked`: the class templates on the way to this base.
const Declaration* member_alias_template_from(const Node& tid, const SymbolTable& st,
                                              std::vector<const Declaration*>& asked) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2 || !tid.children[0]
        || !tid.children[1]) return nullptr;
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName) return nullptr;
    const AliasOwner owner = alias_owner(head);
    const Node* const member = head.children.empty() ? nullptr : head.children.back().get();
    if (!owner.id || !member || member->kind != NodeKind::NameRef) return nullptr;
    const Declaration* primary = class_template_primary(*owner.id->children[0]);
    if (!primary || !primary->template_decl_node
        || std::find(asked.begin(), asked.end(), primary) != asked.end()) return nullptr;
    const Node* const cls = class_nested_in(primary->ast_node, owner.nested, st);
    const Declaration* alias = alias_template_in(cls, member->text, st);
    // Or only a specialization has the name, `template <class O> struct Q<O*> {
    // template <class X> using A = O; };`: which one the arguments take is asked later.
    const Scope* const members = cls ? st.scope_for(cls) : nullptr;
    const bool in_primary = members && members->find_direct(member->text);
    if (!alias && !in_primary && cls) {
        asked.push_back(primary);
        for (const Node* base : types_of_bases(*cls)) {
            const Declaration* const inherited =
                member_alias_template_from(*member_id_in_base(tid, deep_copy(*base)), st, asked);
            if (inherited && alias) return nullptr;
            if (inherited) alias = inherited;
        }
    }
    const Declaration* const pin = head.resolved_decl ? head.resolved_decl : member->resolved_decl;
    if (pin && pin == alias) return alias;
    for (const Declaration* spec : st.specializations_of(primary)) {
        const Declaration* const own =
            spec ? alias_template_in(class_nested_in(class_of_specialization(*spec), owner.nested, st),
                                     member->text, st) : nullptr;
        if (own && pin == own) return own;
        if (!alias && !in_primary) alias = own;
    }
    return pin ? nullptr : alias;
}
}  // namespace

const Declaration* member_alias_template_of_class_template(const Node& tid, const SymbolTable& st) {
    std::vector<const Declaration*> asked;
    return member_alias_template_from(tid, st, asked);
}

namespace {
// `C<int>::traits::ra<U>`, `traits` an alias in `C`: the class before `ra`.
void reduce_owner_of_head(Node& tid, SymbolTable& st) {
    Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName || head.children.size() < 2) return;
    NodePtr prefix;
    if (head.children.size() == 2) {
        if (head.children[0] && head.children[0]->kind == NodeKind::QualifiedName)
            prefix = deep_copy(*head.children[0]);
    } else if (std::any_of(head.children.begin(), head.children.end(), [](const NodePtr& c) {
                   return c && c->kind == NodeKind::TemplateId; })) {
        prefix = deep_copy(head);
        prefix->children.pop_back();
        prefix->resolved_decl = nullptr;
    }
    NodePtr owner = prefix ? try_reduce_qname_member(*prefix, st) : nullptr;
    if (!owner) return;
    NodePtr member = std::move(head.children.back());
    head.children.clear();
    head.children.push_back(std::move(owner));
    head.children.push_back(std::move(member));
}

void reduce_owners_of_heads(Node& n, SymbolTable& st) {
    for (auto& c : n.children) {
        if (c && c->kind != NodeKind::DecltypeExpr) reduce_owners_of_heads(*c, st);
    }
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2 && n.children[0])
        reduce_owner_of_head(n, st);
}
}  // namespace

namespace {
// Each `decltype` in `slot`, the type-id of an alias template in `cls`, that reads a member
// of the class becomes one of `names`, for the type at the same place in `types`.
void name_types_of_members(NodePtr& slot, const Node& path, const Declaration& cls,
                           const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                           SymbolTable& st, std::deque<std::string>& names, std::vector<NodePtr>& types) {
    if (!slot) return;
    if (slot->kind != NodeKind::DecltypeExpr) {
        for (auto& c : slot->children) name_types_of_members(c, path, cls, mapping, packs, st, names, types);
        return;
    }
    NodePtr type = deep_copy(*slot);
    type_member_expressions(type, path, cls, mapping, packs, st);
    if (!type || type->kind == NodeKind::DecltypeExpr) return;
    names.push_back("decltype " + std::to_string(names.size()));
    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = names.back();
    name->is_dependent = true;
    name->start_loc = slot->start_loc;
    name->end_loc = slot->end_loc;
    slot = std::move(name);
    types.push_back(std::move(type));
}
}  // namespace

namespace {
// Reads what is written in a class as it is written outside: with the paths of the classes
// around it, the innermost first, and the arguments of their templates.
struct OutsideOfClass {
    std::vector<NodePtr> paths;
    std::vector<ClassAround> classes;
    SubstitutionMap& mapping;
    SubstitutionPackMap& packs;
    SymbolTable& st;

    NodePtr read(const Node& written) const { return read(written, mapping); }
    NodePtr read(const Node& written, const SubstitutionMap& arguments) const {
        NodePtr type = deep_copy(written);
        qualify_member_names(type, classes, arguments, packs);
        SubstitutionResult sub = substitute(*type, arguments, packs, st.target_info());
        return sub.ok ? std::move(sub.tree) : nullptr;
    }

    // Gives `id` the default arguments of its template `td`, a member of the innermost class:
    // `template <class U, class W = T>`. False when one cannot be read.
    bool fill_defaults(const Node& td, Node& id) const {
        const auto& params = td.children[0]->children;
        ChildList& args = id.children[1]->children;
        SubstitutionMap seen = mapping;
        for (std::size_t i = 0; i < params.size() && params[i] && !params[i]->is_pack; ++i) {
            if (i == args.size()) {
                const Node* const value = ast_helpers::template_param_default(*params[i]);
                if (!value) break;
                NodePtr arg = read(*value, seen);
                if (!arg) return false;
                args.push_back(std::move(arg));
            }
            seen[ast_helpers::template_param_name(*params[i])] = args[i].get();
        }
        return true;
    }

    // From `owner`, `V<int>`, through the member classes `nested` to `cls`.
    bool enter(const Node& owner, const Node& cls, const std::vector<const Node*>& nested) {
        std::vector<const Scope*> scopes;   // the innermost first
        for (const Scope* s = st.scope_for(&cls); s && scopes.size() <= nested.size();
             s = class_scope_around(s->parent)) scopes.push_back(s);
        if (scopes.size() != nested.size() + 1) return false;
        paths.push_back(deep_copy(owner));
        classes.push_back({scopes.back(), paths.back().get()});
        for (std::size_t i = 0; i < nested.size(); ++i) {
            const Node& outer = *classes.front().path;
            auto path = std::make_unique<Node>();
            path->kind = NodeKind::QualifiedName;
            path->start_loc = outer.start_loc;
            path->end_loc = outer.end_loc;
            if (outer.kind == NodeKind::QualifiedName)
                for (const auto& part : outer.children) path->children.push_back(deep_copy(*part));
            else
                path->children.push_back(deep_copy(outer));
            NodePtr name = deep_copy(*nested[i]);
            if (name->kind == NodeKind::TemplateId) {
                const Declaration* const around = classes.front().members->owning_decl;
                const Declaration* const member = around ? member_class_named(around->ast_node, *name, st) : nullptr;
                if (!member || !fill_defaults(*member->template_decl_node, *name)) return false;
                paths.push_back(deep_copy(*name));   // the arguments bound here
                SubstitutionMap bound;
                SubstitutionPackMap bound_packs;
                if (!build_mapping(*member->template_decl_node, *paths.back(), bound, bound_packs, st)) return false;
                for (const auto& [param, value] : bound) mapping[param] = value;
                for (const auto& [param, values] : bound_packs) packs[param] = values;
                path->children.push_back(std::move(name->children[0]));
                name->children[0] = std::move(path);
                path = std::move(name);
            } else {
                path->children.push_back(std::move(name));
            }
            paths.push_back(std::move(path));
            classes.insert(classes.begin(), {scopes[scopes.size() - 2 - i], paths.back().get()});
        }
        return true;
    }
};
}  // namespace

NodePtr expand_member_alias_template(const Node& tid, SymbolTable& st) {
    const Declaration* alias = member_alias_template_of_class_template(tid, st);
    if (!alias) return nullptr;
    const NodePtr copy = deep_copy(tid);
    DefaultFillScratch scratch{copy.get()};
    const Node& path = *copy->children[0];
    const AliasOwner around = alias_owner(path);
    const NodePtr owner_copy = deep_copy(*around.id);
    DefaultFillScratch owner_scratch{owner_copy.get()};
    const Node& owner = *owner_copy;
    const Declaration& primary = *class_template_primary(*owner.children[0]);
    for (std::size_t i = 0; i < around.nested.size(); ++i)
        if (nested_class_member_specialized(st, i == 0 ? &primary : nullptr, name_of_nested(*around.nested[i]),
                                            /*in_plain_class=*/false)) return nullptr;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    if (!build_mapping(*primary.template_decl_node, owner, mapping, packs, st)) return nullptr;
    SpecMatch pick;
    const Declaration* chosen = &primary;
    if (!st.specializations_of(&primary).empty()) {
        if (has_dependent(*owner.children[1]) && !args_are_concrete(*owner.children[1])) return nullptr;
        std::vector<const Node*> requested;
        for (const auto& a : owner.children[1]->children) requested.push_back(a.get());
        pick = select_specialization(st, primary, requested);
        if (pick.undecided || pick.ambiguous || pick.constraint_undecided) return nullptr;
        if (pick.spec) {
            chosen = pick.spec;
            mapping = pick.spec_mapping;
            packs = pick.spec_pack_mapping;
        }
    }
    const Node* const cls = class_nested_in(class_of_specialization(*chosen), around.nested, st);
    if (!cls) return nullptr;
    OutsideOfClass outside{{}, {}, mapping, packs, st};
    if (!outside.enter(owner, *cls, around.nested)) return nullptr;
    alias = alias_template_in(cls, path.children.back()->text, st);
    if (!alias) {
        // Of a base, `struct C : B<T> {};`.
        thread_local int depth = 0;
        struct Deeper {
            Deeper() { ++depth; }
            ~Deeper() { --depth; }
        } const deeper;
        for (const Node* type : types_of_bases(*cls)) {
            NodePtr base = depth < 64 ? outside.read(*type) : nullptr;
            if (!base) return nullptr;
            const NodePtr id = member_id_in_base(*copy, std::move(base));
            if (member_alias_template_of_class_template(*id, st)) return expand_member_alias_template(*id, st);
        }
        return nullptr;
    }
    // The alias's own parameters hide the class's.
    SubstitutionMap own;
    SubstitutionPackMap own_packs;
    if (!outside.fill_defaults(*alias->template_decl_node, *copy)
        || !build_mapping(*alias->template_decl_node, *copy, own, own_packs, st)) return nullptr;
    for (const auto& [name, value] : own) mapping[name] = value;
    for (const auto& [name, values] : own_packs) packs[name] = values;
    NodePtr body = deep_copy(*alias->ast_node->children[1]);
    // The type of `decltype(m)` is found in the class, and is not looked at again.
    std::vector<NodePtr> member_types;
    std::deque<std::string> names;
    if (const Declaration* const own_class = st.scope_for(cls)->owning_decl)
        name_types_of_members(body, path, *own_class, mapping, packs, st, names, member_types);
    for (std::size_t i = 0; i < names.size(); ++i) mapping[names[i]] = own[names[i]] = member_types[i].get();
    // Before the substitution: a name of an argument is no member.
    qualify_member_names(body, outside.classes, own, own_packs);
    SubstitutionResult sub = substitute(*body, mapping, packs, st.target_info());
    if (!sub.ok || !sub.tree) return nullptr;
    bind_zero_arg_calls_at_definition(*sub.tree, alias->owning_scope, st);
    reduce_owners_of_heads(*sub.tree, st);
    if (args_are_concrete(tid) && !semantics::evaluate_array_bounds_in(*sub.tree, st)) return nullptr;
    sub.tree->start_loc = tid.start_loc;
    sub.tree->end_loc = tid.end_loc;
    return std::move(sub.tree);
}

namespace {

// #707 — the name a (possibly modifier-wrapped) local alias node
// declares, or empty. Same two shapes `collect_class_scope_alias_
// targets` reads: `using X = T;` and `typedef T X;`.
std::string_view local_alias_decl_name(const Node& c) {
    const Node* d = &c;
    if (d->kind == NodeKind::DeclModifierList
        && !d->children.empty() && d->children.back()) {
        d = d->children.back().get();
    }
    if (d->kind == NodeKind::UsingAliasDecl
        && !d->children.empty() && d->children[0]
        && d->children[0]->kind == NodeKind::NameRef) {
        return d->children[0]->text;
    }
    if (d->kind == NodeKind::TypedefDecl
        && d->children.size() >= 2 && d->children[1]
        && d->children[1]->kind == NodeKind::NameRef) {
        return d->children[1]->text;
    }
    return {};
}

// Is `name` a declaration of the class whose pattern is `pattern`? A name the
// pattern spells has no declaration yet; one that came with an argument of the
// instance (`List<Box<Node>>` over a `List` with an alias `Node` of its own) has
// the one of its own scope ([temp.arg.type], [basic.lookup.unqual]).
bool may_name_member_of(const Node& name, const Node& pattern) {
    if (!name.resolved_decl) return true;
    const Scope* s = name.resolved_decl->owning_scope;
    return s && s->kind == ScopeKind::Class && s->owning_decl && s->owning_decl->ast_node == &pattern;
}

void rewrite_sibling_alias_args(Node& n, const ClassScopeAliasMap& aliases,
                                bool is_class_body, const Node& pattern,
                                const std::unordered_set<std::string_view>& shadowed) {
    if (!is_class_body && n.kind == NodeKind::ClassBody) return;
    // #707 — a function-local `using iterator = int;` SHADOWS the
    // class-scope alias from its declaration point to the end of its
    // block: matching by text alone respelled the local's uses with
    // the class target and materialised decoy registry instances.
    // Walk a Block's children in order, growing a scoped copy of the
    // shadow set as local alias declarations pass by.
    if (n.kind == NodeKind::Block) {
        std::unordered_set<std::string_view> local = shadowed;
        for (auto& c : n.children) {
            if (!c) continue;
            rewrite_sibling_alias_args(*c, aliases, false, pattern, local);
            std::string_view name = local_alias_decl_name(*c);
            if (!name.empty()) local.insert(name);
        }
        return;
    }
    if (n.kind == NodeKind::TemplateArgList) {
        for (auto& a : n.children) {
            if (!a || a->kind != NodeKind::NameRef) continue;
            if (shadowed.count(a->text)) continue;   // #707
            if (!may_name_member_of(*a, pattern)) continue;
            auto it = aliases.find(a->text);
            if (it == aliases.end() || !it->second) continue;
            const Node& target = *it->second;
            // ONLY a template-id target. That is the shape this fix is
            // about (`using iterator = It<T>;`), and it is the one
            // whose substituted form is a self-contained spelling. A
            // qualified target (`using value_type = typename
            // iterator_traits<It>::value_type;`) must keep going
            // through `try_reduce_qname_member` above — splicing it
            // here re-enters `lower_type`'s alias chase and blows the
            // stack (tests/unit/tree_interp/
            // lower_type_alias_occurs_check).
            if (target.kind != NodeKind::TemplateId) continue;
            if (template_id_names_alias_template(target)) continue;
            if (!args_are_concrete(target)) continue;
            NodePtr rep = deep_copy(target);
            rep->start_loc = a->start_loc;
            rep->end_loc = a->end_loc;
            a = std::move(rep);
        }
    }
    for (auto& c : n.children) {
        if (c) rewrite_sibling_alias_args(*c, aliases, false, pattern, shadowed);
    }
}

// Entry point: `tree` is a freshly substituted class-instance body
// (a ClassDecl) of `pattern`. No-op for every other instance kind.
void reduce_sibling_alias_template_args(Node& tree, const Node& pattern) {
    if (tree.kind != NodeKind::ClassDecl) return;
    for (auto& c : tree.children) {
        if (!c || c->kind != NodeKind::ClassBody) continue;
        ClassScopeAliasMap aliases;
        collect_class_scope_alias_targets(*c, aliases);
        if (aliases.empty()) continue;
        rewrite_sibling_alias_args(*c, aliases, /*is_class_body=*/true, pattern, {});
    }
}

// The same reduction restricted to STATIC_ASSERT subtrees in
// concrete code (template bodies skipped wholesale). Two hard-won
// bounds (#546 regressions caught by tests/std/map/insert_returns_
// pair.in): (a) reducing args inside std's PRIMARY template bodies
// bakes wrong spellings into every instance; (b) reducing ordinary
// user code (`pair<map<int,int>::iterator, bool> r = …`) drifts the
// user-side spelling away from the registry key the #546 machinery
// agreed on. A static_assert's condition feeds only the constexpr
// evaluator — no registry key derives from it — so the trait-fold
// spec matching can safely see the reduced form there
// (`is_same_v<duration<float>::rep, float>`, #494).
void reduce_member_alias_args_walk(Node& n, SymbolTable& st,
                                   bool in_static_assert) {
    if (n.kind == NodeKind::TemplateDecl) return;
    const bool sa = in_static_assert
        || n.kind == NodeKind::StaticAssertDecl;
    for (auto& c : n.children) {
        if (!c) continue;
        reduce_member_alias_args_walk(*c, st, sa);
    }
    if (sa) reduce_template_args_of(n, st);
}

// The template a specialization or an instance is made from, or the class itself.
const Declaration& template_or_self(const Declaration& d) {
    return d.specialization_of ? *d.specialization_of : d;
}

// c6f1p — a Declaration naming a class whose member aliases are
// CONCRETE as written: a non-template class that is not nested in a
// template (a class template's member class, a local class of a
// function template) and not a specialization. Anything else declines
// here, which is what every leg did before.
bool names_plain_class(const Declaration& d) {
    if (!d.ast_node || d.ast_node->kind != NodeKind::ClassDecl) return false;
    if (d.is_template || d.template_decl_node || d.specialization_of) {
        return false;
    }
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams
            || s->kind == ScopeKind::Function
            || s->kind == ScopeKind::Block) {
            return false;
        }
        if (s->kind == ScopeKind::Class) {
            const Declaration* od = s->owning_decl;
            if (!od || od->is_template || od->template_decl_node
                || od->specialization_of) {
                return false;
            }
        }
    }
    return true;
}

// A class nested in a class or a local one, in the tree of an instance or outside
// any template: its members are concrete as written.
bool is_concrete_nested_class(const Declaration& d) {
    if (!d.ast_node || d.ast_node->kind != NodeKind::ClassDecl || d.is_template
        || d.template_decl_node || d.specialization_of || !d.owning_scope
        || (d.owning_scope->kind != ScopeKind::Class && d.owning_scope->kind != ScopeKind::Block
            && d.owning_scope->kind != ScopeKind::Function)) return false;
    for (const Scope* s = d.owning_scope; s; s = s->parent)
        if (s->kind == ScopeKind::TemplateParams) return false;
    return true;
}

// c6f1p-k2 — does the class `cls` itself, or one of its bases, declare
// `name` ([class.member.lookup]: the class's own members first, hiding
// the inherited ones)? Any member counts — a static data member, a
// static member function or member function template, an enumerator
// of an unscoped member enum, a nested class or enum, a member alias,
// a member class template — because a name the target's own class
// declares is bound THERE, and a use site outside the class reaches it
// only qualified. `Ambiguous` = two base paths contribute different
// declarations; the class's own name (its constructors, the
// injected-class-name) is never a member here.
enum class ClassMember { No, Yes, Ambiguous };
ClassMember class_declares_member(const Declaration& cls,
                                  std::string_view name,
                                  std::vector<const Declaration*>* found =
                                      nullptr) {
    if (name == cls.name) return ClassMember::No;
    const Scope* cs = class_scope_of(cls);
    if (!cs) return ClassMember::No;
    if (const auto* own = cs->find_direct(name)) {
        if (found) found->assign(own->begin(), own->end());
        return own->empty() ? ClassMember::No : ClassMember::Yes;
    }
    std::vector<Declaration*> inherited;
    bool ambiguous = false;
    collect_class_base_members(&cls, name, inherited, ambiguous);
    if (ambiguous) return ClassMember::Ambiguous;
    if (found) found->assign(inherited.begin(), inherited.end());
    return inherited.empty() ? ClassMember::No : ClassMember::Yes;
}

// c6f1p-k2 — a member alias's target is written in its class's scope
// ([basic.lookup.unqual]/8: a name used in a member declaration is
// looked up in the class, its bases, then the enclosing scopes), but
// `reduce_member_in_class_body` carries it OUT of the class, to where
// `Head::member` was written. Every later resolution of it — the
// resolver's pass over the site, overload resolution of a call in a
// `decltype`, the key speller's `decltype` fold, the lowering of a
// nested class's name — looks from THERE: `char f(); struct Clk {
// static long f(); using dur = decltype(f()); };` reduced `TP<Clk>`'s
// default `Clk::dur` to `decltype(f())` and the call bound the GLOBAL
// `f` (`TP<Clk, char>`); with no global twin it bound nothing at all;
// `using dur = In;` over a nested `In` lowered as a namespace-scope
// `In`. The class-scope binding is spelled into the tree the one way
// that survives every scope: every name the class (or a base)
// declares is qualified by the HEAD the reduction came through
// (`Clk::f()`, `CT<int>::f()`, `Nest::In` — the head is written at the
// use site, so it names the same class there, and a template head's
// qualified lookup finds the INSTANCE's member). The membership test
// is lookup's own (the class scope, then its bases —
// `class_declares_member`), not the node's pin: inside a template no
// pin survives `substitute` for a member, and a plain class's pin is
// only a hint the call's overload resolution re-derives at the new
// site. A name the class does not declare (a namespace-scope entity, a
// template parameter, a lambda's local) is left alone — found from the
// enclosing scopes, as before. Runs AFTER `fold_decltypes_in_class_
// scope`, so a `decltype` it could answer is already a type.
// Refuses (the caller declines, leaving `Head::member` unreduced —
// the pre-c6f1p key) when a class-scope name cannot be carried that
// way: two base paths contribute it, or it is a member of an
// ENCLOSING class (`struct O { static const int s = 1; struct I {
// using t = R<s>; }; };` — `I::s` would not name it).
bool rehome_class_member_names(
        NodePtr& root, const Node& qname, const Declaration& cls,
        const std::unordered_set<std::string_view>& own_names, SymbolTable& st) {
    if (!root) return false;
    if (qname.children.size() < 2) return false;
    // The head components of `qname` (all but its last): the prefix a
    // re-homed name is qualified by.
    const std::size_t head_n = qname.children.size() - 1;
    const bool plain = names_plain_class(cls);
    const bool concrete = plain || is_concrete_nested_class(cls);
    auto qualify = [&](NodePtr leaf, const Declaration* pin, std::size_t used) -> NodePtr {
        auto qn = std::make_unique<Node>();
        qn->kind = NodeKind::QualifiedName;
        qn->start_loc = leaf->start_loc;
        qn->end_loc = leaf->end_loc;
        qn->is_global_qualified = qname.is_global_qualified;
        for (std::size_t i = 0; i < used; ++i) {
            if (!qname.children[i]) return nullptr;
            qn->children.push_back(deep_copy(*qname.children[i]));
        }
        // c6f1p round 4 — the re-homed name carries the pin its WRITTEN
        // twin gets from the resolver: a QualifiedName is stamped on the
        // node itself with the Declaration the whole path names. Without
        // it a head reached through a namespace-scope ALIAS (`ns::K::dur`
        // over `namespace ns { using K = ::Clk; }`) re-homed `In` as
        // `ns::K::In` with its middle component unpinned, and the key
        // spelled that path literally — `H<ns::K::In>` next to
        // `H<Clk::In>`, two instances of one type. Only for a class
        // whose tree is concrete as written: a template's member pins
        // do not survive `substitute`, and the instance's member is
        // found by the head's lookup. A
        // TYPE only: a function member's call is re-resolved by overload
        // resolution at the new site, which a node pin would pre-empt.
        // (`pin` is the name's own pin, read before the walk clears
        // it from the leaf.)
        if (concrete && pin
            && (pin->kind == DeclKind::Type
                || pin->kind == DeclKind::TypeAlias)) {
            qn->resolved_decl = pin;
        }
        qn->children.push_back(std::move(leaf));
        return qn;
    };
    // `cls` and the classes around it that `qname` names: `N` and `Al` for
    // `Al<int>::N::s`; `N` alone for `NI::s` with `using NI = Al<int>::N;`.
    std::vector<const Declaration*> classes{&cls};
    while (!plain && classes.size() < head_n) {
        const Declaration& inner = *classes.back();
        const Node* named = qname.children[head_n - classes.size()].get();
        if (named && named->kind == NodeKind::TemplateId && !named->children.empty())
            named = named->children[0].get();
        const Scope* const around = class_scope_around(inner.owning_scope);
        if (!around || !around->owning_decl || !named || named->kind != NodeKind::NameRef
            || named->text != template_or_self(inner).name) break;
        classes.push_back(around->owning_decl);
    }
    // How far out of `cls` the class of the member `nr` is: 1 for `st` of `Al` in
    // `Al<int>::N`; 0 when no class around `cls` is known to declare it.
    auto levels_out = [&](const Node& nr) -> std::size_t {
        for (std::size_t up = 1; up < classes.size(); ++up) {
            std::vector<const Declaration*> found;
            const ClassMember is = class_declares_member(*classes[up], nr.text, &found);
            if (is == ClassMember::No) continue;
            const bool same = !nr.resolved_decl
                || std::find(found.begin(), found.end(), nr.resolved_decl) != found.end();
            return is == ClassMember::Yes && same ? up : 0;
        }
        return 0;
    };
    // Is this NameRef a class-scope name the walk must re-home?
    // 0 = leave it, -1 = it cannot be carried (refuse), n = yes: a member of
    // `cls` (1) or of the class n - 1 levels out; kByOwnPath = `own_path` is the
    // path of its class.
    constexpr int kByOwnPath = -2;
    std::vector<NodePtr> own_path;
    auto names_a_type = [](const Declaration& d) {
        return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias;
    };
    // The classes around `d`, each with its pin, an instance as its template-id;
    // empty when one has no name.
    auto classes_around = [](const Declaration& d) {
        std::vector<NodePtr> path;
        for (const Scope* s = d.owning_scope; s && s->kind == ScopeKind::Class; s = s->parent) {
            const Declaration* const around = s->owning_decl;
            if (!around || around->name.empty()) return std::vector<NodePtr>{};
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = template_or_self(*around).name;
            name->resolved_decl = &template_or_self(*around);
            if (around->specialization_of) {
                if (!around->specialization_args) return std::vector<NodePtr>{};
                auto id = std::make_unique<Node>();
                id->kind = NodeKind::TemplateId;
                id->children.push_back(std::move(name));
                id->children.push_back(deep_copy(*around->specialization_args));
                name = std::move(id);
            }
            path.insert(path.begin(), std::move(name));
        }
        return path;
    };
    // `t` of `Al : B<int>` before `B<int>` is instantiated: `B<int>::t`.
    auto in_base_without_instance = [&](std::string_view name) {
        for (const Declaration* c = &cls; c;) {
            if (NodePtr base = uninstantiated_base_with_type(st, c, name, nullptr, true)) {
                if (base->kind != NodeKind::QualifiedName) own_path.push_back(std::move(base));
                else for (auto& part : base->children) own_path.push_back(std::move(part));
                return true;
            }
            const Scope* const around = class_scope_around(c->owning_scope);
            c = around ? around->owning_decl : nullptr;
            if (c && class_declares_member(*c, name) != ClassMember::No) break;
        }
        return false;
    };
    // The tree is the target AFTER `substitute`: besides the class's
    // own names it holds the head's ARGUMENTS, spliced in whole — a
    // use-site `value_type` inside `vector<value_type>` is NOT
    // vector's member of that name, and re-homing it would recurse
    // (`vector<value_type>::value_type` → `T` → `value_type` → …).
    // So a PINNED name is judged by its pin's identity, and an
    // unpinned one only when the class's own written target spells
    // it (`own_names`).
    auto verdict = [&](const Node& nr) -> int {
        if (nr.kind != NodeKind::NameRef || nr.text.empty()) return 0;
        const Declaration* pin = nr.resolved_decl;
        // A pin to something that is not a class member at all (a
        // template parameter, a local, a namespace member) is what
        // lookup from inside the class found first; leave it.
        if (pin && pin->owning_scope
            && pin->owning_scope->kind != ScopeKind::Class) {
            return 0;
        }
        if (!pin && !own_names.count(nr.text)) return 0;
        std::vector<const Declaration*> found;
        switch (class_declares_member(cls, nr.text, &found)) {
            case ClassMember::Ambiguous: return -1;
            case ClassMember::Yes:
                if (!pin) return 1;
                for (const Declaration* d : found) {
                    if (d == pin) return 1;
                }
                break;
            case ClassMember::No: break;
        }
        if (const std::size_t out = levels_out(nr)) return static_cast<int>(out) + 1;
        if (!pin) return in_base_without_instance(nr.text) ? kByOwnPath : 0;
        // Pinned to a member of a class that is neither `cls` nor one
        // of its bases. An ENCLOSING class's member (`Head::` would not
        // name it) refuses; any other class's member came in with an
        // argument and stays as it is.
        for (const Scope* sc = cls.owning_scope; sc; sc = sc->parent) {
            if (sc != pin->owning_scope) continue;
            // `Al::M`, however `cls` is named; `Al<int>::M` in an instance of `Al`.
            if (concrete && names_a_type(*pin)) own_path = classes_around(*pin);
            return own_path.empty() ? -1 : kByOwnPath;
        }
        return 0;
    };
    // The injected-class-name of a template's class (`using Self = MC*;`) is the
    // class the head names, `MC<long>`; the name of the template where a
    // template is wanted (`Other<MC>`, [temp.local]/1). In a nested class also
    // the name of a class around it (`typename V::value_type` in `V<T>::It`).
    // 0 = no such name, n = that of the class n - 1 levels out.
    auto injected_level = [&](const Node& nr, const Node& p, std::size_t i,
                              const Node* owner) -> std::size_t {
        if (plain || nr.kind != NodeKind::NameRef || !own_names.count(nr.text)
            || (p.kind == NodeKind::TemplateId && i == 0)) return 0;
        const auto at = std::find_if(classes.begin(), classes.end(), [&](const Declaration* c) {
            return template_or_self(*c).name == nr.text; });
        // A member of a class further in hides it.
        if (at == classes.end() || std::any_of(classes.begin(), at, [&](const Declaration* c) {
                return class_declares_member(*c, nr.text) != ClassMember::No; })) return 0;
        const std::size_t level = static_cast<std::size_t>(at - classes.begin()) + 1;
        const Declaration* const of = &template_or_self(**at);
        if (const Declaration* pin = nr.resolved_decl;
            pin && pin != of && pin != *at && pin->specialization_of != of) return 0;
        if (p.kind != NodeKind::TemplateArgList || !owner) return level;
        const Node* head = owner->children[0].get();
        const Declaration* t = head ? head->resolved_decl : nullptr;
        if (!t && head && head->kind == NodeKind::QualifiedName && !head->children.empty()
            && head->children.back()) t = head->children.back()->resolved_decl;
        const Node* params = t && t->template_decl_node && !t->template_decl_node->children.empty()
            ? t->template_decl_node->children[0].get() : nullptr;
        if (!params || params->children.empty()) return 0;
        const Node* param = params->children[std::min(i, params->children.size() - 1)].get();
        return param && param->kind == NodeKind::TemplateTypeParam ? level : 0;
    };
    bool ok = true;
    std::function<void(Node&, const Node*)> walk_in = [&](Node& p, const Node* owner) {
        auto walk = [&](Node& c) { walk_in(c, &p); };
        for (std::size_t i = 0; i < p.children.size() && ok; ++i) {
            Node* c = p.children[i].get();
            if (!c) continue;
            // Names that are not looked up where they stand: a member
            // after `.` / `->`, a non-first component of a qualified
            // name, a declarator's own name.
            const bool not_a_lookup =
                (p.kind == NodeKind::MemberAccess && i >= 1)
                || (p.kind == NodeKind::QualifiedName && i >= 1)
                || ((p.kind == NodeKind::ParamDecl
                     || p.kind == NodeKind::VarDecl
                     || p.kind == NodeKind::FieldDecl)
                    && i >= 1);
            if (not_a_lookup) {
                if (c->kind != NodeKind::NameRef) walk(*c);
                continue;
            }
            // A template-id (`M<int>`, `mem_tmpl<int>(…)`) is walked
            // like any node: its NAME is child 0 and is qualified in
            // place (`Mtpl::M<int>` is TemplateId(QualifiedName(Mtpl,
            // M), args) — the shape the parser gives a written one),
            // its arguments are looked up where they stand.
            if (c->kind != NodeKind::NameRef) {
                walk(*c);
                continue;
            }
            const std::size_t level = injected_level(*c, p, i, owner);
            const bool injected = level != 0;
            const int v = injected ? static_cast<int>(level) : verdict(*c);
            if (v == kByOwnPath) {
                std::vector<NodePtr> path = std::move(own_path);
                own_path.clear();
                if (p.kind != NodeKind::QualifiedName) {
                    auto qn = std::make_unique<Node>();
                    qn->kind = NodeKind::QualifiedName;
                    qn->start_loc = c->start_loc;
                    qn->end_loc = c->end_loc;
                    qn->resolved_decl = c->resolved_decl;
                    qn->children = std::move(path);
                    qn->children.push_back(std::move(p.children[i]));
                    p.children[i] = std::move(qn);
                    continue;
                }
                p.children.insert(p.children.begin(), std::make_move_iterator(path.begin()),
                                  std::make_move_iterator(path.end()));
                return;
            }
            if (v < 0) {
                ok = false;
                return;
            }
            if (v == 0) continue;
            // The components of the head that name the class.
            const std::size_t used = head_n + 1 - static_cast<std::size_t>(v);
            // The name keeps no pin: qualified lookup from the head
            // re-derives it (inside a template the pin, if any, names
            // the PRIMARY's member).
            const Declaration* const was_pinned = c->resolved_decl;
            c->resolved_decl = nullptr;
            c->is_dependent = false;
            if (p.kind == NodeKind::QualifiedName && i == 0) {
                // The FIRST component of a qualified name (`In::x`):
                // the head is spliced in front of it, one path.
                std::vector<NodePtr> front;
                for (std::size_t h = 0; h < used; ++h) {
                    if (!qname.children[h]) {
                        ok = false;
                        return;
                    }
                    front.push_back(deep_copy(*qname.children[h]));
                }
                if (injected) p.children.erase(p.children.begin());
                p.children.insert(p.children.begin(),
                                  std::make_move_iterator(front.begin()),
                                  std::make_move_iterator(front.end()));
                if (qname.is_global_qualified) p.is_global_qualified = true;
                // Every later component is a member name, not a lookup.
                return;
            }
            NodePtr q = qualify(std::move(p.children[i]), was_pinned, used);
            if (q && injected) {
                q->children.pop_back();
                q->resolved_decl = nullptr;
                if (q->children.size() == 1 && !q->is_global_qualified) {
                    NodePtr head = std::move(q->children[0]);
                    q = std::move(head);
                }
            }
            if (!q) {
                ok = false;
                return;
            }
            p.children[i] = std::move(q);
        }
    };
    // The target itself may BE the name (`using dur = In;`): walk it
    // as the one child of a neutral holder, so the root is qualified
    // by the same rule as every name inside it.
    Node holder;
    holder.kind = NodeKind::TemplateArgList;
    holder.children.push_back(std::move(root));
    walk_in(holder, nullptr);
    root = std::move(holder.children[0]);
    return ok;
}

// c6f1p-k2 — the `decltype` half of carrying a member alias's target
// out of its class: `decltype(f())` asks for the type of an
// expression that only has its meaning in the class's scope, so it is
// answered THERE, by the one authority for "what type does this
// `decltype` denote" (deduce.cpp `infer_decltype_type`, #1203 — the
// same call the key speller's hook makes, `try_reduce_decltype_arg`,
// only with the class's own scope instead of none). What it cannot
// answer — a dependent operand, a placeholder, a type still naming a
// template parameter, a shape no contract spells — stays a
// `decltype`, and `rehome_class_member_names` still qualifies its
// class-scope names, so a later answer is looked up from the right
// class too.
void fold_decltypes_in_class_scope(NodePtr& slot, SymbolTable& st,
                                   const Scope* scope) {
    if (!slot) return;
    Node& n = *slot;
    if (n.kind == NodeKind::DecltypeExpr && !has_dependent(n)) {
        if (NodePtr ty = infer_decltype_type(n, st, scope)) {
            std::function<bool(const Node&)> has_auto =
                [&](const Node& t) -> bool {
                if (t.kind == NodeKind::BuiltinType
                    && t.keyword_id == KeywordId::Auto) {
                    return true;
                }
                for (const auto& c : t.children) {
                    if (c && has_auto(*c)) return true;
                }
                return false;
            };
            std::string probe;
            if (!has_auto(*ty) && !has_dependent(*ty)
                && canonical::spell(*ty, probe, st.target_info()) && !probe.empty()) {
                ty->start_loc = n.start_loc;
                ty->end_loc = n.end_loc;
                slot = std::move(ty);
                return;
            }
        }
    }
    for (auto& c : n.children) fold_decltypes_in_class_scope(c, st, scope);
}

// #2755 — a member alias of a class TEMPLATE whose target is
// `decltype(m)` for a data member `m` of that class (`template<class T>
// struct S { T a; using A = decltype(a); };`): an unparenthesized
// id-expression naming a member denotes the member's DECLARED type
// ([dcl.type.decltype]/1.3), which is written in the primary's (or the
// selected partial specialization's) own parameters — exactly what the
// head's `mapping` binds. So `S<int>::A` is the primary's answer for
// `decltype(a)` (`T`) substituted (`int`). Before this the target was
// carried out as `decltype(S<int>::a)` with the member name unpinned
// (`rehome_class_member_names`), which nothing answered: a pick over it
// (`Tag<S<int>::A>`) took the primary, silently. Declined — the target
// stays as before — when the name is not the class's own single
// variable (`decltype(::a)` names none), when the declared type still
// needs deduction or holds a name the class declares (it would leave
// its class unqualified), or when the substituted type is still
// dependent or unspellable.
bool names_only_outside_class(const Node& t, const Scope* cs) {
    if (t.kind == NodeKind::NameRef) {
        const Declaration* d = t.resolved_decl;
        if (!d) return false;
        for (const Scope* s = d->owning_scope; s; s = s->parent) {
            if (s == cs) return false;
        }
    }
    for (const auto& c : t.children) {
        if (c && !names_only_outside_class(*c, cs)) return false;
    }
    return true;
}

// Wave d13 residue — a member's declared type substituted by the head's
// mapping can still be a member alias of the argument (`typename T::x
// m;` read through `D1<HL>` is `HL::x`): its last component has no pin
// (the resolver could not bind a member of a parameter), so it names no
// type outside the class until reduced the way the key reduces it
// (`try_reduce_qname_member`: `HL::x` -> `long`), wherever it sits
// (`HL::x*`, `const HL::x&`). A name that does not reduce, fully, is
// left as it was.
NodePtr reduce_substituted_member_type(NodePtr t, SymbolTable& st) {
    if (!t) return t;
    if (t->kind == NodeKind::QualifiedName) {
        NodePtr r = try_reduce_qname_member(*t, st);
        if (r && tree_is_fully_reduced(*r, &st)) return r;
        // #3150 — `typename T::In in;` read through `D<HL>` is `HL::In`,
        // a member CLASS: nothing to reduce, but its leaf was never
        // pinned (the resolver could not bind a member of a
        // parameter), so it named no type. Pin it to the one class of
        // that name declared directly in the (non-template) class the
        // qualifier is pinned to; anything else stays unpinned.
        if (t->children.size() == 2 && t->children[0] && t->children[1]
            && t->children[0]->kind == NodeKind::NameRef
            && t->children[1]->kind == NodeKind::NameRef
            && !t->children[1]->resolved_decl) {
            const Declaration* q = t->children[0]->resolved_decl;
            const Scope* qs = q && q->kind == DeclKind::Type && !q->is_template
                    && q->ast_node && q->ast_node->kind == NodeKind::ClassDecl
                ? class_scope_of(*q) : nullptr;
            const auto* hit = qs ? qs->find_direct(t->children[1]->text)
                                 : nullptr;
            const Declaration* leaf = hit && hit->size() == 1
                ? hit->front() : nullptr;
            // A class TEMPLATE too: named without arguments it can only
            // be a template template argument (`Other<T::template mt>`
            // read through `D<HL>` is `Other<HL::mt>`).
            if (leaf && leaf->kind == DeclKind::Type
                && leaf->owning_scope == qs && leaf->ast_node
                && leaf->ast_node->kind == NodeKind::ClassDecl) {
                t->children[1]->resolved_decl = leaf;
                if (!t->resolved_decl) t->resolved_decl = leaf;
            }
        }
        return t;
    }
    // #3150 — `int arr[T::N];` read through `D<HL>` is `int[HL::N]`,
    // whose bound names a static data member that was never pinned:
    // pin a copy's leaf to the one variable of that name declared
    // directly in the (non-template) class the qualifier is pinned to
    // and keep the bound only when it folds to a literal (`int[3]`).
    if (t->kind == NodeKind::ArrayType && t->children.size() == 2
        && t->children[1] && t->children[1]->kind == NodeKind::QualifiedName
        && t->children[1]->children.size() == 2
        && t->children[1]->children[0] && t->children[1]->children[1]
        && t->children[1]->children[0]->kind == NodeKind::NameRef
        && t->children[1]->children[1]->kind == NodeKind::NameRef
        && !t->children[1]->children[1]->resolved_decl) {
        const Node& bound = *t->children[1];
        const Declaration* q = bound.children[0]->resolved_decl;
        const Scope* qs = q && q->kind == DeclKind::Type && !q->is_template
                && q->ast_node && q->ast_node->kind == NodeKind::ClassDecl
            ? class_scope_of(*q) : nullptr;
        const auto* hit = qs ? qs->find_direct(bound.children[1]->text)
                             : nullptr;
        const Declaration* var = hit && hit->size() == 1 ? hit->front()
                                                         : nullptr;
        if (var && var->kind == DeclKind::Variable
            && var->owning_scope == qs) {
            NodePtr probe = deep_copy(bound);
            probe->children[1]->resolved_decl = var;
            probe->resolved_decl = var;
            if (NodePtr folded = semantics::fold_template_arg(
                    *probe, st.target_info());
                folded && folded->kind == NodeKind::IntegerLit) {
                t->children[1] = std::move(folded);
            }
        }
    }
    // #3150 — `typename T::template tx<long> tp;` read through `D<HL>`
    // is `HL::tx<long>`, a member ALIAS TEMPLATE whose name was never
    // pinned: pin a copy's leaf to the one alias template of that name
    // declared directly in the (non-template) class the qualifier is
    // pinned to, and keep the reduction only when it is complete.
    if (t->kind == NodeKind::TemplateId && t->children.size() >= 2
        && t->children[0] && t->children[0]->kind == NodeKind::QualifiedName
        && t->children[0]->children.size() == 2) {
        const Node& qn = *t->children[0];
        const Node* qual = qn.children[0].get();
        const Node* name = qn.children[1].get();
        const Declaration* q = qual && qual->kind == NodeKind::NameRef
            ? qual->resolved_decl : nullptr;
        const Scope* qs = q && q->kind == DeclKind::Type && !q->is_template
                && q->ast_node && q->ast_node->kind == NodeKind::ClassDecl
            ? class_scope_of(*q) : nullptr;
        const auto* hit = qs && name && name->kind == NodeKind::NameRef
                && !name->resolved_decl
            ? qs->find_direct(name->text) : nullptr;
        const Declaration* alias = hit && hit->size() == 1
            ? hit->front() : nullptr;
        if (alias && alias->is_template && alias->owning_scope == qs
            && alias->ast_node
            && ast_helpers::alias_target_of(*alias->ast_node)) {
            NodePtr probe = deep_copy(*t);
            probe->children[0]->children[1]->resolved_decl = alias;
            probe->children[0]->resolved_decl = alias;
            NodePtr r = try_reduce_alias_template_id(*probe, st);
            if (r && tree_is_fully_reduced(*r, &st)) return r;
        }
    }
    for (auto& c : t->children) c = reduce_substituted_member_type(std::move(c), st);
    return t;
}

// Wave d13 residue — inside a class template the bare template name is
// its injected-class-name ([temp.local]/1): `Node* next;` declares a
// `Node<T>*`. Substituted, that name is still the bare `Node`, which is
// no type outside the class; spell it as the template-id of the head's
// arguments (`Node<int>*`). Only for the PRIMARY (`cls` itself is the
// pin — a partial specialisation's injected name is its own pattern,
// left alone) and only when every parameter is bound, not a pack;
// otherwise the type is returned as it was and the caller declines.
NodePtr spell_injected_class_name(NodePtr t, const Declaration& cls,
                                  const SubstitutionMap& mapping) {
    if (!t || !cls.is_template || !cls.template_decl_node) return t;
    // The kind of the parameter a template-id's `i`th argument binds:
    // an injected-class-name given to a TEMPLATE template parameter
    // names the template itself ([temp.local]/1 — `Other<Node>` stays
    // `Other<Node>`). Unknown when the template-id's template is not
    // pinned, which declines the whole rewrite.
    auto param_kind_at = [](const Node& tid, std::size_t i)
        -> std::optional<NodeKind> {
        if (tid.children.empty() || !tid.children[0]) return std::nullopt;
        const Node& head = *tid.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            d = head.children.back()->resolved_decl;
        }
        const Node* td = d ? d->template_decl_node : nullptr;
        if (!td || td->children.empty() || !td->children[0]
            || td->children[0]->kind != NodeKind::TemplateParamList
            || td->children[0]->children.empty()) {
            return std::nullopt;
        }
        const auto& ps = td->children[0]->children;
        const Node* p = i < ps.size() ? ps[i].get() : nullptr;
        if (!p && ps.back() && ps.back()->is_pack) p = ps.back().get();
        if (!p) return std::nullopt;
        return p->kind;
    };
    std::function<bool(NodePtr&)> walk = [&](NodePtr& n) -> bool {
        if (!n) return true;
        if (n->kind == NodeKind::NameRef && n->resolved_decl == &cls) {
            const Node& td = *cls.template_decl_node;
            if (td.children.empty() || !td.children[0]
                || td.children[0]->kind != NodeKind::TemplateParamList) {
                return false;
            }
            auto tid = std::make_unique<Node>();
            tid->kind = NodeKind::TemplateId;
            tid->start_loc = n->start_loc;
            tid->end_loc = n->end_loc;
            auto list = std::make_unique<Node>();
            list->kind = NodeKind::TemplateArgList;
            for (const auto& p : td.children[0]->children) {
                if (!p || p->is_pack) return false;
                const std::string_view pn = ast_helpers::template_param_name(*p);
                auto it = pn.empty() ? mapping.end() : mapping.find(pn);
                if (it == mapping.end() || !it->second) return false;
                list->children.push_back(deep_copy(*it->second));
            }
            tid->children.push_back(std::move(n));
            tid->children.push_back(std::move(list));
            n = std::move(tid);
            return true;
        }
        if (n->kind == NodeKind::TemplateId) {
            // The head is a template's name, never rewritten; an
            // argument naming the class is rewritten only for a
            // parameter that takes a type or a value.
            for (std::size_t i = 1; i < n->children.size(); ++i) {
                NodePtr& c = n->children[i];
                if (!c || c->kind != NodeKind::TemplateArgList) {
                    if (!walk(c)) return false;
                    continue;
                }
                for (std::size_t j = 0; j < c->children.size(); ++j) {
                    NodePtr& a = c->children[j];
                    if (a && a->kind == NodeKind::NameRef
                        && a->resolved_decl == &cls) {
                        const auto k = param_kind_at(*n, j);
                        if (!k) return false;
                        if (*k == NodeKind::TemplateTemplateParam) continue;
                    }
                    if (!walk(a)) return false;
                }
            }
            return true;
        }
        for (auto& c : n->children) {
            if (!walk(c)) return false;
        }
        return true;
    };
    NodePtr copy = deep_copy(*t);
    if (!walk(copy)) return t;
    return copy;
}

void fold_member_decltypes_through_mapping(
        NodePtr& slot, const Declaration& cls, const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, SymbolTable& st) {
    if (!slot) return;
    Node& n = *slot;
    if (n.kind == NodeKind::DecltypeExpr && n.children.size() == 1
        && n.children[0] && n.children[0]->kind == NodeKind::NameRef
        && !is_global_qualified_name(*n.children[0])) {
        const Scope* cs = class_scope_of(cls);
        const auto* hit = cs ? cs->find_direct(n.children[0]->text) : nullptr;
        if (hit && hit->size() == 1 && hit->front()
            && hit->front()->kind == DeclKind::Variable
            && hit->front()->owning_scope == cs) {
            Node probe;
            probe.kind = NodeKind::DecltypeExpr;
            probe.start_loc = n.start_loc;
            probe.end_loc = n.end_loc;
            auto ref = std::make_unique<Node>();
            ref->kind = NodeKind::NameRef;
            ref->text = n.children[0]->text;
            ref->start_loc = n.children[0]->start_loc;
            ref->end_loc = n.children[0]->end_loc;
            ref->resolved_decl = hit->front();
            probe.children.push_back(std::move(ref));
            NodePtr declared = infer_decltype_type(probe, st, cs);
            if (declared && !type_contains_auto_placeholder(*declared)) {
                SubstitutionResult sub = substitute(*declared, mapping,
                                                    pack_mapping,
                                                    st.target_info());
                if (sub.ok) {
                    sub.tree = reduce_substituted_member_type(
                        spell_injected_class_name(std::move(sub.tree), cls,
                                                  mapping),
                        st);
                }
                std::string spelled;
                if (sub.ok && sub.tree && !has_dependent(*sub.tree)
                    && names_only_outside_class(*sub.tree, cs)
                    && canonical::spell(*sub.tree, spelled, st.target_info())
                    && !spelled.empty()) {
                    sub.tree->start_loc = n.start_loc;
                    sub.tree->end_loc = n.end_loc;
                    slot = std::move(sub.tree);
                    return;
                }
            }
        }
    }
    // Wave d13 residue — `decltype(f())` for a member function `f` of
    // the class (`template<class T> struct F { static T f(); using A =
    // decltype(f()); };`): a call's type is the function's declared
    // return type ([expr.call]/14, [dcl.type.decltype]/1.5), written in
    // the class's parameters like a data member's, so `F<long>::A` is
    // that return type substituted. Only for the class's ONE function of
    // that name (no overload to resolve, no template to deduce) whose
    // return type is written out: neither a placeholder, nor
    // cv-qualified at the top (a non-class prvalue drops it,
    // [expr.type]/2); and the substituted answer must be concrete,
    // spellable and name nothing the class declares.
    // Parentheses around a call change nothing (`decltype((f()))`: only
    // an id-expression or a member access is read unparenthesized).
    const Node* call = n.kind == NodeKind::DecltypeExpr
            && n.children.size() == 1 ? n.children[0].get() : nullptr;
    while (call && call->kind == NodeKind::ParenExpr
           && call->children.size() == 1) {
        call = call->children[0].get();
    }
    if (call && call->kind == NodeKind::CallExpr
        && !call->children.empty() && call->children[0]
        && call->children[0]->kind == NodeKind::NameRef
        && !is_global_qualified_name(*call->children[0])) {
        const Scope* cs = class_scope_of(cls);
        const auto* hit =
            cs ? cs->find_direct(call->children[0]->text) : nullptr;
        const Declaration* fd = hit && hit->size() == 1 ? hit->front()
                                                        : nullptr;
        const Node* fn = fd && fd->kind == DeclKind::Function
                && fd->owning_scope == cs && !fd->is_template
                && !fd->template_decl_node ? fd->ast_node : nullptr;
        if (fn && fn->kind == NodeKind::DeclModifierList
            && !fn->children.empty()) {
            fn = fn->children.back().get();
        }
        const Node* ret = fn
                && (fn->kind == NodeKind::FuncDecl
                    || fn->kind == NodeKind::FuncDef)
                && !fn->children.empty() ? fn->children[0].get() : nullptr;
        if (ret && !type_contains_auto_placeholder(*ret)) {
            SubstitutionResult sub = substitute(*ret, mapping, pack_mapping,
                                                st.target_info());
            if (sub.ok) {
                sub.tree = reduce_substituted_member_type(
                    spell_injected_class_name(std::move(sub.tree), cls,
                                              mapping),
                    st);
            }
            // #3150 — `static const T f()`: the call is a prvalue, and
            // a prvalue of a cv-qualified non-class type has the
            // unqualified type ([expr.type]/2), so `CV<long>::A` is
            // `long`. Dropped only over a substituted builtin or
            // pointer; any other cv-qualified answer (a class, which
            // keeps it, an enumeration, an alias) still declines below.
            if (sub.ok && sub.tree
                && sub.tree->kind == NodeKind::QualifiedType) {
                const Node* core = sub.tree.get();
                while (core && core->kind == NodeKind::QualifiedType
                       && core->children.size() == 1
                       && (core->keyword_id == KeywordId::Const
                           || core->keyword_id == KeywordId::Volatile)) {
                    core = core->children[0].get();
                }
                if (core && (core->kind == NodeKind::BuiltinType
                             || core->kind == NodeKind::PointerType)) {
                    while (sub.tree->kind == NodeKind::QualifiedType) {
                        NodePtr inner = std::move(sub.tree->children[0]);
                        sub.tree = std::move(inner);
                    }
                }
            }
            std::string spelled;
            if (sub.ok && sub.tree && !has_dependent(*sub.tree)
                && sub.tree->kind != NodeKind::QualifiedType
                && names_only_outside_class(*sub.tree, cs)
                && canonical::spell(*sub.tree, spelled, st.target_info())
                && !spelled.empty()) {
                sub.tree->start_loc = n.start_loc;
                sub.tree->end_loc = n.end_loc;
                slot = std::move(sub.tree);
                return;
            }
        }
    }
    for (auto& c : n.children) {
        fold_member_decltypes_through_mapping(c, cls, mapping, pack_mapping,
                                              st);
    }
}

void type_member_expressions(NodePtr& slot, const Node& qname, const Declaration& cls,
                             const SubstitutionMap& mapping,
                             const SubstitutionPackMap& pack_mapping, SymbolTable& st);

// c6f1p-k2 — the target is carried OUT of the class: it is
// spliced where `Head::member` was written (a default template
// argument, a key, a use site), so every name in it that the
// class's own scope bound must still mean that entity there. Three
// steps: (1) copy — a plain class's target is concrete as written,
// so it is COPIED with its pins (`substitute`'s [E1] policy would
// drop a Function's), a template's is substituted with the head's
// mapping as before; (2) every `decltype` the class's own scope
// can answer becomes that type (`fold_decltypes_in_class_scope`);
// (3) every remaining name the class declares is qualified by the
// head (`rehome_class_member_names`), judged against the names the
// class's WRITTEN target spells (`own_names`) so that a spliced-in
// argument is never taken for a member. A target that cannot be
// carried declines the whole reduction (the pre-c6f1p key).
static SubstitutionResult carry_out_of_class(const Node& t, const Node& qname,
                                             const Declaration& body_decl, bool plain_body,
                                             const SubstitutionMap& mapping,
                                             const SubstitutionPackMap& pack_mapping,
                                             SymbolTable& st) {
    SubstitutionResult r;
    if (plain_body) {
        r.tree = deep_copy(t);
    } else {
        r = substitute(t, mapping, pack_mapping, st.target_info());
        if (!r.ok || !r.tree) return r;
        fold_member_decltypes_through_mapping(r.tree, body_decl,
                                              mapping, pack_mapping, st);
        type_member_expressions(r.tree, qname, body_decl, mapping, pack_mapping, st);
    }
    fold_decltypes_in_class_scope(r.tree, st,
                                  class_scope_of(body_decl));
    std::unordered_set<std::string_view> own_names;
    std::function<void(const Node&)> names = [&](const Node& x) {
        if (x.kind == NodeKind::NameRef && !x.text.empty()) {
            own_names.insert(x.text);
        }
        for (const auto& ch : x.children) {
            if (ch) names(*ch);
        }
    };
    names(t);
    if (!rehome_class_member_names(r.tree, qname, body_decl,
                                   own_names, st)) {
        r.ok = false;
        r.tree.reset();
    }
    return r;
}

// `decltype` nodes of a type: one written there, and (`through_aliases`) any
// alias-template id, whose type-id may be one.
static bool holds_decltype(const Node& n, bool through_aliases) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    if (through_aliases && n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            d = head.children.back()->resolved_decl;
        if (d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl) return true;
    }
    for (const auto& c : n.children)
        if (c && holds_decltype(*c, through_aliases)) return true;
    return false;
}

// Every `decltype` of the target of a member alias, `slot`, whose operand reads a
// member of the class `cls` or of a class around it: `m`, `(m)`, `&m`, `*m`, `m.x` or
// a call `f(...)` of its only function `f`. The type is written in the class that
// declares the member and carried out of that class, as an alias there would be.
// Any other operand stays. `qname` names `cls` with `mapping`: `Al<int>::N::s`.
void type_member_expressions(NodePtr& slot, const Node& qname, const Declaration& cls,
                             const SubstitutionMap& mapping,
                             const SubstitutionPackMap& pack_mapping, SymbolTable& st) {
    if (!slot) return;
    if (slot->kind != NodeKind::DecltypeExpr || slot->children.size() != 1 || !slot->children[0]) {
        for (auto& c : slot->children)
            type_member_expressions(c, qname, cls, mapping, pack_mapping, st);
        return;
    }
    NodePtr probe = deep_copy(*slot);
    // The member the operand begins with.
    Node* first = probe->children[0].get();
    bool address = false;
    const Node* call = nullptr;
    while (first) {
        const bool takes_address = first->kind == NodeKind::UnaryOp && !address && !call
            && (first->punct_id == PunctuatorId::Amp || first->punct_id == PunctuatorId::Star);
        const bool calls = first->kind == NodeKind::CallExpr && !call && !address;
        const bool reads_member = first->kind == NodeKind::MemberAccess
            && first->punct_id == PunctuatorId::Dot && !call;
        if ((!takes_address && !calls && !reads_member && first->kind != NodeKind::ParenExpr)
            || first->children.empty()) break;
        address = address || takes_address;
        if (calls) call = first;
        first = first->children[0].get();
    }
    // `Al::m` is `m` of `Al`.
    std::string_view of;
    if (first && first->kind == NodeKind::QualifiedName && !first->is_global_qualified && !address
        && first->children.size() == 2 && first->children[0]->kind == NodeKind::NameRef
        && first->children[1]->kind == NodeKind::NameRef) {
        of = first->children[0]->text;
        first->text = first->children[1]->text;
        first->kind = NodeKind::NameRef;
        first->resolved_decl = nullptr;
        first->children.clear();
    }
    if (!first || first->kind != NodeKind::NameRef || is_global_qualified_name(*first)) return;
    // The class that declares it, `out` classes out of `cls`.
    const Declaration* in = &cls;
    const Declaration* member = nullptr;
    std::size_t out = 0;
    for (; in; ++out) {
        if (!of.empty() && of != template_or_self(*in).name) {
            // `F::z` of a scoped enumeration `F` is an `F`.
            std::vector<const Declaration*> found;
            if (class_declares_member(*in, of, &found) != ClassMember::No) {
                if (found.size() != 1 || !found[0]->ast_node || first != probe->children[0].get()
                    || found[0]->ast_node->kind != NodeKind::EnumDecl) return;
                first->text = of;
                member = found[0];
                break;
            }
            const Scope* const around = class_scope_around(in->owning_scope);
            in = around ? around->owning_decl : nullptr;
            continue;
        }
        std::vector<const Declaration*> found;
        const ClassMember is = class_declares_member(*in, first->text, &found);
        const Scope* const scope = class_scope_of(*in);
        if (is != ClassMember::No) {
            if (is == ClassMember::Yes && found.size() == 1 && found[0]->owning_scope == scope)
                member = found[0];
            break;
        }
        if (uninstantiated_base_with_type(st, in, first->text, nullptr, true)) return;
        const Scope* const around = scope ? class_scope_around(in->owning_scope) : nullptr;
        in = around ? around->owning_decl : nullptr;
    }
    if (!member || out + 2 > qname.children.size()
        || (first->resolved_decl && first->resolved_decl != member)) return;
    first->resolved_decl = member;
    // Its type as the class writes it.
    NodePtr written;
    if (member->kind == DeclKind::Function) {
        const Node* fn = call && !member->is_template && !member->template_decl_node
            ? member->ast_node : nullptr;
        if (fn && fn->kind == NodeKind::DeclModifierList && !fn->children.empty())
            fn = fn->children.back().get();
        if (!fn || (fn->kind != NodeKind::FuncDecl && fn->kind != NodeKind::FuncDef)
            || fn->children.empty() || !fn->children[0]
            || call != ast_helpers::peel_parens(probe->children[0].get())) return;
        written = deep_copy(*fn->children[0]);
    } else if (!of.empty() && member->kind == DeclKind::Type) {
        written = deep_copy(*first);
    } else if (!call && (member->kind == DeclKind::Variable || member->kind == DeclKind::Enumerator)) {
        written = infer_decltype_type(*probe, st, class_scope_of(*in));
    }
    if (!written || type_contains_auto_placeholder(*written)) return;
    NodePtr named = deep_copy(qname);
    named->children.erase(named->children.end() - static_cast<std::ptrdiff_t>(out + 1),
                          named->children.end());
    named->children.push_back(deep_copy(*first));
    SubstitutionResult type = carry_out_of_class(*written, *named, *in, /*plain_body=*/false,
                                                 mapping, pack_mapping, st);
    if (!type.ok || !type.tree || has_dependent(*type.tree)
        || holds_decltype(*type.tree, /*through_aliases=*/false)) return;
    // Nothing in it may still mean a member of the template.
    const Declaration* outermost = &cls;
    while (const Scope* const around = class_scope_around(outermost->owning_scope)) {
        if (!around->owning_decl) return;
        outermost = around->owning_decl;
    }
    const Scope* const inside = class_scope_of(*outermost);
    const std::function<bool(const Node&)> names_member = [&](const Node& n) {
        for (const Scope* s = n.kind == NodeKind::NameRef && n.resolved_decl
                 ? n.resolved_decl->owning_scope : nullptr; s; s = s->parent)
            if (s == inside) return true;
        return std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && names_member(*c); });
    };
    if (names_member(*type.tree)) return;
    // A prvalue of a type that is no class has no `const` ([expr.type]/2).
    if (const Node* const bare = ast_helpers::peel_cv(type.tree.get()); call && bare != type.tree.get()) {
        if (bare->kind != NodeKind::BuiltinType && bare->kind != NodeKind::PointerType) return;
        type.tree = deep_copy(*bare);
    }
    type.tree->start_loc = slot->start_loc;
    type.tree->end_loc = slot->end_loc;
    slot = std::move(type.tree);
}

// #2172 — bumped by every alias-member read whose specialisation pick
// was undecided (SpecMatch::undecided); see
// `try_reduce_alias_template_id_decided`.
static long g_undecided_alias_picks = 0;

// c6f1p — the MEMBER half of `Head::member`: find `leaf` among
// `body_class`'s member aliases (or on a base, substituted), substitute
// its target with the head's `mapping`, chase a bare member-alias chain
// and reduce the result again. Shared by the two head shapes
// `try_reduce_qname_member` accepts — a class TEMPLATE-ID (the mapping
// binds the primary's or the selected partial specialization's
// parameters) and a NON-template class NAME (`Clk::dur`; the mapping is
// empty) — so both reduce through the one body walk.
NodePtr reduce_member_in_class_body(const Node& qname, const Node& leaf,
                                    const Declaration* body_decl,
                                    bool plain_body,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st) {
    if (!body_decl || !body_decl->ast_node) return nullptr;
    const Node* body_class = body_decl->ast_node;
    // Find the named member alias in body_class's ClassBody.
    const Node* class_body = nullptr;
    for (const auto& c : body_class->children) {
        if (c && c->kind == NodeKind::ClassBody) {
            class_body = c.get();
            break;
        }
    }
    if (!class_body) return nullptr;
    const std::string_view target_name = leaf.text;
    // The member-alias table of `body_class`, by name. Used twice: for
    // the requested member, and for the alias-to-alias chase below.
    auto find_member_alias =
        [&class_body](std::string_view want) -> const Node* {
        for (const auto& m : class_body->children) {
            if (!m) continue;
            const Node* probe = m.get();
            if (probe->kind == NodeKind::DeclModifierList
                && !probe->children.empty()) {
                probe = probe->children.back().get();
            }
            if (probe && probe->kind == NodeKind::UsingAliasDecl
                && probe->children.size() >= 2
                && probe->children[0]
                && probe->children[0]->kind == NodeKind::NameRef
                && probe->children[0]->text == want) {
                return probe->children[1].get();
            }
            if (probe && probe->kind == NodeKind::TypedefDecl
                && probe->children.size() >= 2
                && probe->children[1]
                && probe->children[1]->kind == NodeKind::NameRef
                && probe->children[1]->text == want) {
                return probe->children[0].get();
            }
        }
        return nullptr;
    };
    const Node* alias_target = find_member_alias(target_name);
    if (!alias_target) {
        // `using H::st;` names the member of that base, whatever the other bases declare.
        for (const auto& m : class_body->children) {
            const Node* const named = m && m->kind == NodeKind::UsingDecl && m->keyword_id != KeywordId::Enum
                && m->children.size() == 1 ? m->children[0].get() : nullptr;
            if (!named || named->kind != NodeKind::QualifiedName || named->children.size() < 2
                || !named->children.back() || named->children.back()->kind != NodeKind::NameRef
                || named->children.back()->text != target_name) continue;
            SubstitutionResult of_base = carry_out_of_class(*named, qname, *body_decl, plain_body,
                                                            mapping, pack_mapping, st);
            return of_base.ok && of_base.tree ? try_reduce_qname_member(*of_base.tree, st) : nullptr;
        }
        // Inherited member alias — the SFINAE-friendly trait idiom
        // (`struct common_reference<T, U> : __cmnref::two<T, U> {};`)
        // keeps `type` on a BASE. Substitute each base spec with the
        // instance mapping and retry the same reduction against the
        // synthetic `Base<Concrete>::member` shape.
        std::vector<const Node*> bases;
        std::vector<NodePtr> expanded;   // `struct Mx : B... {};`
        for (const auto& m : body_class->children) {
            if (m && m->kind == NodeKind::BaseSpec) bases.push_back(m.get());
            if (!m || m->kind != NodeKind::BaseSpecList) continue;
            const Node* list = m.get();
            if (std::any_of(m->children.begin(), m->children.end(),
                            [](const NodePtr& b) { return b && b->kind == NodeKind::PackExpansion; })) {
                SubstitutionResult all = substitute(*m, mapping, pack_mapping, st.target_info());
                if (!all.ok || !all.tree) return nullptr;
                expanded.push_back(std::move(all.tree));
                list = expanded.back().get();
            }
            for (const auto& b : list->children)
                if (b && b->kind == NodeKind::BaseSpec) bases.push_back(b.get());
        }
        NodePtr found;
        for (const Node* m : bases) {
            if (m->children.empty() || !m->children[0]) continue;
            SubstitutionResult bs =
                substitute(*m->children[0], mapping, pack_mapping, st.target_info());
            if (!bs.ok || !bs.tree) continue;
            auto qn = std::make_unique<Node>();
            qn->kind = NodeKind::QualifiedName;
            qn->start_loc = qname.start_loc;
            qn->end_loc = qname.end_loc;
            qn->children.push_back(std::move(bs.tree));
            auto lf = std::make_unique<Node>();
            lf->kind = NodeKind::NameRef;
            lf->text = leaf.text;
            lf->start_loc = leaf.start_loc;
            lf->end_loc = leaf.end_loc;
            qn->children.push_back(std::move(lf));
            NodePtr again = try_reduce_qname_member(*qn, st);
            // A class or an enumeration nested in a plain base is `Base::N`.
            const Declaration* base = !again && qn->children[0]->kind == NodeKind::NameRef
                ? qn->children[0]->resolved_decl : nullptr;
            if (base && base->kind == DeclKind::Type && !base->is_template && base->introduced_scope)
                if (const auto* hit = base->introduced_scope->find_direct(leaf.text);
                    hit && hit->size() == 1 && hit->front()->kind == DeclKind::Type
                    && !hit->front()->is_template) {
                    qn->children[1]->resolved_decl = hit->front();
                    again = std::move(qn);
                }
            if (!again && qn && qn->children[0]->kind != NodeKind::NameRef
                && names_type_of_instance(*qn, st)) again = std::move(qn);
            // Two bases with a member of that name: one type or ambiguous.
            if (again && found && !types_equal(*again, *found)) return nullptr;
            if (again) found = std::move(again);
        }
        return found;
    }
    const auto copy_target = [&](const Node& t) {
        return carry_out_of_class(t, qname, *body_decl, plain_body, mapping, pack_mapping, st);
    };
    SubstitutionResult sr = copy_target(*alias_target);
    if (!sr.ok || !sr.tree) return nullptr;
    sr.tree->start_loc = qname.start_loc;
    sr.tree->end_loc = qname.end_loc;
    // #1067 — the substituted target may be a BARE member-alias name of
    // the same class: `vector<T, A>` spells `using iterator = pointer;`
    // over `using pointer = typename allocator_traits<A>::pointer;`, so
    // reducing `vector<int, allocator<int>>::iterator` stopped at the
    // NameRef `pointer` — a name that means nothing outside `vector`'s
    // scope, and which the key speller cannot peel because
    // `substitute`'s CB-75 rule drops the pin to the primary's own
    // class-body alias. The key then read `default_searcher<pointer,
    // …>` and matched only the DECOY instance filed under the same
    // unreduced spelling. Chase the chain here, with the SAME mapping,
    // so the reduction reaches the concrete type it exists to produce.
    // Bounded like every alias walk in this file (a self-naming or
    // cyclic alias simply stops). Where the class has a scope the names of
    // its members are qualified by now, and a bare one came with an argument:
    // `size_type` for `T` in `using value_type = T;` of `Al<size_type>`.
    const bool members_are_qualified = class_scope_of(*body_decl) != nullptr;
    for (int hop = 0; hop < 4 && !members_are_qualified && sr.tree->kind == NodeKind::NameRef; ++hop) {
        const Node* next = find_member_alias(sr.tree->text);
        if (!next) break;
        SubstitutionResult sr2 = copy_target(*next);
        if (!sr2.ok || !sr2.tree) break;
        sr2.tree->start_loc = qname.start_loc;
        sr2.tree->end_loc = qname.end_loc;
        sr = std::move(sr2);
    }
    // Recursive reduction on the result — the alias target might
    // itself be a `typename TID::member` shape (alias-chain).
    reduce_typename_member_aliases(*sr.tree, st);
    if (NodePtr again = try_reduce_qname_member(*sr.tree, st)) {
        return again;
    }
    // `using s = char[k];` is the type `char[4]`; unknown before `k` is computed.
    if (!semantics::evaluate_array_bounds_in(*sr.tree, st)) ++g_undecided_alias_picks;
    return std::move(sr.tree);
}

// #3138 — every explicit specialisation of a member CLASS in the TU
// (`template <> struct O<long>::I { … };`, `template <> template <>
// struct O<int>::I<char>`), read from the AST itself: the instantiator's
// `g_member_specs` is refreshed only per `instantiate_all` round, and a
// reduction can be asked before the first one. Each entry is the
// member's name and its owner's class TEMPLATE name (`O`), never the
// owner's arguments: `O2<long>` and `O2<long, int>` are one
// specialisation when `U = int` is a default, and the two sides of a
// spelling compare need not be default-filled alike. The owner name is
// empty — the entry then matches every owner — when the owner is not a
// template-id whose name is pinned to a class template (a typedef
// `OL::I`, an alias template `AO<long>::I`, a class nested deeper).
// Cached per TU root.
struct MemberClassSpec {
    std::string owner;
    std::string name;
};

const Declaration* pinned_class_template(const Node& tid) {
    const Declaration* d = tid.resolved_decl;
    if (!d && !tid.children.empty() && tid.children[0]) {
        const Node& nm = *tid.children[0];
        d = nm.resolved_decl;
        if (!d && nm.kind == NodeKind::QualifiedName && !nm.children.empty()
            && nm.children.back()) {
            d = nm.children.back()->resolved_decl;
        }
    }
    if (d && d->specialization_of) d = d->specialization_of;
    if (!d || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl
        || !d->template_decl_node) {
        return nullptr;
    }
    return d;
}

// `M` of `Al<int>::M`, a class, an enumeration or a class template of the body that
// the arguments select: an entity of its own, no alias of one. Null for anything else.
const Declaration* type_of_instance(const Node& path, SymbolTable& st) {
    const Declaration* cls = nullptr;
    for (const auto& c : path.children) {
        if (!c) return nullptr;
        const Node* id = c.get();
        for (int hop = 0; hop < 16 && !cls && id && id->kind == NodeKind::NameRef; ++hop)
            id = canonical::peel_alias_target(*id);
        if (!cls && id && id->kind == NodeKind::TemplateId) {
            const Declaration* const primary = pinned_class_template(*id);
            if (!primary) return nullptr;
            const SpecMatch m = select_specialization_for_template_id(st, *primary, *id);
            if (m.undecided || m.constraint_undecided || m.ambiguous || m.needs_enclosing) return nullptr;
            cls = m.spec ? m.spec : primary;
            continue;
        }
        if (c->kind != NodeKind::NameRef) return nullptr;
        if (!cls) continue;   // a namespace in front of the template
        const Scope* const scope = class_scope_of(*cls);
        const auto* const named = scope ? scope->find_direct(c->text) : nullptr;
        if (!named || named->empty()) return nullptr;
        const bool last = &c == &path.children.back();
        for (const Declaration* d : *named)
            if (!d || !d->ast_node || (d->ast_node->kind != NodeKind::ClassDecl
                                       && d->ast_node->kind != NodeKind::EnumDecl)
                || (d->is_template && !last)) return nullptr;
        cls = named->front();
        if (last) return cls;
    }
    return nullptr;
}

bool names_type_of_instance(const Node& path, SymbolTable& st) {
    return type_of_instance(path, st) != nullptr;
}

void collect_member_class_specs(const Node& n,
                                std::vector<MemberClassSpec>& out) {
    if (n.kind == NodeKind::TemplateDecl) {
        if (n.children.size() < 2 || !n.children[0]
            || n.children[0]->kind != NodeKind::TemplateParamList
            || !n.children[0]->children.empty()) {
            return;
        }
        const Node* d = n.children[1].get();
        while (d && d->kind == NodeKind::TemplateDecl
               && d->children.size() >= 2) {
            d = d->children[1].get();
        }
        if (!d || d->kind != NodeKind::ClassDecl || d->children.empty()
            || !d->children[0]) {
            return;
        }
        const Node* name = d->children[0].get();
        if (name->kind == NodeKind::TemplateId && !name->children.empty()) {
            name = name->children[0].get();
        }
        if (!name || name->kind != NodeKind::QualifiedName
            || name->children.size() < 2) {
            return;
        }
        const Node* leaf = name->children.back().get();
        if (leaf && leaf->kind == NodeKind::TemplateId
            && !leaf->children.empty()) {
            leaf = leaf->children[0].get();
        }
        if (!leaf || leaf->kind != NodeKind::NameRef) return;
        MemberClassSpec spec;
        spec.name = std::string(leaf->text);
        const Node* owner = name->children[name->children.size() - 2].get();
        if (owner && owner->kind == NodeKind::TemplateId) {
            if (const Declaration* tmpl = pinned_class_template(*owner)) {
                spec.owner = std::string(tmpl->name);
            }
        }
        out.push_back(std::move(spec));
        return;
    }
    if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceDecl
        && n.kind != NodeKind::NamespaceBody) {
        return;
    }
    for (const auto& c : n.children) {
        if (c) collect_member_class_specs(*c, out);
    }
}

// True when the TU explicitly specialises a member class `name` of ANY
// specialisation of the class template `owner` (null for a class nested
// deeper, which every such specialisation of that name matches). By
// template and name only: an explicit specialisation that could apply
// is never read past. `in_plain_class`: the class it is nested in is no
// template, so a specialisation of a template's member is another one.
bool nested_class_member_specialized(SymbolTable& st,
                                     const Declaration* owner,
                                     std::string_view name,
                                     bool in_plain_class = false) {
    thread_local const SymbolTable* cached_st = nullptr;
    thread_local const Node* cached_root = nullptr;
    thread_local std::size_t cached_size = 0;
    thread_local std::vector<MemberClassSpec> cached;
    const Node* root = st.tu_root();
    if (!root) return true;
    if (&st != cached_st || root != cached_root
        || root->children.size() != cached_size) {
        cached.clear();
        collect_member_class_specs(*root, cached);
        cached_st = &st;
        cached_root = root;
        cached_size = root->children.size();
    }
    for (const MemberClassSpec& spec : cached) {
        if (spec.name != name) continue;
        if (in_plain_class && !spec.owner.empty()) continue;
        if (!owner || spec.owner.empty() || spec.owner == owner->name) {
            return true;
        }
    }
    return false;
}

// Wave d13 residue — the explicit specialisation of the member class
// `name` of `primary` (`template <> struct O<long>::I { … };`) that the
// head `primary<requested…>` provably names, or null. Proven means: every
// explicit specialisation of a member class `name` in the TU is a
// non-template member of a template-id pinned to a class template, and
// exactly one of those pinned to `primary` has an owner whose argument
// list, completed with the defaults ([temp.arg]/9), spells argument by
// argument as the head's completed list does — the key speller's identity
// (`spell_with_st`, which `apply_member_specializations` also spells the
// specialisation's qualifier with). Returns whether that
// question is DECIDED: `out` is the specialisation's ClassDecl, or null
// when provably none of them is named (the member class is the
// primary's). Anything else (an owner not pinned, a member template, a
// declaration without a body, an argument that does not spell) is no
// proof — false, and the caller keeps declining.
bool explicit_member_class_spec_for(
        SymbolTable& st, const Declaration& primary, const Node& head,
        const std::vector<const Node*>& requested_args,
        std::string_view name, const Node*& out) {
    out = nullptr;
    const Node* root = st.tu_root();
    if (!root || head.children.empty() || !head.children[0]) return false;
    // #3143 — each argument is spelled against ITS PARAMETER, as the
    // instance key spells it (`spell_template_argument_for_key`): a
    // value parameter's argument by value, so the head `OE<E(2)>` and
    // the owner `OE<E::c>` of `template<> struct OE<E::c>::I` are one
    // argument list, as their instance `OE<2>` is one instance. Spelled
    // alone, the enumerator kept its written name and the cast its
    // value, and the specialisation was missed.
    const Node* params =
        (primary.template_decl_node
         && primary.template_decl_node->kind == NodeKind::TemplateDecl
         && !primary.template_decl_node->children.empty())
            ? primary.template_decl_node->children[0].get()
            : nullptr;
    auto param_at = [&](std::size_t i) -> const Node* {
        if (!params || params->kind != NodeKind::TemplateParamList
            || params->children.empty()) {
            return nullptr;
        }
        if (i < params->children.size()) return params->children[i].get();
        const Node* last = params->children.back().get();
        return (last && last->is_pack) ? last : nullptr;
    };
    auto spelled_args = [&](const Node& tid,
                            std::vector<std::string>& out) -> bool {
        NodePtr completed = complete_defaulted_template_args(tid,
                                                             st.target_info());
        const Node& full = completed ? *completed : tid;
        if (full.children.size() < 2 || !full.children[1]
            || full.children[1]->kind != NodeKind::TemplateArgList) {
            return false;
        }
        const auto& list = full.children[1]->children;
        std::size_t k = 0;
        for (const auto& a : list) {
            std::string sp;
            const std::size_t tj =
                canonical::nttp_param_type_index(param_at(k), params);
            if (!a || a->kind == NodeKind::PackExpansion
                || !spell_template_argument_for_key(
                       *a, param_at(k), sp, st,
                       tj < list.size() ? list[tj].get() : nullptr)
                || sp.empty()) {
                return false;
            }
            out.push_back(std::move(sp));
            ++k;
        }
        return true;
    };
    Node probe;
    probe.kind = NodeKind::TemplateId;
    probe.children.push_back(deep_copy(*head.children[0]));
    auto list = std::make_unique<Node>();
    list->kind = NodeKind::TemplateArgList;
    for (const Node* a : requested_args) {
        if (!a) return false;
        list->children.push_back(deep_copy(*a));
    }
    probe.children.push_back(std::move(list));
    std::vector<std::string> want;
    if (!spelled_args(probe, want)) return false;
    const Node* found = nullptr;
    bool proof = true;
    std::function<void(const Node&)> walk = [&](const Node& n) {
        if (!proof) return;
        if (n.kind == NodeKind::TemplateDecl) {
            // The same shapes `collect_member_class_specs` files: through
            // every template header to a ClassDecl named `A<…>::name`
            // (or `A<…>::name<…>`). Only the plain one — one empty
            // header over a non-template `name` with a body — is read;
            // any other declaration of a member class `name` undecides.
            const Node* d = n.children.size() >= 2 ? n.children[1].get()
                                                   : nullptr;
            int headers = 1;
            while (d && d->kind == NodeKind::TemplateDecl
                   && d->children.size() >= 2) {
                d = d->children[1].get();
                ++headers;
            }
            if (!d || d->kind != NodeKind::ClassDecl || d->children.empty()
                || !d->children[0]) {
                return;
            }
            const Node* nm = d->children[0].get();
            const bool leaf_is_tid = nm->kind == NodeKind::TemplateId;
            if (leaf_is_tid && !nm->children.empty()) {
                nm = nm->children[0].get();
            }
            if (!nm || nm->kind != NodeKind::QualifiedName
                || nm->children.size() < 2) {
                return;
            }
            const Node* leaf = nm->children.back().get();
            bool templ_leaf = leaf_is_tid;
            if (leaf && leaf->kind == NodeKind::TemplateId
                && !leaf->children.empty()) {
                leaf = leaf->children[0].get();
                templ_leaf = true;
            }
            if (!leaf || leaf->kind != NodeKind::NameRef || leaf->text != name)
                return;
            if (headers != 1 || templ_leaf || !n.children[0]
                || n.children[0]->kind != NodeKind::TemplateParamList
                || !n.children[0]->children.empty()) {
                proof = false;
                return;
            }
            const Node* owner = nm->children[nm->children.size() - 2].get();
            const Declaration* tmpl = owner && owner->kind == NodeKind::TemplateId
                ? pinned_class_template(*owner) : nullptr;
            if (!tmpl) { proof = false; return; }
            if (tmpl != &primary) return;
            bool has_body = false;
            for (const auto& c : d->children) {
                if (c && c->kind == NodeKind::ClassBody) has_body = true;
            }
            std::vector<std::string> got;
            if (!has_body || !spelled_args(*owner, got)) {
                proof = false;
                return;
            }
            if (got != want) return;
            if (found) { proof = false; return; }
            found = d;
            return;
        }
        if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceDecl
            && n.kind != NodeKind::NamespaceBody) {
            return;
        }
        for (const auto& c : n.children) {
            if (c) walk(*c);
        }
    };
    walk(*root);
    if (!proof) return false;
    out = found;
    return true;
}

// A member alias that names the next instance (`R<N>::type` as `typename
// R<N - 1>::type`) is followed that far; an endless chain is reported by the
// instantiation of its classes.
constexpr int kMaxMemberChain = 512;
thread_local int g_member_chain = 0;

NodePtr reduce_qname_member_as_written(const Node& qname, SymbolTable& st);

// `G<long>::template ptr<int>` that a member's type-id names, by what the
// alias template `ptr` of `G` stands for: no later step pins that head.
void expand_member_alias_templates(NodePtr& n, SymbolTable& st, int depth = 0) {
    if (!n || depth > 32) return;
    if (args_are_concrete(*n)) {
        if (NodePtr named = expand_member_alias_template(*n, st)) {
            n = std::move(named);
            expand_member_alias_templates(n, st, depth + 1);
            return;
        }
    }
    for (auto& c : n->children) expand_member_alias_templates(c, st, depth);
}

bool holds_template_id(const Node& n) {
    return n.kind == NodeKind::TemplateId
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_template_id(*c); });
}

// `Rm<decltype((b))>::type` is `B` until the arguments of `B b(3L);` are deduced.
bool holds_pending_ctad_name(const Node& n) {
    return type_is_pending_ctad_name(n)
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_pending_ctad_name(*c); });
}

NodePtr read_qname_member(const Node& qname, SymbolTable& st);
bool names_member_of_decltype(const Node& n);

// What the type of each `decltype` in `n` depends on beside its operand: where its names are looked up from.
void append_decltype_contexts(const Node& n, std::string& out) {
    if (n.kind == NodeKind::DecltypeExpr)
        out += '@' + std::to_string(reinterpret_cast<std::uintptr_t>(n.decltype_definition_scope)) + ','
            + std::to_string(n.tu_order);
    for (const auto& c : n.children)
        if (c) append_decltype_contexts(*c, out);
}

// CPPLET_DBG_FOLD_MAPS: is the type kept for a name, or a `decltype`, the one that it stands for now?
template<class Read> void check_kept_type(const Node& kept, Read read) {
    static bool checking = false;   // the second reading takes the kept answers inside it as they are
    if (checking) return;
    struct Checking {
        Checking() { checking = true; }
        ~Checking() { checking = false; }
    } once;
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for(), guesses = undecided_alias_pick_count();
    const NodePtr now = read();
    // Inside another question the same one can end without an answer: that says nothing against the kept one.
    if (cuts != cut_evaluation_count() || waits != class_requests_waited_for() || guesses != undecided_alias_pick_count()) return;
    std::string was, is;
    semantics::append_structural_key(kept, was);
    if (now) semantics::append_structural_key(*now, is);
    if (was == is) return;
    std::fprintf(stderr, "cpplet: CPPLET_DBG_FOLD_MAPS: the type kept for a name is stale:\n  was %s\n  is  %s\n",
                 was.c_str(), is.c_str());
    std::abort();
}

NodePtr read_qname_member(const Node& qname, SymbolTable& st) {
    NodePtr named = reduce_qname_member_as_written(qname, st);
    expand_member_alias_templates(named, st);
    if (NodePtr collapsed = named ? collapsed_reference_argument(*named, st) : nullptr) return collapsed;
    return named;
}

NodePtr try_reduce_qname_member(const Node& qname, SymbolTable& st) {
    // The operators of <iterator> ask 200000 times about 6000 names (`__iter_value<I>::value_type`), and each time a
    // specialization is selected by its constraints. A type found stays the type until another instance is known.
    const InstanceRegistry* const registry = st.instance_registry();
    std::string key;
    if (registry && holds_template_id(qname) && args_are_concrete(qname)) {
        if (st.reduced_member_names_instances != registry->entries().size()) {
            st.reduced_member_names.clear();
            st.reduced_member_names_instances = registry->entries().size();
        }
        key = std::to_string(qname.tu_index) + (qname.is_global_qualified ? "::" : ":")
            + std::to_string(reinterpret_cast<std::uintptr_t>(current_substitution_scope()));
        append_decltype_contexts(qname, key);
        semantics::append_structural_key(qname, key);
        if (const auto known = st.reduced_member_names.find(key); known != st.reduced_member_names.end()
            && (!known->second.question || known->second.question == DecltypeAnswersKept::question())) {
            const auto& kept = known->second;
            if (!kept.question && semantics::fold_maps_checked()) check_kept_type(*kept.type, [&] { return read_qname_member(qname, st); });
            if (kept.waits) note_class_request_waited_for();
            if (kept.guesses) note_undecided_alias_pick();
            return kept.type ? deep_copy(*kept.type) : nullptr;
        }
    }
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for();
    const long guesses = undecided_alias_pick_count();
    NodePtr named = read_qname_member(qname, st);
    if (!key.empty() && cuts == cut_evaluation_count() && st.reduced_member_names_instances == registry->entries().size()) {
        const bool waited = waits != class_requests_waited_for(), guessed = guesses != undecided_alias_pick_count();
        const bool final = named && !waited && !guessed && tree_is_fully_reduced(*named, &st)
            && !names_member_of_decltype(*named) && !holds_pending_ctad_name(*named);
        const unsigned long question = final ? 0 : DecltypeAnswersKept::question();
        if (final || question)
            st.reduced_member_names[std::move(key)] = {named ? deep_copy(*named) : nullptr, question, waited, guessed};
    }
    return named;
}

}  // namespace

const Declaration* declaration_past_namespaces(const Node& qname, SymbolTable& st,
                                               std::size_t& k) {
    // Only the first component is pinned: the later ones are looked up from there.
    Scope* const start = qname.is_global_qualified ? &st.root()
        : !qname.children.empty() && qname.children[0] && qname.children[0]->resolved_decl
            ? qname.children[0]->resolved_decl->owning_scope : nullptr;
    LookupRequest req;
    req.tu = qname.tu_index;
    req.from_scope = start;
    req.kind = LookupKind::Ordinary;
    const Declaration* named = nullptr;
    for (k = 0; k + 1 < qname.children.size(); ++k) {
        const Node* c = qname.children[k].get();
        if (!c) return nullptr;
        if (c->kind != NodeKind::NameRef) break;
        named = c->resolved_decl;
        req.path.push_back(c->text);
        if (!named && k > 0 && start) {
            const LookupResult res = lookup(st, req);
            if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
            named = res.candidates[0];
        }
        if (!named || named->kind != DeclKind::Namespace) break;
    }
    return named;
}

// See instantiate.h.
NodePtr path_behind_alias(const Node& qname, SymbolTable& st) {
    const Node* first = &qname;
    while ((first->kind == NodeKind::QualifiedName || first->kind == NodeKind::TemplateId)
           && !first->children.empty() && first->children[0]) {
        if (first->kind == NodeKind::TemplateId && first->children[0]->kind == NodeKind::NameRef)
            return nullptr;
        first = first->children[0].get();
    }
    NodePtr path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = qname.start_loc;
    path->end_loc = qname.end_loc;
    path->tu_index = qname.tu_index;
    // The names of `n`, a template-id each where it has arguments.
    const std::function<bool(const Node&)> append = [&](const Node& n) {
        if (n.kind == NodeKind::QualifiedName)
            return std::all_of(n.children.begin(), n.children.end(),
                               [&](const NodePtr& c) { return c && append(*c); });
        const Declaration* const of = n.kind == NodeKind::TemplateId && n.children.size() == 2
            && n.children[0] ? class_template_primary(*n.children[0]) : nullptr;
        // `std::map<K, V>` is one name.
        if (n.kind == NodeKind::TemplateId && n.children.size() == 2 && n.children[0]
            && n.children[0]->kind == NodeKind::QualifiedName
            && (!of || class_scope_around(of->owning_scope))) {
            if (!append(*n.children[0]) || path->children.back()->kind != NodeKind::NameRef)
                return false;
            NodePtr id = deep_copy(n);
            id->children[0] = std::move(path->children.back());
            path->children.back() = std::move(id);
            return true;
        }
        path->children.push_back(deep_copy(n));
        return n.kind == NodeKind::NameRef || n.kind == NodeKind::TemplateId;
    };
    path->is_global_qualified = qname.is_global_qualified;
    if (!append(qname)) return nullptr;
    bool behind = false;
    for (int hop = 0; hop < 16; ++hop) {
        std::size_t k = 0;
        const Declaration* d = declaration_past_namespaces(*path, st, k);
        // `W::A` for a member alias `A` of a class `W`.
        while (d && names_plain_class(*d) && k + 2 < path->children.size()
               && path->children[k + 1]->kind == NodeKind::NameRef) {
            std::vector<const Declaration*> found;
            class_declares_member(*d, path->children[++k]->text, &found);
            d = found.size() == 1 ? found[0] : nullptr;
        }
        const Node* target = d && !d->is_template && d->ast_node
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (target) target = ast_helpers::peel_cv(target);
        if (!target || (has_dependent(*target) && !args_are_concrete(*target))) break;
        // `using I = decltype(v.begin());`: the type that the expression has.
        NodePtr denoted;
        if (target->kind == NodeKind::DecltypeExpr) {
            denoted = reduce_decltype_template_arg(*target, st, d->owning_scope);
            if (!denoted) return nullptr;
            target = ast_helpers::peel_cv(denoted.get());
        }
        const NodePtr from = deep_copy(*path);
        path->children.clear();
        path->is_global_qualified =
            target->kind == NodeKind::QualifiedName && target->is_global_qualified;
        if (!append(*target)) return nullptr;
        for (std::size_t i = k + 1; i < from->children.size(); ++i) {
            if (!append(*from->children[i])) return nullptr;
            Node& name = *path->children.back();
            (name.kind == NodeKind::TemplateId ? *name.children[0] : name).resolved_decl = nullptr;
        }
        behind = true;
    }
    return behind ? std::move(path) : nullptr;
}

namespace {
// The class that `n` is pinned to, or an alias in a class like it names, where its
// members are concrete as written.
const Declaration* class_in_instance(const Node& n) {
    const Declaration* d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    for (int hop = 0; hop < 16 && d && !d->is_template && d->ast_node; ++hop) {
        const Node* const target = ast_helpers::alias_target_of(*d->ast_node);
        if (!target) break;
        for (const Scope* s = d->owning_scope; s; s = s->parent)
            if (s->kind == ScopeKind::TemplateParams) return nullptr;
        d = target->kind == NodeKind::NameRef ? target->resolved_decl : nullptr;
    }
    return d && is_concrete_nested_class(*d) ? d : nullptr;
}

// `path`, whose first component is pinned to the class `cls` of an instance.
NodePtr reduce_member_of_class_in_instance(const Node& path, const Declaration& cls,
                                           SymbolTable& st) {
    NodePtr first = std::make_unique<Node>();
    first->kind = NodeKind::QualifiedName;
    first->start_loc = path.start_loc;
    first->end_loc = path.end_loc;
    first->tu_index = path.tu_index;
    first->children.push_back(deep_copy(*path.children[0]));
    first->children.push_back(deep_copy(*path.children[1]));
    if (path.children[1]->kind != NodeKind::NameRef) return nullptr;
    // `N::I::s` for a class `I` of `N`.
    if (path.children.size() > 2) {
        std::vector<const Declaration*> found;
        if (class_declares_member(cls, path.children[1]->text, &found) == ClassMember::Yes
            && found.size() == 1 && found[0] && is_concrete_nested_class(*found[0])) {
            NodePtr in = deep_copy(path);
            in->children.erase(in->children.begin());
            in->children[0]->resolved_decl = const_cast<Declaration*>(found[0]);
            return reduce_member_of_class_in_instance(*in, *found[0], st);
        }
    }
    NodePtr named = reduce_member_in_class_body(*first, *path.children[1], &cls,
                                                /*plain_body=*/true, SubstitutionMap{},
                                                SubstitutionPackMap{}, st);
    if (!named || path.children.size() == 2) return named;
    NodePtr rest = deep_copy(path);
    rest->children.erase(rest->children.begin());
    rest->children[0] = std::move(named);
    const Declaration* next = class_in_instance(*rest->children[0]);
    return next ? reduce_member_of_class_in_instance(*rest, *next, st)
                : try_reduce_qname_member(*rest, st);
}

// #1945 — `decltype(v.begin())::value_type`, or `It::value_type` for `using It =
// decltype(…);`: the path with the class the `decltype` denotes in front. Null
// when no `decltype` is there, or it has no answer yet.
NodePtr member_of_decltype_class(const Node& qname, SymbolTable& st) {
    std::size_t k = 0;
    const Declaration* const named = declaration_past_namespaces(qname, st, k);
    if (k + 1 >= qname.children.size() || !qname.children[k]) return nullptr;
    const Node* type = qname.children[k].get();
    const Scope* at = nullptr;                      // where the operand is written
    for (int hop = 0; hop < 32 && type->kind == NodeKind::NameRef; ++hop) {
        const Declaration* d = hop == 0 ? named : type->resolved_decl;
        const Node* target = d && !d->is_template && !d->is_dependent && d->ast_node
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!target) return nullptr;
        type = target;
        at = d->owning_scope;
    }
    if (type->kind != NodeKind::DecltypeExpr) return nullptr;
    NodePtr answer = infer_decltype_type(*type, st, at, st.instance_registry());
    if (!answer || decltype_answer_not_yet_a_value(*type, answer.get())
        || has_dependent(*answer)) return nullptr;
    const Node* cls = ast_helpers::peel_cv(answer.get());
    if (!cls || (cls->kind != NodeKind::TemplateId && cls->kind != NodeKind::QualifiedName
                 && cls->kind != NodeKind::NameRef)) return nullptr;
    NodePtr path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = qname.start_loc;
    path->end_loc = qname.end_loc;
    path->tu_index = qname.tu_index;
    if (cls->kind == NodeKind::QualifiedName) {
        path->is_global_qualified = cls->is_global_qualified;
        for (const auto& c : cls->children) {
            if (!c) return nullptr;
            path->children.push_back(deep_copy(*c));
        }
    } else {
        path->children.push_back(deep_copy(*cls));
    }
    for (std::size_t i = k + 1; i < qname.children.size(); ++i) {
        if (!qname.children[i]) return nullptr;
        path->children.push_back(deep_copy(*qname.children[i]));
    }
    return path;
}

// #3263 — a MEMBER TEMPLATE of a class-template specialisation as the head:
// `O<int>::K<char>::dur` parses (and `typename C::dur` substitutes for
// `C = O<int>::K<char>`) as `QualifiedName(TemplateId(QualifiedName(O<int>, K),
// <char>), dur)`, whose template name `O<int>::K` carries no pin of its own. It
// names what the flat `O<int>::K<char>::dur` names: the member of the
// specialisation `K<char>` of the member template `K` of `O<int>` ([temp.mem]/1,
// [temp.mem.class]). Returns that spelling, null for any other name.
NodePtr with_flat_member_template_head(const Node& qname) {
    const Node* const head = qname.children.size() == 2 ? qname.children[0].get() : nullptr;
    if (!head || !qname.children[1] || head->kind != NodeKind::TemplateId || head->children.size() < 2
        || !head->children[0] || head->children[0]->kind != NodeKind::QualifiedName
        || !head->children[1] || head->children[1]->kind != NodeKind::TemplateArgList) return nullptr;
    const Node& tq = *head->children[0];
    if (tq.children.size() < 2 || !tq.children.back() || tq.children.back()->kind != NodeKind::NameRef
        || !std::all_of(tq.children.begin(), tq.children.end(), [](const NodePtr& c) { return c != nullptr; })
        || !std::any_of(tq.children.begin(), tq.children.end() - 1,
                        [](const NodePtr& c) { return c->kind == NodeKind::TemplateId; })) return nullptr;
    NodePtr flat = std::make_unique<Node>();
    flat->kind = NodeKind::QualifiedName;
    flat->start_loc = qname.start_loc;
    flat->end_loc = qname.end_loc;
    flat->tu_index = qname.tu_index;
    flat->is_global_qualified = tq.is_global_qualified;
    for (std::size_t i = 0; i + 1 < tq.children.size(); ++i) flat->children.push_back(deep_copy(*tq.children[i]));
    NodePtr member = std::make_unique<Node>();
    member->kind = NodeKind::TemplateId;
    member->start_loc = head->start_loc;
    member->end_loc = head->end_loc;
    member->tu_index = head->tu_index;
    member->children.push_back(deep_copy(*tq.children.back()));
    member->children.push_back(deep_copy(*head->children[1]));
    flat->children.push_back(std::move(member));
    flat->children.push_back(deep_copy(*qname.children[1]));
    return flat;
}

// The type `C::leaf` for a class `C`: what the alias `leaf` names, or `C::leaf` itself where
// that is a class or an enumeration.
NodePtr member_type_of_named_class(NodePtr c, const Node& leaf, SymbolTable& st) {
    const Declaration* cls = c->resolved_decl;
    if (!cls && c->kind == NodeKind::QualifiedName && !c->children.empty() && c->children.back())
        cls = c->children.back()->resolved_decl;
    NodePtr path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = leaf.start_loc;
    path->end_loc = leaf.end_loc;
    path->tu_index = leaf.tu_index;
    path->children.push_back(std::move(c));
    path->children.push_back(deep_copy(leaf));
    path->children.back()->resolved_decl = nullptr;
    ast_helpers::flatten_qualified_names(*path);
    if (NodePtr named = try_reduce_qname_member(*path, st)) return named;
    std::vector<const Declaration*> found;
    if (!cls || !names_plain_class(*cls)) return nullptr;
    class_declares_member(*cls, leaf.text, &found);
    if (found.size() != 1 || found[0]->is_template || !found[0]->ast_node
        || (found[0]->ast_node->kind != NodeKind::ClassDecl && found[0]->ast_node->kind != NodeKind::EnumDecl))
        return nullptr;
    path->children.back()->resolved_decl = const_cast<Declaration*>(found[0]);
    path->children[path->children.size() - 2]->resolved_decl = const_cast<Declaration*>(cls);
    return path;
}

NodePtr reduce_qname_member_as_written(const Node& qname, SymbolTable& st) {
    struct Level {
        Level() { ++g_member_chain; }
        ~Level() { --g_member_chain; }
    } level;
    if (g_member_chain > kMaxMemberChain) return nullptr;
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    if (const NodePtr read = member_of_decltype_class(qname, st)) {
        const Declaration* cls = class_in_instance(*read->children[0]);
        if (NodePtr r = cls ? reduce_member_of_class_in_instance(*read, *cls, st)
                            : try_reduce_qname_member(*read, st)) return r;
    }
    // Only when the walk of nested members decides; and before the guard, which knows both
    // spellings by one name.
    if (const NodePtr flat = with_flat_member_template_head(qname))
        if (NodePtr r = try_reduce_qname_member(*flat, st)) return r;
    // C-5a (#1193) — the cycle cut, and the ONLY one this expansion
    // has (canonical_name.h `MemberExpansionGuard`). Both routes back
    // here close at this line: the tail recursion at the bottom of
    // this function, and a key spelling that peels through the
    // engine's instance-member leg and asks again. Keyed on the
    // IDENTITY of `Head::member` — the head template's Declaration,
    // the shape of its arguments, the member name — because every turn
    // hands back a fresh tree, because the arguments are what tells a
    // 12-deep chain from a cycle, and because two same-named heads in
    // two namespaces must not share one expansion. Answering nullptr
    // leaves the key on the alias-vocabulary spelling, which is what
    // it was before C-5a.
    canonical::MemberExpansionGuard cycle_guard(qname);
    if (cycle_guard.cycle()) return nullptr;
    // `N::s` in a member of the instance that has the class `N`, or in the function
    // that declares it.
    if (const Declaration* cls = qname.children[0] ? class_in_instance(*qname.children[0]) : nullptr;
        cls && !names_plain_class(*cls))
        if (NodePtr r = reduce_member_of_class_in_instance(qname, *cls, st)) return r;
    if (const NodePtr path = path_behind_alias(qname, st)) {
        if (NodePtr r = try_reduce_qname_member(*path, st)) return r;
        // Where the member class has an explicit specialisation, that alone decides (wave d13).
        const Node& first = *path->children[0];
        const Declaration* const of =
            first.kind == NodeKind::TemplateId ? pinned_class_template(first) : nullptr;
        if (of && path->children.size() > 2 && path->children[1]->kind == NodeKind::NameRef
            && nested_class_member_specialized(st, of, path->children[1]->text)) return nullptr;
    }
    // A flat chain such as Traits<T>::value_type::first_type must
    // reduce the type-producing prefix before looking up the final
    // member. Its unpinned middle NameRef is not a namespace path.
    if (qname.children.size() > 2) {
        bool has_template_prefix = false;
        for (std::size_t i = 0; i + 1 < qname.children.size(); ++i)
            if (qname.children[i] && qname.children[i]->kind == NodeKind::TemplateId)
                has_template_prefix = true;
        if (has_template_prefix) {
            NodePtr prefix = deep_copy(qname);
            prefix->children.pop_back();
            prefix->resolved_decl = nullptr;
            NodePtr reduced;
            if (prefix->children.back() && prefix->children.back()->kind == NodeKind::TemplateId
                && prefix->children.back()->children.size() == 2
                && prefix->children.back()->children[0]
                && prefix->children.back()->children[0]->kind == NodeKind::NameRef) {
                // `at<P>::rt<long>` is a template-id with a qualified head.
                NodePtr id = std::move(prefix->children.back());
                prefix->children.back() = std::move(id->children[0]);
                id->children[0] = std::move(prefix);
                if (member_alias_template_of_class_template(*id, st))
                    reduced = try_reduce_alias_template_id(*id, st);
            } else {
                reduced = try_reduce_qname_member(*prefix, st);
            }
            if (reduced) {
                NodePtr joined = std::make_unique<Node>();
                joined->kind = NodeKind::QualifiedName;
                joined->start_loc = qname.start_loc;
                joined->end_loc = qname.end_loc;
                joined->tu_index = qname.tu_index;
                joined->children.push_back(std::move(reduced));
                joined->children.push_back(deep_copy(*qname.children.back()));
                if (NodePtr result = try_reduce_qname_member(*joined, st)) return result;
            }
        }
    }
    const Node* head_p = qname.children[qname.children.size() - 2].get();
    const Node& leaf = *qname.children.back();
    // #1622 — a QUALIFIED head spliced in whole: `typename C::dur` with
    // `C = O<long>::I` substitutes to `QualifiedName(O<long>::I, dur)`,
    // whose head is itself a QualifiedName that no arm below reads, so
    // the default argument kept the spelling `O<long int>::I::dur` and
    // `TP<O<long>::I>` filed a decoy beside `TP<O<long>::I, long>`. It
    // names the member the flat `O<long>::I::dur` names; read it so
    // (#3138's nested-class arm). Only a head that hangs off a
    // template-id — a qualified CLASS name (`ns::Clk2::dur`) keeps its
    // pinned-node route (c6f1p). `typename C::M::dur` is
    // `QualifiedName(O<long>::I, M, dur)`.
    if (const Node* const front = qname.children[0].get();
        front && front->kind == NodeKind::QualifiedName
        && front->children.size() >= 2 && front->children.back()
        && front->children.back()->kind == NodeKind::NameRef
        && std::any_of(front->children.begin(), front->children.end(),
                       [](const NodePtr& c) {
                           return c && c->kind == NodeKind::TemplateId;
                       })) {
        NodePtr flat = std::make_unique<Node>();
        flat->kind = NodeKind::QualifiedName;
        flat->start_loc = qname.start_loc;
        flat->end_loc = qname.end_loc;
        flat->tu_index = qname.tu_index;
        flat->is_global_qualified = front->is_global_qualified;
        for (const ChildList* const part : {&front->children, &qname.children}) {
            for (const auto& c : *part) {
                if (!c) return nullptr;
                if (c.get() != front) flat->children.push_back(deep_copy(*c));
            }
        }
        return try_reduce_qname_member(*flat, st);
    }
    // #3138 — `O<int>::I::type`: the head is a class NESTED (at any
    // depth, through plain names) in a class-template specialisation.
    // The flat-chain step above cannot help — `O<int>::I` names a
    // class, not an alias — and every arm below wants the head to be
    // the template-id. Reduce through the template-id's mapping (its
    // primary's or its selected specialisation's) and read the member
    // in the nested class's body, which is what that specialisation's
    // `I` is ([temp.mem.class], [temp.inst]/3).
    std::vector<std::string_view> nested_path;
    // #3263 — per step of `nested_path`, the TemplateId of a MEMBER
    // TEMPLATE step (`K<char>` in `O<int>::K<char>::dur`), null for a
    // nested class named plainly. Filled only by the member-template
    // arm right below; every other head leaves it all null.
    std::vector<const Node*> nested_args;
    auto member_template_step = [](const Node* c) {
        return c && c->kind == NodeKind::TemplateId && c->children.size() >= 2
               && c->children[0] && c->children[0]->kind == NodeKind::NameRef
               && c->children[1]
               && c->children[1]->kind == NodeKind::TemplateArgList;
    };
    if (qname.children.size() >= 3 && head_p
        && member_template_step(head_p)) {
        // The outer specialisation is the FIRST template-id of the
        // chain (everything after a class names its members); the
        // components between it and the leaf are nested classes and
        // member templates, at least one of them a template-id here.
        std::size_t first_tid = qname.children.size();
        for (std::size_t i = 0; i + 1 < qname.children.size(); ++i) {
            if (qname.children[i]
                && qname.children[i]->kind == NodeKind::TemplateId) {
                first_tid = i;
                break;
            }
        }
        bool ok = first_tid + 2 < qname.children.size();
        for (std::size_t i = 0; ok && i < first_tid; ++i) {
            ok = qname.children[i]
                 && qname.children[i]->kind == NodeKind::NameRef;
        }
        for (std::size_t j = first_tid + 1;
             ok && j + 1 < qname.children.size(); ++j) {
            const Node* c = qname.children[j].get();
            ok = c && (c->kind == NodeKind::NameRef || member_template_step(c));
        }
        if (ok) {
            for (std::size_t j = first_tid + 1; j + 1 < qname.children.size();
                 ++j) {
                const Node* c = qname.children[j].get();
                const bool tmpl = c->kind == NodeKind::TemplateId;
                nested_path.push_back(tmpl ? c->children[0]->text : c->text);
                nested_args.push_back(tmpl ? c : nullptr);
            }
            head_p = qname.children[first_tid].get();
        }
    } else if (qname.children.size() >= 3 && head_p
        && head_p->kind == NodeKind::NameRef) {
        std::size_t k = qname.children.size() - 2;
        while (k > 0 && qname.children[k]
               && qname.children[k]->kind == NodeKind::NameRef) {
            --k;
        }
        const Node* outer = qname.children[k].get();
        if (outer && outer->kind == NodeKind::TemplateId) {
            for (std::size_t j = k + 1; j + 1 < qname.children.size(); ++j) {
                nested_path.push_back(qname.children[j]->text);
            }
            head_p = outer;
        }
    }
    // A NameRef head naming a plain (non-template) alias whose chain
    // lands on a TemplateId — `milliseconds::rep` where
    // `using milliseconds = duration<long long, milli>;` — is the
    // same shape one peel away. Bounded like every alias walk here.
    const Declaration* plain_class = nullptr;
    // c6f1p — a QUALIFIED head (`ns::Clk2::dur`, which is what
    // `typename C::dur` becomes for `C = ns::Clk2`: the substituted
    // argument is spliced in whole) carries its pin on the
    // QualifiedName NODE, the leaf NameRef left unstamped — the same
    // reading `tree_is_fully_reduced` and the TemplateId arm below use.
    // Round 4: the class it NAMES decides, through any number of alias
    // hops (`C = ns::K` over `namespace ns { using K = ::Clk; }`) — the
    // hops are the engine's own `peel_alias_target`, so this is the
    // head `instance_member_alias_target` sent here, not a second
    // alias walker's opinion of it.
    auto qualified_head_class = [](const Node* h) -> const Declaration* {
        if (!h || h->kind != NodeKind::QualifiedName || h->children.empty()
            || !h->children.back()
            || h->children.back()->kind != NodeKind::NameRef) {
            return nullptr;
        }
        auto pin_of = [](const Node& n) -> const Declaration* {
            if (n.kind == NodeKind::NameRef) return n.resolved_decl;
            if (n.kind != NodeKind::QualifiedName) return nullptr;
            if (n.resolved_decl) return n.resolved_decl;
            return (!n.children.empty() && n.children.back())
                       ? n.children.back()->resolved_decl
                       : nullptr;
        };
        auto is_class = [](const Declaration* d) {
            return d && d->ast_node
                   && d->ast_node->kind == NodeKind::ClassDecl;
        };
        const Declaration* qd = pin_of(*h);
        if (is_class(qd)) return qd;
        if (!qd) return nullptr;
        const Node* peeled = canonical::peel_alias_target(*h);
        if (!peeled) return nullptr;
        const Declaration* pd = pin_of(*peeled);
        return is_class(pd) ? pd : nullptr;
    };
    plain_class = qualified_head_class(head_p);
    const Scope* alias_scope = nullptr;   // of the last alias the hops passed
    for (int hop = 0;
         hop < 4 && head_p && head_p->kind == NodeKind::NameRef; ++hop) {
        const Declaration* hd = head_p->resolved_decl;
        // Namespace-qualified spellings (`std::chrono::milliseconds::
        // rep`) leave the middle components unpinned — the resolver
        // only pins the QN head and the whole-chain leaf. Re-derive
        // the head's Declaration by walking the qualifier path.
        //
        // #1496 r2 — the walk STARTS WHERE THE FIRST COMPONENT'S PIN
        // lives, never at the global scope. `a::string::value_type`
        // written inside `namespace b { namespace a { … } }` names
        // `b::a::string`, and the resolver already said so on the
        // first component (`NameRef a -> a@…` = `b::a`); walking the
        // written path from the root found the GLOBAL `::a` whenever
        // one existed and keyed `Box<a::string::value_type>` as the
        // other namespace's type (merged with it). Looking the first
        // name up again from the scope that OWNS its pinned
        // Declaration lands on that same Declaration by construction,
        // and every later component is the qualified step `lookup`
        // already performs. A `::`-qualified path starts at the root
        // by definition (the flag, not the pin: the resolver pins
        // `::a`'s first component through the enclosing scope chain).
        // No pin and no `::` means the writing scope is unknown here,
        // so the path is NOT re-derived — the key stays on its alias
        // spelling, which is what it was before C-5a.
        if (!hd && head_p == qname.children[qname.children.size() - 2].get()
            && qname.children.size() >= 3) {
            const Node* first = qname.children[0].get();
            Scope* start = nullptr;
            if (qname.is_global_qualified) {
                start = &st.root();
            } else if (first && first->resolved_decl) {
                start = first->resolved_decl->owning_scope;
            }
            LookupRequest req;
            req.tu = qname.tu_index;
            bool path_ok = start != nullptr;
            for (std::size_t i = 0; i + 1 < qname.children.size(); ++i) {
                const Node* c = qname.children[i].get();
                if (!c || c->kind != NodeKind::NameRef) {
                    path_ok = false;
                    break;
                }
                req.path.push_back(c->text);
            }
            if (path_ok && !req.path.empty()) {
                req.from_scope = start;
                req.kind = LookupKind::Ordinary;
                LookupResult res = lookup(st, req);
                if (res.found_any() && !res.is_ambiguous) {
                    for (const Declaration* d : res.candidates) {
                        if (d && (d->kind == DeclKind::TypeAlias
                                  || d->kind == DeclKind::Type)) {
                            hd = d;
                            break;
                        }
                    }
                }
            }
        }
        if (!hd || !hd->ast_node) break;
        alias_scope = hd->owning_scope;
        const Node& had = *hd->ast_node;
        const Node* tgt = nullptr;
        if (had.kind == NodeKind::UsingAliasDecl
            && had.children.size() >= 2) {
            tgt = had.children[1].get();
        } else if (had.kind == NodeKind::TypedefDecl
                   && had.children.size() >= 2) {
            tgt = had.children[0].get();
        }
        if (!tgt) {
            // c6f1p — the chain ends on a CLASS name: `Clk::dur`, or
            // `C::dur` once `typename C::dur` (a default template
            // argument) is substituted with a non-template `C`.
            if (had.kind == NodeKind::ClassDecl) plain_class = hd;
            break;
        }
        head_p = tgt;
    }
    // `using R = decltype(f());` then `R::type`: the member of the class the
    // `decltype` denotes.
    if (!plain_class && alias_scope && nested_path.empty() && head_p
        && head_p->kind == NodeKind::DecltypeExpr) {
        NodePtr denoted =
            infer_decltype_type(*head_p, st, alias_scope, st.instance_registry());
        const Node* cls = denoted ? ast_helpers::peel_cv(denoted.get()) : nullptr;
        if (!cls || (cls->kind != NodeKind::TemplateId && cls->kind != NodeKind::NameRef
                     && cls->kind != NodeKind::QualifiedName)) return nullptr;
        NodePtr joined = std::make_unique<Node>();
        joined->kind = NodeKind::QualifiedName;
        joined->start_loc = qname.start_loc;
        joined->end_loc = qname.end_loc;
        joined->tu_index = qname.tu_index;
        joined->children.push_back(deep_copy(*cls));
        joined->children.push_back(deep_copy(leaf));
        joined->children.back()->resolved_decl = nullptr;
        return try_reduce_qname_member(*joined, st);
    }
    // c6f1p round 4 — a chain that leaves the NameRef hops on a
    // QUALIFIED class name (`using K2 = ns::K;`, `using K = ::Clk;`).
    // Only a class this leg can reduce: any other QualifiedName head
    // keeps going to the arms below exactly as before.
    if (!plain_class && head_p && head_p->kind == NodeKind::QualifiedName) {
        const Declaration* qc = qualified_head_class(head_p);
        if (qc && names_plain_class(*qc)) plain_class = qc;
    }
    // #1587 — the hops may instead leave on an INSTANCE's member alias:
    // `using VS = V<int*>::S;` then `VS::const_iterator`. No arm below
    // reads a QualifiedName head, so the key kept the alias vocabulary
    // (`Box<Str<long int>::const_iterator>`, a decoy beside `Box<const
    // long int*>`), although `V<int*>::S::const_iterator` written out
    // reduces through the flat-chain step above. Reduce the alias
    // target the hops reached to the type it names, then read the
    // member there — that step, one alias away ([dcl.typedef]/2).
    if (!plain_class && head_p && nested_path.empty()
        && head_p->kind == NodeKind::QualifiedName
        && head_p != qname.children[qname.children.size() - 2].get()) {
        if (NodePtr reduced = try_reduce_qname_member(*head_p, st)) {
            if (reduced->kind == NodeKind::TemplateId) {
                NodePtr joined = std::make_unique<Node>();
                joined->kind = NodeKind::QualifiedName;
                joined->start_loc = qname.start_loc;
                joined->end_loc = qname.end_loc;
                joined->tu_index = qname.tu_index;
                joined->children.push_back(std::move(reduced));
                joined->children.push_back(deep_copy(leaf));
                if (NodePtr result = try_reduce_qname_member(*joined, st)) {
                    return result;
                }
            }
        }
        // #3264 — the alias target may instead name a CLASS nested in
        // an instance (`using NP = V<int>::N;` then `NP::it`): it
        // reduces to no type (it is one), so the step above declines,
        // and the key kept `Box<V<int>::N::it>` — a decoy beside the
        // `Box<int>` the written-out `V<int>::N::it` reduces to. The
        // alias names that class ([dcl.typedef]/2), so `NP::it` is the
        // flat `V<int>::N::it`: read it through the nested-class walk,
        // as #1622 does for a qualified head spliced in whole. Only
        // when that walk decides.
        if (head_p->children.size() >= 2 && head_p->children.back()
            && head_p->children.back()->kind == NodeKind::NameRef
            && std::all_of(head_p->children.begin(), head_p->children.end(),
                           [](const NodePtr& c) { return c != nullptr; })
            && std::any_of(head_p->children.begin(),
                           head_p->children.end() - 1,
                           [](const NodePtr& c) {
                               return c->kind == NodeKind::TemplateId;
                           })) {
            NodePtr flat = std::make_unique<Node>();
            flat->kind = NodeKind::QualifiedName;
            flat->start_loc = qname.start_loc;
            flat->end_loc = qname.end_loc;
            flat->tu_index = qname.tu_index;
            flat->is_global_qualified = head_p->is_global_qualified;
            for (const auto& c : head_p->children) {
                flat->children.push_back(deep_copy(*c));
            }
            flat->children.push_back(deep_copy(leaf));
            if (NodePtr result = try_reduce_qname_member(*flat, st)) {
                return result;
            }
        }
    }
    // #3263 — the hops may leave on a member TEMPLATE's specialisation
    // (`using OK = O<int>::K<short>;` then `OK::dur`): the `Head::member`
    // shape read by the member-template arm above, one alias away.
    if (!plain_class && head_p && nested_path.empty()
        && head_p->kind == NodeKind::TemplateId
        && head_p != qname.children[qname.children.size() - 2].get()
        && !head_p->children.empty() && head_p->children[0]
        && head_p->children[0]->kind == NodeKind::QualifiedName) {
        NodePtr joined = std::make_unique<Node>();
        joined->kind = NodeKind::QualifiedName;
        joined->start_loc = qname.start_loc;
        joined->end_loc = qname.end_loc;
        joined->tu_index = qname.tu_index;
        joined->children.push_back(deep_copy(*head_p));
        joined->children.push_back(deep_copy(leaf));
        if (NodePtr result = try_reduce_qname_member(*joined, st)) {
            return result;
        }
    }
    // c6f1p — a head naming a NON-template class reduces through that
    // class's own member aliases, with nothing to substitute. Before
    // this every leg declined it (the engine's `instance_member_alias_
    // target` asks for a TemplateId head), so `time_point<Clock,
    // Duration = typename Clock::duration>` filled for `system_clock`
    // was keyed `time_point<system_clock, system_clock::duration>` — a
    // DECOY beside the `time_point<system_clock, nanoseconds>` the
    // source spells — and `TP<Clk>` / `TP<Clk, long>` were two types.
    if (plain_class && head_p
        && (head_p->kind == NodeKind::NameRef
            || head_p->kind == NodeKind::QualifiedName)) {
        if (!names_plain_class(*plain_class)
            || leaf.kind != NodeKind::NameRef) {
            return nullptr;
        }
        return reduce_member_in_class_body(qname, leaf, plain_class,
                                           /*plain_body=*/true,
                                           SubstitutionMap{},
                                           SubstitutionPackMap{}, st);
    }
    // #1496 — the head may name an ALIAS TEMPLATE specialization:
    // `pmr::string::const_iterator` over `using string =
    // basic_string<char>;` where THAT `basic_string` is `pmr`'s
    // `template<class C, class T = char_traits<C>> using basic_string
    // = std::basic_string<C, T, polymorphic_allocator<C>>`. The member
    // lives in the CLASS the alias template names, with the alias
    // template's own arguments substituted — the primary lookup below
    // reads an alias template as "no class" and gave up, so std/regex's
    // `pmr::smatch` keyed `match_results<basic_string<…>::
    // const_iterator, …>` (a decoy of `match_results<const char*, …>`)
    // and every member of the `basic_string<…::const_iterator::
    // value_type, …>` it spells lowered untyped. Reduce the head
    // through the one alias-template reducer first; the tree is owned
    // here for the rest of this reduction.
    NodePtr reduced_head;
    if (head_p && head_p->kind == NodeKind::TemplateId
        && (template_id_names_alias_template(*head_p)
            || member_alias_template_of_class_template(*head_p, st))) {
        reduced_head = try_reduce_alias_template_id(*head_p, st);
        if (!reduced_head) return nullptr;
        // #1945 — `typename iterator_t<R>::value_type`: the alias is a `decltype`.
        if (reduced_head->kind == NodeKind::DecltypeExpr && nested_path.empty()
            && args_are_concrete(*head_p)) {
            NodePtr joined = std::make_unique<Node>();
            joined->kind = NodeKind::QualifiedName;
            joined->start_loc = qname.start_loc;
            joined->end_loc = qname.end_loc;
            joined->tu_index = qname.tu_index;
            joined->children.push_back(std::move(reduced_head));
            joined->children.push_back(deep_copy(leaf));
            return try_reduce_qname_member(*joined, st);
        }
        // `typename remove_reference_t<D&>::pointer`: a member of the class `D`.
        if (nested_path.empty() && leaf.kind == NodeKind::NameRef
            && (reduced_head->kind == NodeKind::NameRef || reduced_head->kind == NodeKind::QualifiedName))
            return member_type_of_named_class(std::move(reduced_head), leaf, st);
        head_p = reduced_head.get();
    }
    if (!head_p) return nullptr;
    const Node& head = *head_p;
    if (head.kind != NodeKind::TemplateId
        || leaf.kind != NodeKind::NameRef) {
        return nullptr;
    }
    if (head.children.empty()) return nullptr;
    // Resolve the head's primary class template Declaration.
    const Node& tid_head = *head.children[0];
    const Declaration* primary = nullptr;
    if (tid_head.kind == NodeKind::NameRef) {
        primary = tid_head.resolved_decl;
    } else if (tid_head.kind == NodeKind::QualifiedName
                && !tid_head.children.empty()
                && tid_head.children.back()) {
        // A namespace-qualified template name
        // (`__detail::alloc_pointer<A>`) is pinned on the
        // QualifiedName NODE, not on its trailing NameRef — the
        // resolver resolves the whole path at once. Reading only
        // the leaf left `typename allocator_traits<A>::pointer`
        // stuck one hop short of its underlying type.
        // `tree_is_fully_reduced` already reads it this way.
        primary = tid_head.resolved_decl;
        if (!primary) primary = tid_head.children.back()->resolved_decl;
    }
    if (!primary || !primary->ast_node) return nullptr;
    if (primary->ast_node->kind != NodeKind::ClassDecl) return nullptr;
    if (primary->specialization_of) {
        primary = primary->specialization_of;
        if (!primary || !primary->ast_node
            || primary->ast_node->kind != NodeKind::ClassDecl) {
            return nullptr;
        }
    }
    // Build requested-args view from the TemplateId.
    //
    // c6f1p3 — a non-type template argument is matched by its VALUE
    // ([temp.arg.nontype]/1, [temp.spec.partial.match]/2), also when it
    // sits INSIDE a type argument. A head this reduction substituted
    // carries it as written: `ratio<N / G, D / G>` reduced for
    // `N = D = G = 1` hands back `ratio<1 / 1, 1 / 1>`, and a partial
    // specialization `X<ratio<N1, D1>>` cannot deduce `N1` from `1 / 1`
    // — the spec was missed, the primary (declared only) had no body,
    // and the key kept the alias spelling. `select_specialization`
    // folds a TOP-level argument (`reduce_arg_once`); a NESTED one is
    // folded here, on a copy, by the pipeline's own template-argument
    // folder (`fold_template_arg_constants`: literals and operators on
    // them only — a dependent or non-constant argument stays as
    // written). The materialising path already sees `ratio<1, 1>`
    // (the pass runs over every instance body); this is the reduction
    // agreeing with it.
    std::vector<const Node*> requested_args;
    NodePtr folded_id;
    if (head.children.size() >= 2 && head.children[1]
        && head.children[1]->kind == NodeKind::TemplateArgList) {
        const Node* arg_list = head.children[1].get();
        std::function<bool(const Node&)> has_nested_expr =
            [&](const Node& x) -> bool {
            if (x.kind == NodeKind::TemplateArgList) {
                for (const auto& a : x.children) {
                    if (a && (a->kind == NodeKind::BinaryOp
                              || a->kind == NodeKind::UnaryOp
                              || a->kind == NodeKind::ParenExpr
                              || a->kind == NodeKind::TernaryExpr
                              || a->kind == NodeKind::QualifiedName)) {
                        return true;
                    }
                }
            }
            for (const auto& ch : x.children) {
                if (ch && has_nested_expr(*ch)) return true;
            }
            return false;
        };
        if (has_nested_expr(*arg_list) && args_are_concrete(head)) {
            // A `Head::member` argument (`X<typename R<ratio<1>>::type>`)
            // is matched by the TYPE it names, exactly as the key
            // speller spells it: reduce it first, with this same
            // reduction, then fold what the reduction substituted.
            // With its head: an argument for a reference is no value.
            folded_id = std::make_unique<Node>();
            folded_id->kind = NodeKind::Block;
            folded_id->children.push_back(deep_copy(head));
            Node& id = *folded_id->children[0];
            reduce_typename_member_aliases(*id.children[1], st);
            semantics::fold_template_arg_constants(*folded_id, st);
            arg_list = id.children[1].get();
        }
        for (const auto& c : arg_list->children) {
            requested_args.push_back(c.get());
        }
    }
    // Pick spec (or fall back to primary).
    const Declaration* body_decl = primary;
    SubstitutionMap mapping;
    // #615: the spec's pack bindings must ride along — dropping them
    // leaves any `Ts...` in the alias RHS unexpanded (an EMPTY pack
    // then never erases its PackExpansion), and the reduced type
    // (`List<int, Ts...>`) is not identity-equal to its spelled form
    // (`List<int>`), so `Same<A, A>`-style partial specs can't match.
    SubstitutionPackMap pack_mapping;
    // CB-212 / heap-use-after-free fix: `SpecMatch::spec_mapping`
    // holds raw `const Node*`s into trees that `SpecMatch::
    // mapping_storage` deep-owns. Move the storage out into a
    // call-scoped lifetime — without this, `sm`'s destructor at
    // the end of the if-block frees the storage and leaves
    // `mapping`'s values dangling, which `substitute` below
    // dereferences. ASan reports the use-after-free directly;
    // the non-deterministic SEGVs in CB-212's Phase 3 wiring
    // (rare ~15% failure rate, dependent on allocator reuse)
    // trace back here.
    std::vector<NodePtr> mapping_storage;
    // #1846 — [temp.arg]/9: the specialisation is selected for the
    // COMPLETED argument list, the one the materialising path hands
    // `select_specialization` (its canonical `synth` id is built from
    // `build_mapping`'s default-filled bindings). A head written short
    // (`dt<HasX>` against `template<class T, class = void>` with a
    // `dt<T, void_t<typename T::x>>` partial) matched no spec here —
    // arity differs — and the member was read from the PRIMARY, a
    // second answer disagreeing with the instance. Complete the TOP
    // level only, with the matcher's own filler; the written
    // arguments stay as they are.
    std::vector<const Node*> spec_requested = requested_args;
    NodePtr completed_head;
    bool value_waits = false;   // a filled `N = f(A<char>::v)`, not a value yet
    if (!st.specializations_of(primary).empty()
        && head.children.size() >= 2 && head.children[1]
        && head.children[1]->kind == NodeKind::TemplateArgList) {
        Node probe;
        probe.kind = NodeKind::TemplateId;
        probe.children.push_back(deep_copy(*head.children[0]));
        auto list_copy = std::make_unique<Node>();
        list_copy->kind = NodeKind::TemplateArgList;
        for (const Node* a : requested_args) {
            list_copy->children.push_back(a ? deep_copy(*a) : nullptr);
        }
        probe.children.push_back(std::move(list_copy));
        completed_head = complete_defaulted_template_args(probe, st.target_info());
        if (completed_head && completed_head->children.size() >= 2
            && completed_head->children[1]
            && completed_head->children[1]->children.size()
                   > requested_args.size()) {
            // A filled default is read as the TYPE it names, like the
            // instance's own binding: `A = typename T::alloc` filled for
            // `S1` is `int`, not `S1::alloc` (which no `tr<T, int>`
            // pattern matches). Reduced by the one inferred-type walker;
            // a default it cannot reduce fully leaves the selection
            // UNPROVEN, and the member is then not read at all (null —
            // every caller keeps the spelling as written) rather than
            // read from a primary the instance might not use.
            auto& full = completed_head->children[1]->children;
            for (std::size_t k = requested_args.size(); k < full.size();
                 ++k) {
                if (!full[k]) return nullptr;
                reduce_inferred_alias_ids(full[k], st);
                if (!full[k]) return nullptr;
                if (!tree_is_fully_reduced(*full[k], &st)) {
                    request_measured_classes(*full[k], st);
                    if (!binds_non_type_parameter(primary->template_decl_node, k)
                        || has_dependent(*full[k])) return nullptr;
                    value_waits = true;
                }
                spec_requested.push_back(full[k].get());
            }
        }
    }
    if (!st.specializations_of(primary).empty()) {
        const long waited_for = class_requests_waited_for();
        SpecMatch sm = select_specialization(st, *primary, spec_requested);
        // #2172 — no specialisation matched only because a non-type
        // argument is not a value yet (SpecMatch::undecided): the
        // primary is NOT proven (`cond_t<sm<T>::value, long, X>` with
        // `sm` an `integral_constant`-style trait reads `long` for
        // every T). The member is still read from the primary — keys,
        // lowering and deduction keep the answer they always had —
        // but the walk is marked, so a reader that must not take a
        // guess for a verdict (`try_reduce_alias_template_id_decided`,
        // the overload ranker) sees it.
        if (sm.undecided)
            for (std::size_t i = 0; i < spec_requested.size(); ++i) {
                if (!spec_requested[i]) continue;
                request_measured_classes(*spec_requested[i], st);
                // `If<A<int>::value, B, C>::type`: the value of a base of `A<int>` has the instance.
                if (!binds_non_type_parameter(primary->template_decl_node, i)) continue;
                request_qualifying_classes(*spec_requested[i], st);
                if (names_member_of_base_to_be_made(*spec_requested[i], st)) note_class_request_waited_for();
            }
        if (sm.undecided && value_waits) return nullptr;
        // So does the size of a class in a constraint, which is known once the class is made.
        if (sm.undecided || (sm.constraint_undecided && (sm.ambiguous || class_requests_waited_for() != waited_for)))
            ++g_undecided_alias_picks;
        // Several match while the constraints of one wait for a class: none is chosen yet.
        if (sm.ambiguous && sm.constraint_undecided) return nullptr;
        // `Tr<I>::type` where the body of a new instance declares `I`: the name has its
        // meaning once the instance is resolved, and may then match one of them.
        // The callee in `prom<int, __is_integral(int)>` gets none.
        const std::function<void(Node&)> drop_callees = [&](Node& n) {
            if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
                && n.children[0]->kind == NodeKind::NameRef) n.children.erase(n.children.begin());
            for (auto& c : n.children)
                if (c) drop_callees(*c);
        };
        if (std::any_of(spec_requested.begin(), spec_requested.end(), [&](const Node* arg) {
                if (!arg || args_are_concrete_at(*arg, /*unresolved_is_concrete=*/false)) return false;
                const NodePtr operands = deep_copy(*arg);
                drop_callees(*operands);
                return !args_are_concrete_at(*operands, /*unresolved_is_concrete=*/false);
            })) return nullptr;
        // A type argument that is a `decltype` with no answer yet (a call of a
        // function whose return type is still to be deduced) matches no
        // specialisation, and proves nothing about the primary: the member
        // is read once the argument has a type.
        if (!sm.spec) {
            for (std::size_t i = 0; i < spec_requested.size(); ++i) {
                const Node* arg = spec_requested[i];
                if (!arg || binds_non_type_parameter(primary->template_decl_node, i)
                    || !holds_decltype(*arg, /*through_aliases=*/true)) {
                    continue;
                }
                NodePtr type = deep_copy(*arg);
                reduce_inferred_alias_ids(type, st);
                if (type && !has_dependent(*type) && holds_decltype(*type, false)) return nullptr;
            }
        }
        if (sm.spec && sm.spec->ast_node
            && sm.spec->ast_node->kind == NodeKind::ClassDecl) {
            body_decl = sm.spec;
            mapping = std::move(sm.spec_mapping);
            pack_mapping = std::move(sm.spec_pack_mapping);
            mapping_storage = std::move(sm.mapping_storage);
        }
    }
    // Read a primary's arguments with the same defaults/pack binding
    // as materialization. An empty pack is a binding too: omitting it
    // leaves declval<Args>()... in an alias such as invoke_result::type.
    NodePtr primary_head;
    DefaultFillScratch primary_scratch{nullptr};
    if (body_decl == primary && primary->template_decl_node) {
        primary_head = deep_copy(head);
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        for (const Node* argument : spec_requested)
            args->children.push_back(argument ? deep_copy(*argument) : nullptr);
        if (primary_head->children.size() < 2)
            primary_head->children.push_back(std::move(args));
        else primary_head->children[1] = std::move(args);
        primary_scratch.root = primary_head.get();
        if (!build_mapping(*primary->template_decl_node, *primary_head,
                           mapping, pack_mapping, st)) return nullptr;
    }
    // w11-r2 — the member's initialiser is a BODY: its non-type
    // parameters carry their declared types (`stamp_nttp_arguments`).
    {
        const Node* td = body_decl ? body_decl->template_decl_node : nullptr;
        if (!td && primary) td = primary->template_decl_node;
        if (td && td->kind == NodeKind::TemplateDecl && !td->children.empty()) {
            stamp_nttp_arguments({td->children[0].get()}, mapping,
                                 mapping_storage, st.target_info(), &pack_mapping);
        }
    }
    // #3138 — down the nested classes, keeping the enclosing
    // specialisation's mapping (a nested class has no parameters of its
    // own). A name that is not exactly one defined class there, or one
    // the TU specialises explicitly for any specialisation of this
    // owner's template (`template <> struct O<long>::I`, which that
    // instance splices in place of the primary's —
    // `nested_class_member_specialized`), is not read.
    for (std::size_t step = 0; step < nested_path.size(); ++step) {
        const std::string_view nm = nested_path[step];
        if (step < nested_args.size() && nested_args[step]
            && nested_class_member_specialized(
                   st, step == 0 ? primary : nullptr, nm)) {
            // #3263 — an explicit specialisation of a member TEMPLATE
            // (`template<> template<> struct O<int>::K<char>`) is not
            // decided by the owner's arguments alone: not read.
            return nullptr;
        }
        if (nested_class_member_specialized(st, step == 0 ? primary : nullptr,
                                            nm)) {
            // Wave d13 residue — `O<long>::I::type` beside `template <>
            // struct O<long>::I { using type = int; };`: the instance's
            // `I` IS that specialisation (the splice in
            // `apply_member_specializations`), a class with no
            // parameters, so its member is read from its own body with
            // no mapping when the head provably names it.
            // A head none of them names (`O<int>::I::type`) reads the
            // primary's member class, as without them.
            const Node* spec_class = nullptr;
            const bool decided = step == 0 && primary
                && explicit_member_class_spec_for(st, *primary, head,
                                                  requested_args, nm,
                                                  spec_class);
            if (!decided) return nullptr;
            // #3142 — the head selected a PARTIAL specialisation
            // (`P<int*>` from `P<T*>`): an explicit specialisation of
            // the member class of some other specialisation
            // (`template <> struct P<int>::I`) replaces only THAT
            // specialisation's member ([temp.expl.spec]/16), so when
            // none provably names this head, the member class is the
            // partial specialisation's own, read below with its
            // mapping. One that does name it is still not read here.
            if (spec_class && body_decl != primary) return nullptr;
            if (spec_class) {
                // The specialisation has no class scope of its own, so
                // its members are found by name in its body: a nested
                // class by its ClassDecl (`O<long>::I::J::deep`), and the
                // member read must name nothing that body declares — a
                // name of it would not be re-homed (no scope to judge it
                // by), and the bare spelling would be another type.
                std::unordered_set<std::string_view> declared;
                auto body_of = [](const Node& cls) -> const Node* {
                    for (const auto& c : cls.children) {
                        if (c && c->kind == NodeKind::ClassBody) return c.get();
                    }
                    return nullptr;
                };
                std::function<void(const Node&)> collect =
                    [&](const Node& cls) {
                    const Node* b = body_of(cls);
                    if (!b) return;
                    for (const auto& m : b->children) {
                        const Node* d = m.get();
                        if (d && d->kind == NodeKind::DeclModifierList
                            && !d->children.empty()) {
                            d = d->children.back().get();
                        }
                        if (!d) continue;
                        for (const auto& c : d->children) {
                            if (c && c->kind == NodeKind::NameRef
                                && !c->text.empty()) {
                                declared.insert(c->text);
                            }
                        }
                        if (d->kind == NodeKind::ClassDecl) collect(*d);
                    }
                };
                const Node* cls = spec_class;
                collect(*cls);
                for (std::size_t j = 1; j < nested_path.size(); ++j) {
                    if (nested_class_member_specialized(st, nullptr,
                                                        nested_path[j])) {
                        return nullptr;
                    }
                    const Node* b = body_of(*cls);
                    if (!b) return nullptr;
                    const Node* next = nullptr;
                    for (const auto& m : b->children) {
                        const Node* d = m.get();
                        if (d && d->kind == NodeKind::ClassDecl
                            && !d->children.empty() && d->children[0]
                            && d->children[0]->kind == NodeKind::NameRef
                            && d->children[0]->text == nested_path[j]
                            && body_of(*d)) {
                            if (next) return nullptr;
                            next = d;
                        }
                    }
                    if (!next) return nullptr;
                    cls = next;
                }
                Declaration spec_view;
                spec_view.name = nested_path.back();
                spec_view.kind = DeclKind::Type;
                spec_view.ast_node = cls;
                NodePtr r = reduce_member_in_class_body(
                    qname, leaf, &spec_view, /*plain_body=*/true,
                    SubstitutionMap{}, SubstitutionPackMap{}, st);
                bool names_own = false;
                std::function<void(const Node&)> scan = [&](const Node& x) {
                    if (x.kind == NodeKind::NameRef && declared.count(x.text))
                        names_own = true;
                    for (const auto& c : x.children) {
                        if (c) scan(*c);
                    }
                };
                if (r) scan(*r);
                std::string spelled;
                if (r && !names_own && tree_is_fully_reduced(*r, &st)
                    && spell_with_st(*r, spelled, st) && !spelled.empty()) {
                    return r;
                }
                return nullptr;
            }
        }
        const Scope* cs = class_scope_of(*body_decl);
        const auto* hit = cs ? cs->find_direct(nm) : nullptr;
        const Declaration* nested = nullptr;
        if (hit) {
            for (const Declaration* d : *hit) {
                if (!d || !d->ast_node
                    || d->ast_node->kind != NodeKind::ClassDecl) {
                    continue;
                }
                bool has_body = false;
                for (const auto& c : d->ast_node->children) {
                    if (c && c->kind == NodeKind::ClassBody) has_body = true;
                }
                if (!has_body) continue;
                if (nested) return nullptr;
                nested = d;
            }
        }
        if (!nested) return nullptr;
        body_decl = nested;
        // #3263 — a member TEMPLATE step: the class is the member
        // template's specialisation for the step's arguments
        // ([temp.mem.class]), so its own parameters join the enclosing
        // specialisation's mapping (a member template's parameter
        // names cannot shadow the enclosing ones, [temp.local]/6).
        // Decided only for a definition with no partial specialisation
        // (which one the arguments select is not read here), complete
        // and concrete arguments, and no pack.
        const Node* step_tid =
            step < nested_args.size() ? nested_args[step] : nullptr;
        if (step_tid) {
            const Node* td = nested->template_decl_node;
            if (!td || td->kind != NodeKind::TemplateDecl
                || td->children.empty() || !td->children[0]
                || td->children[0]->kind != NodeKind::TemplateParamList
                || !args_are_concrete(*step_tid)) {
                return nullptr;
            }
            // #3262 — the arguments left to defaults, and which partial
            // specialisation all of them take, as the class in front has it.
            NodePtr through = std::make_unique<Node>();
            through->kind = NodeKind::TemplateId;
            through->children.push_back(std::make_unique<Node>());
            through->children[0]->kind = NodeKind::QualifiedName;
            for (const auto& c : qname.children) {
                if (c.get() == step_tid) break;
                through->children[0]->children.push_back(deep_copy(*c));
            }
            through->children[0]->children.push_back(
                deep_copy(*step_tid->children[0]));
            through->children.push_back(deep_copy(*step_tid->children[1]));
            if (NodePtr full = head_with_class_defaults(
                    *through, *nested, *td, st, /*any_default=*/true)) {
                through = std::move(full);
            }
            if (!st.specializations_of(nested).empty()) {
                const auto& own = td->children[0]->children;
                if (own.size() != through->children[1]->children.size()
                    || (!own.empty() && own.back() && own.back()->is_pack)) {
                    return nullptr;
                }
                std::vector<const Node*> asked;
                for (const auto& a : through->children[1]->children) {
                    asked.push_back(a.get());
                }
                SpecMatch sm = select_specialization(
                    st, *nested, asked,
                    enclosing_instance_of_head(*through, *nested, st));
                if (sm.undecided || sm.constraint_undecided || sm.ambiguous
                    || sm.needs_enclosing) {
                    return nullptr;
                }
                if (sm.spec) {
                    if (!sm.spec->ast_node
                        || sm.spec->ast_node->kind != NodeKind::ClassDecl) {
                        return nullptr;
                    }
                    body_decl = sm.spec;
                    for (const auto& [name, arg] : sm.spec_mapping) {
                        mapping[name] = arg;
                    }
                    for (auto& [name, args] : sm.spec_pack_mapping) {
                        pack_mapping[name] = std::move(args);
                    }
                    for (NodePtr& n : sm.mapping_storage) {
                        mapping_storage.push_back(std::move(n));
                    }
                    mapping_storage.push_back(std::move(through));
                    continue;
                }
            }
            step_tid = through.get();
            mapping_storage.push_back(std::move(through));
            const Node& params = *td->children[0];
            const Node& args = *step_tid->children[1];
            if (params.children.size() != args.children.size()) {
                return nullptr;
            }
            for (const auto& p : params.children) {
                if (!p || p->is_pack) return nullptr;
            }
            for (const auto& a : args.children) {
                if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
            }
            if (!build_mapping(*td, *step_tid, mapping, pack_mapping, st)) {
                return nullptr;
            }
            stamp_nttp_arguments({td->children[0].get()}, mapping,
                                 mapping_storage, st.target_info(),
                                 &pack_mapping);
        }
    }
    return reduce_member_in_class_body(qname, leaf, body_decl,
                                       /*plain_body=*/false, mapping,
                                       pack_mapping, st);
}

bool build_mapping(const Node& template_decl, const Node& template_id,
                    SubstitutionMap& out, SubstitutionPackMap& out_packs,
                    SymbolTable& st) {
    if (template_decl.children.size() < 2) return false;
    if (template_id.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node& args = *template_id.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;

    // Locate the (at most one) pack template-param. Pack position
    // may be anywhere (head, middle, tail). Multiple packs in the
    // same list are ill-formed.
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        if (params.children[i]->is_pack) {
            if (pack_idx != SIZE_MAX) return false;
            pack_idx = i;
        }
    }
    const std::size_t head_count =
        (pack_idx == SIZE_MAX) ? params.children.size() : pack_idx;
    const std::size_t tail_count =
        (pack_idx == SIZE_MAX) ? 0
                                 : (params.children.size() - pack_idx - 1);
    if (pack_idx == SIZE_MAX) {
        // Short arg-lists are accepted when the missing tail params
        // all carry defaults (`vector<int>` against `template<class
        // T, class A = allocator<T>>`). The default expressions get
        // substituted with the head bindings built below and stored
        // back into the same TemplateArgList so downstream passes
        // see the full arg list.
        if (args.children.size() > params.children.size()) return false;
    } else {
        // A trailing pack can be empty after completing the defaulted
        // prefix. A non-trailing pack still requires its fixed tail.
        if (tail_count && args.children.size() < head_count + tail_count) return false;
    }

    // Which child of a parameter is its name and which its default is
    // ONE rule, `ast_helpers::template_param_name_node` /
    // `template_param_default` — including the UNNAMED shape
    // `template<class A, class = void>`, whose second parameter is
    // [BuiltinType(void)]: the default alone, no NameRef. The name is
    // null for an unnamed parameter — the substitution path skips it
    // (nothing to bind in the SubstitutionMap, the default just gets
    // carried through into the canonical TemplateArgList).
    using ast_helpers::template_param_default;
    using ast_helpers::template_param_name_node;

    // Head positions.
    const std::size_t bound_head = std::min(head_count, args.children.size());
    // #1496 — decided here, answered at the very end: the default
    // fill below still runs (its in-place append to the use site is
    // what every later scan of this TemplateId relies on, CB-120), but
    // no caller gets a mapping that binds the current, still-dependent
    // specialisation under its bare name.
    bool binds_dependent_injected_name = false;
    for (std::size_t i = 0; i < bound_head; ++i) {
        if (is_dependent_injected_class_name_arg(*params.children[i],
                                                 args.children[i].get())) {
            binds_dependent_injected_name = true;
        }
        const Node* name_node = template_param_name_node(*params.children[i]);
        if (!name_node) {
            // CB-183 — Unnamed primary param
            // (`template<class> class function;`). Bind the arg
            // under a synthetic per-position key so spell_canonical
            // and synth_template_id can recover it when iterating
            // the primary's params. Without this the canonical name
            // collapses to `function<>` and every spec of a
            // body-less primary instantiates as the same empty
            // class.
            std::string syn = "__cpplet_unnamed_t_";
            syn += std::to_string(i);
            out[st.intern(syn)] = args.children[i].get();
            continue;
        }
        if (name_node->kind != NodeKind::NameRef) return false;
        // #2605 r3 — [temp.arg.nontype]/1, [expr.const]/10: a floating
        // argument is never a converted constant expression of an
        // INTEGRAL type. No mapping, so no instance: the template-id
        // stays without a target (loud), never `N` = the truncated value
        // (`ai<2.5 * 2>` silently 5). The ranker refuses the same
        // candidate (overload.cpp `rank_template_candidate`), so another
        // overload can take the argument.
        if (args.children[i] && semantics::nttp_parameter_int_kind(*params.children[i])
            && (args.children[i]->kind == NodeKind::FloatLit
                || semantics::fold_floating_constant(*args.children[i], st.target_info())))
            return false;
        out[name_node->text] = args.children[i].get();
    }
    // Fill missing fixed-prefix arguments, including before an empty
    // trailing pack, through the shared default-argument core (#2166).
    // The default may reference earlier params (`allocator<T>` after T
    // bound), so each fill runs through `substitute` with the mapping
    // built so far. Substituted nodes are appended to the template-id's
    // TemplateArgList so subsequent passes (lower, canonicalize) see
    // the full arg list. The TemplateId is the source AST node, so we
    // intentionally const_cast to mutate the children vector.
    //
    // Idempotency: subsequent `instantiate_all` passes can re-queue
    // the SAME template_id node (root scan walks the now-filled
    // outer args and re-discovers nested TIDs). On a re-visit the
    // mutation block must NOT add the SAME defaults again — that
    // would chain-fill nested TIDs' nested defaults, drifting the
    // canonical away from the registered instance name and turning
    // `c.empty()` on a `W<int>` member into "non-class type" at
    // lowering. We mark the TemplateId via `is_destructor_name`
    // (currently unused on TemplateId nodes) after the first fill;
    // re-entries detect the marker and skip the mutation. CB-120.
    if (tail_count == 0 && bound_head < head_count
        && !is_default_filled(template_id)) {
        Node& mut_args =
            const_cast<Node&>(*template_id.children[1]);
        for (std::size_t i = bound_head; i < head_count; ++i) {
            const Node* name_node = template_param_name_node(*params.children[i]);
            const Node* defv = template_param_default(*params.children[i]);
            if (!defv) return false;
            // #1375 — the shared core (semantics/default_args.h): the
            // default is substituted with the bindings built so far
            // ([temp.param]/15) and the result is OWNED by the caller.
            // Here the home is the use-site TemplateArgList below; on
            // the fold path (fold_variable_templates.cpp) it is the
            // caller's `owned_defaults`. A failed substitution is a
            // failed mapping on this path.
            // #3262 — `class V = T` of a member template of `Out<T>` is the
            // argument of the class the template-id names it through: the
            // appended `T` would mean nothing at the use.
            NodePtr in_class;
            const Declaration* member =
                st.primary_for_template_decl(&template_decl);
            const bool in_a_class = member && member->owning_scope
                && member->owning_scope->kind == ScopeKind::Class;
            if (in_a_class) {
                in_class = tree_in_enclosing_class(
                    *defv, *template_id.children[0], *member, template_decl, st);
                // `Out<T>::M<char>` in a template: each instance fills it.
                if (in_class && has_dependent(*in_class)) return false;
            }
            NodePtr filled =
                fill_default_arg(in_class ? *in_class : *defv, out, &out_packs,
                                 template_id, st.target_info());
            if (!filled) return false;
            // `bool = (sizeof(T) > 1)` as the `true` a written one is by now:
            // the path `Out<int>::M<char, …>` is looked up with values.
            if (in_a_class
                && params.children[i]->kind == NodeKind::TemplateNonTypeParam) {
                if (NodePtr value = semantics::fold_template_arg(
                        *filled, st.target_info())) {
                    filled = std::move(value);
                }
            }
            // Reduce any `typename TID::member` shapes the default
            // spelling carried in. Sibling-referencing defaults like
            // `Compare = less<typename Container::value_type>` only
            // get Container rewritten by `substitute`; the qualified-
            // name `typename vector<int>::value_type` then has to be
            // resolved against vector<int>'s class body so the
            // canonical name lookup against the registered `less<int>`
            // matches. CB-74.
            reduce_typename_member_aliases(*filled, st);
            if (NodePtr again = try_reduce_qname_member(*filled, st)) {
                filled = std::move(again);
            }
            // `U = Fst<const T>` is the type the alias template names: the
            // class is keyed `S<int, const int>`, and a lookup through an alias
            // of `S<T>` finds it by the arguments written here.
            if (filled->kind == NodeKind::TemplateId) {
                const long undecided = g_undecided_alias_picks;
                NodePtr named = try_reduce_alias_template_id(*filled, st);
                if (named && g_undecided_alias_picks == undecided) filled = std::move(named);
            }
            complete_default_arguments(*filled, st);
            // Mark the appended subtree's TemplateIds as
            // "already-default-filled" so a subsequent
            // `instantiate_all` root scan that re-discovers them
            // through the outer use-site args skips its own
            // build_mapping mutation. Without this skip, W<int>'s
            // recorded args drift from `[int, vector<int>]` to
            // `[int, vector<int, allocator<int>>]` between
            // instantiate passes, breaking the canonical match
            // against the registered `W<int, vector<int>>`
            // instance. CB-120.
            mark_default_filled(*filled);
            // Record the appended arg's ROOT node directly so the
            // strip-defaults canonicaliser (lower_type, CB-167) can
            // recognise it even when the default isn't a TemplateId
            // (mark_default_filled only marks TIDs). The set's existing
            // consumers (the build_mapping skip-guard at lines 479/524)
            // only ever query the PARENT TemplateId, so adding leaf arg
            // nodes here is inert for them.
            default_filled_tids().insert(NodeKey{filled.get()});
            // CB-201 (a) — also set the Node-level flag so the mark
            // survives the deep_copy that substitute() performs when
            // it splices an outer-use-site TID into a substituted body.
            // The pointer-set above keys on Node address and is
            // intentionally NOT propagated through deep_copy (CB-120 —
            // the TID-level skip marker must stay per-Node so each
            // substituted body's TID still goes through build_mapping
            // to fill its OWN defaults). The flag carries the
            // per-arg "this came from a default" signal alongside.
            filled->is_default_filled_arg = true;
            mut_args.children.push_back(std::move(filled));
            mut_args.live_ticket_.edited();   // #3296
            // Unnamed param — nothing to bind in the
            // SubstitutionMap, but the synthesised arg still
            // contributes to the canonical TemplateArgList.
            if (name_node && name_node->kind == NodeKind::NameRef) {
                out[name_node->text] =
                    mut_args.children.back().get();
            }
        }
        default_filled_tids().insert(NodeKey{&template_id});
    } else if (tail_count == 0 && bound_head < head_count
               && is_default_filled(template_id)) {
        // Re-visit: defaults were already filled and live in args.
        // Bind the trailing mapping slots from the already-present
        // args so spell_canonical / substitute(body) still get a
        // complete mapping.
        const Node& mut_args = *template_id.children[1];
        for (std::size_t i = bound_head;
             i < head_count
                 && i < mut_args.children.size(); ++i) {
            const Node* name_node = template_param_name_node(*params.children[i]);
            if (name_node && name_node->kind == NodeKind::NameRef
                && mut_args.children[i]) {
                out[name_node->text] = mut_args.children[i].get();
            }
        }
    }
    // Tail positions: last `tail_count` params bind to last
    // `tail_count` args.
    if (tail_count > 0) {
        const std::size_t tail_arg_base =
            args.children.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            const Node* name_node =
                template_param_name_node(*params.children[pack_idx + 1 + k]);
            if (!name_node) continue;
            if (name_node->kind != NodeKind::NameRef) return false;
            if (is_dependent_injected_class_name_arg(
                    *params.children[pack_idx + 1 + k],
                    args.children[tail_arg_base + k].get())) {
                binds_dependent_injected_name = true;
            }
            out[name_node->text] = args.children[tail_arg_base + k].get();
        }
    }
    // Pack absorbs the middle.
    if (pack_idx != SIZE_MAX) {
        const Node* name_node = template_param_name_node(*params.children[pack_idx]);
        if (!name_node || name_node->kind != NodeKind::NameRef) return false;
        auto& pack_list = out_packs[name_node->text];
        const std::size_t pack_end =
            args.children.size() - tail_count;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            if (is_dependent_injected_class_name_arg(
                    *params.children[pack_idx], args.children[i].get())) {
                binds_dependent_injected_name = true;
            }
            pack_list.push_back(args.children[i].get());
        }
    }
    return !binds_dependent_injected_name;
}

// One pending request: which TemplateDecl to expand, which TemplateId
// triggered it (used to compute the canonical name + mapping), and
// the depth at which the request was queued (top-level = 1).
//
// `owned_template_id` holds storage for synthesised TemplateId nodes
// produced by slice-7 deduction; for explicit `f<args>` calls it
// stays null and `template_id` points into the source AST.
struct Request {
    const Node* template_decl;
    const Node* template_id;
    NodePtr owned_template_id;
    int depth;
    // CB-214 step 3: when this TemplateId was reached through a
    // `QualifiedName(OuterTID, InnerTID)` chain (`Outer<int,
    // Lam>::Inner<false>`), record the outer TID's use site so
    // the queue loop can find the materialised
    // `Outer<int, Lam>` instance and pass it as
    // `outer_class_inst` to `materialize_one`. Without this, the
    // nested class template `Inner<false>` substitutes only its
    // own params (`Const → false`) and leaves the outer params
    // (`V`, `F`) dependent, producing `(Param p (Reference ?))`
    // on the substituted ctor and breaking iteration through
    // any view that wraps `iterator_impl<bool>`.
    const Node* outer_use_site = nullptr;
    // #1175 — the value of the queue loop's `created` counter the
    // last time this request was pushed to the back waiting for its
    // `outer_use_site` instance; -1 = never waited. The wait is
    // granted again only while the loop is making PROGRESS (some
    // other request materialised something since), so a chain
    // `A<int>::B<char>::C<long>` can wait as many rounds as it has
    // levels, while an outer that never materialises costs one
    // fruitless pass and then runs unchanged. A fixed budget cannot
    // do both: one round is too few for depth 3 (round 2's review,
    // F4) and any constant is arbitrary.
    int outer_waited_at = -1;
    // #2141 — the same progress-gated wait, for a request whose key
    // would spell a block-scope alias of a `decltype` that cannot be
    // answered YET (`local_decltype_alias_state` below).
    int alias_waited_at = -1;
    // #3002 — the same progress-gated wait, for a request whose
    // specialisation pick rests on an undecided constraint
    // (`g_spec_pick_wait_out` below).
    int spec_waited_at = -1;
    int argument_waited_at = -1;   // the same for the type of an argument (`ArgumentWait`)
    // The instance whose body the request was found in; null for one of the root.
    Instance* found_in = nullptr;
};

using TemplatesByName = std::unordered_map<std::string_view, const Node*>;

// The class template `S` that the path `Q<char>::S` names, when the bare name finds
// that of another class in `templates`, or in `local` first; null otherwise.
const Node* member_template_of(const Node& path, const TemplatesByName& templates,
                               const TemplatesByName* local, SymbolTable& st) {
    if (path.kind != NodeKind::QualifiedName || path.children.size() < 2 || !path.children.back()
        || path.children.back()->kind != NodeKind::NameRef) return nullptr;
    const std::string_view name = path.children.back()->text;
    const Node* by_name = nullptr;
    if (const auto it = templates.find(name); it != templates.end()) by_name = it->second;
    if (local)
        if (const auto it = local->find(name); it != local->end()) by_name = it->second;
    if (!by_name) return nullptr;
    const Declaration* const named = type_of_instance(path, st);
    const Node* const own = named && !named->is_specialization ? named->template_decl_node : nullptr;
    // The copy in an instance of `Q` has the place of its pattern.
    return own && (own->start_loc.line != by_name->start_loc.line
                   || own->start_loc.column != by_name->start_loc.column) ? own : nullptr;
}

// The same for `S<int>` at `i` of the path `Q<char>::S<int>::t`.
const Node* member_template_at(const Node& path, std::size_t i, const TemplatesByName& templates,
                               const TemplatesByName* local, SymbolTable& st) {
    const Node* const id = path.children[i].get();
    if (path.kind != NodeKind::QualifiedName || i == 0 || !id || id->kind != NodeKind::TemplateId
        || id->children.size() < 2 || !id->children[0] || !id->children[1]
        || id->children[0]->kind != NodeKind::NameRef) return nullptr;
    Node head;
    head.kind = NodeKind::QualifiedName;
    for (std::size_t k = 0; k < i; ++k) {
        if (!path.children[k]) return nullptr;
        head.children.push_back(deep_copy(*path.children[k]));
    }
    head.children.push_back(deep_copy(*id->children[0]));
    return member_template_of(head, templates, local, st);
}

// Gives that `S<int>` the default arguments of its template `own`, which may name
// the parameters of the class before it.
void fill_defaults_in_path(const Node& path, std::size_t i, const Node& own, SymbolTable& st) {
    const Node& part = *path.children[i];
    if (is_default_filled(part)) return;
    auto id = std::make_unique<Node>();
    id->kind = NodeKind::TemplateId;
    auto head = std::make_unique<Node>();
    head->kind = NodeKind::QualifiedName;
    for (std::size_t k = 0; k < i; ++k) head->children.push_back(deep_copy(*path.children[k]));
    head->children.push_back(deep_copy(*part.children[0]));
    id->children.push_back(std::move(head));
    id->children.push_back(deep_copy(*part.children[1]));
    DefaultFillScratch scratch{id.get()};
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    if (!build_mapping(own, *id, mapping, packs, st)) return;
    Node& args = const_cast<Node&>(*part.children[1]);
    auto& filled = id->children[1]->children;
    for (std::size_t k = args.children.size(); k < filled.size(); ++k) {
        args.children.push_back(std::move(filled[k]));
        args.live_ticket_.edited();
    }
    default_filled_tids().insert(NodeKey{&part});
}

// #845 — make instance-registry keys independent of default-fill
// TIMING. `build_mapping` fills a use-site TemplateId's own missing
// defaults exactly once (CB-120), but a NESTED user-written TID inside
// the outer's argument list (`V<V<int>>` with `V`'s trailing `U =
// A<T>`) used to be filled only when the scan later processed the
// inner's OWN request — AFTER the outer's canonical key had been
// spelled from the still-unfilled shape. Every later respelling of the
// outer type (substituted bodies, member-receiver lookups, CB-214's
// outer_use_site probe) then produced a longer spelling, missed the
// registry, and materialised a TWIN instance of the same class — the
// `vector<vector<T>>::operator=` Placeholder cluster.
//
// Pre-filling the nested TIDs depth-first right before the outer's
// build_mapping makes the FIRST spelling and every later one agree by
// construction. The CB-120 marker guards keep this idempotent, and
// default-DERIVED subtrees (mark_default_filled'd by the fill itself)
// are skipped by build_mapping exactly as before, so this cannot
// chain-fill — it only moves the fill each nested TID would receive
// anyway ahead of the outer's key spelling.
//
// Resolution: by the `templates` name map (the same map
// scan_for_requests resolves against), CROSS-CHECKED against the TID
// head's `resolved_decl` when the resolver pinned one — a nested
// template shadowed by an instance-local template must not be filled
// against the identically-named global primary.
void prefill_nested_arg_defaults(
    const Node& n,
    const std::unordered_map<std::string_view, const Node*>& templates,
    SymbolTable& st, bool in_path = false) {
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* c = n.children[i].get();
        if (!c) continue;
        const Node* const own = member_template_at(n, i, templates, nullptr, st);
        prefill_nested_arg_defaults(*c, templates, st, own != nullptr);
        if (own) fill_defaults_in_path(n, i, *own, st);
    }
    if (n.kind != NodeKind::TemplateId || in_path) return;
    if (n.children.empty() || !n.children[0]) return;
    const Node* head = n.children[0].get();
    if (head->kind == NodeKind::QualifiedName && !head->children.empty()) {
        head = head->children.back().get();
    }
    if (!head || head->kind != NodeKind::NameRef) return;
    if (const Node* own = member_template_of(*n.children[0], templates, nullptr, st)) {
        SubstitutionMap mapping;
        SubstitutionPackMap packs;
        build_mapping(*own, n, mapping, packs, st);
        return;
    }
    auto it = templates.find(head->text);
    if (it == templates.end() || !it->second) return;
    if (head->resolved_decl && head->resolved_decl->ast_node) {
        const Node* pinned = head->resolved_decl->ast_node;
        if (pinned != it->second
            && pinned != template_wrapped_decl(*it->second)) {
            return;
        }
    }
    const Node* wrapped = template_wrapped_decl(*it->second);
    if (wrapped && (wrapped->kind == NodeKind::FuncDef
                    || wrapped->kind == NodeKind::FuncDecl)) return;
    SubstitutionMap fill_only;
    SubstitutionPackMap fill_only_packs;
    // Result deliberately ignored: a mismatching window returns false
    // without mutating; a matching one appends the TID's own defaults
    // under the CB-120 guards — the only effect we want here.
    build_mapping(*it->second, n, fill_only, fill_only_packs, st);
}

// #742: the FUNCTION template a resolved use site is pinned to — the
// TemplateId itself or its head name carries the picker's
// `resolved_decl`. Null for class templates, unpinned sites, and pins
// that already point at an instance (an instance Declaration is not
// `is_template`).
const Node* pinned_function_template(const Node& tid) {
    const Declaration* d = tid.resolved_decl;
    if (!d && !tid.children.empty() && tid.children[0]) {
        const Node& head = *tid.children[0];
        if (head.kind == NodeKind::NameRef) {
            d = head.resolved_decl;
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty() && head.children.back()) {
            d = head.children.back()->resolved_decl;
        }
    }
    if (!d) return nullptr;
    // The picker pins a per-use-site specialisation stub whose
    // `specialization_of` chain leads back to the arm's own
    // Declaration; walk it to the template.
    for (int hop = 0; d && hop < 8; ++hop) {
        if (d->is_template && d->template_decl_node) break;
        if (!d->specialization_of) break;
        d = d->specialization_of;
    }
    if (!d) return nullptr;
    if (d->is_template && d->template_decl_node) {
        const Node* w = template_wrapped_decl(*d->template_decl_node);
        if (w && (w->kind == NodeKind::FuncDef
                  || w->kind == NodeKind::FuncDecl)) {
            return d->template_decl_node;
        }
        return nullptr;
    }
    if (!d->ast_node || (d->ast_node->kind != NodeKind::FuncDef
                         && d->ast_node->kind != NodeKind::FuncDecl)) {
        return nullptr;
    }
    auto it = g_fn_overloads.find(template_decl_name(*d->ast_node));
    if (it == g_fn_overloads.end()) return nullptr;
    for (const Node* td : it->second) {
        if (template_wrapped_decl(*td) == d->ast_node) return td;
    }
    return nullptr;
}

// #1786 — [basic.def]/1: a function template's body-less forward
// declaration and its definition declare ONE template, not two
// overloads. `g_fn_overloads` lists both as arms, and the request
// scanner below — which runs before the picker has pinned anything —
// takes the first arm whose signature survives the explicit arguments:
// the forward declaration, collected first. An explicit instantiation
// `template int tw<int>(int);` behind `template <class T> T tw(T);`
// therefore filed `tw<int>` from the DECLARATION — a body-less
// instance the later call found under its key ("function 'tw<int>'
// has no body"). The answer is the definition, by the same collapse
// overload resolution applies to the same two declarations
// (`drop_forward_redeclarations`, the forward folds onto its
// definition) plus the return-type half of the signature that collapse
// does not compare ([temp.over.link]/4 — `function_template_definition_of`):
// `chosen` when it is not a body-less function template or no
// definition of it exists.
const Node* function_template_definition(const Node* chosen,
                                         const SymbolTable& st) {
    if (!chosen) return chosen;
    const Node* w = template_wrapped_decl(*chosen);
    if (!w || w->kind != NodeKind::FuncDecl) return chosen;
    const Declaration* cd = st.primary_for_template_decl(chosen);
    if (!cd || !cd->is_template) return chosen;
    auto it = g_fn_overloads.find(template_decl_name(*w));
    if (it == g_fn_overloads.end()) return chosen;
    for (const Node* arm : it->second) {
        if (!arm || arm == chosen) continue;
        const Node* aw = template_wrapped_decl(*arm);
        if (!aw || aw->kind != NodeKind::FuncDef) continue;
        const Declaration* ad = st.primary_for_template_decl(arm);
        if (!ad || ad->owning_scope != cd->owning_scope) continue;
        if (function_template_definition_of(cd, ad)) return arm;
    }
    return chosen;
}

// #3327 — a specialisation is filed under the declaration of its primary
// it was written after (`template <class T> int h(T); template <> int
// h<int>(int) { … } template <class T> int h(T) { … }`), and the request
// carries the definition. Both declare one template ([basic.def]/1), so
// its specialisations are those of any of its declarations
// ([temp.expl.spec]/7 asks only that one precede the first use). Returns
// the earlier declaration of `definition` that has some; null when none
// provably declares the same template.
const Declaration* specialized_declaration_of(const SymbolTable& st,
                                              const Declaration& definition) {
    if (!definition.owning_scope || !definition.is_template) return nullptr;
    const auto* bucket = definition.owning_scope->find_direct(definition.name);
    if (!bucket) return nullptr;
    for (const Declaration* d : *bucket) {
        if (d && d != &definition && d->is_template
            && d->tu_local_index == definition.tu_local_index
            && !st.specializations_of(d).empty()
            && function_template_definition_of(d, &definition)) {
            return d;
        }
    }
    return nullptr;
}

// #1176 — the CLASS-template declaration a qualified TemplateId head
// is PINNED to, when that pin names a class template owned by a CLASS
// scope. `templates` is keyed by the BARE name, so two class templates
// of the same name nested in DIFFERENT classes (`Outer::Box` and
// `Other::Box`) collide there and the scanner instantiated whichever
// was collected first: `Other::Box<int*>` was filed under the FIRST
// owner's key (`Outer::Box<int*, eq<void>>`), so its member template's
// receiver lookup missed and every member reference lowered to a
// Placeholder. #357's `pick_namespaced_template` cannot see this — it
// follows a NAMESPACE qualifier and both owners sit in the global
// namespace. The resolver already wrote the answer on the head
// (`QualifiedName -> Box@23:5`); follow it.
//
// Deliberately narrow, so an unambiguous TU keys byte-identically:
// only a pin whose OWNER is a class scope (a namespace-scope clash
// stays #357's), never an explicit specialization (those must keep
// going through the primary), and only when the wrapped ClassDecl
// carries the same bare name. In such a TU the bare-name index holds
// the pinned template already, so following the pin changes nothing.
// #2758 — the head may be a BARE name as well: `It<false>` written
// inside `struct TV { template<bool C> struct It; … }` (a member's
// return type, and the type `auto` deduces from that member) is pinned
// to `TV::It`, while the bare-name index answered the namespace-scope
// `::It` collected first: `TV::It<false>` was materialised from `::It`'s
// body and filed under its key `It<false>`, so `v.begin().get()` ran
// `::It<false>::get` and every reader asking `TV::It<false>` missed.
const Node* pinned_class_template(const Node& tid, std::string_view nm) {
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName
        && head.kind != NodeKind::NameRef) {
        return nullptr;
    }
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d || d->is_specialization) return nullptr;
    if (!d->is_template || !d->template_decl_node) return nullptr;
    const Scope* own = d->owning_scope;
    if (!own || own->kind != ScopeKind::Class) return nullptr;
    const Node* w = template_wrapped_decl(*d->template_decl_node);
    if (!w || w->kind != NodeKind::ClassDecl) return nullptr;
    if (template_decl_name(*w) != nm) return nullptr;
    return d->template_decl_node;
}

// The member template `nm` of the class template before it in `B<int>::nm<..>`,
// when that is not `own`, the one the class around the use declares.
const Node* template_of_other_class(const Node& tid, std::string_view nm,
                                    const Node& own) {
    const Node& head = *tid.children[0];
    if (head.kind != NodeKind::QualifiedName || head.children.size() != 2
        || !head.children[0] || head.children[0]->kind != NodeKind::TemplateId
        || head.children[0]->children.empty() || !head.children[0]->children[0]) {
        return nullptr;
    }
    const Declaration* cls = head.children[0]->children[0]->resolved_decl;
    if (!cls || cls->kind != DeclKind::Type || !cls->is_template) return nullptr;
    const Scope* body = class_scope_of(*cls);
    const auto* found = body ? body->find_direct(nm) : nullptr;
    const Declaration* member =
        found && found->size() == 1 ? found->front() : nullptr;
    if (!member || member->is_specialization || !member->template_decl_node) {
        return nullptr;
    }
    const Node& decl = *member->template_decl_node;
    const Node* w = template_wrapped_decl(decl);
    if (!w || w->kind != NodeKind::ClassDecl
        || (decl.start_loc.line == own.start_loc.line
            && decl.start_loc.column == own.start_loc.column)) {
        return nullptr;
    }
    return &decl;
}

// #1347 — the TU-LOCAL class template a TemplateId head is pinned to.
// `templates` is keyed by the BARE name across the WHOLE `--program`
// merge, so two TUs that each write `namespace { template <class T>
// struct Tok { … }; }` collide there and every request resolved to
// whichever TU was collected first. Before the head carried its
// `$tuN::` marker that collapse was invisible (one key, one instance,
// the first TU's body silently serving both — the #1136 shape one
// level up); now TU 2's use site asks for `$tu2::Tok<int>` while the
// scanner still hands `materialize_one` TU 1's declaration, which
// files `$tu1::Tok<int>` and leaves the asked-for key empty. The
// resolver already wrote the answer on the head — it is the same pin
// the `$tu2::` in the argument came from — so follow it.
//
// Deliberately narrow, exactly like #1176's class-scope sibling: only
// a pin that is TU-local (`tu_local_index != 0`, #798's stamp, which
// is set only under a multi-TU `--program`), only a NAMESPACE-scope
// class template, never an explicit specialization, and only when the
// wrapped ClassDecl carries the same bare name. A single-TU run stamps
// nothing, so its keys are byte-identical.
const Node* pinned_tu_local_template(const Node& tid, std::string_view nm) {
    if (tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    if (!d || d->is_specialization) return nullptr;
    if (!d->is_template || !d->template_decl_node) return nullptr;
    if (d->tu_local_index == 0) return nullptr;
    const Scope* own = d->owning_scope;
    if (!own || own->kind != ScopeKind::Namespace) return nullptr;
    const Node* w = template_wrapped_decl(*d->template_decl_node);
    if (!w || w->kind != NodeKind::ClassDecl) return nullptr;
    if (template_decl_name(*w) != nm) return nullptr;
    return d->template_decl_node;
}

// #1493 part 3 — the NAMESPACE-scope class template a TemplateId head
// is pinned to, when the bare-name pick (`templates`, or #357's
// `pick_namespaced_template`) named a template of the same leaf name
// declared in a DIFFERENT namespace. #357's index only lists templates
// WITH a body, so a body-less primary completed by partial
// specializations (`namespace __t { template <class T> struct storage;
// template <class T> struct storage<T*> { … }; }` next to the same pair
// in `__v` — std/tuple's and std/variant's `storage<Head, Tail...>`)
// never made the name "ambiguous", and every `__v::storage<int*>` was
// materialised from whichever namespace was collected FIRST, although
// the resolver had already pinned the head to `__v`'s primary. The pin
// is the declaration's identity; follow it. The same bare-name pick
// also handed a namespace-scope class template's request to a
// same-named CLASS-MEMBER function template collected first
// (`vector::assign` shadowing <tuple>'s `__tuple_detail::assign<>`).
//
// Gated on a real mismatch of the OWNING scope, so a TU whose pick
// already names the pinned template — every unambiguous TU, and a
// forward declaration with its body-bearing redeclaration in the same
// namespace (CB-48 / CB-119: `templates` prefers the one with the body)
// — keys byte-identically. Within the pinned namespace the same
// preference applies: a body-bearing redeclaration beats the pinned
// forward, exactly as `collect_templates` chooses.
const Node* pinned_namespace_template(const Node& tid, std::string_view nm,
                                       const Node* chosen,
                                       const SymbolTable& st) {
    if (!chosen || tid.children.empty() || !tid.children[0]) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    // Inside a user-written (partial) specialization's body the head
    // names the injected-class-name — the SPEC's own Declaration
    // (`template <class H, class... T> struct A<H, T...> { … A<T...> … }`);
    // the template it instantiates is the spec's primary.
    if (d && d->specialization_of) d = d->specialization_of;
    if (!d || d->is_specialization) return nullptr;
    if (!d->is_template || !d->template_decl_node) return nullptr;
    if (d->template_decl_node == chosen) return nullptr;
    const Scope* own = d->owning_scope;
    // The global namespace is a distinct owner too: a pinned ::R must
    // not instantiate the first collected N::R with the same leaf name.
    if (!own || (own->kind != ScopeKind::Namespace
                 && own->kind != ScopeKind::Global)) return nullptr;
    const Node* w = template_wrapped_decl(*d->template_decl_node);
    if (!w || w->kind != NodeKind::ClassDecl) return nullptr;
    if (template_decl_name(*w) != nm) return nullptr;
    const Declaration* cur = st.primary_for_template_decl(chosen);
    if (!cur || cur->owning_scope == own) return nullptr;
    if (!class_template_has_body(*w)) {
        if (const auto* siblings = own->find_direct(d->name)) {
            for (const Declaration* sib : *siblings) {
                if (!sib || sib == d || sib->is_specialization) continue;
                if (!sib->is_template || !sib->template_decl_node) continue;
                const Node* sw = template_wrapped_decl(*sib->template_decl_node);
                if (sw && sw->kind == NodeKind::ClassDecl
                    && class_template_has_body(*sw)) {
                    return sib->template_decl_node;
                }
            }
        }
    }
    return d->template_decl_node;
}

// #992 — a FUNCTION template's explicit template-argument list is a
// PREFIX, not the whole list: [temp.arg.explicit]/3 leaves every
// parameter the list does not reach to deduction from the call's
// arguments, and a trailing parameter PACK the list does not fill is
// EXTENDED by that deduction. `scan_for_requests` pre-materialises an
// explicit TemplateId by handing it straight to `build_mapping`, which
// treats the list as complete: a pack with no explicit argument binds
// to the EMPTY pack (see the "Pack absorbs the middle" loop), so
// `ha<double>(v)` against
//
//   template<class T, class... Ts> bool ha(const V<Ts...>& v);
//
// files a SECOND instance keyed `ha<double>` beside the live
// `ha<double, int, double>` the call's own deduction later files. The
// key LOOKS concrete — no dependent name in it — so the #854
// partially-concrete-key gate cannot see it, while the body it lowers
// substituted `Ts...` with nothing: every use of the pack (`V<Ts...>`,
// `tget<T, Types...>::cat`) collapses to an unexpanded/empty shape and
// lowers to a Placeholder. The instance is dead — the call sites lower
// to the live name — so it is pure over-instantiation, but the ladder
// counts its Placeholders as real debt (33 sites on cps_interp.cpp,
// #992's cluster).
//
// The non-pack shape needs no rule: `build_mapping` already REFUSES a
// short argument list whose missing trailing params carry no default
// (`return false` on `!defv`), so `g<int>(2.5)` against
// `template<class T, class U> T g(U)` never files `g<int>` — only the
// deduced `g<int, double>`.
//
// So the rule is exactly: a function template whose parameter pack is
// DEDUCIBLE — i.e. it appears in the function's own parameter types,
// which is what makes the call able to extend it — must not be
// pre-materialised from an explicit argument list. Deduction at the
// call site files the complete key. A pack that is NOT deducible
// (named only in the return type or the body, or in no signature
// position at all) cannot be extended by any call, so the explicit
// list IS complete there and the request stays: that is what keeps
// `template<class T, class... Ts> int n() { return sizeof...(Ts); }`
// called `n<int>()` working.
// [temp.deduct.type]/5 — the pack is DEDUCIBLE from a parameter type
// only where it sits in a deduced context. Round 2 of #992 (review
// run/local/992-review.md): a textual "the name occurs somewhere under
// the ParamList" also matched the nested-name-specifier of a qualified
// type (`typename W<Ts...>::type` — non-deduced, /5.1), a `decltype`
// operand (/5.2) and a pack named only in a DEFAULT ARGUMENT (not a
// parameter type at all), and the refusal then left a valid program
// with no complete instance — `sizeof...(Ts)` survived unsubstituted.
// So: walk the parameter's TYPE only; a QualifiedName contributes
// nothing (its prefix is non-deduced and its last component is a
// member name, never a pack); a `decltype` contributes nothing; an
// EXPRESSION contributes nothing unless it is the bare name of the
// pack (a non-type pack as a template argument or an array bound);
// everything else — pointer / reference / cv wrappers, template
// arguments, pack expansions, function types, member pointers —
// recurses.
bool pack_in_deduced_context(const Node& n, std::string_view name) {
    switch (n.kind) {
        case NodeKind::NameRef:
            return n.text == name;
        case NodeKind::QualifiedName:
        case NodeKind::DecltypeExpr:
            return false;
        case NodeKind::PackExpansion:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
        case NodeKind::FunctionType:
        case NodeKind::ParamList:
        case NodeKind::ParamDecl:
        case NodeKind::TemplateId:
        case NodeKind::TemplateArgList:
            for (const auto& c : n.children) {
                if (c && pack_in_deduced_context(*c, name)) return true;
            }
            return false;
        default:
            // An expression (`sizeof...(Ts)`, `Ns + 1`, a call, a cast)
            // is a non-deduced context (/5.3).
            return false;
    }
}

// True when `template_id`'s explicit argument list leaves
// `template_decl`'s FUNCTION-template parameter pack for the call to
// deduce: the pack is named in the function's own ParamList (so a call
// argument can bind it) AND the explicit list stops before it, giving
// it ZERO arguments. `build_mapping` would silently bind it to the
// EMPTY pack; deduction at the call site binds it for real.
//
// An explicit list that DOES reach the pack (`invoke_v<int, int, int>`
// against `template<class R, class... Args> R invoke_v(VBase<R,
// Args...>*, Args...)`) is left alone: the programmer spelled the pack,
// the key `build_mapping` builds is the one deduction would build, and
// the scan is the only thing that files it — refusing there loses the
// instance outright (tests/unit/tree_interp/cb142_variadic_call_via_param).
// [temp.arg.explicit]/3 does let deduction EXTEND a partially-given
// pack; that shape still files a partial key beside the deduced one and
// is named as residue in the #992 report.
bool fn_template_pack_left_to_deduction(const Node& template_decl,
                                         const Node& template_id) {
    if (template_decl.kind != NodeKind::TemplateDecl
        || template_decl.children.size() < 2) {
        return false;
    }
    if (template_id.children.size() < 2 || !template_id.children[1]) {
        return false;
    }
    const Node* wrapped = template_wrapped_decl(template_decl);
    if (!wrapped) return false;
    if (wrapped->kind != NodeKind::FuncDef
        && wrapped->kind != NodeKind::FuncDecl) {
        return false;
    }
    const Node& params = *template_decl.children[0];
    const Node& args = *template_id.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;
    // The (at most one) pack template-parameter, its index and name.
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        if (params.children[i] && params.children[i]->is_pack) {
            if (pack_idx != SIZE_MAX) return false;  // ill-formed
            pack_idx = i;
        }
    }
    if (pack_idx == SIZE_MAX) return false;
    const Node& pack = *params.children[pack_idx];
    std::string_view pack_name;
    if (pack.kind == NodeKind::TemplateTypeParam) {
        if (!pack.children.empty() && pack.children[0]
            && pack.children[0]->kind == NodeKind::NameRef) {
            pack_name = pack.children[0]->text;
        }
    } else if ((pack.kind == NodeKind::TemplateNonTypeParam
                || pack.kind == NodeKind::TemplateTemplateParam)
               && pack.children.size() >= 2 && pack.children[1]) {
        pack_name = pack.children[1]->text;
    }
    if (pack_name.empty()) return false;
    // Same arithmetic as `build_mapping`: the pack absorbs
    // args[head_count .. size - tail_count). Empty means the explicit
    // list never reached it.
    const std::size_t head_count = pack_idx;
    const std::size_t tail_count = params.children.size() - pack_idx - 1;
    if (args.children.size() < head_count + tail_count) return false;
    if (args.children.size() - tail_count > head_count) {
        return false;   // the explicit list DOES give the pack arguments
    }
    // Deducible iff the pack sits in a DEDUCED context of one of the
    // function's own parameter TYPES — the only place a call argument
    // can bind it. A ParamDecl is (type, [name], [default]): the
    // default argument is not a deduction source.
    for (const auto& c : wrapped->children) {
        if (!c || c->kind != NodeKind::ParamList) continue;
        for (const auto& pd : c->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl
                || pd->children.empty() || !pd->children[0]) {
                continue;
            }
            if (pack_in_deduced_context(*pd->children[0], pack_name)) {
                return true;
            }
        }
    }
    return false;
}

// #2141 — the `decltype` operands of a (substituted) alias-template
// body; see the alias-template arm of `scan_for_requests`.
bool subtree_has_decltype(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    for (const auto& c : n.children) {
        if (c && subtree_has_decltype(*c)) return true;
    }
    return false;
}
// #2141 — does `n` name a (non-template) type ALIAS — block, class or
// namespace scope — anywhere in it? Arm A of `scan_for_requests` (the
// decltype operands of an alias-template body) keys every request it
// finds by the arguments' spelling, and an alias NAME is exactly where
// that spelling can stay literal: `using Base = conditional_t<Const,
// const V, V>;` in a member class template's PATTERN carried by a class
// instance (std/ranges' view iterators) reads as concrete to
// `has_dependent` (the NameRef `Base` is not itself marked), so
// `iterator_t<Base>` filed `declval<Base&>` / `__begin_fn::operator()
// <Base&>` decoys — and a valid `static_assert` over the decoy's
// parameter failed. Reached in a CONCRETE instance instead, the same
// arm files the right keys, but early enough to change which route
// files the CPO's `operator()` first (std/ranges transform_pipe_size
// then left `begin` untyped under STRICT — an ordering the prefix never
// reached). So the arm expands only arguments that name no alias — the
// arguments a substitution wrote (`bp<double, double>`): one-sided, a
// skipped expansion requests exactly what the prefix requested. The
// head of a template-id is not a type alias name (an alias TEMPLATE is
// R1's: `local_decltype_alias_state`).
bool names_type_alias(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        const Declaration* d = n.resolved_decl;
        const Node* ad = d && !d->template_decl_node ? d->ast_node : nullptr;
        if (ad && (ad->kind == NodeKind::UsingAliasDecl
                   || ad->kind == NodeKind::TypedefDecl)) {
            return true;
        }
    }
    if (n.kind == NodeKind::TemplateId) {
        return n.children.size() >= 2 && n.children[1]
               && names_type_alias(*n.children[1]);
    }
    for (const auto& c : n.children) {
        if (c && names_type_alias(*c)) return true;
    }
    return false;
}

// A NON-TYPE template argument the alias substitution made concrete
// that is a compiler-intrinsic call (`nth<__variant_fun_index(T, Ts...),
// Ts...>::type` with T and Ts bound) is folded to its literal here, the
// value its slot holds, so the member reduction below can pick the
// specialisation by it (`try_reduce_alias_template_id_impl`), and the
// request scan below can key the class instance it names. Left a call,
// the pick saw no value and the alias did not reduce wherever no
// earlier pass had folded the call — in a constraint or a trait probe
// (`is_assignable_v<alias<T>&, T>`) it read as "no such type". A call
// with no answer yet stays a call.
void fold_intrinsic_template_args(Node& n, SymbolTable& st) {
    for (auto& c : n.children) {
        if (!c) continue;
        if (n.kind == NodeKind::TemplateArgList && c->kind == NodeKind::CallExpr
            && !c->children.empty() && c->children[0]
            && c->children[0]->kind == NodeKind::NameRef
            && c->children[0]->text.substr(0, 2) == "__") {
            NodePtr folded = semantics::try_fold_intrinsic_call(*c, st);
            if (folded && (folded->kind == NodeKind::IntegerLit
                           || folded->kind == NodeKind::BoolLit)) {
                c = std::move(folded);
                continue;
            }
        }
        fold_intrinsic_template_args(*c, st);
    }
}

// True when `type` names a member of a class template specialisation
// (`typename nth<I - 1, Tail...>::type`) or an alias template
// (`rc_t<Tail...>`) — a type the specialisation pick cannot read off
// the member's declaration alone.
bool type_names_specialisation_member(const Node& type) {
    if (type.kind == NodeKind::QualifiedName && !type.children.empty()
        && type.children[0]
        && type.children[0]->kind == NodeKind::TemplateId) {
        return true;
    }
    if (type.kind == NodeKind::TemplateId
        && template_id_names_alias_template(type)) {
        return true;
    }
    for (const auto& c : type.children) {
        if (c && type_names_specialisation_member(*c)) return true;
    }
    return false;
}

// `struct D : B<…>` — a direct base written as a template-id.
bool has_template_id_base(const Node& cls) {
    for (const auto& c : cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpecList) {
            if (has_template_id_base(*c)) return true;
            continue;
        }
        if (c->kind != NodeKind::BaseSpec) continue;
        for (const auto& t : c->children) {
            if (t && (t->kind == NodeKind::TemplateId
                      || (t->kind == NodeKind::QualifiedName && !t->children.empty()
                          && t->children.back()
                          && t->children.back()->kind == NodeKind::TemplateId))) {
                return true;
            }
        }
    }
    return false;
}

// True when the class template the template-id `qualifier` names —
// its primary or any of its specialisations — declares member `member`
// as a type that is itself a member of another specialisation: the
// chained trait `nth<I, Ts...>::type = typename nth<I - 1, …>::type`.
// A member written as a plain type (`remove_cv<const T>::type = T`) is
// not. One written as a specialisation itself, `using type = Y<T>;`, is one too:
// `using U = result_t<double>; U u;` is where `Y<double>` is named. #780 — and a class that declares no such member but derives from
// a class template specialisation INHERITS it (`template<class F, class...
// A> struct invoke_result : result<…> {};`): only the instance's own base
// supplies the member, so the class is needed complete too.
bool member_type_is_chained(const Node& qualifier, const Node& member,
                            const SymbolTable& st) {
    if (member.kind != NodeKind::NameRef || qualifier.children.empty()
        || !qualifier.children[0]) {
        return false;
    }
    const Node* head = qualifier.children[0].get();
    const Declaration* primary = head->resolved_decl;
    if (!primary && head->kind == NodeKind::QualifiedName
        && !head->children.empty() && head->children.back()) {
        primary = head->children.back()->resolved_decl;
    }
    if (!primary) return false;
    auto declares_chained = [&](const Node* decl) {
        if (decl && decl->kind == NodeKind::TemplateDecl) {
            decl = template_wrapped_decl(*decl);
        }
        if (!decl || decl->kind != NodeKind::ClassDecl) return false;
        bool declares = false;
        for (const auto& body : decl->children) {
            if (!body || body->kind != NodeKind::ClassBody) continue;
            for (const auto& m : body->children) {
                if (!m) continue;
                const Node* name = nullptr;
                const Node* type = nullptr;
                if (m->kind == NodeKind::UsingAliasDecl
                    && m->children.size() >= 2) {
                    name = m->children[0].get();
                    type = m->children[1].get();
                } else if (m->kind == NodeKind::TypedefDecl
                           && m->children.size() >= 2) {
                    name = m->children.back().get();
                    type = m->children[0].get();
                }
                if (name && type && name->kind == NodeKind::NameRef
                    && name->text == member.text) {
                    declares = true;
                    const Node* const named = ast_helpers::peel_cv(type);
                    if (type_names_specialisation_member(*type) || named->kind == NodeKind::TemplateId
                        || (named->kind == NodeKind::QualifiedName && !named->children.empty()
                            && named->children.back() && named->children.back()->kind == NodeKind::TemplateId))
                        return true;
                }
            }
        }
        return !declares && has_template_id_base(*decl);
    };
    if (declares_chained(primary->ast_node)) return true;
    for (const Declaration* spec : st.specializations_of(primary)) {
        if (spec && declares_chained(spec->ast_node)) return true;
    }
    return false;
}

// True when every NON-TYPE argument of the class template-id `tid` is
// a value — a literal — so the request names the specialisation the
// pick chooses. An argument still spelled as an expression
// (`cond<en<long>::value, …>`, a C++03 `enum { value }` trait whose value
// the evaluation above does not trust) would key a decoy instance whose
// pick reads the primary for every argument (#2172 round 2).
bool nttp_args_are_values(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Node* head = tid.children[0].get();
    if (head->kind == NodeKind::QualifiedName && !head->children.empty())
        head = head->children.back().get();
    const Declaration* d = head ? head->resolved_decl : nullptr;
    const Node* tdecl = d ? d->template_decl_node : nullptr;
    if (!tdecl || tdecl->kind != NodeKind::TemplateDecl
        || tdecl->children.empty() || !tdecl->children[0]
        || tdecl->children[0]->kind != NodeKind::TemplateParamList) {
        return false;
    }
    const auto& params = tdecl->children[0]->children;
    const auto& args = tid.children[1]->children;
    std::size_t pi = 0;
    for (const auto& a : args) {
        if (!a) return false;
        if (pi >= params.size() || !params[pi]) return false;
        const Node& prm = *params[pi];
        if (prm.kind == NodeKind::TemplateNonTypeParam
            && a->kind != NodeKind::IntegerLit
            && a->kind != NodeKind::BoolLit
            && a->kind != NodeKind::CharLit) {
            return false;
        }
        if (!prm.is_pack) ++pi;
    }
    return true;
}

// Does the alias body `typename K<sz<T>::value>::t` compute a value in the
// arguments of its class, rather than pass its own parameters on
// (`typename cond<B, T, F>::type`)?
bool qualifier_computes_a_value(const Node& body) {
    const Node* tid = body.kind == NodeKind::QualifiedName && !body.children.empty()
        ? body.children[0].get() : nullptr;
    if (!tid || tid->kind != NodeKind::TemplateId || tid->children.size() < 2
        || !tid->children[1] || nttp_args_are_values(*tid)) return false;
    const Declaration* primary = class_template_primary(*tid->children[0]);
    const Node* decl = primary ? primary->template_decl_node : nullptr;
    if (!decl || decl->children.empty() || !decl->children[0]) return false;
    const auto& params = decl->children[0]->children;
    const auto& args = tid->children[1]->children;
    for (std::size_t i = 0; i < args.size() && i < params.size(); ++i)
        if (args[i] && params[i] && params[i]->kind == NodeKind::TemplateNonTypeParam
            && args[i]->kind != NodeKind::NameRef && args[i]->kind != NodeKind::PackExpansion)
            return true;
    return false;
}

// The class template-ids whose member class is named in `n`: `O<long>` of
// `O<long>::In::value`.
void collect_member_class_owners(const Node& n, std::vector<const Node*>& out) {
    if (n.kind == NodeKind::QualifiedName && n.children.size() >= 3)
        for (std::size_t i = 0; i + 2 < n.children.size(); ++i)
            if (n.children[i] && n.children[i]->kind == NodeKind::TemplateId)
                out.push_back(n.children[i].get());
    for (const auto& c : n.children)
        if (c) collect_member_class_owners(*c, out);
}

void collect_decltype_operands(const Node& n,
                               std::vector<const Node*>& out) {
    if (n.kind == NodeKind::DecltypeExpr) {
        out.push_back(&n);
        return;
    }
    for (const auto& c : n.children) {
        if (c) collect_decltype_operands(*c, out);
    }
}

// #3158 — the TemplateIds a class instance's body names only as the
// pointee of a data member's pointer / reference type, that are
// specialisations of the instance's OWN template, and whose argument
// list strictly GROWS the instance's own (`Node<T*>* q` in `Node<int>`,
// `Wrap<Wrap<T>>* up` in `Wrap<char>`, `G<T, T, Ts...>*` in `G<T,
// Ts...>`), once the instance sits `kPointeeDeferDepth` deep:
// `scan_for_requests` files no request for them. A pointer to a
// specialisation does not require it to be complete, so it is not
// implicitly instantiated ([temp.inst]/2, /11) — and instantiating it
// eagerly never ends when each specialisation names a bigger one
// ("instantiation depth exceeded"; `Wrap<Wrap<T>>* up` grew its keys
// until the run timed out). A chain that shrinks (`TL<T...>*` in
// `TL<H, T...>`) or moves sideways (`L<N + 1>*`) may end on its own and
// is never cut, nor is a growing one whose template has a specialisation
// to end it at; only a growing chain of a specialisation-free template
// already this deep is, so every finite chain a program reached before
// stays eager.
constexpr int kPointeeDeferDepth = 16;
const std::unordered_set<const Node*>* g_deferred_pointee_ids = nullptr;

std::size_t type_node_count(const Node& n) {
    std::size_t k = 1;
    for (const auto& c : n.children) {
        if (c) k += type_node_count(*c);
    }
    return k;
}

bool contains_subterm(const Node& hay, const Node& needle) {
    if (types_equal(hay, needle)) return true;
    for (const auto& c : hay.children) {
        if (c && contains_subterm(*c, needle)) return true;
    }
    return false;
}

// Does the argument list `grown` strictly grow `own`: larger, and every
// argument of `own` a sub-term of some argument of `grown`? Both are
// TemplateArgLists (or null: no).
bool template_args_grow(const Node* grown, const Node* own) {
    if (!grown || !own || grown->kind != NodeKind::TemplateArgList
        || own->kind != NodeKind::TemplateArgList || own->children.empty()) {
        return false;
    }
    std::size_t grown_size = 0;
    std::size_t own_size = 0;
    for (const auto& c : grown->children) {
        if (!c) return false;
        grown_size += type_node_count(*c);
    }
    for (const auto& a : own->children) {
        if (!a) return false;
        own_size += type_node_count(*a);
        bool found = false;
        for (const auto& c : grown->children) {
            if (contains_subterm(*c, *a)) {
                found = true;
                break;
            }
        }
        if (!found) return false;
    }
    return grown_size > own_size;
}

// A growing chain can still END, at an explicit or partial
// specialisation (`template<> struct P<int********> { … };`), so it is
// cut only for a template that has none: then every link is the
// primary, and the primary names a bigger link every time.
bool template_has_no_specialization(const SymbolTable& st,
                                    const Node* template_decl) {
    if (!template_decl) return false;
    const Declaration* primary = st.primary_for_template_decl(template_decl);
    if (!primary || primary->name.empty()) return false;
    return st.specializations_of(primary).empty()
        && st.qualified_specializations_named(primary->name).empty();
}

void collect_deferred_pointee_ids(const Node& tree, std::string_view self,
                                  const Node* own_args,
                                  std::unordered_set<const Node*>& out) {
    if (tree.kind != NodeKind::ClassDecl || self.empty() || !own_args) return;
    const auto collect_growing = [&](const auto& again, const Node& n) -> void {
        if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
            && template_name_of(n) == self
            && template_args_grow(n.children[1].get(), own_args)) {
            out.insert(&n);
            return;
        }
        for (const auto& c : n.children) {
            if (c) again(again, *c);
        }
    };
    for (const auto& body : tree.children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        for (const auto& m : body->children) {
            if (!m) continue;
            if (m->kind == NodeKind::TemplateDecl && m->children.size() >= 2
                && m->children[1]
                && m->children[1]->kind == NodeKind::ClassDecl
                && !m->children[1]->children.empty()
                && m->children[1]->children[0]
                && m->children[1]->children[0]->kind == NodeKind::TemplateId) {
                // #3262 — `template<class U> struct M<U, Out<Q*>>` only
                // compares the argument with a type.
                collect_growing(collect_growing,
                                *m->children[1]->children[0]);
                continue;
            }
            if (m->kind != NodeKind::VarDecl || m->children.empty()
                || !m->children[0]) {
                continue;
            }
            const Node* t = m->children[0].get();
            bool under_pointer = false;
            while (t && (t->kind == NodeKind::PointerType
                         || t->kind == NodeKind::ReferenceType
                         || t->kind == NodeKind::QualifiedType)
                   && !t->children.empty()) {
                if (t->kind != NodeKind::QualifiedType) under_pointer = true;
                t = t->children[0].get();
            }
            if (under_pointer && t && t->kind == NodeKind::TemplateId
                && t->children.size() >= 2
                && template_name_of(*t) == self
                && template_args_grow(t->children[1].get(), own_args)) {
                out.insert(t);
            }
        }
    }
}

bool holds_node(const Node& tree, const Node& n) {
    return &tree == &n || std::any_of(tree.children.begin(), tree.children.end(),
                                      [&](const NodePtr& c) { return c && holds_node(*c, n); });
}

// Is an argument in the list `args` a variable, or an expression of one, whose type is written with a
// template parameter, or whose value depends on such a one: `constexpr int v = sizeof(a) + 1;` in
// `[](auto a)`? The parameters of `lambda`, the closure expression around `args`, are its own matter.
bool names_variable_of_dependent_type(const Node& args, int depth = 0, const Node* lambda = nullptr) {
    return std::any_of(args.children.begin(), args.children.end(), [&](const NodePtr& c) {
        if (!c) return false;
        const Declaration* const d = c->kind == NodeKind::NameRef ? c->resolved_decl : nullptr;
        const Node* const v = d && d->kind == DeclKind::Variable && !d->is_template ? d->ast_node : nullptr;
        if (v && (v->kind == NodeKind::ParamDecl || v->kind == NodeKind::VarDecl) && !v->children.empty()
            && v->children[0] && !(lambda && holds_node(*lambda, *v))) {
            if (has_dependent(*v->children[0])) return true;
            if (v->kind == NodeKind::ParamDecl && type_contains_auto_anchor(*v->children[0])) return true;
            const Scope* const in = d->owning_scope;
            if (v->kind == NodeKind::VarDecl && depth < 16 && in
                && (in->kind == ScopeKind::Block || in->kind == ScopeKind::Function)
                && names_variable_of_dependent_type(*v, depth + 1)) return true;
        }
        return names_variable_of_dependent_type(*c, depth, !lambda && c->kind == NodeKind::LambdaExpr ? c.get() : lambda);
    });
}

// Does an argument in the list `args` name a variable or a parameter of a function, or a type
// `using X = decltype(v);` of one?
bool names_local_variable(const Node& args, int hops = 0) {
    const Declaration* const d = args.kind == NodeKind::NameRef ? args.resolved_decl : nullptr;
    const Scope* const in = d && !d->is_template ? d->owning_scope : nullptr;
    if (in && (in->kind == ScopeKind::Block || in->kind == ScopeKind::Function)) {
        if (d->kind == DeclKind::Variable) return true;
        const Node* const target = hops < 8 && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (target && names_local_variable(*target, hops + 1)) return true;
    }
    return std::any_of(args.children.begin(), args.children.end(),
                       [&](const NodePtr& c) { return c && names_local_variable(*c, hops); });
}

// Set by a scan that met a template-id which waits for the type of a local variable
// (`Instance::scan_waits_for_locals`).
thread_local bool g_scan_waits_for_locals = false;

void scan_for_requests(const Node& n,
                       const std::unordered_map<std::string_view, const Node*>& templates,
                       int depth,
                       std::deque<Request>& queue,
                       SymbolTable& st,
                       const std::unordered_map<std::string_view, const Node*>* alias_templates = nullptr,
                       std::vector<NodePtr>* expanded_storage = nullptr,
                       int alias_depth = 0,
                       const std::unordered_map<std::string_view, const Node*>* local_templates = nullptr,
                       const std::unordered_set<std::string_view>* surrounding_template_names = nullptr) {
    // Bound the alias-template expansion recursion so a self-
    // referential alias body (e.g.
    // `using rebind_t<P, U> = typename pointer_traits<P>::template rebind<U>;`
    // where the result type's body again expands `rebind_t<…>`)
    // doesn't unwind the host stack into operator new during the
    // substitute walk.
    // Bound the alias-template expansion recursion so a self-
    // referential alias body (e.g. pointer_traits<P>::rebind<block>
    // inside a struct whose member's type is the alias result) doesn't
    // unwind the host stack. Each level here invokes substitute →
    // walk → walk → walk through the body's full subtree (each walk
    // frame is large), so the cap is intentionally tight — a handful
    // of legitimate alias chains exist in std (decay_t,
    // common_type_t, allocator_traits) but they all collapse in 3–4
    // levels.
    constexpr int kMaxAliasDepth = 8;
    if (alias_depth > kMaxAliasDepth) return;
    if (g_deferred_pointee_ids && g_deferred_pointee_ids->count(&n)) return;
    if ((n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl || n.kind == NodeKind::CtorDef
         || n.kind == NodeKind::CtorDecl) && member_is_refused(n, st)) return;
    // CB-206 — when a TemplateId reference inside a primary class
    // template body names a template DECLARED INSIDE THAT SAME
    // primary body (e.g. `Iter<1>` in `Wrap<V>`'s alias `iterator
    // = Iter<1>` where `Iter` is `Wrap`'s nested template), skip
    // root-scan queueing — the inner template's body sees the
    // outer template's params (`V`), so substituting it with only
    // the inner mapping (`N→1`) leaves `V` dependent and produces
    // a broken `Wrap::Iter<1>` instance with `(Field val ?)`. The
    // outer template's instantiation pass will later queue the
    // same TemplateId WITH the outer substitution propagated (via
    // the local_templates path on the substituted body) and
    // produce a fully concrete `Wrap<int>::Iter<1>` instead.
    // References to EXTERNAL templates (`integral_constant<size_t,
    // 0>` in `rank<T>`'s base-spec) still queue at root scan
    // because their body is independent of the surrounding
    // template's params.
    const bool is_surrounded =
        surrounding_template_names
        && n.kind == NodeKind::TemplateId
        && n.children.size() >= 2
        && (surrounding_template_names->count(template_name_of(n))
            || (n.children[1] && semantics::holds_an_operand(*n.children[1])));
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
        && !is_surrounded) {
        const std::string_view nm = template_name_of(n);
        // CB-206: prefer a LOCAL (per-outer-instance) template
        // declaration over the global primary when the TemplateId
        // sits inside an instance body. The local template carries
        // the outer instance's substitution already applied (e.g.
        // `Wrap<int>` body's nested `Iter` template has `V→int`
        // already woven into its body), so instantiating from it
        // produces a fully-concrete inner instance. The global
        // primary lookup would substitute only the immediate args
        // and leave outer-template params dependent, yielding
        // `(Field val ?)` etc. in the IR.
        auto it = templates.end();
        if (local_templates) {
            auto lit = local_templates->find(nm);
            // `B<int>::template M<..>` in a class with an `M` of its own.
            const Node* const other = lit != local_templates->end()
                ? template_of_other_class(n, nm, *lit->second) : nullptr;
            if (other) {
                if (args_are_concrete(*n.children[1])) {
                    queue.push_back(Request{other, &n, nullptr, depth,
                                            n.children[0]->children[0].get()});
                }
                for (const auto& c : n.children) {
                    scan_for_requests(*c, templates, depth, queue, st,
                                       alias_templates, expanded_storage,
                                       alias_depth, local_templates);
                }
                return;
            }
            if (lit != local_templates->end()) {
                it = templates.find(nm);   // keep `it != end` semantics
                if (it == templates.end()) {
                    // No global by this name — still use the local
                    // as the request's template_decl below. Borrow
                    // `it`'s slot via a temporary by walking the
                    // existing branch with the local node.
                    queue.push_back(Request{lit->second, &n, nullptr, depth});
                    for (const auto& c : n.children) {
                        scan_for_requests(*c, templates, depth, queue, st,
                                           alias_templates,
                                           expanded_storage,
                                           alias_depth, local_templates);
                    }
                    return;
                }
                // Both global and local exist: shadow with the local
                // for the request's template_decl, but follow the
                // global's existing dependency-check semantics.
                const bool cached_dep = has_dependent(*n.children[1]);
                const bool ok = !cached_dep
                                  || args_are_concrete(*n.children[1]);
                if (ok) {
                    queue.push_back(Request{lit->second, &n, nullptr, depth});
                }
                for (const auto& c : n.children) {
                    scan_for_requests(*c, templates, depth, queue, st,
                                       alias_templates, expanded_storage,
                                       alias_depth, local_templates);
                }
                return;
            }
        }
        it = templates.find(nm);
        // #1496 — `templates` is keyed by the BARE name, and an ALIAS
        // template may share it with the class template it names:
        // std/string's `pmr::basic_string<C, T>` is `std::basic_string<
        // C, T, polymorphic_allocator<C>>`. When the resolver pinned
        // the head to the alias template, this TemplateId is NOT a
        // request for the same-named class: queueing it that way
        // filed `basic_string<char, char_traits<char>, allocator<char>>`
        // for `pmr::string` (the WRONG allocator), and `build_mapping`
        // appended the CLASS's defaults to the alias-template-id IN
        // PLACE, so `pmr::basic_string<char>` read two arguments ever
        // after and no alias reduction could bind it again (std/regex's
        // `pmr::smatch` then keyed a `match_results<basic_string<…>::
        // const_iterator, …>` decoy). The pin decides, exactly as the
        // #1176 / #1347 / #1493 pins below do for class templates: the
        // alias-template arm expands it.
        // The head of `H<int>::ptr<int>` carries no pin while `H<int>` is no
        // instance, and that of the member of the instance afterwards; the
        // class template it names declares the member.
        NodePtr unpinned;
        if (n.children[0]->kind == NodeKind::QualifiedName && template_id_names_alias_template(n)) {
            unpinned = deep_copy(n);
            Node& head = *unpinned->children[0];
            head.resolved_decl = head.children.back()->resolved_decl = nullptr;
        }
        const Node& member_id = unpinned ? *unpinned : n;
        if (member_alias_template_of_class_template(member_id, st)) {
            const bool concrete = args_are_concrete(n);
            if (NodePtr named = concrete ? expand_member_alias_template(member_id, st) : nullptr;
                named && expanded_storage && alias_depth < 32) {
                const Node* expanded = named.get();
                expanded_storage->push_back(std::move(named));
                scan_for_requests(*expanded, templates, depth, queue, st, alias_templates,
                                   expanded_storage, alias_depth + 1, local_templates);
            }
            for (const auto& c : n.children) {
                scan_for_requests(*c, templates, depth, queue, st, alias_templates,
                                   expanded_storage, alias_depth, local_templates);
            }
            return;
        }
        const bool head_pins_alias_template = template_id_names_alias_template(n);
        if (it != templates.end() && !head_pins_alias_template) {
            // Two-track dependency check. The cached `is_dependent`
            // flag fast-paths the common case where the template id
            // sits at template-definition scope (its args carry
            // template-param NameRefs the resolver flagged
            // `is_dependent=true`). When the cached flag claims
            // dependency, fall back to the live `args_are_concrete`
            // check: `substitute` inherits the flag verbatim from
            // the dependent primary source, so a fully-substituted
            // TemplateId would otherwise never enqueue its inner
            // instantiation request. With the live fallback,
            // instances reachable only through nested type-alias
            // chains (e.g. `allocator_traits<…>::size_type` →
            // `__detail::alloc_size_type<allocator<int>>::type`)
            // materialise alongside the outer instance.
            const bool cached_dep = has_dependent(*n.children[1]);
            // `C<t>` in `template <class T> int f(T t)` is one of each instance.
            // `C<decltype(l)>` with `auto l = T(1);`: the names in the body of a new instance are
            // still those of the pattern.
            const bool waits = depth > 1 && names_local_variable(*n.children[1])
                && !args_are_concrete(*n.children[1]);
            if (waits) g_scan_waits_for_locals = true;
            const bool ok = !waits && (!cached_dep || args_are_concrete(*n.children[1]))
                && !(depth == 1 && names_variable_of_dependent_type(*n.children[1]));
            if (ok) {
                // CB-214 step 3: extract outer use site when the
                // TID is qualified by another TID (`Outer<int,
                // Lam>::Inner<false>` parses as
                // `TID(QN(TID, NameRef Inner), <false>)`).
                const Node* outer_use_site = nullptr;
                if (n.children.size() >= 1 && n.children[0]
                    && n.children[0]->kind == NodeKind::QualifiedName
                    && !n.children[0]->children.empty()
                    && n.children[0]->children[0]) {
                    const Declaration* const pin = class_template_primary(*n.children[0]);
                    if (n.children[0]->children[0]->kind == NodeKind::TemplateId) {
                        outer_use_site = n.children[0]->children[0].get();
                    } else if (expanded_storage && (!pin || class_scope_around(pin->owning_scope))) {
                        // `OI::Inner<false>` over `using OI = Outer<int, Lam>;`.
                        NodePtr path = path_behind_alias(*n.children[0], st);
                        if (path && path->children[0]->kind == NodeKind::TemplateId) {
                            outer_use_site = path->children[0].get();
                            expanded_storage->push_back(std::move(path));
                        }
                    }
                }
                // #357: `templates` is keyed by the bare name, so a
                // qualified `B::X<int>` would instantiate whichever
                // same-named template was collected first. When the
                // name really is ambiguous, follow the qualifier.
                const Node* picked = pick_namespaced_template(*n.children[0],
                                                               nm);
                const Node* chosen = picked ? picked : it->second;
                // #1176 — a CLASS-scope owner is invisible to the
                // namespace picker above; the head's own pin decides.
                if (const Node* owned = pinned_class_template(n, nm)) {
                    chosen = owned;
                }
                // `S` of `Q<char>::S<int>`, by the body of `Q` that the
                // arguments select: another class may have an `S` as well.
                if (const Node* own = member_template_of(*n.children[0], templates, nullptr, st))
                    chosen = own;
                // #1347 — the same rule one scope out: a TU-LOCAL
                // (unnamed-namespace) class template is invisible to
                // both the namespace picker and the class-owner pin.
                if (const Node* tu_own = pinned_tu_local_template(n, nm)) {
                    chosen = tu_own;
                }
                // #1493 part 3 — a NAMESPACE-scope twin the #357 index
                // cannot see (a body-less primary): the head's pin decides.
                if (const Node* ns_own =
                        pinned_namespace_template(n, nm, chosen, st)) {
                    chosen = ns_own;
                }
                // #742: `templates` holds ONE declaration per bare
                // name, so for an overloaded FUNCTION template this
                // scanner always instantiated the arm collected
                // first — even after the picker had already pinned
                // the use site to another arm (`pick<30>()` →
                // `pick@4:27`, the `N >= 10` overload). Every arm
                // shares the instance key `pick<30>`, so the wrong
                // body shadowed the right one and the SFINAE verdict
                // was silently undone one phase later. When the use
                // site carries a pin to a DIFFERENT function template
                // of the same name, follow the pin.
                bool pinned_arm = false;
                // `b::f<int>`: the overloads that `b` declares, by one of them. (The path has no
                // declaration while several are possible.)
                if (const Node& path = *n.children[0]; path.kind == NodeKind::QualifiedName) {
                    const auto of_function = [&](const Declaration* d) {
                        const Node* const declared = d && d->is_template ? d->template_decl_node : nullptr;
                        const Node* const f = declared ? template_wrapped_decl(*declared) : nullptr;
                        if (!f || (f->kind != NodeKind::FuncDef && f->kind != NodeKind::FuncDecl)
                            || template_decl_name(*f) != nm) return false;
                        chosen = declared;
                        return true;
                    };
                    const Declaration* const first = path.children.empty() ? nullptr : path.children[0]->resolved_decl;
                    if (!of_function(path.resolved_decl) && first && first->owning_scope) {
                        LookupRequest req;
                        for (const NodePtr& c : path.children) {
                            if (c->kind == NodeKind::NameRef)
                                req.path.push_back(req.path.empty() ? std::string_view(first->name) : c->text);
                        }
                        req.from_scope = first->owning_scope;
                        if (req.path.size() == path.children.size()) {
                            const LookupResult found = lookup(st, req);
                            std::any_of(found.candidates.begin(), found.candidates.end(), of_function);
                        }
                    }
                }
                if (const Node* pinned = pinned_function_template(n)) {
                    if (template_decl_name(
                            *template_wrapped_decl(*pinned)) == nm) {
                        chosen = pinned;
                        pinned_arm = true;
                    }
                }
                // Not pinned yet (the scanner runs before the first
                // resolve pass) and the name has several function-
                // template arms: take the first arm whose signature
                // SURVIVES substitution of the explicit arguments —
                // the same [temp.deduct]/8 probe the picker applies —
                // instead of blindly the first collected. Everything
                // the probe cannot introspect keeps today's order.
                bool arm_undecided = false;   // its signature names a member of a class not made yet
                if (!pinned_arm) {
                    auto oit = g_fn_overloads.find(nm);
                    // The index is by BARE name, so `operator()` holds
                    // every class's call operator: only arms declared
                    // in the same scope as the collected one are its
                    // overloads.
                    const Scope* home = st.scope_for(chosen);
                    const Scope* home_parent = home ? home->parent : nullptr;
                    // #3163 — and whose explicit arguments FIT its
                    // parameters by kind, by the picker's own predicate
                    // (`explicit_template_arg_fit`), so no instance is
                    // filed for an arm the picker rejects (`m<int>` from
                    // `template<int N> int m()`, which then shared the
                    // key `m<int>` with the `template<class T>` arm the
                    // call is pinned to). The scanner does not know the
                    // use site's scope, so a class template's name is
                    // first read as NO type — the template template arm
                    // is its exact fit, and where a type arm could take
                    // the injected-class-name too the call is ambiguous
                    // ([temp.local]/1) — and only when no arm fits that
                    // way, as possibly the injected-class-name.
                    const auto explicit_args_fit = [&](const Node& arm,
                                                       InjectedName inj) {
                        const Node* params = arm.children.empty()
                            ? nullptr : arm.children[0].get();
                        if (!params
                            || params->kind != NodeKind::TemplateParamList) {
                            return true;
                        }
                        std::size_t pi = 0;
                        for (const auto& a : n.children[1]->children) {
                            if (!a) continue;
                            // No fixed position past an expansion; the
                            // arity is `build_mapping`'s question.
                            if (a->kind == NodeKind::PackExpansion
                                || pi >= params->children.size()) {
                                return true;
                            }
                            const Node* tp = params->children[pi].get();
                            if (tp && explicit_template_arg_fit(
                                          *tp, *a, inj, st.target_info())
                                          == ExplicitArgFit::Misfits) {
                                return false;
                            }
                            if (!tp || !tp->is_pack) ++pi;
                        }
                        return true;
                    };
                    if (oit != g_fn_overloads.end() && oit->second.size() >= 2
                        && args_are_concrete(*n.children[1])) {
                        bool arm_found = false;
                        for (int pass = 0; pass < 2 && !arm_found; ++pass)
                        for (const Node* arm : oit->second) {
                            const Scope* as = st.scope_for(arm);
                            if (!as || !home_parent || as->parent != home_parent) {
                                continue;
                            }
                            if (!explicit_args_fit(*arm, pass == 0
                                                       ? InjectedName::No
                                                       : InjectedName::Maybe)) {
                                continue;
                            }
                            // `std::get<1>(p)`: the types of a `variant` are deduced by the call, so the signature
                            // is not that of `variant<>`. No request is made for such an arm (#992, below).
                            if (fn_template_pack_left_to_deduction(*arm, n)) {
                                chosen = arm;
                                arm_found = true;
                                break;
                            }
                            SubstitutionMap m;
                            SubstitutionPackMap pm;
                            NodePtr probe = deep_copy(n);
                            DefaultFillScratch scratch{probe.get()};
                            if (!build_mapping(*arm, *probe, m, pm, st)) continue;
                            const Scope* sc = st.scope_for(arm);
                            if (!sc) sc = &st.root();
                            const long waited_before = class_requests_waited_for();
                            if (function_template_signature_prunes(*arm, m, pm,
                                                                   st, sc)
                                || used_template_default_prunes(*arm, m, pm,
                                    st, sc, probe->children[1].get())) {
                                continue;
                            }
                            chosen = arm;
                            arm_found = true;
                            arm_undecided = class_requests_waited_for() != waited_before;
                            break;
                        }
                    }
                }
                // #1786 — whichever arm was chosen, a forward
                // declaration is materialised from its definition.
                chosen = function_template_definition(chosen, st);
                // Explicit template-ids are scanned before overload
                // resolution. They must obey the same default-argument
                // SFINAE gate as deduced calls, even for one overload.
                const Node* chosen_body = template_wrapped_decl(*chosen);
                if (chosen_body && (chosen_body->kind == NodeKind::FuncDef
                                    || chosen_body->kind == NodeKind::FuncDecl)) {
                    SubstitutionMap m;
                    SubstitutionPackMap pm;
                    NodePtr probe = deep_copy(n);
                    DefaultFillScratch scratch{probe.get()};
                    if (build_mapping(*chosen, *probe, m, pm, st)) {
                        const Scope* sc = st.scope_for(chosen);
                        if (!sc) sc = &st.root();
                        if (used_template_default_prunes(*chosen, m, pm, st,
                                                         sc, probe->children[1].get())) {
                            return;
                        }
                    }
                }
                // #992 — REFUSE a partial key. A function template
                // whose pack the call deduces is never completely
                // keyed by the explicit list; queueing it here files a
                // dead instance whose body substituted the pack with
                // nothing. The call site's own deduction (the C3
                // picker through `instantiate_on_demand`) files the
                // complete key. So does it for an arm that is not decided yet.
                if (arm_undecided || fn_template_pack_left_to_deduction(*chosen, n)) {
                    if (std::getenv("CPPLET_DBG_CHAIN")) {
                        std::fprintf(stderr,
                                      "[DBG-CHAIN] scan_for_requests reject"
                                      " incomplete-explicit-args %.*s\n",
                                      static_cast<int>(nm.size()), nm.data());
                    }
                } else {
                    queue.push_back(Request{chosen, &n,
                                             nullptr, depth, outer_use_site});
                }
            }
        } else if (alias_templates) {
            // Alias-template expansion. `bool_constant<false>` is
            // `using bool_constant = integral_constant<bool, B>;` —
            // not in `templates` (which only holds class / func
            // templates). Substitute the alias body with the
            // TemplateId's args bound to the alias's params and
            // re-scan the result so the underlying class instance
            // (`integral_constant<bool, false>`) lands in the
            // queue. Restricted to bodies whose top-level shape is a
            // bare class TemplateId — bodies shaped like
            // `typename X<T>::type` (QualifiedName-headed) are
            // skipped to avoid materialising identity-stub member
            // chains that would reintroduce ref/cv types into
            // pair / make_pair / decay paths. For non-class alias
            // chains that terminate at a builtin scalar (e.g.
            // `using ct_t<T,U> = typename ct<T,U>::type;`,
            // `ct_t<int,int>(m)`), the functional-cast branch in
            // `lower_call_expr` chases the alias via `lower_type`
            // instead. CB-29.
            auto ait = alias_templates->find(nm);
            // #1496 — a head pinned to an alias template names THAT
            // alias template, whatever the bare-name index collected.
            const Node* pinned_alias_tdecl = nullptr;
            if (head_pins_alias_template) {
                const Node& h = *n.children[0];
                const Declaration* d = h.resolved_decl;
                if (!d && h.kind == NodeKind::QualifiedName
                    && !h.children.empty() && h.children.back()) {
                    d = h.children.back()->resolved_decl;
                }
                if (d) pinned_alias_tdecl = d->template_decl_node;
            }
            if ((pinned_alias_tdecl || ait != alias_templates->end())
                && !has_dependent(*n.children[1])) {
                const Node& tdecl =
                    pinned_alias_tdecl ? *pinned_alias_tdecl : *ait->second;
                if (tdecl.children.size() >= 2) {
                    const Node* wrapped =
                        template_wrapped_decl(tdecl);
                    // #2141 — the alias's TYPE is what the use site
                    // names, and a `decltype` operand in it is how that
                    // type is computed: `bp<T, U> = decltype(dv<pr<U>>()
                    // .F(dv<T>()))` names `pr<double>` for `bp<double,
                    // double>`, whose members the operand's call needs
                    // complete ([temp.inst]/2–3). A bare-TemplateId body
                    // is scanned whole (CB-29 above); any other body
                    // shape keeps CB-29's skip for its type structure
                    // and scans only its `decltype` operands — the same
                    // request rule every TemplateId in an instance body
                    // gets.
                    const Node* body_node =
                        (wrapped
                         && wrapped->kind == NodeKind::UsingAliasDecl
                         && wrapped->children.size() >= 2)
                            ? wrapped->children[1].get() : nullptr;
                    const bool whole_body =
                        body_node && body_node->kind == NodeKind::TemplateId;
                    // Only for arguments that name no type alias
                    // (`names_type_alias` above).
                    const bool decltype_operands =
                        body_node && !whole_body
                        && subtree_has_decltype(*body_node)
                        && !names_type_alias(*n.children[1]);
                    // A body naming a MEMBER of a class template
                    // specialisation, `typename nth<I, Ts...>::type`,
                    // names that member of the instance, so the class
                    // itself is needed complete ([temp.inst]/2) wherever
                    // the alias is used — a block-scope `using J =
                    // second_t<Ts...>;` in a function template body is
                    // reached by no other request, and the type did not
                    // lower ("sizeof: type unresolved") unless the same
                    // instance was requested elsewhere. Only the
                    // qualifying class template-id is scanned, never the
                    // member chain behind it (CB-29 above), and only when
                    // that member is itself declared as another
                    // specialisation or its member (`member_type_is_chained`):
                    // a member written as a plain type
                    // (`remove_cv_t<const int>`) lowers from the pick
                    // alone, and requesting every class a trait alias
                    // names cost a whole extra resolve round on a
                    // std/string compile.
                    const Node* member_qualifier =
                        (body_node && !whole_body && !decltype_operands
                         && body_node->kind == NodeKind::QualifiedName
                         && body_node->children.size() == 2
                         && body_node->children[0]
                         && body_node->children[0]->kind
                                == NodeKind::TemplateId
                         && !template_id_names_alias_template(
                                *body_node->children[0])
                         && member_type_is_chained(
                                *body_node->children[0],
                                *body_node->children[1], st))
                            ? body_node->children[0].get() : nullptr;
                    // `typename K<sizeof(Hold<T>) == 16>::t`: not requested
                    // either, but its value is computed here, where the
                    // classes it asks about can still be made.
                    const Node* valued_qualifier =
                        (body_node && !whole_body && !decltype_operands && !member_qualifier
                         && qualifier_computes_a_value(*body_node))
                            ? body_node->children[0].get() : nullptr;
                    // `using L = trait_t<int>; L x;` over `trait<T>::type = Box<T>`: the class it
                    // names may be named nowhere else. One among the arguments is requested as such.
                    if (body_node && !whole_body && !decltype_operands && expanded_storage
                        && body_node->kind == NodeKind::QualifiedName && args_are_concrete(*n.children[1])) {
                        NodePtr named = try_reduce_alias_template_id_decided(n, st);
                        const Node* cls = named.get();
                        while (cls && !cls->children.empty()
                               && (cls->kind == NodeKind::QualifiedType || cls->kind == NodeKind::ReferenceType
                                   || cls->kind == NodeKind::PointerType || cls->kind == NodeKind::ArrayType))
                            cls = cls->children[0].get();
                        if (cls && cls->kind == NodeKind::TemplateId && args_are_concrete(*cls)
                            && !contains_subterm(*n.children[1], *cls)) {
                            expanded_storage->push_back(std::move(named));
                            scan_for_requests(*cls, templates, depth, queue, st, alias_templates, expanded_storage,
                                              alias_depth + 1, local_templates, surrounding_template_names);
                        }
                    }
                    if (whole_body || decltype_operands || member_qualifier || valued_qualifier) {
                        const Node& body = member_qualifier ? *member_qualifier
                            : valued_qualifier ? *valued_qualifier : *body_node;
                        SubstitutionMap mapping;
                        SubstitutionPackMap pack_map;
                        // `H::s<char>` with `template <class U, class W = T> using s`: the
                        // `T` of the class that `H` is, no argument to keep in the tree.
                        const NodePtr probe = n.children[0]->kind == NodeKind::QualifiedName ? deep_copy(n) : nullptr;
                        DefaultFillScratch scratch{probe.get()};
                        if (build_mapping(tdecl, probe ? *probe : n, mapping, pack_map, st)) {
                            SubstitutionResult sub =
                                substitute(body, mapping, pack_map, st.target_info());
                            if (sub.ok && sub.tree && expanded_storage) {
                                // #2171 (N1) — the request is keyed by
                                // the VALUES the pick chooses by.
                                if (whole_body || member_qualifier || valued_qualifier) {
                                    fold_intrinsic_template_args(*sub.tree, st);
                                    semantics::evaluate_nttp_args_for_key_in(
                                        *sub.tree, st);
                                }
                                const Node* expanded = sub.tree.get();
                                expanded_storage->push_back(std::move(sub.tree));
                                std::vector<const Node*> roots;
                                if (valued_qualifier) {
                                    // `K<O<T>::In::value>::t`: the value is
                                    // read from the instance of `O<T>`.
                                    if (!nttp_args_are_values(*expanded))
                                        collect_member_class_owners(*expanded, roots);
                                } else if (member_qualifier
                                           && !nttp_args_are_values(*expanded)) {
                                    // keyed by no value: no request
                                } else if (whole_body || member_qualifier) {
                                    roots.push_back(expanded);
                                } else {
                                    collect_decltype_operands(*expanded,
                                                              roots);
                                }
                                for (const Node* r : roots) {
                                    scan_for_requests(*r, templates,
                                                       depth, queue, st,
                                                       alias_templates,
                                                       expanded_storage,
                                                       alias_depth + 1,
                                                       local_templates,
                                                       surrounding_template_names);
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    // CB-206 — when descending into a TemplateDecl with dependent
    // params, build a set of templates DECLARED INSIDE its body
    // and pass that as the surrounding-template name set for the
    // recursion. Inner TemplateId references whose name is in this
    // set are skipped at root-scan queueing (see the
    // `is_surrounded` check above); references to external
    // templates pass through normally so primary-body shapes like
    // `: integral_constant<size_t, 0>` (which names a NAMESPACE-
    // scope template) still queue. Explicit specializations
    // (`template<> struct foo<int> { … }`) have an empty
    // TemplateParamList and don't introduce dependent params, so
    // their body is treated as fully concrete and no
    // surrounding-name shadowing applies.
    auto has_dependent_params = [](const Node& tdecl) {
        if (tdecl.children.empty() || !tdecl.children[0]) return false;
        const Node& params = *tdecl.children[0];
        if (params.kind != NodeKind::TemplateParamList) return false;
        for (const auto& p : params.children) {
            if (!p) continue;
            if (p->kind == NodeKind::TemplateTypeParam
                || p->kind == NodeKind::TemplateNonTypeParam
                || p->kind == NodeKind::TemplateTemplateParam) {
                return true;
            }
        }
        return false;
    };
    std::unordered_set<std::string_view> child_surrounding_storage;
    const std::unordered_set<std::string_view>* child_surrounding =
        surrounding_template_names;
    if (n.kind == NodeKind::TemplateDecl && has_dependent_params(n)) {
        if (surrounding_template_names) {
            child_surrounding_storage = *surrounding_template_names;
        }
        std::unordered_map<std::string_view, const Node*> inner;
        collect_templates(n, inner);
        for (auto& kv : inner) {
            child_surrounding_storage.insert(kv.first);
        }
        child_surrounding = &child_surrounding_storage;
    }
    // CB-214 step 3: QualifiedName(OuterTID, InnerTID) — the nested
    // class template `Inner` reached through `Outer<int, Lam>::
    // Inner<false>`. The standard child walk queues both TIDs
    // without context; we additionally walk the chain in pairs
    // and, on the most recent pair-queue, look up Inner's
    // request and stamp it with `outer_use_site = OuterTID` so
    // the queue loop can find the materialised outer instance
    // and propagate its args into the inner mapping.
    // `struct S<int> : Base<char>` is made after `Base<char>`: a closure in it reads the
    // members of the base when it is made.
    const bool specialization = n.kind == NodeKind::ClassDecl && !n.children.empty()
        && n.children[0] && n.children[0]->kind == NodeKind::TemplateId;
    for (std::size_t k = 0; k < n.children.size(); ++k) {
        const std::size_t i = specialization ? (k + 1) % n.children.size() : k;
        const Node* c = n.children[i].get();
        // `friend It<!C>;` makes no class.
        if (c->kind == NodeKind::TemplateId && i > 0 && n.children[i - 1] && n.children[i - 1]->kind == NodeKind::TokenKw
            && n.children[i - 1]->keyword_id == KeywordId::Friend) continue;
        if (const Node* own = member_template_at(n, i, templates, local_templates, st)) {
            fill_defaults_in_path(n, i, *own, st);
            c = c->children[1].get();
        }
        scan_for_requests(*c, templates, depth, queue, st,
                           alias_templates, expanded_storage,
                           alias_depth, local_templates,
                           child_surrounding);
    }
}

// Synthesize a `TemplateId(NameRef(template-name), TemplateArgList(deduced-args))`
// node from a successful deduction.  The new node's children own
// deep-copies of the deduced types; the template name is taken from
// the wrapped declaration's NameRef (start_loc inherited so the
// canonical-spelling helper's source-location heuristic stays sane).
// Pretty-print an OperatorName as `operator+`, `operator()` etc.
// Mirrors the table in scope_builder.cpp; kept local so the
// canonical-name builder doesn't pull in scope_builder.
std::string spell_operator_name(const Node& op) {
    if (op.keyword_id == KeywordId::New)   // #2300 T7d-2b review r1 B2
        return op.punct_id == PunctuatorId::LeftBracket ? "operator new[]" : "operator new";
    if (op.keyword_id == KeywordId::Delete)
        return op.punct_id == PunctuatorId::LeftBracket ? "operator delete[]"
                                                        : "operator delete";
    if (op.keyword_id == KeywordId::CoAwait) return "operator co_await";  // #775
    // #1223 r2 — a conversion-function TEMPLATE is named by its target,
    // through THE conversion-name speller: `template<class U> operator
    // U()` and `template<class U> operator U*()` are two templates, and
    // the bare `operator` this used to fall through to (no punct_id)
    // filed both instances for `int` under ONE key `operator<int>`.
    if (const Node* cv = conv_target_of_operator_name(op)) {
        std::string conv = "operator ";
        if (spell_conversion_target(*cv, conv)) return conv;
    }
    std::string out = "operator";
    switch (op.punct_id) {
        case PunctuatorId::LeftParen:   return out + "()";
        case PunctuatorId::LeftBracket: return out + "[]";
        case PunctuatorId::Plus:        return out + "+";
        case PunctuatorId::Minus:       return out + "-";
        case PunctuatorId::Star:        return out + "*";
        case PunctuatorId::Slash:       return out + "/";
        case PunctuatorId::Percent:     return out + "%";
        case PunctuatorId::Amp:         return out + "&";
        case PunctuatorId::Pipe:        return out + "|";
        case PunctuatorId::Caret:       return out + "^";
        case PunctuatorId::Tilde:       return out + "~";
        case PunctuatorId::LogicalNot:  return out + "!";
        case PunctuatorId::Assign:      return out + "=";
        case PunctuatorId::Less:        return out + "<";
        case PunctuatorId::Greater:     return out + ">";
        case PunctuatorId::Equal:       return out + "==";
        case PunctuatorId::NotEqual:    return out + "!=";
        case PunctuatorId::LessEqual:   return out + "<=";
        case PunctuatorId::GreaterEqual:return out + ">=";
        case PunctuatorId::LogicalAnd:  return out + "&&";
        case PunctuatorId::LogicalOr:   return out + "||";
        case PunctuatorId::LeftShift:   return out + "<<";
        case PunctuatorId::RightShift:  return out + ">>";
        case PunctuatorId::Arrow:       return out + "->";
        case PunctuatorId::PlusPlus:    return out + "++";
        case PunctuatorId::MinusMinus:  return out + "--";
        case PunctuatorId::Comma:       return out + ",";
        default: return out;
    }
}

// Fast-path canonical-name spelling: writes `Name<arg, arg, ...>` to
// `out` by walking `template_decl`'s TemplateParamList and looking
// each param up in `mapping` / `pack_mapping`, calling the existing
// `spell` on the mapped value directly. Avoids allocating any Node
// (no `deep_copy` of the args, no synthesised tree) — pays only the
// existing per-arg `spell()` cost.
//
// Returns false on the same shapes that `synth_template_id` would
// return null for (missing mapping for a non-pack param,
// unsubstitutable unnamed default). Callers should fall back to the
// full `synth_template_id` + `spell` path when this returns false.
//
// Used for CB-83 — the dominant cost during heavy-template tests
// (chrono / ratio) is the per-call canonical-key computation. Cache
// hits in the registry don't need the full Node tree, only the
// canonical text; this skips the allocations on those hits.
// #1228: `noid`, when supplied, distinguishes the two ways this can
// return false. A SHAPE bail (missing mapping, unsubstitutable unnamed
// default) leaves `noid->hit` clear and the caller falls back to
// `synth_template_id`; an UNSPELLABLE argument sets it, and there is no
// slow path to fall back to — the key would be the forbidden `<expr>`
// either way, so the caller must refuse the request instead.
bool spell_canonical(const Node& template_decl,
                      const SubstitutionMap& mapping,
                      SymbolTable& st,
                      const SubstitutionPackMap& pack_mapping,
                      std::string& out,
                      NoIdentityArg* noid = nullptr) {
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return false;
    const Node& wrapped = *wrapped_p;
    const Node* tmpl_name_node = nullptr;
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 2) {
            const Node& name_slot = *wrapped.children[1];
            if (name_slot.kind == NodeKind::NameRef
                || name_slot.kind == NodeKind::OperatorName) {
                tmpl_name_node = &name_slot;
            }
        }
    } else if (wrapped.kind == NodeKind::ClassDecl) {
        tmpl_name_node = class_template_name_node(wrapped);
    } else if (wrapped.kind == NodeKind::CtorDef
               || wrapped.kind == NodeKind::CtorDecl) {
        if (!wrapped.children.empty()
            && wrapped.children[0]->kind == NodeKind::NameRef) {
            tmpl_name_node = wrapped.children[0].get();
        }
    }
    if (!tmpl_name_node) return false;
    // #1347 — the KEY's own head carries the primary's declaring
    // NAMESPACE. Without it `namespace a { template <class T> struct
    // Tr; }` and a `b` twin both file `Tr<char>`: one body, one set of
    // statics, and the second namespace's members are those of
    // whichever was requested first (the key half of #1319). The
    // prefix comes out of the SAME helper #989 / #1346 use for
    // arguments, so the inline / unnamed skip and the `$tuN::` TU
    // marker (#1026) are identical for heads and arguments. std is
    // qualified just like every other namespace (#2308/#2161).
    //
    // CLASS templates only, and only at NAMESPACE scope: a member
    // template's enclosing-class chain is prepended by the
    // `outer_class_inst` / `func_decl` block in `materialize_one`
    // (#1175), whose owner walk deliberately differs from
    // `spell_owner_class_prefix`, and a FUNCTION template's key is not
    // a type identity (`spell_owner_class_prefix`'s own #989 walk fires
    // only for a ClassDecl / EnumDecl, so heads and arguments decline
    // the same shapes).
    if (wrapped.kind == NodeKind::ClassDecl) {
        if (const Declaration* prim =
                st.primary_for_template_decl(&template_decl)) {
            canonical::spell_head_ns_prefix(*prim, out);
        }
    }
    if (tmpl_name_node->kind == NodeKind::OperatorName) {
        out += spell_operator_name(*tmpl_name_node);
    } else {
        out.append(tmpl_name_node->text.data(), tmpl_name_node->text.size());
    }
    out += '<';
    const Node& params = *template_decl.children[0];
    bool first = true;
    std::size_t param_index = 0;
    for (const auto& p : params.children) {
        // #3143 r2 — `T V`: the argument `T` is bound to (canonical_name.h
        // `spell_nttp_argument`).
        const Node* type_binding = nullptr;
        if (const std::size_t tj =
                canonical::nttp_param_type_index(p.get(), &params);
            tj != SIZE_MAX) {
            auto bit = mapping.find(
                ast_helpers::template_param_name(*params.children[tj]));
            if (bit != mapping.end()) type_binding = bit->second;
        }
        NodePtr reduced_binding;
        type_binding = reduced_type_binding(type_binding, st, reduced_binding);
        auto spell_argument = [&](const Node& arg) {
            if (canonical::spell_nttp_argument(arg, *p, out, st.target_info(),
                                               type_binding)) {
                return true;
            }
            const std::size_t pre = out.size();
            if (!spell_with_st(arg, out, st, noid)) return false;
            canonical::respell_enumerator_by_value(out, pre, p.get(),
                                                   type_binding,
                                                   st.target_info());
            return true;
        };
        const Node* name_node = ast_helpers::template_param_name_node(*p);
        const Node* unnamed_default =
            name_node ? nullptr : ast_helpers::template_param_default(*p);
        // An UNNAMED parameter's argument, when the use site WROTE one:
        // build_mapping binds every unnamed head position under the
        // synthetic `__cpplet_unnamed_t_<idx>` key (CB-183), defaulted
        // or not, so `X<long, char>` against `template<class, class =
        // void>` carries `char` there. Only an arg the fill loop
        // appended from the default (`is_default_filled_arg`) yields to
        // the default arm below — spelling the explicit arg's position
        // with the DEFAULT keyed `X<long, char>` as `X<long, void>`
        // (#1476 review, other bug 1).
        const Node* unnamed_written = nullptr;
        if (!name_node) {
            std::string syn = "__cpplet_unnamed_t_";
            syn += std::to_string(param_index);
            auto it = mapping.find(syn);
            if (it != mapping.end() && it->second
                && (!unnamed_default
                    || !it->second->is_default_filled_arg)) {
                unnamed_written = it->second;
            }
        }
        // CB-183 — Primary template with a NAMELESS parameter
        // (`template<class> class function;`). build_mapping binds
        // the arg under a synthetic per-position key
        // `__cpplet_unnamed_t_<idx>` so we can recover it here. The
        // canonical name then carries the actual arg ('function<int
        // (int)>') instead of collapsing to `function<>` and
        // colliding across instantiations / shadowing partial-spec
        // matching.
        if (!name_node && (unnamed_written || !unnamed_default)) {
            ++param_index;
            if (!unnamed_written) return false;
            if (!first) out += ", ";
            if (!spell_argument(*unnamed_written)) return false;
            first = false;
            continue;
        }
        ++param_index;
        if (p->is_pack && name_node) {
            auto pit = pack_mapping.find(name_node->text);
            if (pit == pack_mapping.end()) continue;
            for (const Node* elem : pit->second) {
                if (!first) out += ", ";
                if (!spell_argument(*elem)) return false;
                first = false;
            }
            continue;
        }
        if (name_node) {
            auto it = mapping.find(name_node->text);
            if (it == mapping.end()) return false;
            if (!first) out += ", ";
            if (!spell_argument(*it->second)) return false;
            first = false;
        } else {
            // Unnamed-default param: needs substitution. Bail to the
            // slow path so the existing `substitute` machinery
            // handles it.
            return false;
        }
    }
    out += '>';
    (void)st;
    return true;
}

}  // namespace

const Node* reduced_type_binding(const Node* type_binding, SymbolTable& st,
                                 NodePtr& storage) {
    if (!type_binding) return nullptr;
    if (NodePtr r = alias_reduce_hook(st)(*type_binding)) {
        storage = std::move(r);
        return storage.get();
    }
    return type_binding;
}

bool spell_template_argument_for_key(const Node& arg, const Node* param,
                                     std::string& out, SymbolTable& st,
                                     const Node* type_binding) {
    NodePtr reduced_storage;
    type_binding = reduced_type_binding(type_binding, st, reduced_storage);
    const std::size_t pre = out.size();
    if (param
        && canonical::spell_nttp_argument(arg, *param, out, st.target_info(),
                                          type_binding)) {
        return true;
    }
    out.resize(pre);
    if (!spell_with_st(arg, out, st)) return false;
    canonical::respell_enumerator_by_value(out, pre, param, type_binding,
                                           st.target_info());
    return true;
}

bool asks_a_requirement(const Node& n);

namespace {
bool holds_type_not_known_yet(const Node& n, SymbolTable& st, int depth = 0);

// #1228 (slow path) — an UNNAMED defaulted template parameter's default
// is substituted HERE, during `instantiate_all`, so it is the ONE
// template argument in the program that the pipeline's
// `fold_variable_templates` and `fold_template_arg_constants` STEPs
// (compiler.cpp `run_pipeline`, both of which run BEFORE
// `instantiate_all`) never see. It therefore reached the key speller as
// a LIVE expression — `std::enable_if_t<!std::is_integral_v<float>>` —
// which the ONE engine has to decline, and the declined position used
// to be filled with the bare `<expr>` string: ONE key for every
// slow-path failure in the whole TU, so two unrelated templates shared
// one instance, one body and one `static`.
//
// Re-running exactly those passes, in the pipeline's own order —
// `fold_intrinsics`, `fold_variable_templates`,
// `fold_template_arg_constants` — over just this argument turns it
// into the VALUE it denotes (`enable_if_t<true>`, which the speller's
// CB-212 hook then reduces to `void`). This is not a second speller and
// not a second folder: it is the same three folds every other template
// argument already went through, applied to the one argument the pass
// order skipped. `fold_intrinsics` is in the list because the earlier
// STEPs already rewrote the PATTERN's `is_integral_v<T>` into the
// intrinsic call `__is_integral(T)`, so what substitution hands over is
// `!__is_integral(float)` — a shape only the intrinsic fold answers.
//
// The var-template maps must come from the WHOLE TU:
// `fold_variable_templates_in` over the live root reproduces the
// STEP's own collection (`fold_variable_templates` collects from the
// tree it rewrites, which there IS the root), and a source set holding
// only the templates the argument NAMES stops one hop short —
// `is_integral_v<float>` rewrites to `is_integral<float>::value` and
// needs `is_integral` in the same maps to reach `false`.
//
// Guarded by the CHEAP question first: an argument the engine already
// spells is returned untouched, so the synthesised TemplateId — which
// `substitute` also uses as the injected-class-name self-reference and
// which is stashed as `Instance::synth_args_tree` — stays bit-for-bit
// what it was for every request except the one that used to produce
// `<expr>`.
NodePtr fold_substituted_default(NodePtr arg, SymbolTable& st,
                                  const Node* tu_root) {
    if (!arg || !tu_root) return arg;
    std::string probe;
    if (spell_with_st(*arg, probe, st)) return arg;
    const std::vector<const Node*> sources{tu_root};
    // INSIDE the argument first. All three folds rewrite the CHILDREN
    // of their input, so calling them on the argument NODE leaves the
    // argument's own top-level shape alone and reaches everything under
    // it: `enable_if_t<!is_integral_v<float>>` keeps its alias head —
    // which the key speller's own CB-212 hook reduces (`enable_if_t<
    // true>` → `void`) — while `!is_integral_v<float>` inside it
    // becomes `true`. Handing the whole argument to the fold instead
    // would INLINE the alias into `enable_if<…>::type`, a
    // QualifiedName the engine cannot spell at all: the fold's job here
    // is the VALUE under the argument, not the argument's spelling.
    semantics::fold_intrinsics(*arg, st);
    semantics::fold_variable_templates_in(*arg, sources, &st);
    semantics::fold_template_arg_constants(*arg, st);
    if (spell_with_st(*arg, probe, st)) return arg;
    // Still nothing — the argument's own TOP-LEVEL node is what needs
    // replacing (a bare var-template reference standing as the whole
    // argument). Give it a parent slot; `TemplateArgList` is that
    // parent's real kind here, and it is the kind
    // `fold_template_arg_constants` folds a non-literal entry under.
    // Its result is kept only if it actually earned an identity: this
    // stage can also INLINE an alias-template head into
    // `enable_if<…>::type`, a QualifiedName that spells no better than
    // what it replaced.
    Node wrapper;
    wrapper.kind = NodeKind::TemplateArgList;
    wrapper.start_loc = arg->start_loc;
    wrapper.end_loc = arg->end_loc;
    wrapper.children.push_back(deep_copy(*arg));
    semantics::fold_intrinsics(wrapper, st);
    semantics::fold_variable_templates_in(wrapper, sources, &st);
    semantics::fold_template_arg_constants(wrapper, st);
    if (!wrapper.children.empty()
        && spell_with_st(*wrapper.children[0], probe, st)) {
        return std::move(wrapper.children[0]);
    }
    return arg;
}

// #2033 — the NON-TYPE template arguments of a freshly SUBSTITUTED
// instance body, folded to their VALUES by the same three folds
// `fold_substituted_default` above applies (`fold_intrinsics`,
// `fold_variable_templates_in` over the live TU root,
// `fold_template_arg_constants`).
//
// `S1<T, U> { using type = K<Br<T, U>::value>; }` hands `instantiate_all`
// the body `K<Br<int, int>::value>`: the pipeline's
// `fold_variable_templates` STEP, which turns the SAME argument written
// in `main` into its value (it inlines `Br`'s partial-specialisation
// initializer under the mapping, recursively, and reduces the type
// aliases the initializer names), ran before `instantiate_all` and
// never sees an instance body, and the body's own
// `fold_template_arg_constants` can only read an initializer through a
// pinned declaration — `Br<int, int>` does not exist yet, and when it
// does its initializer is itself a request (`Mx<Rk<int, int>::value,
// …>::value`). So the key kept the NAME: `K<Br<int, int>::value>` is a
// different instance from `K<5>` ([temp.type]/1 — the identity of a
// non-type argument is its value), and where the named member belongs
// to a class template the #1186 guard refuses it outright ("names a
// constant object instead of its value") — #2023's variant design,
// `__alt_bcount<__alt_brank<T, Ts...>::value, …>`.
//
// ONE-SIDED, and a VALUE change only: only an argument in a NON-TYPE
// parameter's position (read off the head's template parameter list),
// only a concrete one, only one the cheap folder cannot already
// answer, and the result is taken only when it IS a literal — a type
// argument is never touched and a partial fold is dropped, so the
// argument is either its value or exactly what it was.
const Node* template_param_list_of_head(const Node& tid) {
    if (tid.kind != NodeKind::TemplateId || tid.children.empty()
        || !tid.children[0]) {
        return nullptr;
    }
    const Declaration* d = tid.children[0]->resolved_decl;
    if (!d) return nullptr;
    const Node* td = d->template_decl_node;
    if (!td && d->ast_node && d->ast_node->kind == NodeKind::TemplateDecl) {
        td = d->ast_node;
    }
    if (!td || td->kind != NodeKind::TemplateDecl || td->children.empty()
        || !td->children[0]
        || td->children[0]->kind != NodeKind::TemplateParamList) {
        return nullptr;
    }
    return td->children[0].get();
}

void structural_signature(const Node& n, std::string& out) {
    out += std::to_string(static_cast<int>(n.kind));
    out += ':';
    out.append(n.text.data(), n.text.size());
    out += ':';
    out += std::to_string(n.int_value);
    out += '(';
    for (const auto& c : n.children) {
        if (c) structural_signature(*c, out);
        out += ',';
    }
    out += ')';
}

// #2033 round 2 — a PLACEHOLDER-typed non-type parameter (`auto V`,
// `decltype(auto) V`, `auto* P`): the argument's TYPE is deduced from
// the argument ([temp.param]/6, [temp.arg.nontype]/1) and is part of
// the instance's identity (`X<5L>` is not `X<5>`, [temp.type]/1). The
// fold below produces a BARE literal whose type is the folded
// expression's, not the argument's (`Br<T,T>::value` declared `long`
// folds to an `int` 5), so for such a parameter the slot is left as
// written — the pre-#2033 behaviour — instead of guessing a type. The
// one exception, a member read folded with its template-id so that the
// member's type is kept, is `placeholder_slot_wants_member_value`.
bool nttp_param_type_is_placeholder(const Node& t) {
    if ((t.kind == NodeKind::BuiltinType && t.keyword_id == KeywordId::Auto)
        || t.kind == NodeKind::ConstrainedAutoType) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && nttp_param_type_is_placeholder(*c)) return true;
    }
    return false;
}

// #3175 — a bare name of a class-scope static member of an instance
// (`num` in `using type = ratio<num, den>;` inside `ratio<2, 4>`,
// re-pinned to that instance's own member): a constant of THAT
// instance, the C-4 shape.
bool names_per_instance_static_member(const Node& a) {
    if (a.kind != NodeKind::NameRef) return false;
    const Declaration* d = a.resolved_decl;
    if (!d || d->kind != DeclKind::Variable) return false;
    const Scope* home = d->owning_scope;
    if (!home || !scope_pred::is_class(home)) return false;
    return scope_inside_template(home)
        || (home->owning_decl && home->owning_decl->is_specialization);
}

bool nttp_arg_needs_value_fold(const Node& a, const target::TargetInfo& ti) {
    // A qualified ENUMERATOR (`E::One`) already IS a value — the one
    // `nttp_value` reads for the pick — though the key's folder keeps a
    // namespace-scope one as written (#1040) and so answers null below.
    // Read as "wants evaluation", it made every pick it took part in
    // undecided (#2172), and the member-alias chase refused its answer:
    // `is_c<pe<E::One, const int>::type>` matched no `is_c<const T>`.
    if (a.kind == NodeKind::QualifiedName) {
        const Declaration* d = a.resolved_decl;
        if (!d && !a.children.empty() && a.children.back()) {
            d = a.children.back()->resolved_decl;
        }
        if (d && d->kind == DeclKind::Enumerator) return false;
    }
    // So is an ADDRESS constant (`&gobj`, `&f`): no fold makes it a
    // literal, and the pick compares it as written.
    if (a.kind == NodeKind::UnaryOp && a.punct_id == PunctuatorId::Amp
        && a.children.size() == 1 && a.children[0]) {
        const Node& o = *a.children[0];
        const Declaration* d = o.resolved_decl;
        if (!d && o.kind == NodeKind::QualifiedName && !o.children.empty()
            && o.children.back()) {
            d = o.children.back()->resolved_decl;
        }
        if (d && (d->kind == DeclKind::Variable
                  || d->kind == DeclKind::Function)) {
            return false;
        }
    }
    switch (a.kind) {
        case NodeKind::QualifiedName:
        case NodeKind::TemplateId:
        case NodeKind::BinaryOp:
        case NodeKind::UnaryOp:
        case NodeKind::TernaryExpr:
        case NodeKind::ParenExpr:
        case NodeKind::CallExpr:
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
        case NodeKind::RequiresExpr:
        case NodeKind::NoexceptExpr:
            break;
        default:
            return false;
    }
    if (!args_are_concrete(a) || semantics::is_enumeration_value(a, ti)) return false;
    return semantics::fold_template_arg(a, ti) == nullptr;
}

// `size` of `static constexpr int size = TS<T>::value;` in an instance, whose
// initializer the folds by name do not read (a partial specialization of `TS` gives
// the value): written as `(int)TS<X<2>>::value`, which they fold as any argument.
bool spell_out_member_constants(NodePtr& n) {
    if (!n || n->kind == NodeKind::TemplateArgList || n->kind == NodeKind::SizeofExpr || n->kind == NodeKind::DecltypeExpr
        || n->kind == NodeKind::NoexceptExpr || n->kind == NodeKind::LambdaExpr || n->kind == NodeKind::RequiresExpr
        || (n->kind == NodeKind::UnaryOp && n->punct_id == PunctuatorId::Amp)) return false;
    if (!names_per_instance_static_member(*n)) {
        bool any = false;
        for (auto& c : n->children) any = spell_out_member_constants(c) || any;
        return any;
    }
    const Declaration& d = *n->resolved_decl;
    const Node* const var = d.ast_node;
    if (!d.member_specializations.empty() || !var || var->kind != NodeKind::VarDecl || var->children.size() != 3
        || !var->children[0] || !var->children[2]) return false;
    const Node* type = var->children[0].get();
    if (!d.is_constexpr && !(type->kind == NodeKind::QualifiedType && type->keyword_id == KeywordId::Const)) return false;
    for (int hop = 0; type && hop < 64; ++hop) {
        type = ast_helpers::peel_cv(type);
        const Node* const next = value_category::alias_hop_through_pin(type);
        if (!next) break;
        type = next;
    }
    const Node* init = var->children[2].get();
    if (init->kind == NodeKind::InitList && init->children.size() == 1) init = init->children[0].get();
    if (!type || type->kind != NodeKind::BuiltinType || !init || init->kind == NodeKind::InitList
        || tree_has_dependent_name_ref(*init)) return false;
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::CastExpr;
    cast->start_loc = n->start_loc;
    cast->end_loc = n->end_loc;
    cast->children.push_back(deep_copy(*type));
    cast->children.push_back(deep_copy(*init));
    n = std::move(cast);
    return true;
}

// Are the types in the template arguments of `n` known? The value of `Kind<It>::value` with an alias `It` of
// a member of a class that is not instantiated yet can be that of the primary template, wrongly.
bool template_args_are_known(const Node& n, SymbolTable& st) {
    return n.kind == NodeKind::TemplateArgList ? !holds_type_not_known_yet(n, st)
        : std::all_of(n.children.begin(), n.children.end(),
                      [&](const NodePtr& c) { return !c || template_args_are_known(*c, st); });
}

// One argument slot `a` that `nttp_arg_wants_evaluation` has already
// accepted, folded to its VALUE: replaced only when the folds produce a
// literal, so the slot is either its value or exactly what it was.
// Returns true when it was replaced.
bool fold_nttp_slot_to_value(NodePtr& a, SymbolTable& st,
                             const Node* tu_root) {
    const std::vector<const Node*> sources{tu_root};
    Node wrapper;
    wrapper.kind = NodeKind::TemplateArgList;
    wrapper.start_loc = a->start_loc;
    wrapper.end_loc = a->end_loc;
    wrapper.children.push_back(deep_copy(*a));
    // The pipeline interleaves the two folds (`fold_intrinsics`,
    // `fold_variable_templates`, `fold_intrinsics`, …, and the
    // post-instantiate pair): an intrinsic the var-template fold
    // exposes (`is_same_v<int, double>` → `__is_same(int, double)`)
    // is a value only after the NEXT intrinsic fold, and the alias
    // it guards (`conditional_t<…>`) is inlined only by the fold
    // after that. Same order here, to a fixpoint — the structural
    // signature stops changing — not a fixed count.
    std::string before;
    int spelled_out = 0;
    for (;;) {
        semantics::fold_intrinsics(wrapper, st);
        semantics::fold_variable_templates_in(wrapper, sources, &st);
        semantics::fold_template_arg_constants(wrapper, st);
        if (wrapper.children.size() != 1 || !wrapper.children[0]
            || semantics::is_template_arg_literal(*wrapper.children[0])) {
            break;
        }
        std::string after;
        structural_signature(*wrapper.children[0], after);
        if (after == before && (spelled_out++ == 16 || !spell_out_member_constants(wrapper.children[0]))) break;
        before = std::move(after);
    }
    if (wrapper.children.size() != 1 || !wrapper.children[0]) return false;
    // A value of an enumeration has no literal: it is the enumerator, or a cast. A requirement without a
    // verdict keeps its template-id, so the value of one is taken with an unknown type, too.
    const Node& value = *wrapper.children[0];
    if (!semantics::is_template_arg_literal(value)
        && (!holds_template_id(*a) || holds_template_id(value)
            || !semantics::nttp_value(value, st.target_info())
            || !(asks_a_requirement(*a) || template_args_are_known(*a, st))))
        return false;
    a = std::move(wrapper.children[0]);
    return true;
}

// #2862 — the one PLACEHOLDER-slot argument the note above no longer
// has to leave as written: `Cls<args>::member` for a `template<auto V>`
// parameter. `fold_variable_templates` types that read by the MEMBER's
// declared type when it knows the slot is deduced
// (`keep_member_value_type`), so the written `AV<L<int>::s>` with
// `static constexpr short s = 3;` is `AV<(short)3>`. The same argument
// substituted into an instance body (`AV<L<T>::s>` in `f<int>`) must
// name that same instance; left as written it was filed as a second
// one, `AV<L<int>::s>`, and the lowering fold then bound the call to
// a third, `AV<(int)3>`. Only an id-expression whose identity is its
// typed value (`nttp_identity_of_argument`: not a `decltype(auto)`
// glvalue), never an operand expression, whose fold would type the
// result by the promoted operation instead.
bool placeholder_slot_wants_member_value(const Node& arg, const Node& params,
                                         std::size_t index,
                                         const target::TargetInfo& ti) {
    if (arg.kind != NodeKind::QualifiedName
        || params.kind != NodeKind::TemplateParamList
        || params.children.empty()) {
        return false;
    }
    const std::size_t pi = std::min(index, params.children.size() - 1);
    const Node* p = params.children[pi].get();
    if (!p || p->kind != NodeKind::TemplateNonTypeParam
        || p->children.empty() || !p->children[0]) {
        return false;
    }
    if (index >= params.children.size() && !p->is_pack) return false;
    if (!nttp_param_type_is_placeholder(*p->children[0])) return false;
    if (semantics::nttp_param_binds_object(params, index)) return false;
    if (semantics::nttp_identity_of_argument(*p, arg)
        != semantics::NttpIdentity::TypedValue) {
        return false;
    }
    return nttp_arg_needs_value_fold(arg, ti);
}

// Slot `index` of `tid` folded to its value WITH its template-id, so
// the fold binds it to its parameter exactly as it does in the written
// tree (`fold_nttp_slot_to_value` folds an argument alone, where the
// parameter is unknown). Replaced only by a literal. Returns true when
// it was replaced.
bool fold_placeholder_slot_to_value(Node& tid, std::size_t index,
                                    SymbolTable& st, const Node* tu_root) {
    const std::vector<const Node*> sources{tu_root};
    Node wrapper;
    wrapper.kind = NodeKind::Block;   // a neutral context: no argument nesting
    wrapper.start_loc = tid.start_loc;
    wrapper.end_loc = tid.end_loc;
    wrapper.children.push_back(deep_copy(tid));
    const std::size_t arity = tid.children[1]->children.size();
    auto slot = [&]() -> NodePtr* {
        Node* t = wrapper.children.size() == 1 ? wrapper.children[0].get()
                                               : nullptr;
        if (!t || t->kind != NodeKind::TemplateId || t->children.size() < 2
            || !t->children[1]
            || t->children[1]->kind != NodeKind::TemplateArgList
            || t->children[1]->children.size() != arity) {
            return nullptr;
        }
        return &t->children[1]->children[index];
    };
    std::string before;
    for (;;) {
        semantics::fold_intrinsics(wrapper, st);
        semantics::fold_variable_templates_in(wrapper, sources, &st);
        semantics::fold_template_arg_constants(wrapper, st);
        NodePtr* s = slot();
        if (!s || !*s || semantics::is_template_arg_literal(**s)) break;
        std::string after;
        structural_signature(**s, after);
        if (after == before) break;
        before = std::move(after);
    }
    NodePtr* s = slot();
    if (!s || !*s || !semantics::is_template_arg_literal(**s)) return false;
    tid.children[1]->children[index] = std::move(*s);
    return true;
}

// Does the template-id name `__make_integer_seq<…>`, through alias templates
// (`make_index_sequence<N>`)?
bool names_integer_seq(const Node& tid) {
    const Node* t = &tid;
    for (int hops = 0; hops < 8 && t && t->kind == NodeKind::TemplateId && !t->children.empty() && t->children[0]; ++hops) {
        const Node& head = *t->children[0];
        const Node& leaf = head.kind == NodeKind::QualifiedName && !head.children.empty() ? *head.children.back() : head;
        if (leaf.text == "__make_integer_seq") return true;
        const Declaration* d = head.resolved_decl ? head.resolved_decl : leaf.resolved_decl;
        if (!d || !d->ast_node || d->ast_node->kind != NodeKind::UsingAliasDecl
            || d->ast_node->children.size() < 2) return false;
        t = d->ast_node->children[1].get();
    }
    return false;
}

// `make_index_sequence<3>`, whose argument the substitution supplied, is the
// `integer_sequence<size_t, 0, 1, 2>` it is where it was written so: the
// pipeline's folds, which expand it there, never see an instance body.
void expand_integer_seq(NodePtr& slot, SymbolTable& st, const Node* tu_root) {
    if (slot->kind != NodeKind::TemplateId || !names_integer_seq(*slot) || !args_are_concrete(*slot)) return;
    const std::vector<const Node*> sources{tu_root};
    Node wrapper;
    wrapper.kind = NodeKind::Block;
    wrapper.start_loc = slot->start_loc;
    wrapper.end_loc = slot->end_loc;
    wrapper.children.push_back(deep_copy(*slot));
    // The length is the last argument of each of the names.
    Node& args = *wrapper.children[0]->children[1];
    if (!args.children.empty() && args.children.back() && nttp_arg_needs_value_fold(*args.children.back(), st.target_info()))
        (void)fold_nttp_slot_to_value(args.children.back(), st, tu_root);
    semantics::fold_variable_templates_in(wrapper, sources, &st);
    semantics::fold_intrinsics(wrapper, st);
    if (wrapper.children.size() == 1 && wrapper.children[0]
        && wrapper.children[0]->kind == NodeKind::TemplateId && !names_integer_seq(*wrapper.children[0]))
        slot = std::move(wrapper.children[0]);
}

void fold_nttp_args_in_instance_body(Node& n, SymbolTable& st,
                                     const Node* tu_root, const Scope* scope = nullptr) {
    if (const Scope* const own = st.scope_for(&n)) scope = own;
    const semantics::ArgumentsWrittenIn here(scope);
    for (auto& c : n.children) {
        if (!c) continue;
        fold_nttp_args_in_instance_body(*c, st, tu_root, scope);
        expand_integer_seq(c, st, tu_root);
    }
    // #3167 — an array BOUND is a value too ([dcl.array]/1): `X<int[K<T>
    // ::n]>` substituted to `X<int[K<int>::n]>` is `X<int[2]>`. The
    // member read is folded by the same folds as a non-type slot (the
    // pipeline's `fold_variable_templates` never sees an instance body),
    // then reduced to the bare literal every bound is
    // (`fold_concept_id_args`), before the enclosing template-id is
    // read. Post-order: an inner bound first.
    if (n.kind == NodeKind::ArrayType && n.children.size() >= 2
        && n.children[1]
        && nttp_arg_needs_value_fold(*n.children[1], st.target_info())
        && fold_nttp_slot_to_value(n.children[1], st, tu_root)) {
        semantics::fold_concept_id_args(n, st);
    }
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2
        || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList) {
        return;
    }
    const Node* params = template_param_list_of_head(n);
    if (!params || params->children.empty()) return;
    Node& args = *n.children[1];
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a) continue;
        // #2862 — a deduced slot's member read, typed by the member.
        if (placeholder_slot_wants_member_value(*a, *params, i,
                                                st.target_info())) {
            (void)fold_placeholder_slot_to_value(n, i, st, tu_root);
            continue;
        }
        // #2171 — the one slot / argument test (instantiate.h).
        if (!nttp_arg_wants_evaluation(*a, *params, i, st.target_info())) continue;
        (void)fold_nttp_slot_to_value(a, st, tu_root);
    }
}

// `static constexpr decltype(g()) size = K;` in an instance: the value of such a
// constant is asked by its type, so a builtin one is written out.
void name_decltypes_of_constant_members(Node& n, SymbolTable& st) {
    for (auto& c : n.children) {
        if (!c) continue;
        if (c->kind == NodeKind::ClassBody || c->kind == NodeKind::ClassDecl || c->kind == NodeKind::DeclModifierList)
            name_decltypes_of_constant_members(*c, st);
        if (c->kind != NodeKind::VarDecl || c->children.size() < 3 || !c->children[0]) continue;
        NodePtr* type = &c->children[0];
        while (*type && (*type)->kind == NodeKind::QualifiedType && !(*type)->children.empty()) type = &(*type)->children[0];
        if (!*type || (*type)->kind != NodeKind::DecltypeExpr || tree_has_dependent_name_ref(**type)) continue;
        NodePtr named = infer_decltype_type(**type, st, st.scope_for(&n), st.instance_registry());
        if (named && named->kind == NodeKind::BuiltinType) *type = std::move(named);
    }
}

// #3175 — every non-type argument slot of `n` that names this
// instance's own static member (`names_per_instance_static_member`,
// read AFTER the instance's names are re-pinned to its declarations),
// folded to its value: `ratio<num, den>` in `ratio<2, 4>` is
// `ratio<1, 2>`. Before, `fold_template_arg_constants` left a member
// whose initialiser calls a constexpr function with arguments as its
// name, and the key `ratio<std::num, std::den>` was ONE instance for
// every ratio. Only a value parameter: a placeholder's type and a
// reference's object are not this question.
void fold_per_instance_member_args(Node& n, SymbolTable& st,
                                   const Node* tu_root) {
    for (auto& c : n.children) {
        if (!c) continue;
        fold_per_instance_member_args(*c, st, tu_root);
        expand_integer_seq(c, st, tu_root);   // its length may name the instance's own `c::size`
    }
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2
        || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList) {
        return;
    }
    const Node* params = nullptr;
    Node& args = *n.children[1];
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a || !names_per_instance_static_member(*a)) continue;
        if (!params) params = template_param_list_of_head(n);
        if (!params || params->children.empty()) return;
        const std::size_t pi = std::min(i, params->children.size() - 1);
        const Node* p = params->children[pi].get();
        if (!p || p->kind != NodeKind::TemplateNonTypeParam) continue;
        if (i >= params->children.size() && !p->is_pack) continue;
        if (!p->children.empty() && p->children[0]
            && nttp_param_type_is_placeholder(*p->children[0])) {
            continue;
        }
        if (semantics::nttp_param_binds_object(*params, i)) continue;
        // Such a member's initialiser is a constant expression that may
        // CALL a constexpr function (`… / std::__ratio_gcd(N, D)`): its
        // value is asked as #3167 asks an array bound's, with the call's
        // parameters bound to its arguments.
        (void)fold_nttp_slot_to_value(a, st, tu_root);
    }
}

// G1 — the non-type DEFAULT arguments `build_mapping` appended to a
// request's TemplateId, folded to their values by the same folds
// (`fold_nttp_slot_to_value`). A default is substituted at REQUEST time
// ([temp.param]/15), after every fold the pipeline and #2033's
// instance-body fold apply to WRITTEN arguments, so a default whose
// value needs a fold — `bool = __is_enum(S)` / `is_en<S>::value` for
// `info<__underlying_type(S)>` named in an instance body — reached the
// key still spelled as an expression and the request was refused as
// no-identity: the base / member never existed. Only default-filled
// slots, and only those the #2171 slot test wants evaluated, are
// touched; the replacement keeps the default-filled marks (CB-120 /
// CB-167 / CB-201). Returns true when any slot changed — the caller's
// mapping must then be rebuilt. The replaced expression goes to
// `replaced`: a request scanned out of it (`Out<int>::M<char, char>` in
// `bool = Out<int>::M<char, char>::v`) may still wait in the queue.
bool arg_has_no_identity(const Node& v, const target::TargetInfo& ti);

// The values inside the type `n`, `In<sizeof(Bx<long>)>` or `int[sizeof(C)]`, folded likewise.
bool fold_values_in_type(Node& n, SymbolTable& st, const Node* tu_root) {
    bool changed = false;
    const Node* const params = template_param_list_of_head(n);
    for (auto& c : n.children) {
        if (!c) continue;
        if (n.kind == NodeKind::ArrayType && &c != &n.children[0]) {
            if (c->kind != NodeKind::IntegerLit) changed = fold_nttp_slot_to_value(c, st, tu_root) || changed;
            continue;
        }
        if (!params || c->kind != NodeKind::TemplateArgList) {
            changed = fold_values_in_type(*c, st, tu_root) || changed;
            continue;
        }
        for (std::size_t i = 0; i < c->children.size(); ++i) {
            NodePtr& a = c->children[i];
            if (!a) continue;
            const bool value = nttp_arg_wants_evaluation(*a, *params, i, st.target_info());
            changed = (value ? fold_nttp_slot_to_value(a, st, tu_root) : fold_values_in_type(*a, st, tu_root)) || changed;
        }
    }
    return changed;
}

bool fold_default_filled_nttp_args(const Node& template_decl,
                                   const Node& tid, SymbolTable& st,
                                   const Node* tu_root,
                                   std::vector<NodePtr>& replaced) {
    if (!tu_root || template_decl.children.empty()
        || !template_decl.children[0]
        || template_decl.children[0]->kind != NodeKind::TemplateParamList
        || tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) {
        return false;
    }
    const Node& params = *template_decl.children[0];
    Node& args = const_cast<Node&>(*tid.children[1]);
    // Never while ANOTHER argument of the request is itself unreduced
    // (no identity, or an unresolved name — `const __underlying_type(
    // Color)`, which substitution does not reduce under a cv-qualifier):
    // the default reads that argument (`tr<S>::v`), and folding it now
    // would pick `tr`'s primary and freeze a WRONG literal into the
    // use site. Left as an expression the request is refused exactly as
    // before, and a later visit — after the argument is reduced — can
    // still fold it.
    for (const auto& a : args.children) {
        if (!a || template_arg_is_default_filled(*a)) continue;
        if (arg_has_no_identity(*a, st.target_info())
            || !args_are_concrete_at(*a, /*unresolved_is_concrete=*/false)) {
            return false;
        }
    }
    bool changed = false;
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a || !template_arg_is_default_filled(*a)) continue;
        const bool member_of_auto = placeholder_slot_wants_member_value(*a, params, i, st.target_info());
        const Node* const param = params.children[std::min(i, params.children.size() - 1)].get();
        const bool type = param && param->kind == NodeKind::TemplateTypeParam;
        if (!member_of_auto && !type && !nttp_arg_wants_evaluation(*a, params, i, st.target_info())) {
            continue;
        }
        const NodeKey old_key{a.get()};
        const bool in_set = is_default_filled(*a);
        NodePtr value;
        if (member_of_auto) {
            // `template<class T, auto N = A<T>::v>`: typed by the member.
            const NodePtr whole = deep_copy(tid);
            if (!fold_placeholder_slot_to_value(*whole, i, st, tu_root)) continue;
            value = std::move(whole->children[1]->children[i]);
        } else {
            value = deep_copy(*a);
            if (!(type ? fold_values_in_type(*value, st, tu_root) : fold_nttp_slot_to_value(value, st, tu_root))) continue;
        }
        a->live_ticket_.edited();
        replaced.push_back(std::move(a));
        a = std::move(value);
        a->is_default_filled_arg = true;
        if (in_set) {
            default_filled_tids().erase(old_key);
            default_filled_tids().insert(NodeKey{a.get()});
        }
        changed = true;
    }
    return changed;
}

// `K<sizeof(Hold<long>) == 16>`, `K<tr<Hold<long>>::value>`: the written
// non-type arguments that name a class whose layout was unknown when the
// folds of the whole tree ran. What a value replaces goes to `replaced`: a
// queued request may name a template-id inside it.
void fold_nttp_args_reading_sizes(const Node& template_decl, const Node& tid,
                                  SymbolTable& st, const Node* tu_root,
                                  std::vector<NodePtr>& replaced) {
    if (!tu_root || template_decl.children.empty() || !template_decl.children[0]
        || template_decl.children[0]->kind != NodeKind::TemplateParamList
        || tid.children.size() < 2 || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList) return;
    Node& args = const_cast<Node&>(*tid.children[1]);
    const semantics::ArgumentsWrittenIn somewhere(nullptr);
    for (std::size_t i = 0; i < args.children.size(); ++i) {
        NodePtr& a = args.children[i];
        if (!a || template_arg_is_default_filled(*a)
            || !nttp_arg_wants_evaluation(*a, *template_decl.children[0], i, st.target_info()))
            continue;
        NodePtr value = deep_copy(*a);
        if (!fold_nttp_slot_to_value(value, st, tu_root)) continue;
        std::swap(a, value);
        replaced.push_back(std::move(value));
    }
}

// `tu_root` — the live TU root, for #1228's `fold_substituted_default`
// (the only unnamed-default argument it touches is one the engine
// cannot spell). Null keeps the pre-#1228 behaviour: no fold.
NodePtr synth_template_id(const Node& template_decl,
                           const SubstitutionMap& mapping,
                           SymbolTable& st,
                           const SubstitutionPackMap& pack_mapping = {},
                           const Node* tu_root = nullptr) {
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return nullptr;
    const Node& wrapped = *wrapped_p;
    const Node* tmpl_name_node = nullptr;
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 2) {
            const Node& name_slot = *wrapped.children[1];
            if (name_slot.kind == NodeKind::NameRef
                || name_slot.kind == NodeKind::OperatorName) {
                tmpl_name_node = &name_slot;
            }
        }
    } else if (wrapped.kind == NodeKind::ClassDecl) {
        tmpl_name_node = class_template_name_node(wrapped);
    } else if (wrapped.kind == NodeKind::CtorDef
               || wrapped.kind == NodeKind::CtorDecl) {
        // Ctor template: name slot is children[0] (the class name).
        // CB-72 — member-template-ctor instantiation via
        // `instantiate_on_demand`.
        if (!wrapped.children.empty()
            && wrapped.children[0]->kind == NodeKind::NameRef) {
            tmpl_name_node = wrapped.children[0].get();
        }
    }
    if (!tmpl_name_node) return nullptr;

    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = template_decl.start_loc;
    tid->end_loc = template_decl.end_loc;

    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    if (tmpl_name_node->kind == NodeKind::OperatorName) {
        // OperatorName has no text — synthesise the canonical
        // `operator<…>` spelling so the instance's canonical name
        // (and the instance dump) is readable.
        head->text = st.intern(spell_operator_name(*tmpl_name_node));
    } else {
        head->text = tmpl_name_node->text;
    }
    head->start_loc = tmpl_name_node->start_loc;
    head->end_loc = tmpl_name_node->end_loc;
    // Pin the head NameRef's `resolved_decl` to the primary template
    // Declaration. Downstream consumers — ADL's `collect_from_type`,
    // `operand_is_class_typed`'s lookup, alias_target_scope's instance
    // walk — read the head's `resolved_decl` to recover the owning
    // namespace. Without this pin, a synth'd TemplateId carrying just
    // a bare text-only NameRef ("duration") looked unresolvable from
    // the call site (main has no visible "duration"), so ADL returned
    // 0 associated namespaces for arguments whose deduced type wraps
    // back into the same template's class-instance (e.g. `auto mn =
    // chrono::seconds::min()` deduces to `duration<long long int,
    // ratio<1, 1>>`, then `mn >= mx` couldn't find the chrono
    // `operator>=`). CB-110.
    if (Declaration* primary =
            st.primary_for_template_decl(&template_decl)) {
        head->resolved_decl = primary;
    }
    tid->children.push_back(std::move(head));

    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = template_decl.start_loc;
    args->end_loc = template_decl.end_loc;

    // Emit args in TemplateParamList order so canonical spelling is
    // stable across runs. For pack template params, the pack's
    // elements expand inline as separate args. For UNNAMED params
    // (`template<class A, class = void>` — the second has no
    // NameRef child, only the default-type), fall back to the
    // param's default-type expression directly: there's nothing
    // in `mapping` to look up, but the canonical spelling still
    // needs the position filled.
    const Node& params = *template_decl.children[0];
    std::size_t param_index = 0;
    for (const auto& p : params.children) {
        const Node* name_node = ast_helpers::template_param_name_node(*p);
        const Node* unnamed_default =
            name_node ? nullptr : ast_helpers::template_param_default(*p);
        // An UNNAMED parameter's argument, when the use site WROTE one:
        // build_mapping binds every unnamed head position under the
        // synthetic `__cpplet_unnamed_t_<idx>` key (CB-183), defaulted
        // or not, so `X<long, char>` against `template<class, class =
        // void>` carries `char` there. Only an arg the fill loop
        // appended from the default (`is_default_filled_arg`) yields to
        // the default arm below — spelling the explicit arg's position
        // with the DEFAULT keyed `X<long, char>` as `X<long, void>`
        // (#1476 review, other bug 1).
        const Node* unnamed_written = nullptr;
        if (!name_node) {
            std::string syn = "__cpplet_unnamed_t_";
            syn += std::to_string(param_index);
            auto it = mapping.find(syn);
            if (it != mapping.end() && it->second
                && (!unnamed_default
                    || !it->second->is_default_filled_arg)) {
                unnamed_written = it->second;
            }
        }
        // CB-183 — Unnamed primary param: recover the bound arg
        // via the synthetic `__cpplet_unnamed_t_<idx>` key seeded
        // by build_mapping. Mirrors spell_canonical's fallback so
        // the slow path also produces the right TemplateArgList.
        if (!name_node && (unnamed_written || !unnamed_default)) {
            ++param_index;
            if (!unnamed_written) continue;
            args->children.push_back(deep_copy(*unnamed_written));
            continue;
        }
        ++param_index;
        if (p->is_pack && name_node) {
            auto pit = pack_mapping.find(name_node->text);
            if (pit == pack_mapping.end()) continue;  // empty pack
            for (const Node* elem : pit->second) {
                args->children.push_back(deep_copy(*elem));
            }
            continue;
        }
        if (name_node) {
            auto it = mapping.find(name_node->text);
            if (it == mapping.end()) return nullptr;
            args->children.push_back(deep_copy(*it->second));
        } else {
            // Substitute through the mapping in case the unnamed
            // param's default references earlier named params — and
            // through the PACK mapping: a function template's default
            // may follow its pack and read it ([temp.param]/14 allows
            // a parameter after a function template's pack when it is
            // deducible or defaulted). With an empty pack map
            // `template <class... A, class = enable_if_t<(sizeof...(A)
            // > 0)>>` kept a live `sizeof...(A)` in the key, the
            // request had no identity, and the call / brace init lost
            // its only candidate.
            // w118 r4 (#2136), #2706 — a function template's or a
            // constructor template's unnamed default
            // takes the ONE substituted-default rule its NAMED twin
            // takes in `deduce_template_args` (deduce.h
            // `substitute_template_param_default`): `class =
            // decltype(dv<T&>()++)` gets its calls bound at the
            // definition and is answered there, instead of reaching
            // the scope-less key speller unbound (no identity — the
            // call left unresolved).
            NodePtr sub_tree;
            if (tmpl_name_node && (wrapped.kind == NodeKind::FuncDef
                                   || wrapped.kind == NodeKind::FuncDecl
                                   || wrapped.kind == NodeKind::CtorDef
                                   || wrapped.kind == NodeKind::CtorDecl)) {
                sub_tree = substitute_template_param_default(
                    *unnamed_default, template_decl, mapping, pack_mapping,
                    st);
            } else {
                SubstitutionResult sub =
                    substitute(*unnamed_default, mapping, pack_mapping, st.target_info());
                if (sub.ok) sub_tree = std::move(sub.tree);
            }
            if (!sub_tree) return nullptr;
            // #1228 — the two folds `run_pipeline` ran before
            // `instantiate_all`, applied to the one argument that pass
            // order skipped. Without this the key speller sees a live
            // `!std::is_integral_v<float>` and has to decline.
            NodePtr folded = fold_substituted_default(std::move(sub_tree),
                                                       st, tu_root);
            if (!folded) return nullptr;
            args->children.push_back(std::move(folded));
        }
    }
    tid->children.push_back(std::move(args));
    return tid;
}

}  // namespace

// #2171 — see instantiate.h.
bool nttp_arg_wants_evaluation(const Node& arg, const Node& params,
                               std::size_t index, const target::TargetInfo& ti) {
    if (params.kind != NodeKind::TemplateParamList
        || params.children.empty()) {
        return false;
    }
    const std::size_t pi = std::min(index, params.children.size() - 1);
    const Node* p = params.children[pi].get();
    if (!p || p->kind != NodeKind::TemplateNonTypeParam) return false;
    // Past the last parameter only a trailing PACK absorbs it.
    if (index >= params.children.size() && !p->is_pack) return false;
    if (!p->children.empty() && p->children[0]
        && nttp_param_type_is_placeholder(*p->children[0])) {
        return false;
    }
    // #2698 — a reference parameter's argument names an object.
    if (semantics::nttp_param_binds_object(params, index)) return false;
    return nttp_arg_needs_value_fold(arg, ti);
}

bool array_bound_wants_evaluation(const Node& type, const target::TargetInfo& ti) {
    return type.kind == NodeKind::ArrayType && type.children.size() >= 2 && type.children[1]
        && !semantics::is_template_arg_literal(*type.children[1])
        && !tree_has_dependent_name_ref(*type.children[1])
        && nttp_arg_needs_value_fold(*type.children[1], ti);
}

// See instantiate.h.
bool fold_member_for_auto_parameter(Node& tid, std::size_t index, SymbolTable& st) {
    const InstanceRegistry* registry = st.instance_registry();
    const Node* tu_root = registry ? registry->root_ast() : nullptr;
    const Node* params = tu_root ? template_param_list_of_head(tid) : nullptr;
    if (!params || tid.children.size() < 2 || index >= tid.children[1]->children.size()
        || !tid.children[1]->children[index]
        || semantics::nttp_arg_evaluation_suppressed()
        || !placeholder_slot_wants_member_value(*tid.children[1]->children[index], *params, index,
                                                st.target_info())) return false;
    semantics::NttpArgEvaluationReentryGuard no_reentry;
    return fold_placeholder_slot_to_value(tid, index, st, tu_root);
}

// #2874 — see instantiate.h.
NodePtr fold_deduced_nttp_default(const Node& value, const Node& params,
                                  std::size_t index,
                                  const SubstitutionMap& bound,
                                  SymbolTable& st) {
    const InstanceRegistry* registry = st.instance_registry();
    const Node* tu_root = registry ? registry->root_ast() : nullptr;
    if (!tu_root
        || !nttp_arg_wants_evaluation(value, params, index,
                                      st.target_info())) {
        return nullptr;
    }
    // G1's guard (`fold_default_filled_nttp_args`): never next to an
    // argument that is itself unreduced — the default reads it, and the
    // fold would freeze a value read from a primary trait.
    for (const auto& [name, v] : bound) {
        if (!v) continue;
        if (arg_has_no_identity(*v, st.target_info())
            || !args_are_concrete_at(*v, /*unresolved_is_concrete=*/false)) {
            return nullptr;
        }
    }
    NodePtr slot = deep_copy(value);
    semantics::bind_constants_of_plain_classes(*slot, st);   // `(int)T::value`
    if (!fold_nttp_slot_to_value(slot, st, tu_root)) return nullptr;
    return slot;
}

// w11-r2 — [temp.arg.nontype]/2: the value a non-type parameter stands
// for in a substituted BODY is a converted constant expression of the
// PARAMETER's type. An integer-literal argument is filed as written
// (`S<2147483647>` for `template<long N>`) and a literal is typed by its
// suffix and value, so without this the body's `N + 1` read an `int`
// and wrapped — in the folder and in the IR alike. Rebinds every
// non-type parameter of `param_lists` (first list wins on a name) whose
// argument is an IntegerLit to a copy stamped with the parameter's type
// (fold_constants.cpp `stamp_literal_as_type`), owned by `storage`; an
// argument of any other folding shape (w11-r3: CharLit, BoolLit,
// enumerator, constexpr name) is folded first, for an int-or-wider
// parameter (`fold_nttp_argument_as_type`). A
// parameter typed by an earlier type parameter (`template<class T, T
// v>`) reads that parameter's argument from the same mapping. BODY
// mappings only: the key speller reads a literal's value, never its
// suffix, and every caller spells its key before calling this.
// w11-r4: the elements of a non-type template PACK (`template<long...
// Ns>`) live in `packs`, not in `mapping`; each element is folded and
// stamped exactly as a scalar argument is (the element type is the pack
// parameter's declared type, `T` of `template<class T, T... vs>` read
// from `mapping`), so `(Ns + ... + 0xFFFFFFFFu)` over a `unsigned long`
// pack does not wrap at 32 bits.
namespace {
// [temp.arg.nontype]/2 with [conv.func] and [conv.array]: `f` and `a` given
// for a pointer (`int (*V)(int)`, `int* V`, `auto V`) are the values `&f` and
// `&a[0]`, so `decltype(V)` is a pointer type and `sizeof(V)` its size.
// Given for a reference they are the objects themselves, and `decltype(V)`
// is a reference type: `(x)`. No node for any other argument or parameter.
NodePtr stamp_designating_argument(const Node& arg, const Node& type) {
    const auto declaration = [](const Node& n) -> const Declaration* {
        const Node* leaf = n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children.back().get() : &n;
        if (leaf && leaf->kind == NodeKind::TemplateId && !leaf->children.empty()) leaf = leaf->children[0].get();
        return leaf && leaf->resolved_decl ? leaf->resolved_decl : n.resolved_decl;
    };
    const Node* const name = ast_helpers::peel_parens(&arg);
    const auto designated = [&](const Node* t) {
        for (int hop = 0; t && hop < 64; ++hop) {
            t = ast_helpers::peel_cv(t);
            const Declaration* const d = t ? declaration(*t) : nullptr;
            const Node* const target = d && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            if (!target) break;
            t = target;
        }
        return t;
    };
    const Node* const to = designated(&type);
    if (!to || !name) return nullptr;
    const auto wrap = [&](NodeKind kind, NodePtr inner) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = arg.start_loc;
        n->end_loc = arg.end_loc;
        n->children.push_back(std::move(inner));
        return n;
    };
    // `nullptr` for `int* V` is the null pointer of that type ([conv.ptr]/1, [conv.mem]/1).
    if (name->kind == NodeKind::NullPtrLit
        && (to->kind == NodeKind::PointerType || to->kind == NodeKind::MemberPointerType)) {
        auto null = wrap(NodeKind::NamedCast, deep_copy(type));
        null->keyword_id = KeywordId::StaticCast;
        null->children.push_back(deep_copy(*name));
        return null;
    }
    if (name->kind != NodeKind::NameRef && name->kind != NodeKind::QualifiedName
        && name->kind != NodeKind::TemplateId) return nullptr;
    const Declaration* const of = declaration(*name);
    if (!of || (of->kind != DeclKind::Function && (of->kind != DeclKind::Variable || of->is_template))) return nullptr;
    // `f`, a template, for `int (*V)(int)`: the function of that type ([over.over]/1).
    if (of->is_template && name->kind != NodeKind::TemplateId) {
        if (to->kind != NodeKind::PointerType || tree_has_dependent_name_ref(type)) return nullptr;
        auto selected = wrap(NodeKind::NamedCast, deep_copy(type));
        selected->keyword_id = KeywordId::StaticCast;
        selected->children.push_back(deep_copy(*name));
        return selected;
    }
    if (to->kind == NodeKind::ReferenceType) return wrap(NodeKind::ParenExpr, deep_copy(*name));
    const bool placeholder = (to->kind == NodeKind::BuiltinType && to->keyword_id == KeywordId::Auto)
        || to->kind == NodeKind::ConstrainedAutoType;
    if (!placeholder && to->kind != NodeKind::PointerType && to->kind != NodeKind::FunctionType) return nullptr;
    NodePtr object = deep_copy(*name);
    if (of->kind == DeclKind::Variable) {
        const Node* const declared = of->ast_node && of->ast_node->kind == NodeKind::VarDecl
            ? designated(ast_helpers::child_at(*of->ast_node, 0)) : nullptr;
        if (!declared || declared->kind != NodeKind::ArrayType) return nullptr;
        object = wrap(NodeKind::SubscriptExpr, std::move(object));
        auto zero = std::make_unique<Node>();
        zero->kind = NodeKind::IntegerLit;
        zero->text = "0";
        zero->start_loc = arg.start_loc;
        zero->end_loc = arg.end_loc;
        object->children.push_back(std::move(zero));
    }
    NodePtr address = wrap(NodeKind::UnaryOp, std::move(object));
    address->punct_id = PunctuatorId::Amp;
    return address;
}

NodePtr stamp_one_nttp_argument(const Node& arg, const Node& type, const target::TargetInfo& ti) {
    if (NodePtr designating = stamp_designating_argument(arg, type)) return designating;
    if (type.kind == NodeKind::MemberPointerType
        && arg.kind == NodeKind::UnaryOp && arg.punct_id == PunctuatorId::Amp) {
        // The NTTP's declared type selects an overloaded member address.
        // Keep that target in the substituted body through the ordinary
        // static-cast path, just as numeric arguments keep their type.
        auto cast = std::make_unique<Node>();
        cast->kind = NodeKind::NamedCast;
        cast->keyword_id = KeywordId::StaticCast;
        cast->start_loc = arg.start_loc;
        cast->end_loc = arg.end_loc;
        cast->children.push_back(deep_copy(type));
        cast->children.push_back(deep_copy(arg));
        return cast;
    }
    // #2605 — a floating argument is a value of the parameter's floating
    // type; a placeholder parameter's (`auto`, `C auto`, `decltype(auto)`
    // of a prvalue or of an unparenthesized name) is a value of its own.
    // The body reads that value, never the constant object it was named by.
    if (semantics::is_floating_nttp_type(type, ti))
        return semantics::fold_floating_constant_as(arg, type, ti);
    const bool placeholder =
        (type.kind == NodeKind::BuiltinType && type.keyword_id == KeywordId::Auto)
        || type.kind == NodeKind::ConstrainedAutoType;
    const bool decltype_auto = type.kind == NodeKind::DecltypeExpr && !type.children.empty()
        && type.children[0] && type.children[0]->kind == NodeKind::BuiltinType
        && type.children[0]->keyword_id == KeywordId::Auto;
    if ((placeholder || (decltype_auto && arg.kind != NodeKind::ParenExpr))
        && arg.kind != NodeKind::FloatLit) {
        if (NodePtr f = semantics::fold_floating_constant(arg, ti)) return f;
        // `decltype(V)` is the type of the value, `char` for a `const char` object.
        if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName)
            if (NodePtr value = semantics::fold_template_arg(arg, ti)) return value;
    }
    if (arg.kind == NodeKind::IntegerLit) {
        NodePtr lit = deep_copy(arg);
        // `IC<bool, 1>`, `IC<char, 65>`: the body reads `true` and `'A'`.
        const auto kind = semantics::integral_type_kind(type);
        if (kind == target::IntKind::Bool && (arg.int_value == 0 || arg.int_value == 1)) {
            lit->kind = NodeKind::BoolLit;
            lit->keyword_id = arg.int_value ? KeywordId::True : KeywordId::False;
            lit->type_modifiers = 0;
            return lit;
        }
        if (kind == target::IntKind::Char && arg.int_value >= -128 && arg.int_value <= 255) {
            static const std::string bytes = [] {
                std::string all;
                for (int c = 0; c < 256; ++c) all += static_cast<char>(c);
                return all;
            }();
            lit->kind = NodeKind::CharLit;
            lit->keyword_id = KeywordId::Char;
            lit->type_modifiers = 0;
            lit->text = std::string_view(bytes).substr(
                static_cast<unsigned char>(arg.int_value), 1);
            return lit;
        }
        if (!semantics::stamp_literal_as_type(*lit, type, ti)) return nullptr;
        return lit;
    }
    // w11-r3: a CharLit / BoolLit / enumerator / constexpr argument
    // folds to its value first, then is stamped.
    if (NodePtr value = semantics::fold_nttp_argument_as_type(arg, type, ti)) return value;
    // `constexpr E v = E::a;` for `template <E x>`: the enumerator.
    if ((arg.kind != NodeKind::NameRef && arg.kind != NodeKind::QualifiedName)
        || (type.kind != NodeKind::NameRef && type.kind != NodeKind::QualifiedName)
        || !semantics::enumeration_type_decl_named(type)) return nullptr;
    return semantics::fold_template_arg(arg, ti);
}
}  // namespace

void stamp_nttp_arguments(const std::vector<const Node*>& param_lists,
                          SubstitutionMap& mapping,
                          std::vector<NodePtr>& storage,
                          const target::TargetInfo& ti,
                          SubstitutionPackMap* packs) {
    std::unordered_set<std::string_view> seen;
    for (const Node* params : param_lists) {
        if (!params || params->kind != NodeKind::TemplateParamList) continue;
        for (const auto& tp : params->children) {
            if (!tp || tp->kind != NodeKind::TemplateNonTypeParam
                || tp->children.size() < 2 || !tp->children[0]
                || !tp->children[1]
                || tp->children[1]->kind != NodeKind::NameRef) {
                continue;
            }
            const std::string_view nm = tp->children[1]->text;
            if (!seen.insert(nm).second) continue;
            const Node* type = ast_helpers::peel_cv(tp->children[0].get());
            if (type && type->kind == NodeKind::NameRef) {
                auto tit = mapping.find(type->text);
                if (tit != mapping.end() && tit->second) {
                    type = tit->second;
                } else if (packs && packs->count(type->text)) {
                    // `template<class... Ts, Ts... vs>`: a per-element
                    // type; not rebound here.
                    continue;
                }
            }
            if (!type) continue;
            NodePtr concrete_type;
            if (type->kind == NodeKind::MemberPointerType || type->kind == NodeKind::PointerType) {
                SubstitutionResult sub = substitute(*type, mapping, ti);
                if (sub.ok && sub.tree) {
                    concrete_type = std::move(sub.tree);
                    type = concrete_type.get();
                }
            }
            auto it = mapping.find(nm);
            if (it != mapping.end() && it->second) {
                NodePtr lit = stamp_one_nttp_argument(*it->second, *type, ti);
                if (!lit) continue;
                storage.push_back(std::move(lit));
                it->second = storage.back().get();
                continue;
            }
            if (!packs || !tp->is_pack) continue;
            auto pit = packs->find(nm);
            if (pit == packs->end()) continue;
            for (const Node*& elem : pit->second) {
                if (!elem) continue;
                NodePtr lit = stamp_one_nttp_argument(*elem, *type, ti);
                if (!lit) continue;
                storage.push_back(std::move(lit));
                elem = storage.back().get();
            }
        }
    }
}


// #2141 — the type-id of the BLOCK-SCOPE alias (`using X = …;` /
// `typedef … X;` in a function body) `n` names, or null. Read on the
// alias's OWN declaration: a block-scope alias in an instance body is
// the instance's, pinned by the per-instance resolve.
const Node* block_alias_target(const Node& n) {
    if (n.kind != NodeKind::NameRef && n.kind != NodeKind::QualifiedName) {
        return nullptr;
    }
    const Declaration* d = n.resolved_decl;
    if (!d && n.kind == NodeKind::QualifiedName && !n.children.empty()
        && n.children.back()) {
        d = n.children.back()->resolved_decl;
    }
    if (!d || !d->ast_node || !d->owning_scope
        || (d->owning_scope->kind != ScopeKind::Block
            && d->owning_scope->kind != ScopeKind::Function)) {
        return nullptr;
    }
    const Node& ad = *d->ast_node;
    if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
        return ad.children[1].get();
    }
    if (ad.kind == NodeKind::TypedefDecl && !ad.children.empty()) {
        return ad.children[0].get();
    }
    return nullptr;
}

// An alias-template-id whose pattern computes its type with a
// `decltype` (`__fun_t<T, Ts...> = decltype(declval<__fun_set<…>&>()
// .__fun(declval<T>()))`, std/variant [variant.ctor]/14).
bool alias_template_body_has_decltype(const Node& tid) {
    if (!template_id_names_alias_template(tid)) return false;
    const Node& head = *tid.children[0];
    const Declaration* d = head.resolved_decl;
    if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) {
        d = head.children.back()->resolved_decl;
    }
    const Node* ad = d ? d->ast_node : nullptr;
    return ad && ad->kind == NodeKind::UsingAliasDecl
           && ad->children.size() >= 2 && ad->children[1]
           && subtree_has_decltype(*ad->children[1]);
}

// The alias target whose TYPE a `decltype` computes: the `decltype`
// itself, or an alias-template-id whose pattern is one (above). Null for
// every other target.
const Node* decltype_computed_target(const Node* tgt) {
    if (!tgt) return nullptr;
    if (tgt->kind == NodeKind::DecltypeExpr) {
        // `decltype(<lambda-expression>)` is the closure type itself
        // ([expr.prim.lambda.closure]/1), named by `lower_lambdas` before
        // any key is spelled — no instantiation computes it.
        if (tgt->children.size() == 1 && tgt->children[0]
            && tgt->children[0]->kind == NodeKind::LambdaExpr) {
            return nullptr;
        }
        return tgt;
    }
    if (tgt->kind == NodeKind::TemplateId
        && alias_template_body_has_decltype(*tgt)) {
        return tgt;
    }
    return nullptr;
}

// Does the key's own reduction answer it now? The same two reducers the
// engine's alias peel asks (`alias_reduce_hook`).
bool decltype_computed_target_answers(const Node& tgt, SymbolTable& st) {
    if (tgt.kind == NodeKind::DecltypeExpr) {
        return static_cast<bool>(reduce_decltype_template_arg(tgt, st));
    }
    NodePtr r = try_reduce_alias_template_id(tgt, st);
    if (!r) return false;
    // aliasdecl — an alias template whose pattern IS a `decltype`
    // (`same_t<T> = decltype(declv<T>())`) reduces to that `decltype`
    // with its arguments substituted. The engine's peel does not stop
    // there: `spell_arg_via_hook` spells the replacement THROUGH the
    // hook again, whose `try_reduce_decltype_arg` leg computes its type.
    // Ask that same second leg here, or a block alias naming the
    // alias-template-id (`using X = same_t<double>; W<X>::at()`) is
    // never answerable and its request is deferred pass after pass —
    // never filed. A reduction that still CONTAINS a `decltype` below
    // its root (`Box<decltype(…)>`) is not an answer.
    if (r->kind == NodeKind::DecltypeExpr) {
        return decltype_computed_target_answers(*r, st);
    }
    return !subtree_has_decltype(*r);
}

// #2141 / #2149 — a request argument that names a BLOCK-SCOPE alias
// (`using X = decltype(E<T, char, long>::fun(dv<T>())); at<X, char,
// long>::pos()` in a function or constructor template). When the key's
// reduction cannot answer the alias, the engine's peel rolls back to the
// alias's literal NAME and files a decoy (`at<X, char, long int>`) that
// is SHARED by every instance declaring an `X`, and whose body never
// sees X's type — r_2141b's recursive walker never finds it (a run-time
// hang). Two states:
//   Deferred  — the alias's type is computed by a concrete `decltype`
//               (directly or through an alias template), whose answer
//               needs classes the SAME request queue is still
//               materialising: the class the operand names and its
//               BASES, which the scan queues behind it and which carry
//               the using-declared overload set. Asked early, inference
//               either fails (the literal-name decoy) or — worse —
//               answers from the incomplete class (`E<double, 0, char,
//               short, double>` alone offers only `fun(char)`, so X read
//               `char` for a `double` argument, w113 n29). The queue
//               loops let such a request WAIT while the queue makes
//               progress, and DEFER it to the next pass (after a resolve
//               round has pinned the operand's call) if the reduction
//               still cannot answer — never the decoy.
//   Dependent — the alias's type-id still names an unbound template
//               parameter (the alias sits in a member-template PATTERN
//               that a class instance's body carries; `using X = T;` is
//               #2149's `dd::same<X, long int>`): the argument is a
//               dependent type ([temp.dep.type]) and has no key at all,
//               like every other dependent request.
// Class- and namespace-scope aliases are not this rule's: their
// spelling is the cb105 / #1029 contract of the speller.
enum class LocalAliasState { None, Deferred, Dependent };

LocalAliasState local_decltype_alias_state(const Node& n, SymbolTable& st,
                                           int hops = 0) {
    // The operand of a `decltype` written IN the argument is reduced
    // as a whole by the hook; its leaves are an expression. #1978 — a
    // CONCRETE one is the alias-template-id's disease with the alias
    // already peeled: substitution expands `fun_t<T, Ts...>` (`=
    // decltype(declval<fs<0, Ts...>&>().fun(declval<T>()))`, std/variant
    // [variant.ctor]/14) into the bare `decltype` in the instance body,
    // and the classes its operand needs complete (`fs<0, int, Str>` and
    // its bases) are queued BEHIND the request by the same scan. Asked
    // first, the hook either cannot answer (the key has no identity and
    // the request is refused for good) or answers from the INCOMPLETE
    // overload set — `fs<0, int, Str>` before its base `fs<1, Str>`
    // offers only `int fun(int)`, so a `const char*` source keyed
    // `tget<int, int, Str>`. Deferred, it waits for them, and the
    // answer is asked only once the queue is quiet (never here: an
    // early inference is the wrong answer this arm exists to avoid).
    if (n.kind == NodeKind::DecltypeExpr) {
        return decltype_computed_target(&n) && !has_dependent(n)
                   ? LocalAliasState::Deferred
                   : LocalAliasState::None;
    }
    // An alias-template-id whose pattern computes its type with a
    // `decltype` (`it_t<V>`, `it_t<T> = decltype(beg(dv<T&>()))`),
    // written in the argument itself or reached through the alias
    // arm of `scan_for_requests` (`rr_t<T> = decltype(*Box<it_t<T>>
    // ::get())` requests `Box<it_t<V>>`). It is the block alias's
    // disease one hop away: when the key's reduction cannot answer it
    // YET, the engine's peel rolls back to the alias-template-id's
    // LITERAL spelling and files the decoy `Box<it_t<V>>`, whose body
    // sees no type (a VALID `static_assert(__is_pointer(U))` fails).
    // The request is Deferred like the block alias (wait; answered
    // then, the key is the reduced type; still unanswered, the next
    // pass) — never keyed by the spelling. Its own
    // arguments are read first: a dependent block alias in them makes
    // the whole request dependent.
    if (n.kind == NodeKind::TemplateId
        && alias_template_body_has_decltype(n)) {
        for (const auto& c : n.children) {
            if (c && local_decltype_alias_state(*c, st, hops)
                         == LocalAliasState::Dependent) {
                return LocalAliasState::Dependent;
            }
        }
        // #1978 — always Deferred, answered only once the queue is
        // quiet: asked now, the operand may read a class whose bases
        // the queue has not materialised yet and answer from the
        // incomplete overload set (the bare-`decltype` arm above).
        return LocalAliasState::Deferred;
    }
    LocalAliasState out = LocalAliasState::None;
    if (const Node* tgt = hops < 4 ? block_alias_target(n) : nullptr) {
        // The scan's own two-track test: the cached flag survives
        // `substitute` verbatim, so a concrete instance copy is
        // re-checked live.
        const bool dependent =
            has_dependent(*tgt) && !args_are_concrete(*tgt);
        if (dependent) return LocalAliasState::Dependent;
        if (decltype_computed_target(tgt)) return LocalAliasState::Deferred;
        // `using Y = X;` / `using Y = W<X>;` — the chain's own
        // arguments decide.
        out = local_decltype_alias_state(*tgt, st, hops + 1);
        if (out == LocalAliasState::Dependent) return out;
    }
    for (const auto& c : n.children) {
        if (!c) continue;
        const LocalAliasState s = local_decltype_alias_state(*c, st, hops);
        if (s == LocalAliasState::Dependent) return s;
        if (s == LocalAliasState::Deferred) out = s;
    }
    return out;
}

LocalAliasState mapping_local_decltype_alias_state(
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping, SymbolTable& st) {
    LocalAliasState out = LocalAliasState::None;
    auto fold = [&](const Node* v) {
        if (!v || out == LocalAliasState::Dependent) return;
        const LocalAliasState s = local_decltype_alias_state(*v, st);
        if (s != LocalAliasState::None) out = s;
    };
    for (const auto& kv : mapping) fold(kv.second);
    for (const auto& kv : pack_mapping) {
        for (const Node* e : kv.second) fold(e);
    }
    return out;
}

// Can every `Deferred` alias the argument names be answered NOW?
bool local_decltype_alias_answerable_at(const Node& n, SymbolTable& st,
                                        int hops = 0) {
    if (n.kind == NodeKind::DecltypeExpr) {
        // #1978 — the classifier's Deferred arm for a concrete
        // `decltype` written in the argument.
        return !decltype_computed_target(&n) || has_dependent(n)
               || decltype_computed_target_answers(n, st);
    }
    // A decltype-computed alias-template-id in the argument (the
    // classifier's first arm): answered iff its reduction answers.
    if (n.kind == NodeKind::TemplateId
        && alias_template_body_has_decltype(n)) {
        return decltype_computed_target_answers(n, st);
    }
    if (const Node* tgt = hops < 4 ? block_alias_target(n) : nullptr) {
        if (const Node* dt = decltype_computed_target(tgt)) {
            return decltype_computed_target_answers(*dt, st);
        }
        if (!local_decltype_alias_answerable_at(*tgt, st, hops + 1)) {
            return false;
        }
    }
    for (const auto& c : n.children) {
        if (c && !local_decltype_alias_answerable_at(*c, st, hops)) {
            return false;
        }
    }
    return true;
}

bool local_decltype_alias_answerable(const SubstitutionMap& mapping,
                                     const SubstitutionPackMap& pack_mapping,
                                     SymbolTable& st) {
    for (const auto& kv : mapping) {
        if (kv.second && !local_decltype_alias_answerable_at(*kv.second, st)) {
            return false;
        }
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* e : kv.second) {
            if (e && !local_decltype_alias_answerable_at(*e, st)) return false;
        }
    }
    return true;
}

// `D<cv<rr<I>>>` with `using I = decltype(v.begin());`, whose arguments could not be read
// when they were substituted: the body takes the types they stand for.
void reduce_answered_arguments(SubstitutionMap& mapping, SymbolTable& st, std::vector<NodePtr>& storage) {
    for (auto& [name, bound] : mapping) {
        if (!bound || (bound->kind != NodeKind::TemplateId && bound->kind != NodeKind::QualifiedName)
            || !args_are_concrete(*bound)) continue;
        const long guesses = undecided_alias_pick_count();
        NodePtr type = deep_copy(*bound);
        reduce_inferred_alias_ids(type, st);
        if (!type || undecided_alias_pick_count() != guesses || tree_has_dependent_name_ref(*type)
            || types_equal(*type, *bound)) continue;
        type->start_loc = bound->start_loc;
        type->end_loc = bound->end_loc;
        bound = type.get();
        storage.push_back(std::move(type));
    }
}

void defer_alias_request(InstanceRegistry& registry, Request& req, const char* why = "unanswered-local-alias") {
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr,
            "[DBG-CHAIN] materialize_one defer %s %s\n", why,
            std::string(template_name_of(*req.template_id)).c_str());
    }
    InstanceRegistry::DeferredRequest d;
    d.template_decl = req.template_decl;
    d.template_id = req.owned_template_id
                        ? std::move(req.owned_template_id)
                        : deep_copy(*req.template_id);
    d.depth = req.depth;
    registry.deferred_requests().push_back(std::move(d));
}

// Does the value `n` ask a concept or a requires-expression?
bool asks_a_requirement(const Node& n) {
    if (n.kind == NodeKind::RequiresExpr) return true;
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* d = head.resolved_decl;
        if (!d && head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back())
            d = head.children.back()->resolved_decl;
        if (d && d->kind == DeclKind::Concept) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && asks_a_requirement(*c); });
}

// The initializer of the local constant that `a` names (`constexpr bool u = C<T>; S<u> s;`) if it
// asks a requirement, else null. The folds of constants do not read a concept there.
const Node* requirement_of_local_constant(const Node& a) {
    const Declaration* const d = a.kind == NodeKind::NameRef ? a.resolved_decl : nullptr;
    const Scope* const in = d && d->kind == DeclKind::Variable ? d->owning_scope : nullptr;
    if (!in || (in->kind != ScopeKind::Block && in->kind != ScopeKind::Function)) return nullptr;
    const Node* const var = d->ast_node;
    if (!var || !d->is_constexpr || var->kind != NodeKind::VarDecl || var->children.size() < 3 || !var->children[2]) return nullptr;
    return asks_a_requirement(*var->children[2]) ? var->children[2].get() : nullptr;
}

// The value arguments of `tid` with their parameters.
template<class F> void for_each_value_argument(const Node& template_decl, const Node& tid, F&& visit) {
    if (template_decl.children.empty() || !template_decl.children[0]
        || template_decl.children[0]->kind != NodeKind::TemplateParamList
        || tid.children.size() < 2 || !tid.children[1]) return;
    const auto& params = template_decl.children[0]->children;
    auto& args = const_cast<Node&>(*tid.children[1]).children;
    for (std::size_t i = 0; i < args.size() && i < params.size(); ++i)
        if (args[i] && params[i] && !params[i]->is_pack && params[i]->kind == NodeKind::TemplateNonTypeParam) visit(args[i]);
}

// `S<u>` over such a constant, and `S<C<T> ? 1 : 2>`, become `S<true>` and `S<1>` when the requirement
// has a value; what the values replace goes to `replaced`.
bool fold_args_asking_requirements(const Node& template_decl, const Node& tid, SymbolTable& st,
                                   const Node* tu_root, std::vector<NodePtr>& replaced) {
    bool changed = false;
    for_each_value_argument(template_decl, tid, [&](NodePtr& a) {
        if (!tu_root || template_arg_is_default_filled(*a)) return;
        const Node* const init = requirement_of_local_constant(*a);
        NodePtr value = init ? deep_copy(*init) : asks_a_requirement(*a) ? deep_copy(*a) : nullptr;
        if (!value || !fold_nttp_slot_to_value(value, st, tu_root)) return;
        a->live_ticket_.edited();
        std::swap(a, value);
        replaced.push_back(std::move(value));
        changed = true;
    });
    return changed;
}

// Is an argument of `tid` a requirement that has no value yet, or such a constant
// (`InstanceRegistry::note_argument_without_verdict`)?
bool argument_has_no_verdict(const Node& template_decl, const Node& tid, InstanceRegistry& registry) {
    if (registry.arguments_are_final()) return false;
    bool waits = false;
    for_each_value_argument(template_decl, tid, [&](NodePtr& a) {
        waits = waits || asks_a_requirement(*a) || requirement_of_local_constant(*a);
    });
    if (waits) registry.note_argument_without_verdict();
    return waits;
}

// Scans the body of `inst`; each request knows where it was found.
void scan_body_for_requests(Instance& inst, const std::unordered_map<std::string_view, const Node*>& templates,
                            int depth, std::deque<Request>& queue, SymbolTable& st,
                            const std::unordered_map<std::string_view, const Node*>* alias_templates,
                            std::vector<NodePtr>* alias_expanded_storage,
                            const std::unordered_map<std::string_view, const Node*>* local_templates = nullptr) {
    g_scan_waits_for_locals = false;
    const std::size_t queued = queue.size();
    scan_for_requests(*inst.tree, templates, depth, queue, st, alias_templates, alias_expanded_storage,
                      /*alias_depth=*/0, local_templates);
    for (std::size_t i = queued; i < queue.size(); ++i) queue[i].found_in = &inst;
    inst.scan_waits_for_locals = g_scan_waits_for_locals;
}

// The request is found again in the body, whose arguments the next pass reads.
void wait_for_verdict(InstanceRegistry& registry, Request& req) {
    if (req.owned_template_id) defer_alias_request(registry, req, "argument-without-verdict");
    else if (req.found_in) req.found_in->scan_waits_for_locals = true;
}

// #854 / #1201 — THE predicate. "Would filing this request produce a
// registry key that still names an unbound template parameter?"
//
// It is deliberately PUBLIC and deliberately the only one: every site
// that RAISES an instantiation request asks it BEFORE asking, and
// `materialize_one` asks it again as an ASSERTION (a `true` there is
// an internal invariant violation, not a user error). Two predicates
// for one question is what let the #854 gate refuse silently, once per
// request, 75 701 times over the unit corpus alone — every one of them
// a call resolved inside an UNINSTANTIATED PRIMARY body, where the
// deduced mapping binds one of the primary's own parameters. Such a
// call has no answer yet: the per-instance resolve picks it again with
// concrete arguments, and materialising it now files a decoy under a
// key naming an unbound parameter, which no use site can ever find.
//
// See the #854 comment on `materialize_one` for the shape that
// motivated the gate and for what SCOPE 2's retirement measured.
bool request_key_is_dependent(const SubstitutionMap& mapping,
                              const SubstitutionPackMap& pack_mapping) {
    for (const auto& kv : mapping) {
        if (kv.second && !args_are_concrete(*kv.second)) return true;
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* elem : kv.second) {
            if (elem && !args_are_concrete(*elem)) return true;
        }
    }
    return false;
}

// CB-212: a tree is "fully reduced" when it carries no
// QualifiedName whose preceding sibling is a TemplateId (those
// are unresolved `typename TID::member` qname-member shapes) AND
// no NameRef/QualifiedName-headed TemplateId whose head NameRef
// resolves to a template UsingAliasDecl (those are unreduced
// alias-template TIDs). Partial reductions would leave the
// registry keyed under a non-canonical spelling
// (`decay<int>::type`) distinct from BOTH the alias form
// (`decay_t<int>`) and the underlying class form (`int`),
// fragmenting downstream class lookup.
namespace {
// #1029 — `reducible_st` is the escape valve for the ONE case where an
// unreduced alias-template TID is NOT a decoy: when the caller is about
// to hand this tree back to the CB-212 hook, whose `spell_arg_via_hook`
// re-runs every TemplateId ARG through the hook recursively. An arg
// `try_reduce_alias_template_id` can reduce therefore never reaches the
// key verbatim, and rejecting the whole tree for it kept the decoy
// instead (`template<class T, class D = DelA<T>> struct Box;` filled to
// `Box<N1, DelA<N1>>` was refused, so `NP = Box<N1>` stayed a second
// key). `try_reduce_alias_template_id` already proves its own output
// fully reduced, so accepting only what it CAN reduce is exact rather
// than a blanket relaxation. Left null (the default) the check is the
// strict pre-#1029 one — the qname-member arm stays strict in BOTH
// modes, because nothing downstream re-reduces `decay<int>::type`.
//
// aliasdecl2 — a `decltype` OPERAND is an expression, never a
// spelling, so it is not judged: the speller's DecltypeExpr arm writes
// no operand token (it spells a named variable's declared type, a
// closure's name, or the type the hook's `try_reduce_decltype_arg` leg
// infers — else it refuses), so an alias-template-id or a
// `Cls<T>::member` inside the operand can never reach a key verbatim.
// Judging it refused `same_t<double>` (`= decltype(declv<decay_t<T>>
// ())`) for the `decay_t<double>` in its operand — although
// `infer_decltype_type` reads that operand as `double` exactly as it
// does the same `decltype` written out — so a request naming it was
// never keyed (std/variant's `__fun_t`, `decay_t<T>` in `__fun_set`).
bool tree_is_fully_reduced(const Node& n, SymbolTable* reducible_st) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    if (n.kind == NodeKind::QualifiedName && !names_member_class(n)) {
        for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
            if (n.children[i]
                && n.children[i]->kind == NodeKind::TemplateId) {
                if (reducible_st && names_type_of_instance(n, *reducible_st)) break;
                return false;
            }
        }
    }
    if (n.kind == NodeKind::TemplateId
        && !n.children.empty()
        && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* d = nullptr;
        if (head.kind == NodeKind::NameRef) {
            d = head.resolved_decl;
        } else if (head.kind == NodeKind::QualifiedName
                   && !head.children.empty()
                   && head.children.back()) {
            d = head.resolved_decl;
            if (!d) d = head.children.back()->resolved_decl;
        }
        if (d && d->ast_node
            && d->ast_node->kind == NodeKind::UsingAliasDecl
            && d->template_decl_node) {
            if (!reducible_st) return false;
            if (!try_reduce_alias_template_id(n, *reducible_st)) return false;
            // The reduced form is fully reduced by construction; the
            // unreduced children below are never what gets spelled.
            return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && !tree_is_fully_reduced(*c, reducible_st)) return false;
    }
    return true;
}

bool tree_is_fully_reduced(const Node& n) {
    return tree_is_fully_reduced(n, nullptr);
}

NodePtr try_reduce_alias_template_id_impl(const Node& tid,
                                          SymbolTable& st,
                                          int depth,
                                          bool allow_partial = false);

// C-5 (instance-aliases.md §4) — the depth-8 budget below used to be
// SILENT: the reduction just failed, and every caller then spelled the
// alias template-id VERBATIM, i.e. minted exactly the primary-vocabulary
// decoy key this family exists to remove. The cut latches here; the CB-212
// hook below turns the latch into `canonical::kAliasDepthExceeded`, a
// spelling no registered key can match, so the lookup MISSES loudly.
// One latch, not a return channel, because the budget is spent deep inside
// the recursion while only the hook's caller can act on it.
//
// The budget is KEPT rather than deleted, and the measurement is why:
// instrumented over the whole tests/std/ranges corpus the deepest
// recursion reached is 3 of 8, and two synthetic chains written to force
// it (25 direct `using A_k = A_{k-1}<T>;` hops; 12
// `using A_k = typename W_k<T>::type;` qname hops) recurse to depth 0 —
// earlier reductions collapse them before this function sees a nested
// alias TID. That is headroom, not a proof of unreachability, so the cut
// stays; being loud is what makes a future breach findable.
bool g_alias_tid_depth_cut = false;

}  // namespace

// c6f4 (#1496 family 4) — [temp.dep.candidate]: the non-ADL half of a
// DEPENDENT unqualified call in a template's pattern is found by
// lookup at the DEFINITION context. For an alias template that call
// sits in its type-id (`template<class T> using iterator_t =
// decltype(ranges::begin(declval<T&>()));`), where the resolver
// deliberately leaves `declval<T&>` unbound — the callee depends on
// `T`. Every expansion is a COPY taken out of that context: into a
// use site's tree (`fold_variable_templates` / `build_mapping` write
// it in place) or into a transient node the registry key or the IR
// type lowerer reduces with no scope at all. From there ordinary
// lookup starts in the WRONG namespace (`main` cannot see `std::
// declval` unqualified), and a scope-less `infer_type` has only the
// pins to go on — so `iterator_t<vector<int>>` denoted no type, and
// with it `range_difference_t<V>` (the `count_` / `n` of every
// `take_view` / `drop_view` instance) and `iterator_traits<…>::
// difference_type`.
//
// Bind such a callee here, in the alias's own scope, exactly when the
// definition context is the WHOLE answer: the call has no arguments,
// so argument-dependent lookup has no associated entities to add
// ([basic.lookup.argdep]/2), and lookup finds exactly ONE function
// (template) — an overload set is left to the picker. The pin is the
// same datum `mark_dependent_names` leaves on a non-dependent call,
// and the one a moved copy's inference already trusts
// (`infer_decltype_type`'s scope-less retry). An already-pinned call is
// untouched; a qualified callee is looked up the same way, qualified,
// from the same scope (#1601 below adds the call with arguments).
//
// Only inside an UNEVALUATED `decltype` operand: the pin names the
// function TEMPLATE, which is all type inference needs (explicit
// arguments + deduction, `infer_type`'s pinned-call arm) but not what
// an evaluated call must bind to — its instance is the picker's to
// choose and materialise.
namespace {
// Same node shape: kind, spelling and children, recursively.
bool same_shape(const Node& a, const Node& b) {
    if (a.kind != b.kind || a.text != b.text || a.keyword_id != b.keyword_id
        || a.punct_id != b.punct_id || a.children.size() != b.children.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node* x = a.children[i].get();
        const Node* y = b.children[i].get();
        if (!x || !y) {
            if (x != y) return false;
            continue;
        }
        if (!same_shape(*x, *y)) return false;
    }
    return true;
}

// #2983 — `same_shape` for two TYPES: `long` and `int` are one
// BuiltinType keyword apart only in `type_modifiers`, and an array
// bound lives in an IntegerLit's `int_value`.
bool same_type_node(const Node& a, const Node& b) {
    if (a.kind != b.kind || a.text != b.text || a.keyword_id != b.keyword_id
        || a.punct_id != b.punct_id || a.type_modifiers != b.type_modifiers
        || a.int_value != b.int_value
        || a.is_global_qualified != b.is_global_qualified
        || a.children.size() != b.children.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node* x = a.children[i].get();
        const Node* y = b.children[i].get();
        if (!x || !y) {
            if (x != y) return false;
            continue;
        }
        if (!same_type_node(*x, *y)) return false;
    }
    return true;
}

// #1676 — the call operator of the closure behind the COPY `le` of an
// immediately-invoked lambda that an alias expansion took out of its
// definition, looked up by the closure tag from `def_scope` (the
// alias's own scope, where `lower_lambdas` parked the closure; a use
// site in another namespace cannot see it). Every specialization of the
// alias has its own closure type ([temp.alias]); the ONE closure
// `lower_lambdas` built from the pattern stands in for this copy's only
// when the copy is that closure's lambda — nothing in it depended on
// the alias's parameters, so substitution left the copy's parameters
// and body exactly the operator's (an `auto` parameter excepted: the
// closure spells it as its invented template parameter). Otherwise the
// call stays unbound, as before: a closure built from `T{}` with the
// template's `T` out of reach would bind a different `T` silently.
const Declaration* iife_operator_at_definition(const Node& le,
                                               const Scope* def_scope,
                                               const SymbolTable& st) {
    if (le.text.empty() || !def_scope || le.children.empty()
        || !le.children[0] || le.children[0]->kind != NodeKind::CaptureList
        || !le.children[0]->children.empty() || !le.children.back()) {
        return nullptr;
    }
    LookupRequest req;
    req.path = {le.text};
    req.from_scope = const_cast<Scope*>(def_scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
    const Declaration* cls = res.candidates.front();
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node
        || !is_closure_class_decl(*cls->ast_node) || !cls->introduced_scope) {
        return nullptr;
    }
    const auto* hit =
        cls->introduced_scope->find_direct(std::string_view("operator()"));
    if (!hit || hit->size() != 1) return nullptr;
    const Declaration* op = hit->front();
    if (!op || op->kind != DeclKind::Function || !op->ast_node
        || op->ast_node->kind != NodeKind::FuncDef
        || op->ast_node->children.size() < 4) {
        return nullptr;
    }
    const Node& fd = *op->ast_node;
    // The lambda's parameter list, written return type and body.
    const Node* params = nullptr;
    const Node* written_ret = nullptr;
    for (std::size_t i = 1; i + 1 < le.children.size(); ++i) {
        if (le.children[i] && le.children[i]->kind == NodeKind::ParamList) {
            params = le.children[i].get();
            if (i + 2 < le.children.size()) {
                written_ret = le.children[i + 1].get();
            }
            break;
        }
    }
    if (!params || !fd.children[2]
        || fd.children[2]->kind != NodeKind::ParamList
        || params->children.size() != fd.children[2]->children.size()) {
        return nullptr;
    }
    for (std::size_t i = 0; i < params->children.size(); ++i) {
        const Node* p = params->children[i].get();
        const Node* q = fd.children[2]->children[i].get();
        if (!p || !q || p->kind != q->kind) return nullptr;
        if (p->kind != NodeKind::ParamDecl || p->children.size() != q->children.size()) {
            if (!same_shape(*p, *q)) return nullptr;
            continue;
        }
        for (std::size_t k = 0; k < p->children.size(); ++k) {
            const Node* x = p->children[k].get();
            const Node* y = q->children[k].get();
            if (!x || !y) {
                if (x != y) return nullptr;
                continue;
            }
            if (k == 0 && ast_helpers::is_auto_builtin(*x)) continue;
            if (!same_shape(*x, *y)) return nullptr;
        }
    }
    if (written_ret && written_ret->kind != NodeKind::RequiresClause
        && (!fd.children[0] || !same_shape(*written_ret, *fd.children[0]))) {
        return nullptr;
    }
    if (!fd.children.back() || !same_shape(*le.children.back(), *fd.children.back())) {
        return nullptr;
    }
    return op;
}

// #2983 — the names lambda `le` declares itself: its parameters and
// every variable its body declares, each with its declaration. False
// when the body declares anything else (a local class, alias, enum,
// function, structured binding, using-declaration) or holds a nested
// lambda — a name the deduction below cannot see past.
using OwnNames = std::vector<std::pair<std::string_view, const Node*>>;
bool collect_lambda_own_names(const Node& n, bool is_body, OwnNames& out) {
    switch (n.kind) {
    case NodeKind::LambdaExpr:
    case NodeKind::ClassDecl:
    case NodeKind::EnumDecl:
    case NodeKind::UsingAliasDecl:
    case NodeKind::TypedefDecl:
    case NodeKind::UsingDecl:
    case NodeKind::UsingDirective:
    case NodeKind::StructuredBindingDecl:
    case NodeKind::FuncDecl:
        if (is_body) return false;
        break;
    case NodeKind::VarDecl:
    case NodeKind::ParamDecl:
        if (n.children.size() >= 2 && n.children[1]
            && n.children[1]->kind == NodeKind::NameRef) {
            out.emplace_back(n.children[1]->text, &n);
        }
        break;
    default:
        break;
    }
    for (const auto& c : n.children) {
        if (c && !collect_lambda_own_names(*c, true, out)) return false;
    }
    return true;
}

bool names_any_of(const Node& n, const OwnNames& names) {
    if (n.kind == NodeKind::NameRef) {
        for (const auto& [name, decl] : names) {
            if (name == n.text) return true;
        }
    }
    for (const auto& c : n.children) {
        if (c && names_any_of(*c, names)) return true;
    }
    return false;
}

void collect_return_stmts(const Node& n, std::vector<const Node*>& out) {
    if (n.kind == NodeKind::ReturnStmt) out.push_back(&n);
    for (const auto& c : n.children) {
        if (c) collect_return_stmts(*c, out);
    }
}

// #2983 — an alias template's immediately-invoked lambda with a DEDUCED
// return that names the alias's parameters (lower_lambdas.cpp
// `collect_lambdas_naming` marks it `iife_return_per_specialization`):
// every specialization has a closure type of its own ([temp.alias]/2),
// and the one built from the pattern reads its `T` at namespace scope.
// Its copy `le`, taken out of the alias's definition by substitution,
// is typed here instead, in the definition's scope `def_scope`, and the
// caller drops the copy's closure only when this returns true (the
// type was written in): the call operator's return type
// is deduced from its `return`s ([expr.prim.lambda.closure]/7,
// [dcl.spec.auto.general]/3), so the type their operands agree on,
// decayed as for `auto`, is written into the copy as its trailing
// return type, which deduce.cpp
// `closureless_iife_written_return` reads. `e` may not name anything the
// lambda declares (its parameters, its body's variables) — the
// definition's scope cannot see those — except when `e` IS such a name,
// declared once with a written type that is not a placeholder: that type
// is `e`'s ([expr.prim.id.unqual]/3) — or with a bare `auto` and an
// initializer naming nothing the lambda declares, whose type it takes.
// Any other shape (no `return`, a
// bare `return;`, `return`s that disagree, a local class, a nested
// lambda, a capture, a `return` reading a local) returns false and is
// left as it was: with its closure, the pattern's answer, as before.
bool stamp_closureless_iife_return(Node& le, const Scope* def_scope,
                                   SymbolTable& st) {
    if (le.keyword_id == KeywordId::Static
        || le.children.size() < 3 || !le.children[0]
        || le.children[0]->kind != NodeKind::CaptureList
        || !le.children[0]->children.empty() || !le.children[1]
        || le.children[1]->kind != NodeKind::ParamList
        || !le.children.back()
        || le.children.back()->kind != NodeKind::Block) {
        return false;
    }
    for (std::size_t i = 2; i + 1 < le.children.size(); ++i) {
        const Node* k = le.children[i].get();
        if (!k || (k->kind != NodeKind::RequiresClause
                   && k->kind != NodeKind::NoexceptSpec)) {
            return false;  // a written return type, or an unknown shape
        }
    }
    const Node& params = *le.children[1];
    for (const auto& p : params.children) {
        if (!p || p->kind != NodeKind::ParamDecl || p->children.empty()
            || !p->children[0] || p->keyword_id == KeywordId::This
            || type_contains_auto_anchor(*p->children[0])) {
            return false;
        }
    }
    const Node& body = *le.children.back();
    OwnNames own;
    if (!collect_lambda_own_names(params, false, own)
        || !collect_lambda_own_names(body, true, own)) {
        return false;
    }
    std::vector<const Node*> returns;
    collect_return_stmts(body, returns);
    NodePtr deduced;
    for (const Node* r : returns) {
        if (r->children.empty() || !r->children[0]) return false;
        const Node& e = *r->children[0];
        // Only the TYPE is asked, as of a `decltype` operand: an unpinned
        // call (`h(long{})`) answers through the unevaluated ranker.
        auto type_of = [&](const Node& x) -> NodePtr {
            if (names_any_of(x, own)) return nullptr;
            UnevaluatedOperandScope unevaluated(def_scope);
            return infer_type(x, st, def_scope, nullptr);
        };
        NodePtr t;
        if (e.kind == NodeKind::NameRef && names_any_of(e, own)) {
            const Node* decl = nullptr;
            int seen = 0;
            for (const auto& [name, d] : own) {
                if (name == e.text) {
                    decl = d;
                    ++seen;
                }
            }
            const Node* written =
                seen == 1 && decl && !decl->children.empty()
                    ? decl->children[0].get() : nullptr;
            const Node* bare = written;
            if (bare && bare->kind == NodeKind::QualifiedType
                && bare->children.size() == 1) {
                bare = bare->children[0].get();
            }
            if (written && !type_contains_auto_anchor(*written)) {
                t = deep_copy(*written);
            } else if (bare && ast_helpers::is_auto_builtin(*bare)
                       && decl->kind == NodeKind::VarDecl
                       && decl->children.size() == 3 && decl->children[2]) {
                // `auto v = init;` / `auto v{init};`: `v` has the type
                // of `init`, decayed ([dcl.type.auto.deduct]/2) — and so
                // does the `return v;`, decayed again.
                const Node* init = decl->children[2].get();
                if (init->kind == NodeKind::InitList) {
                    init = init->children.size() == 1
                        ? init->children[0].get() : nullptr;
                }
                if (init) t = type_of(*init);
            }
        } else {
            t = type_of(e);
        }
        if (!t || type_contains_auto_anchor(*t)) return false;
        t = decay_auto_inference(std::move(t));
        if (!t || t->kind == NodeKind::DecltypeExpr) return false;
        // [dcl.spec.auto.general]/12: every `return` deduces the same
        // type; a disagreement (or an `if constexpr` this copy cannot
        // decide between) leaves the call untyped.
        if (deduced && !same_type_node(*deduced, *t)) return false;
        if (!deduced) deduced = std::move(t);
    }
    if (!deduced) return false;
    NodePtr t = std::move(deduced);
    le.children.insert(le.children.begin() + 2, std::move(t));
    return true;
}

void bind_zero_arg_calls_walk(Node& n, const Scope* def_scope,
                              SymbolTable& st, bool unevaluated) {
    // #1601 — a `sizeof` operand is unevaluated too ([expr.sizeof]/1).
    const bool inner = unevaluated || n.kind == NodeKind::DecltypeExpr
                       || n.kind == NodeKind::SizeofExpr;
    for (auto& c : n.children) {
        if (c) bind_zero_arg_calls_walk(*c, def_scope, st, inner);
    }
    if (!unevaluated) return;
    if (n.kind != NodeKind::CallExpr || n.resolved_decl) return;
    if (n.children.size() < 2 || !n.children[0] || !n.children[1]) return;
    if (n.children[1]->kind != NodeKind::ArgList) return;
    // #1601 — a call WITH arguments: ordinary lookup still happens at
    // the definition ([temp.dep.candidate]) and ADL is added at the use
    // site, so the NAME is bound here (never the call — its target
    // depends on the arguments and is the picker's) when the definition
    // finds ONE entity; overload.cpp `resolve_callee` then keeps that
    // binding's candidate set when the use site cannot see it. The
    // entity may be a function or an OBJECT whose class has an
    // `operator()` (a niebloid, `inline constexpr F f{}`; ADL does not
    // apply to it, [basic.lookup.argdep]/3).
    const bool has_args = !n.children[1]->children.empty();
    // #1676 — an immediately-invoked LAMBDA, `decltype([] { return
    // h(0); }())`: no name, so the definition's answer is the closure
    // the lambda was given (`lower_lambdas` parks it in the alias's
    // namespace, where the copy's tag is looked up), whatever the
    // arguments — a closure has one call operator.
    if (const Node* le = ast_helpers::peel_parens(n.children[0].get());
        le && le->kind == NodeKind::LambdaExpr) {
        // #2983 — a marked copy is typed from its own `return`s and
        // drops the pattern's closure only when that succeeds.
        if (le->iife_return_per_specialization && !le->text.empty()
            && stamp_closureless_iife_return(const_cast<Node&>(*le),
                                             def_scope, st)) {
            const_cast<Node&>(*le).text = {};
            return;
        }
        if (const Declaration* op = iife_operator_at_definition(*le, def_scope,
                                                                 st)) {
            n.resolved_decl = const_cast<Declaration*>(op);
        }
        return;
    }
    Node& callee = *n.children[0];
    Node* name = &callee;
    if (callee.kind == NodeKind::TemplateId) {
        if (callee.children.empty() || !callee.children[0]) return;
        name = callee.children[0].get();
    }
    LookupRequest req;
    req.from_scope = const_cast<Scope*>(def_scope);
    req.kind = LookupKind::Ordinary;
    if (name->kind == NodeKind::NameRef) {
        if (is_global_qualified_name(*name)) return;
        req.path = {name->text};
    } else if (name->kind == NodeKind::QualifiedName) {
        // c1 (#1620 residue) — a QUALIFIED callee (`ns::dv<T&>()`,
        // `std::declval<V&>()`, `ranges::begin(…)`) is bound at the
        // definition exactly like an unqualified one, and with less
        // doubt: a qualified name is never a dependent name
        // ([temp.dep.general]/2 names only an unqualified-id), so its
        // lookup ([basic.lookup.qual]) happens in the definition context
        // and ADL never adds to it ([basic.lookup.argdep]/1). Skipping
        // it left `decltype(*ns::dv<T&>())` in an alias unbound once the
        // alias was expanded outside its namespace: the copy reached a
        // scope-less `infer_type` with no pin, so a template member
        // returning the alias lowered with NO return type while the
        // unqualified spelling was typed. Only a path of plain names
        // (`Cls<T>::f` has a dependent qualifier — the picker's).
        for (const auto& c : name->children) {
            if (!c || c->kind != NodeKind::NameRef || c->is_dependent) {
                return;
            }
            req.path.push_back(c->text);
        }
        if (req.path.size() < 2) return;
        apply_global_qualifier(st, *name, req);
    } else {
        return;
    }
    // #1601 r2 — the lookup is the DEFINITION's: a declaration written
    // after the alias is not declared there yet ([basic.scope.pdecl]).
    // The copy carries the definition's `tu_order` (NodePayload), so
    // the call node itself is the point; a later overload in the
    // ARGUMENT's namespace is ADL's, added at the use site.
    LookupResult res = lookup_visible_at(st, req, n.tu_order);
    if (res.is_ambiguous) return;
    // Name lookup finds the template, never its specializations
    // ([temp.spec]/5): the instances this TU already materialised
    // (`declval<Vec&>`, filed in the same scope under the same name
    // with `is_specialization` set) are not further candidates.
    std::vector<const Declaration*> found;
    if (has_args && res.candidates.size() == 1
        && (!name->resolved_decl || name->resolved_decl == res.candidates[0])
        && res.candidates[0] && res.candidates[0]->kind == DeclKind::Variable
        && res.candidates[0]->owning_scope
        && (res.candidates[0]->owning_scope->kind == ScopeKind::Namespace
            || res.candidates[0]->owning_scope->kind == ScopeKind::Global)) {
        name->resolved_decl = res.candidates[0];
        // The resolver replaces the pin by the object's `operator()`; a later
        // round finds the object again here, not another `f` of the use site.
        if (name->kind == NodeKind::NameRef && !name->ordinary_lookup_scope)
            name->ordinary_lookup_scope = def_scope;
        return;
    }
    for (const Declaration* cd : res.candidates) {
        if (!cd || cd->is_specialization) continue;
        if (cd->kind != DeclKind::Function) return;  // not a call to a
                                                     // function (set)
        if (std::find(found.begin(), found.end(), cd) == found.end()) {
            found.push_back(cd);
        }
    }
    // c6f4b r2 (R4a-a) — [basic.def]/1: several DECLARATIONS of ONE
    // function are one candidate, not an overload set. std declares
    // `declval` twice (std/utility, std/type_traits); counting
    // Declarations left every std alias's `declval<V&>()` unbound. The
    // collapse is overload resolution's own (`filter_functions` →
    // `drop_forward_redeclarations`), so this walker and the picker
    // agree on what "one function" means; a genuine overload set still
    // survives it and stays the picker's.
    std::vector<const Declaration*> entity = found;
    collapse_function_redeclarations(entity, &n);
    if (entity.size() != 1 || !entity[0]->ast_node) return;
    const Declaration* only = entity[0];
    // c6f4b r2 (R4a-b) — the callee NAME may already carry a pin (the
    // resolver binds a non-dependent name in the pattern) while the
    // CALL does not; `infer_type`'s pinned-call arm reads the CALL's.
    // Pin the call too — to the name's own declaration when it is one
    // of the declarations of this one entity, never to anything else
    // (a name pinned to a specialization or to an unrelated entity is
    // left alone).
    if (has_args) {
        if (!name->resolved_decl) {
            name->resolved_decl = const_cast<Declaration*>(only);
        }
        return;
    }
    if (name->resolved_decl) {
        const Declaration* pinned = name->resolved_decl;
        if (std::find(found.begin(), found.end(), pinned) == found.end()) {
            return;
        }
        n.resolved_decl = const_cast<Declaration*>(pinned);
        return;
    }
    name->resolved_decl = const_cast<Declaration*>(only);
    n.resolved_decl = const_cast<Declaration*>(only);
}
}  // namespace

void bind_zero_arg_calls_at_definition(Node& n, const Scope* def_scope,
                                       SymbolTable& st) {
    bind_zero_arg_calls_walk(n, def_scope, st, /*unevaluated=*/false);
}

namespace {

bool names_member_of_decltype(const Node& n) {
    if (n.kind == NodeKind::QualifiedName && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::DecltypeExpr) return true;
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_member_of_decltype(*c); });
}

void reduce_nested_aliases(Node& n, SymbolTable& st, int depth) {
    for (auto& c : n.children) {
        if (!c || c->kind == NodeKind::DecltypeExpr) continue;
        reduce_nested_aliases(*c, st, depth);
        NodePtr r = c->kind == NodeKind::QualifiedName ? try_reduce_qname_member(*c, st)
            : c->kind == NodeKind::TemplateId
                ? try_reduce_alias_template_id_impl(*c, st, depth + 1, false) : nullptr;
        // `ir<R>::dt` with `ir` a `decltype`: `decltype(…)::dt` has no reader.
        if (r && !names_member_of_decltype(*r) && !(n.kind == NodeKind::QualifiedName && r->kind == NodeKind::DecltypeExpr)) c = std::move(r);
    }
}

// The ids of alias templates that have no type yet, within one question (deduce.h, `DecltypeAnswersKept`):
// each concept on the way to `range_difference_t<V>` asks for `remove_reference_t<iterator_t<V>>` again.
struct AliasRefusals {
    struct Open {
        bool waits = false, guesses = false;   // as in the answers of `infer_decltype_type`
    };
    const SymbolTable* st = nullptr;
    unsigned long question = 0;
    std::size_t instances = 0;
    std::unordered_map<std::string, Open> known;
};
thread_local AliasRefusals t_alias_refusals;

// Where the operands in `n` were written.
void append_operand_scopes(const Node& n, std::string& key) {
    if (n.kind == NodeKind::DecltypeExpr)
        key += std::to_string(reinterpret_cast<std::uintptr_t>(n.decltype_definition_scope)) + '@' + std::to_string(n.tu_order) + ',';
    for (const auto& c : n.children)
        if (c) append_operand_scopes(*c, key);
}

// Keeps that `tid` has no type, unless `answered` is set, if nothing cut the search for it short.
class AliasRefusal {
public:
    AliasRefusal(const Node& tid, const SymbolTable& st, int depth, bool allow_partial)
        : st_(st), key_(std::to_string(tid.tu_index) + (depth == 0 ? ":0" : ":n") + (allow_partial ? 'p' : '-')
                        + (decltype_answer_being_reduced() ? 'r' : '-')
                        + std::to_string(reinterpret_cast<std::uintptr_t>(current_substitution_scope())) + ':') {
        append_node_shape(tid, key_);
        append_operand_scopes(tid, key_);
        AliasRefusals& kept = t_alias_refusals;
        if (kept.st == &st && kept.question == DecltypeAnswersKept::question() && kept.instances == instances()) return;
        kept.known.clear();
        kept.st = &st;
        kept.question = DecltypeAnswersKept::question();
        kept.instances = instances();
    }
    ~AliasRefusal() {
        AliasRefusals& kept = t_alias_refusals;
        if (!answered && cuts_ == cut_evaluation_count() && events_ == canonical::spell_event_count()
            && kept.question == DecltypeAnswersKept::question() && kept.instances == instances())
            kept.known.emplace(std::move(key_), AliasRefusals::Open{waits_ != class_requests_waited_for(),
                                                                    guesses_ != undecided_alias_pick_count()});
    }
    AliasRefusal(const AliasRefusal&) = delete;
    AliasRefusal& operator=(const AliasRefusal&) = delete;

    bool known() {
        const auto hit = t_alias_refusals.known.find(key_);
        if (hit == t_alias_refusals.known.end()) return false;
        if (hit->second.waits) note_class_request_waited_for();
        if (hit->second.guesses) note_undecided_alias_pick();
        return answered = true;
    }
    bool answered = false;

private:
    std::size_t instances() const { return st_.instance_registry() ? st_.instance_registry()->entries().size() : 0; }
    const SymbolTable& st_;
    std::string key_;
    const long cuts_ = cut_evaluation_count(), waits_ = class_requests_waited_for(), guesses_ = undecided_alias_pick_count();
    const std::uint64_t events_ = canonical::spell_event_count();
};

NodePtr try_reduce_alias_template_id_impl(const Node& tid,
                                          SymbolTable& st,
                                          int depth,
                                          bool allow_partial) {
    if (depth > 8) {
        g_alias_tid_depth_cut = true;
        canonical::note_alias_depth_cut(
            "try_reduce_alias_template_id (depth 8)",
            tid.children.empty() || !tid.children[0]
                ? std::string_view{}
                : tid.children[0]->text);
        return nullptr;
    }
    if (tid.kind != NodeKind::TemplateId) return nullptr;
    if (tid.children.size() < 2) return nullptr;
    const Node& head = *tid.children[0];
    const Declaration* d = nullptr;
    if (head.kind == NodeKind::NameRef) {
        d = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()) {
        d = head.resolved_decl;
        if (!d) d = head.children.back()->resolved_decl;
    }
    // A member alias template of a class with no instance yet.
    SubstitutionResult sub;
    if (const Declaration* const member = member_alias_template_of_class_template(tid, st)) {
        sub.tree = args_are_concrete(tid) ? expand_member_alias_template(tid, st) : nullptr;
        if (!sub.tree) return nullptr;
        sub.ok = true;
        d = member;
    }
    const bool expanded = sub.tree != nullptr;
    if (!d || !d->ast_node) return nullptr;
    if (d->ast_node->kind != NodeKind::UsingAliasDecl) return nullptr;
    if (!d->template_decl_node) return nullptr;
    const Node& tdecl = *d->template_decl_node;
    if (tdecl.kind != NodeKind::TemplateDecl
        || tdecl.children.size() < 2) return nullptr;
    const Node& ad = *d->ast_node;
    if (ad.children.size() < 2 || !ad.children[1]) return nullptr;
    // One id is asked about thousands of times (`iterator_t<const array&>`):
    // a type found stays the type until another instance is known.
    const InstanceRegistry* const registry = st.instance_registry();
    std::string key;
    if (!allow_partial && registry && args_are_concrete(tid) && !subtree_has_decltype(tid)) {
        if (st.reduced_alias_ids_instances != registry->entries().size()) {
            st.reduced_alias_ids.clear();
            st.reduced_alias_ids_instances = registry->entries().size();
        }
        key = (depth == 0 ? "0:" : "n:") + std::to_string(tid.tu_index) + ':';
        semantics::append_structural_key(tid, key);
        if (const auto known = st.reduced_alias_ids.find(key); known != st.reduced_alias_ids.end())
            return deep_copy(*known->second);
    }
    const DecltypeAnswersKept one_question;
    AliasRefusal refusal(tid, st, depth, allow_partial);
    if (refusal.known()) return nullptr;
    const long undecided_before = g_undecided_alias_picks;
    // CB-212: own a private deep_copy of the input so the
    // mapping pointers we hand to `substitute` outlive any
    // transient caller node. `build_mapping` registers the
    // resulting TemplateId's address into the file-scope
    // `default_filled_tids()` set; track those insertions and
    // erase them on return so the global set never carries
    // dangling pointers into freed memory (the
    // `is_default_filled` lookup is otherwise non-
    // deterministically wrong when a later allocation happens
    // to reuse one of those freed addresses).
    NodePtr tid_owned = deep_copy(tid);
    if (!tid_owned) return nullptr;
    DefaultFillScratch scratch{tid_owned.get()};
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    if (!expanded) {
        if (!build_mapping(tdecl, *tid_owned, mapping, pack_map, st)) return nullptr;
        sub = substitute(*ad.children[1], mapping, pack_map, st.target_info());
    }
    if (!sub.ok || !sub.tree) return nullptr;
    if (!expanded && d->owning_scope) {
        bind_zero_arg_calls_at_definition(*sub.tree, d->owning_scope, st);
    }
    fold_intrinsic_template_args(*sub.tree, st);
    // Reduce qname-member shapes: the typical alias-template
    // body is `typename Cls<T>::type` and the substituted result
    // is `typename Cls<concrete>::type`, which
    // `try_reduce_qname_member` resolves to the actual type via
    // the matching spec / primary body.
    if (sub.tree->kind == NodeKind::QualifiedName) {
        if (NodePtr q = try_reduce_qname_member(*sub.tree, st)) {
            sub.tree = std::move(q);
        }
    }
    // CB-212: chain-reduce when the qname-reduce result is itself
    // an alias-template TID (`remove_cvref_t<T>` → `typename
    // remove_cvref<T>::type` → `using type = remove_cv_t<remove_
    // reference_t<T>>` — another alias TID). Bounded by `depth`
    // so a pathological self-reference can't loop. Now safe to
    // recurse: the `try_reduce_qname_member` UAF fix
    // (`mapping_storage` move into call scope) makes the
    // underlying reduction deterministic.
    if (sub.tree
        && sub.tree->kind == NodeKind::TemplateId) {
        if (NodePtr inner = try_reduce_alias_template_id_impl(
                *sub.tree, st, depth + 1, allow_partial)) {
            sub.tree = std::move(inner);
        }
        // #3366 — `make_index_sequence<2>` is `integer_sequence<size_t, 0, 1>`.
        if (sub.tree->kind == NodeKind::TemplateId && !sub.tree->children.empty()
            && sub.tree->children[0]
            && sub.tree->children[0]->text == "__make_integer_seq" && st.tu_root())
            expand_integer_seq(sub.tree, st, st.tu_root());
    }
    // The same for the ids and members inside the arguments: `at<ra<U>>`
    // with `ra` another alias template (#1751).
    if (sub.tree && !allow_partial && args_are_concrete(tid)) reduce_nested_aliases(*sub.tree, st, depth);
    // Commit only on a FULLY reduced shape: a `decay<int>::type`
    // residue would key the registry under a third spelling
    // distinct from `decay_t<int>` and from the underlying class
    // form.
    // #1618 — `allow_partial` (the declared-type sweep only) keeps the
    // expansion as the lowerer's inline expander would lower it; it
    // never reaches a key.
    if (!sub.tree) return nullptr;
    // #2171 (N1) — a class template-id the reduction produced is keyed
    // by the VALUES its non-type arguments evaluate to (the pick's).
    if (depth == 0) semantics::evaluate_nttp_args_for_key_in(*sub.tree, st);
    if (!allow_partial && !tree_is_fully_reduced(*sub.tree, expanded ? &st : nullptr)) return nullptr;
    if (!key.empty() && g_undecided_alias_picks == undecided_before && !g_alias_tid_depth_cut
        && st.reduced_alias_ids_instances == registry->entries().size()
        && !names_member_of_decltype(*sub.tree))   // its operand may get a type yet
        st.reduced_alias_ids.emplace(std::move(key), deep_copy(*sub.tree));
    refusal.answered = true;
    return std::move(sub.tree);
}

// A plain NameRef template-arg naming a class-scope alias whose
// chain ENDS in a `Cls<args>::member` qualified name, reduced to that
// member's TYPE.
//
// C-5a (#1193) — this is NO LONGER a spelling mechanism. The ONE
// engine now peels exactly this shape for every key
// (`canonical::peel_alias_target`'s QualifiedName leg ->
// `reduce_member_alias_for_key`), and the reducer's third caller, the
// CB-212 `alias_reduce_hook`, was retired on a measured capture. What
// is left are the two sites that REWRITE A TREE, which a speller may
// not do: the arg nodes a var-template fold matches against, and the
// substitution mapping an instance's body is built from. See the
// design doc's C-5a row for the captures that pinned each.
NodePtr try_reduce_alias_nameref(const Node& a, SymbolTable& st) {
    if (a.kind != NodeKind::NameRef) return nullptr;
    const Node* cur = &a;
    for (int hop = 0; hop < 4; ++hop) {
        if (!cur->resolved_decl || !cur->resolved_decl->ast_node) {
            return nullptr;
        }
        const Node& ad = *cur->resolved_decl->ast_node;
        const Node* tgt = nullptr;
        if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() >= 2) {
            tgt = ad.children[1].get();
        } else if (ad.kind == NodeKind::TypedefDecl
                   && ad.children.size() >= 2) {
            tgt = ad.children[0].get();
        }
        if (!tgt) return nullptr;
        if (tgt->kind == NodeKind::QualifiedName) {
            // A still-dependent target means we are looking at the
            // primary template's own body — reducing there would
            // bake an unbound parameter into the tree.
            if (!args_are_concrete(*tgt)) return nullptr;
            NodePtr rep = try_reduce_qname_member(*tgt, st);
            if (rep && tree_is_fully_reduced(*rep)) return rep;
            return nullptr;
        }
        if (tgt->kind != NodeKind::NameRef) return nullptr;
        cur = tgt;
    }
    return nullptr;
}
}  // namespace

NodePtr try_reduce_alias_template_id(const Node& tid, SymbolTable& st) {
    NodePtr r = try_reduce_alias_template_id_impl(tid, st, 0);
    if (r) semantics::fold_array_bounds(*r, st.target_info());
    return r;
}

long undecided_alias_pick_count() { return g_undecided_alias_picks; }
void note_undecided_alias_pick() { ++g_undecided_alias_picks; }
UndecidedAliasPicksApart::UndecidedAliasPicksApart() : before_(g_undecided_alias_picks) {}
UndecidedAliasPicksApart::~UndecidedAliasPicksApart() { g_undecided_alias_picks = before_; }

NodePtr try_reduce_alias_template_id_decided(const Node& tid,
                                             SymbolTable& st) {
    const long before = g_undecided_alias_picks;
    NodePtr r = try_reduce_alias_template_id_impl(tid, st, 0);
    if (g_undecided_alias_picks != before) return nullptr;
    if (r) semantics::fold_array_bounds(*r, st.target_info());
    return r;
}

// Each name in the operand of a `decltype` is bound, or is the one of a member.
static bool names_are_bound(const Node& n, bool member = false) {
    if (n.is_dependent || (n.kind == NodeKind::NameRef && !n.resolved_decl && !member)) return false;
    const bool access = n.kind == NodeKind::MemberAccess;
    for (std::size_t i = 0; i < n.children.size(); ++i)
        if (n.children[i] && !names_are_bound(*n.children[i], access && i > 0)) return false;
    return true;
}

const Node* type_behind_alias_template(const Node& t, SymbolTable& st, bool of_decltype) {
    // An id in a declaration may be `decltype(dv<X&>())` already.
    const bool written_decltype = t.kind == NodeKind::DecltypeExpr && names_are_bound(t);
    if (!written_decltype
        && (t.kind != NodeKind::TemplateId || !template_id_names_alias_template(t) || tree_has_dependent_name_ref(t)
            || !args_are_concrete(t))) return nullptr;
    // Each candidate asks this of the same parameter types; what waits for an instance is asked again with the next one.
    const InstanceRegistry* const registry = st.instance_registry();
    const std::size_t known_so_far = registry ? registry->entries().size() : 0;
    if (st.types_of_alias_ids_instances != known_so_far) {
        st.types_of_alias_ids.clear();
        st.types_of_alias_ids_instances = known_so_far;
    }
    std::string id = std::to_string(t.tu_index) + (of_decltype ? ':' : '-');
    semantics::append_structural_key(t, id);
    if (const auto known = st.types_of_alias_ids.find(id); known != st.types_of_alias_ids.end()) return known->second;
    const UndecidedAliasPicksApart apart;
    NodePtr type = written_decltype ? deep_copy(t) : try_reduce_alias_template_id_decided(t, st);
    if (of_decltype && type && type->kind == NodeKind::DecltypeExpr && !tree_has_dependent_name_ref(*type))
        type = infer_decltype_type(*type, st, nullptr, registry);   // `decltype(begin(dv<T&>()))`
    const Node* kept = nullptr;
    if (type && type->kind != NodeKind::DecltypeExpr && !tree_has_dependent_name_ref(*type)) {
        std::string key;
        semantics::append_structural_key(*type, key);
        kept = st.types_behind_alias_templates.try_emplace(std::move(key), std::move(type)).first->second.get();
    }
    if (st.types_of_alias_ids_instances == known_so_far) st.types_of_alias_ids.emplace(std::move(id), kept);
    return kept;
}

// #1618 — see instantiate.h. Every question asked here is one the
// lowerer asks of the same node later (lower_type's decltype arm and
// its alias-template expansion); asking it BEFORE lowering is what
// lets a deferred `operator()` request be filed by the fixpoint.
namespace {
void sweep_declared_type_object_calls_walk(const Node& n, SymbolTable& st,
                                           const InstanceRegistry& reg,
                                           int depth,
                                           std::vector<NodePtr>& waiting,
                                           bool type_constraint = false) {
    // An uninstantiated primary is dependent by definition: no
    // request may come out of it (its instances are walked instead).
    if (n.kind == NodeKind::TemplateDecl
        || n.kind == NodeKind::ConceptDecl) {
        return;
    }
    if (n.kind == NodeKind::DecltypeExpr) {
        if (!has_dependent(n)) {
            (void)infer_decltype_type(n, st, nullptr, &reg);
        }
        return;
    }
    // #3037 — a concept-id the lowerer evaluates (a run-time condition
    // `if (!C<D<long>>)`, a block-scope `static_assert`): its requirement
    // `{ f(t) } -> …` over a function template with a deduced return type
    // instantiates that function ([dcl.spec.auto.general]/12), and the
    // unevaluated ranker records the request (overload.cpp
    // `unevaluated_pick_of`) only when it is asked. Asked here, the
    // fixpoint files it, as for the `if constexpr` fold's concept-ids.
    // Only a head the resolver pinned to a concept: no lookup per id,
    // and never a type-constraint (`C<long> auto v`, `{ e } -> C<long>`,
    // a requires-clause), whose written arguments omit the constrained
    // type.
    if (n.kind == NodeKind::ConstrainedAutoType
        || n.kind == NodeKind::RequiresExpr
        || n.kind == NodeKind::RequiresClause) {
        type_constraint = true;
    }
    if (!type_constraint && n.kind == NodeKind::TemplateId
        && !n.children.empty() && n.children[0]) {
        const Node& head = *n.children[0];
        const Declaration* hd = head.resolved_decl;
        if (!hd && head.kind == NodeKind::QualifiedName
            && !head.children.empty() && head.children.back()) {
            hd = head.children.back()->resolved_decl;
        }
        if (hd && hd->kind == DeclKind::Concept && !has_dependent(n)
            && !tree_has_dependent_name_ref(n)) {
            bool satisfied = false;
            // `decltype(f().begin())` in it may be known in the next round only.
            if (has_untyped_decltype(n, st, &st.root())) {
                waiting.push_back(deep_copy(n));
                return;
            }
            const long nameless = nameless_requests();
            const bool decided = evaluate_concept_id_to_bool(n, st, &st.root(), satisfied);
            if (!decided || nameless_requests() != nameless) waiting.push_back(deep_copy(n));
            return;
        }
    }
    if (n.kind == NodeKind::TemplateId && depth < 8) {
        // The expansion the lowerer's inline expander lowers
        // (lower_type.cpp): an alias whose body is not FULLY reduced
        // (`ref_t<it_t<V>>`, a decltype over another alias id) has no
        // registry-key form, but it is still a type the lowerer types.
        NodePtr r = try_reduce_alias_template_id_impl(n, st, 0,
                                                      /*allow_partial=*/true);
        if (r) {
            sweep_declared_type_object_calls_walk(*r, st, reg, depth + 1,
                                                  waiting, type_constraint);
        }
    }
    for (const auto& c : n.children) {
        if (c) sweep_declared_type_object_calls_walk(*c, st, reg, depth,
                                                     waiting, type_constraint);
    }
}
}  // namespace

void sweep_declared_type_object_calls(SymbolTable& st, const Node& root,
                                      const InstanceRegistry& registry,
                                      DeclaredTypeSweepState& state) {
    // The sweep reads the program and files requests; a requirement `{ e } noexcept` of each concept
    // asks for the exception specifications of all its functions.
    const semantics::FoldMapWindow fold_maps(st, "sweep_declared_type_object_calls");
    const std::vector<NodePtr> again = std::move(state.waiting);
    state.waiting.clear();
    for (const NodePtr& id : again)
        sweep_declared_type_object_calls_walk(*id, st, registry, 0, state.waiting);
    if (!state.root_done) {
        sweep_declared_type_object_calls_walk(root, st, registry, 0, state.waiting);
        state.root_done = true;
    }
    const auto& entries = registry.entries();
    for (std::size_t i = state.instances_done; i < entries.size(); ++i) {
        const auto& inst = entries[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        sweep_declared_type_object_calls_walk(*inst->tree, st, registry, 0, state.waiting);
    }
    state.instances_done = entries.size();
}

NodePtr try_reduce_alias_nameref_arg(const Node& a, SymbolTable& st) {
    return try_reduce_alias_nameref(a, st);
}

// C-5a (#1193) — the environment's answer to the ONE engine's
// `Head::member` question (`canonical::MemberAliasReduceFn`,
// canonical_name.h). This is `try_reduce_alias_nameref`'s body with
// its NameRef-chain walk removed: the engine's `peel_alias_target`
// already walks the alias chain and hands the QualifiedName TARGET
// over, so the only thing left that lived in instantiate.cpp is the
// reduction itself — which stays here because it substitutes the
// primary's body, and a speller may not.
//
// Same two guards the retired reducer carried, for the same reasons:
// a still-dependent shape is the PRIMARY's own body and reducing
// there would bake an unbound parameter into a key; a partially
// reduced result (`decay<int>::type`) would key the registry under a
// THIRD spelling, so it is refused and the alias spelling stands.
//
// Ownership is the CALLER's: the engine borrows a `const Node*` that
// has to outlive the spelling, so somebody must keep the tree, and
// that somebody is the pipeline — `Compiler::run_pipeline` parks it in
// the same object that owns the callback and frees the lot when the
// run ends. A `static` here would have been a process-lifetime cache
// (~240 small type nodes per TU) in a compiler whose ladder already
// sits at 39 GB.
NodePtr reduce_member_alias_for_key(const Node& qname, SymbolTable& st) {
    canonical::ReductionInProgress reducing;   // time6
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (!args_are_concrete(qname)) return nullptr;
    NodePtr rep = try_reduce_qname_member(qname, st);
    // #1313 — the RELAXED check (`reducible_st`), and the reason the
    // #1029 escape valve now applies here too: with the alias-template
    // reduction installed as ENVIRONMENT (canonical_name.h
    // `ArgAliasReduceFn`), the engine re-reduces an alias-template TID
    // in EVERY contract — including the peeled target this node
    // becomes, which #1241 part 1 routes through `spell_arg_via_hook`.
    // The strict check refused `iterator_traits<const char*, void>::
    // value_type -> remove_cv_t<const char>` for carrying an alias
    // template, so the member spelling stood and a whole family of
    // decoys was filed beside the reduced keys
    // (`basic_string<iterator_traits<const char*, void>::value_type,
    // …>` next to `basic_string<char, …>`). The `decay<int>::type`
    // arm above stays strict — nothing re-reduces a class-member
    // qualified name.
    //
    // #1204 — the same valve seen from the member-alias-chain side. The strict mode's reason ("nothing downstream re-reduces
    // it") stopped being true with #1241 part 1: BOTH peel arms of the
    // canonical engine now hand the peeled target to
    // `spell_arg_via_hook`, so an alias-TEMPLATE result (`using at =
    // Wrap<typename A<T>::z>` reducing to `Wrap<int*>`) is reduced to
    // `int**` before it can reach a key. Refusing it kept the whole
    // reduction instead, and the instance was filed under the alias
    // vocabulary `Box<AT<int>::at>` beside the real `Box<int**>` —
    // two keys for one type. Everything else stays refused: the valve
    // accepts only what `try_reduce_alias_template_id` itself can
    // reduce, `decay<int>::type` included in the refusal.
    if (!rep || !tree_is_fully_reduced(*rep, &st)) return nullptr;
    return rep;
}

NodePtr member_alias_type_as_written(const Node& qname, SymbolTable& st) {
    canonical::ReductionInProgress reducing;
    if (qname.kind != NodeKind::QualifiedName || !args_are_concrete(qname)) return nullptr;
    return try_reduce_qname_member(qname, st);
}

void reduce_alias_types_deep(NodePtr& n, SymbolTable& st) {
    if (!n) return;
    for (auto& c : n->children) reduce_alias_types_deep(c, st);
    NodePtr rep;
    if (n->kind == NodeKind::TemplateId) {
        rep = try_reduce_alias_template_id(*n, st);
    } else if (n->kind == NodeKind::QualifiedName) {
        rep = try_reduce_qname_member(*n, st);
    } else if ((n->kind == NodeKind::QualifiedType || n->kind == NodeKind::ReferenceType)
               && !n->children.empty() && n->children[0]) {
        // `const AL<T>` and `AL<T>&&` where the alias named a reference.
        const Node* const named = ast_helpers::peel_cv(n->children[0].get());
        if (named && named->kind == NodeKind::ReferenceType) rep = collapsed_reference_argument(*n, st);
    }
    if (rep) {
        rep->start_loc = n->start_loc;
        rep->end_loc = n->end_loc;
        n = std::move(rep);
    }
}

void reduce_member_alias_args(Node& root, SymbolTable& st) {
    reduce_member_alias_args_walk(root, st, /*in_static_assert=*/false);
}

namespace {

// True when a REDUCED type node cannot be spelled at the USE site.
// (moved from resolve_auto.cpp with its one caller, #1052.) The
// member-alias reducer below is shared with the registry-key
// speller, which reads a key from INSIDE the instance: there a nested
// class filed under its bare name (`Cont<int>::iterator` -> `It`) is a
// perfectly good key. A deduced TYPE SLOT is read where the variable
// is declared, and the qualification WAS the only spelling that
// reached that name (#987 / #997 say the same from the lookup side) —
// so a bare leaf that carries no pin, or one declared directly in a
// CLASS scope, is refused and the alias spelling stands. Anything
// else (a TemplateId, a builtin, a pointer to a namespace-scope
// class — `allocator<T>::value_type -> T`, the shape this issue is
// about) is adopted.
bool reduced_leaf_is_unspellable(const Node& n) {
    const Node* t = &n;
    for (int peel = 0; t && peel < 8; ++peel) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType
            || t->kind == NodeKind::PointerType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
            continue;
        }
        break;
    }
    if (!t) return true;
    if (t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedName) {
        return false;
    }
    const Declaration* d = t->resolved_decl;
    if (t->kind == NodeKind::QualifiedName && !d && !t->children.empty()
        && t->children.back()) {
        d = t->children.back()->resolved_decl;
    }
    if (!d) return true;
    // `N::D::It` that names its class `D` is spelled in full.
    if (t->kind == NodeKind::QualifiedName && t->children.size() > 1) {
        const Node* const around = t->children[t->children.size() - 2].get();
        if (around && around->kind == NodeKind::NameRef && around->resolved_decl
            && names_plain_class(*around->resolved_decl)) return false;
    }
    return d->owning_scope
        && d->owning_scope->kind == ScopeKind::Class;
}

// #1122 — reduce every alias-template id inside a freshly INFERRED
// type, in place, before the deduction rules below look at its shape.
//
// #1052 — hoisted here from resolve_auto.cpp, and now ALSO the walker of
// #818's trait operands (intrinsics.cpp `fold_intrinsics`, whose own
// `reduce_alias_ids_in_type` copy was this walker WITHOUT the #1428
// arm below): a type cpplet INFERS from an instantiated return
// slot still carries the alias spelling the template-argument path
// would have reduced had the same type been WRITTEN. `std::move`'s
// instantiated return type is `ReferenceType(&&) -> remove_reference_t<
// vector<P>&>`, never `vector<P>&&`, so `auto local = std::move(v);`
// stamped `remove_reference_t<vector<P>&>` on the local. That spelling
// lowers fine (lower_type.cpp reduces it), but the SEMANTIC side never
// re-asks: a later `auto it = local.begin();` — the shape
// `desugar_range_for` synthesises for every `for (x : local)` — found
// no class on the receiver and left `it` (and therefore the loop
// variable) untyped, which is how `(Reference ?).first` reaches the
// interpreter as a Placeholder.
//
// Two ordering facts matter. Children first, so a nested alias
// argument is reduced before its parent is asked. And this runs BEFORE
// `decay_auto_inference` / `strip_top_reference`, because the
// reference the decay must strip can be *inside* the alias body
// (`add_lvalue_reference_t<int>` -> `int&` -> `int`).
//
// `try_reduce_alias_template_id` commits only on a fully reduced shape
// and returns null otherwise, so anything it cannot resolve is left
// byte-identical — this never guesses.
NodePtr try_reduce_decltype_arg(const Node& a, SymbolTable& st,
                                const Scope* scope = nullptr);

// The reduced type can end in a member alias of the class that wrote the
// argument: `It<Cell, reference>::reference` with `using reference = Ref;` is
// that class's `reference`. No use site spells it, but its declaration says
// what it is; false when that is no type of its own (`reduced_leaf_is_unspellable`).
bool read_alias_leaf(NodePtr& type, SymbolTable& st, int depth);

void reduce_inferred_alias_ids_walk(NodePtr& slot, SymbolTable& st, int depth) {
    if (!slot || depth > 8) return;
    for (auto& c : slot->children) {
        reduce_inferred_alias_ids_walk(c, st, depth + 1);
    }
    if (slot->kind == NodeKind::TemplateId) {
        // D1052 r2 — a DEPENDENT alias-template id is left alone, the
        // guard every other TemplateId caller in this file already
        // asks (`reduce_template_args_of`) and the one the member-alias
        // arm below gets from `reduce_member_alias_for_key`. The
        // reduction goes through `try_reduce_qname_member`, which picks
        // the class template's partial specialization BY THE ARGUMENT:
        // with an unbound `R` it can only ever pick the primary, so
        // `remove_cvref_t<R>` "reduced" to `R` — true for no `R` that
        // is a reference. #1052 made `resolve_func_def` reduce the
        // PRIMARY's deduced return slot too, and `views::all`'s
        // `auto operator()(R&& r)` stamped `ref_view<R>` in place of
        // `ref_view<remove_cvref_t<R>>`; instantiated at `R = V&` that
        // filed `ref_view<V&>`, whose `R* r_` read a `V&` cell as the
        // object (tests/std/ranges/pipe_size_then_iterate). The
        // instance's own slot is re-deduced after substitution, where
        // the argument is concrete and this arm reduces it exactly.
        if (!args_are_concrete(*slot)) return;
        if (NodePtr reduced = try_reduce_alias_template_id(*slot, st)) {
            slot = std::move(reduced);
            // c6f7 — an alias template whose type-id is a `decltype`
            // (`iter_reference_t<I> = decltype(*declval<I&>())`)
            // reduces to that DecltypeExpr, which is not a type shape
            // the deduction rules can read: `auto c = r;` over an
            // `r` declared `iter_reference_t<long*>` saw no top-level
            // reference to decay and spliced the spelling verbatim,
            // so `c` lowered as a `long&` BOUND to `r`'s referent
            // instead of a copy ([dcl.spec.auto.deduct]). Answer the
            // type it denotes through the key hook's own decltype
            // reducer (the one `infer_decltype_type` authority, with
            // its dependent / unspellable refusals).
            if (slot->kind == NodeKind::DecltypeExpr) {
                if (NodePtr denoted = try_reduce_decltype_arg(*slot, st)) {
                    slot = std::move(denoted);
                }
            }
        }
        return;
    }
    // c6f7 — the same for a DecltypeExpr that ARRIVES already reduced
    // (`infer_type` of a name declared `ref_t<long*>` hands back the
    // alias's `decltype(...)` type-id).
    if (slot->kind == NodeKind::DecltypeExpr) {
        if (NodePtr denoted = try_reduce_decltype_arg(*slot, st)) {
            slot = std::move(denoted);
        }
        return;
    }
    // #1428 — the MEMBER-alias half of the same hazard, and the one
    // `desugar_range_for` walks into on every container: a type
    // inferred from an instantiated return slot can be spelled
    // through an UNRELATED class's member alias. `vector<T>::begin()`
    // returns `iterator` = `pointer` =
    // `allocator_traits<allocator<T>>::pointer` = `allocator<T>::
    // value_type*`, so `const auto& m = *__it_K;` stamped
    // `const allocator<unique_ptr<A, default_delete<A>>>::value_type&`
    // on the loop variable. That spelling lowers fine (lower_type.cpp
    // reduces it) but the SEMANTIC side never re-asks: `infer_type`
    // has no route from a member-alias QualifiedName to the class it
    // names, so `*m` came back UNTYPED, `rank_args_vec` skipped its
    // conversion check for that argument (CB-30), and a call with
    // several same-arity candidates fell to the by-name rescue's
    // source order — `pick(const B&, int)` won over
    // `pick(const A&, int)` for an `A`. Same contract as the
    // alias-template arm above: `reduce_member_alias_for_key` refuses
    // a dependent shape (that would be the primary's own body) and a
    // partially reduced one, so anything it cannot resolve is left
    // byte-identical and this never guesses.
    //
    // ONE extra guard on top of that (`reduced_leaf_is_unspellable`
    // above): the reducer is shared with the registry-key speller,
    // which may drop a qualification this slot still needs.
    if (slot->kind == NodeKind::QualifiedName) {
        if (NodePtr reduced = reduce_member_alias_for_key(*slot, st)) {
            if (reduced_leaf_is_unspellable(*reduced)
                && !read_alias_leaf(reduced, st, depth)) return;
            slot = std::move(reduced);
        }
    }
}

// `V<int>::Ref` for the member `Ref` of the class `V<int>`; null for a class
// that is no member, or is one of a template's pattern.
NodePtr path_to_member_class(const Node& name) {
    const Declaration* cls = name.kind == NodeKind::NameRef ? name.resolved_decl : nullptr;
    if (!cls || cls->kind != DeclKind::Type || !cls->ast_node || cls->is_template
        || cls->ast_node->kind != NodeKind::ClassDecl || declared_in_template(*cls)) return nullptr;
    auto path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = name.start_loc;
    path->end_loc = name.end_loc;
    for (; cls; cls = cls->owning_scope && cls->owning_scope->kind == ScopeKind::Class
                ? cls->owning_scope->owning_decl : nullptr) {
        path->children.insert(path->children.begin(), named_class(*cls, name));
    }
    return path->children.size() > 1 ? std::move(path) : nullptr;
}

bool read_alias_leaf(NodePtr& type, SymbolTable& st, int depth) {
    NodePtr* leaf = &type;
    while (((*leaf)->kind == NodeKind::ReferenceType || (*leaf)->kind == NodeKind::QualifiedType
            || (*leaf)->kind == NodeKind::PointerType)
           && !(*leaf)->children.empty() && (*leaf)->children[0]) {
        leaf = &(*leaf)->children[0];
    }
    if (NodePtr path = path_to_member_class(**leaf)) {
        *leaf = std::move(path);
        return true;
    }
    const Declaration* const alias = alias_pin(**leaf);
    if (!alias || !means_one_type(**leaf)) return false;
    NodePtr named = deep_copy(*ast_helpers::alias_target_of(*alias->ast_node));
    if (!args_are_concrete(*named)) return false;
    reduce_inferred_alias_ids_walk(named, st, depth + 1);
    if (reduced_leaf_is_unspellable(*named)
        && (depth > 8 || !read_alias_leaf(named, st, depth + 1))) return false;
    *leaf = std::move(named);
    if (NodePtr collapsed = collapsed_reference_argument(*type, st)) type = std::move(collapsed);
    return true;
}

}  // namespace

void reduce_inferred_alias_ids(NodePtr& slot, SymbolTable& st) {
    reduce_inferred_alias_ids_walk(slot, st, 0);
}

const Node& reduced_alias_with_arguments(const Node& t, SymbolTable& st, NodePtr& hold) {
    if (!names_alias_with_arguments(t)) return t;
    hold = deep_copy(t);
    reduce_inferred_alias_ids(hold, st);
    return hold ? *hold : t;
}

namespace {
// w62 — the leaf of an inferred OPERAND type under its cv / reference /
// pointer wrappers, and the alias-template id that leaf denotes: the
// leaf itself, or the target of the non-template alias it names
// (`using IndexType = conditional_t<…>; IndexType current_;`). Null
// when the leaf is neither.
const Node* operand_alias_template_leaf(const Node& t, const Node** leaf_out) {
    const Node* leaf = &t;
    while ((leaf->kind == NodeKind::ReferenceType
            || leaf->kind == NodeKind::QualifiedType
            || leaf->kind == NodeKind::PointerType)
           && !leaf->children.empty() && leaf->children[0]) {
        leaf = leaf->children[0].get();
    }
    if (leaf_out) *leaf_out = leaf;
    const Node* tid = leaf;
    // #970 — aliases compose: Parent2 = Parent = conditional_t<...>
    // denotes the same type as Parent. Follow only bare alias-name
    // hops here, so no cv / reference wrapper can be discarded when
    // the leaf is replaced by the reduced template-id below.
    for (int hop = 0; hop < kArgReductionBackstop
                      && tid->kind == NodeKind::NameRef; ++hop) {
        const Node* next = value_category::alias_hop_through_pin(tid);
        if (!next || next == tid) break;
        tid = next;
    }
    // `using pointer = typename remove_reference_t<D>::pointer;` is a member of what the id names.
    if (tid->kind == NodeKind::QualifiedName) {
        const bool of_alias = std::any_of(tid->children.begin(), tid->children.end(), [](const NodePtr& c) {
            return c && c->kind == NodeKind::TemplateId && template_id_names_alias_template(*c);
        });
        return of_alias ? tid : nullptr;
    }
    if (tid->kind != NodeKind::TemplateId
        || !template_id_names_alias_template(*tid)) {
        return nullptr;
    }
    return tid;
}

// w118 (#2136) — a `Head<Args>::member` QualifiedName anywhere in `t`:
// the member-alias shape `reduce_inferred_alias_ids` reduces (#1428)
// through `reduce_member_alias_for_key`, which needs no instance.
bool spells_template_id_member(const Node& t) {
    if (t.kind == NodeKind::QualifiedName) {
        for (const auto& c : t.children) {
            if (c && c->kind == NodeKind::TemplateId) return true;
        }
    }
    for (const auto& c : t.children) {
        if (c && spells_template_id_member(*c)) return true;
    }
    return false;
}

bool spells_alias_template_id(const Node& t) {
    if (t.kind == NodeKind::TemplateId && template_id_names_alias_template(t)) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && spells_alias_template_id(*c)) return true;
    }
    return false;
}
}  // namespace

bool operand_type_spells_alias_template(const Node& t) {
    return operand_alias_template_leaf(t, nullptr) != nullptr
           || spells_alias_template_id(t);
}

bool unevaluated_type_spells_reducible_alias(const Node& t) {
    return operand_type_spells_alias_template(t)
           || spells_template_id_member(t);
}

bool operand_leaf_spells_template_id_member(const Node& t) {
    const Node* leaf = &t;
    for (int peel = 0; leaf && peel < 8; ++peel) {
        if (leaf->kind != NodeKind::ReferenceType
            && leaf->kind != NodeKind::QualifiedType
            && leaf->kind != NodeKind::PointerType) {
            break;
        }
        leaf = leaf->children.empty() ? nullptr : leaf->children[0].get();
    }
    if (!leaf || leaf->kind != NodeKind::QualifiedName) return false;
    for (const auto& c : leaf->children) {
        if (c && c->kind == NodeKind::TemplateId) return true;
    }
    return false;
}

void reduce_inferred_operand_type(NodePtr& slot, SymbolTable& st) {
    if (!slot) return;
    const Declaration* named = nullptr;
    // `add_rvalue_reference_t<B&>` is `B&`, and `using B = iterator_t<R>;` names an alias template again.
    for (int step = 0; step < kArgReductionBackstop; ++step) {
        // The leaf first: a member alias naming an alias-template id is
        // replaced by that id's reduction (the alias NAME is kept when its
        // target is a class or does not reduce — the reducer answers null).
        NodePtr* leaf = &slot;
        while ((*leaf)->kind == NodeKind::ReferenceType
               || (*leaf)->kind == NodeKind::QualifiedType
               || (*leaf)->kind == NodeKind::PointerType) {
            if ((*leaf)->children.empty() || !(*leaf)->children[0]) break;
            leaf = &(*leaf)->children[0];
        }
        const Declaration* const name = (*leaf)->kind == NodeKind::NameRef ? (*leaf)->resolved_decl : nullptr;
        if (step && (!name || name == named || !operand_alias_template_leaf(**leaf, nullptr))) return;
        named = name;
        if ((*leaf)->kind == NodeKind::NameRef) {
            if (const Node* tid = operand_alias_template_leaf(**leaf, nullptr)) {
                if (args_are_concrete(*tid)) {
                    NodePtr r;
                    if (tid->kind == NodeKind::TemplateId) {
                        r = try_reduce_alias_template_id(*tid, st);
                    } else {
                        r = deep_copy(*tid);
                        reduce_inferred_alias_ids(r, st);
                        // `D::pointer` of a class in `D` keeps its name, with `D` for the id.
                        if (r && r->kind == NodeKind::QualifiedName) {
                            if (operand_alias_template_leaf(*r, nullptr)) r = nullptr;
                            else ast_helpers::flatten_qualified_names(*r);
                        }
                    }
                    if (r) {
                        r->start_loc = (*leaf)->start_loc;
                        r->end_loc = (*leaf)->end_loc;
                        *leaf = std::move(r);
                    }
                }
            }
        }
        reduce_inferred_alias_ids(slot, st);
    }
}

namespace {

// True if any node in `t` still spells a placeholder type (`auto`,
// `decltype(auto)`). Such a slot is not an answer yet — the reducer
// below refuses to bake one into a registry key, the same rule
// `fold_intrinsics` applies to its `decltype` arguments.
bool spells_placeholder(const Node& t) {
    if (t.kind == NodeKind::BuiltinType && t.keyword_id == KeywordId::Auto) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && spells_placeholder(*c)) return true;
    }
    return false;
}

// `decltype(expr)` sitting directly in a template-argument position —
// `minmax_result<range_value_t<R>>` after substitution, or the plain
// `Res<decltype(1 + 1)>` a user can write by hand. `canonical::spell`
// only knows the `decltype(name)` form (it peels the name's declared
// type); every other operand shape made it return false, and the two
// sides of the contract then disagreed: the instantiator's `spell`
// wrapper filled the position with its `<expr>` placeholder and
// registered `Res<<expr>>`, while `lower_type`'s
// `canonicalize_template_id` failed outright and gave the variable a
// null type. The result was a class instance nobody could name —
// `(Local out ?)` and a `member-access on non-class type` Placeholder
// at every use (#495, the blocker under `ranges::minmax(R&&)`).
//
// Reducing here rather than in `canonical::spell` is deliberate: the
// speller is purely syntactic, and answering "what type is this
// expression" needs the SymbolTable. The hook is the designed
// st-aware extension point and is applied by BOTH sides at every
// argument position, so the registration key and the lookup key move
// together — the one rule this file must never break.
//
// Deliberately conservative. A dependent operand keeps its verbatim
// spelling: its type is not knowable until the enclosing template is
// instantiated, and rewriting it would desynchronise the primary's
// key from its instances. Anything `infer_type` can't answer, or
// answers with a placeholder or an unspellable shape, falls back to
// the previous behaviour.
static NodePtr decltype_arg_now(const Node& a, SymbolTable& st, const Scope* scope) {
    // #1203 — ONE authority for "what type does this `decltype`
    // denote" (deduce.cpp, `infer_decltype_type`), shared with the IR
    // type lowerer. The private copy this replaced typed only a BARE
    // name and a parenthesised one: every compound operand (`s.m`,
    // `*p`, `a + b`, `p[0]`, `f()`) fell through to the caller's BARE
    // `<expr>` placeholder, so every unspellable `decltype` argument in
    // the TU collapsed onto ONE instance. It also wrapped the reference
    // for the parenthesised form only — `decltype(*p)` keyed as `int`
    // where the declaration denotes `int&` — and left the synthesised
    // `ReferenceType` with no `punct_id` at all.
    NodePtr ty = infer_decltype_type(a, st, scope,
                                     st.instance_registry());
    if (!ty || spells_placeholder(*ty)) return nullptr;
    // `B b(3);` whose class is not deduced yet (#2797).
    if (type_is_pending_ctad_name(*ty)) return nullptr;
    // #1493 — a TYPE-dependent operand ([temp.dep.expr]/3: an
    // id-expression whose declared type names a template parameter,
    // `decltype(value)` for `const U& value`) carries no
    // `is_dependent` flag of its own — the flag marks names that
    // bind to a parameter, not names whose TYPE does — so
    // `has_dependent(a)` above passes it, and in the PRIMARY's body
    // the answer is `const U&`. Keying that files a decoy
    // (`rr<const U&>`) that the primary's `rr<decltype(value)>::type`
    // then resolves against, and its member reads the unbound `U`
    // in every instance. Same refusal as the operand check: the
    // instance re-reduces `decltype(value)` with its own parameter.
    if (has_dependent(*ty)) return nullptr;
    // Only accept a replacement the speller can actually render;
    // otherwise the key would degrade to `<expr>` anyway and we would
    // have paid for the inference for nothing.
    std::string probe;
    if (!canonical::spell(*ty, probe, st.target_info()) || probe.empty()) return nullptr;
    return ty;
}

NodePtr try_reduce_decltype_arg(const Node& a, SymbolTable& st,
                                const Scope* scope) {
    if (a.kind != NodeKind::DecltypeExpr) return nullptr;
    if (a.children.empty() || !a.children[0]) return nullptr;
    if (has_dependent(a)) return nullptr;
    // A key is spelled from the types of all its arguments, and a member of a view names `iterator_t<V>`, a
    // `decltype`, many times: 4 types were asked for 23000 times. As for the names of members (`try_reduce_qname_member`),
    // a type found stays the type until another instance is known.
    const InstanceRegistry* const registry = st.instance_registry();
    std::string key;
    if (registry) {
        if (st.reduced_member_names_instances != registry->entries().size()) {
            st.reduced_member_names.clear();
            st.reduced_member_names_instances = registry->entries().size();
        }
        key = "decltype" + std::to_string(a.tu_index) + ':' + std::to_string(reinterpret_cast<std::uintptr_t>(scope)) + ':'
            + std::to_string(reinterpret_cast<std::uintptr_t>(current_substitution_scope()));
        append_decltype_contexts(a, key);
        semantics::append_structural_key(a, key);
        if (const auto known = st.reduced_member_names.find(key); known != st.reduced_member_names.end()) {
            if (semantics::fold_maps_checked()) check_kept_type(*known->second.type, [&] { return decltype_arg_now(a, st, scope); });
            return deep_copy(*known->second.type);
        }
    }
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for();
    const long guesses = undecided_alias_pick_count();
    NodePtr type = decltype_arg_now(a, st, scope);
    if (type && !key.empty() && cuts == cut_evaluation_count() && waits == class_requests_waited_for()
        && guesses == undecided_alias_pick_count() && st.reduced_member_names_instances == registry->entries().size()
        && tree_is_fully_reduced(*type, &st) && !holds_pending_ctad_name(*type))
        st.reduced_member_names[std::move(key)] = {deep_copy(*type)};
    return type;
}

// Each `decltype` in `n` becomes the type it denotes, where that is known.
bool name_nested_decltypes(Node& n, SymbolTable& st) {
    bool named = false;
    for (NodePtr& c : n.children) {
        if (!c || c->kind == NodeKind::LambdaExpr) continue;
        if (NodePtr type = try_reduce_decltype_arg(*c, st)) {
            c = std::move(type);
            named = true;
        } else if (name_nested_decltypes(*c, st)) {
            named = true;
        }
    }
    return named;
}

}  // namespace

NodePtr reduce_decltype_template_arg(const Node& a, SymbolTable& st,
                                     const Scope* scope) {
    return try_reduce_decltype_arg(a, st, scope);
}

// #2141 — see instantiate.h.
void request_decltype_operand_classes(const Node& tree, SymbolTable& st) {
    std::vector<const Node*> roots;
    collect_decltype_operands(tree, roots);
    std::function<void(const Node&)> walk = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateId && n.children.size() >= 2
            && n.children[0] && n.children[1]
            && n.children[1]->kind == NodeKind::TemplateArgList
            && args_are_concrete(*n.children[1])) {
            const Node& head = *n.children[0];
            const Declaration* hd = head.resolved_decl;
            if (!hd && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back()) {
                hd = head.children.back()->resolved_decl;
            }
            const Node* td = hd ? hd->template_decl_node : nullptr;
            const Node* wrapped = td ? template_wrapped_decl(*td) : nullptr;
            if (td && td->kind == NodeKind::TemplateDecl && wrapped
                && wrapped->kind == NodeKind::ClassDecl) {
                SubstitutionMap mapping;
                SubstitutionPackMap pack_mapping;
                complete_default_arguments(*n.children[1], st);
                if (build_mapping(*td, n, mapping, pack_mapping, st)) {
                    defer_object_call_request(st, *td, mapping,
                                              pack_mapping, nullptr);
                }
            }
        }
        for (const auto& c : n.children) {
            if (c) walk(*c);
        }
    };
    for (const Node* r : roots) walk(*r);
}

// #2845 — see instantiate.h.
namespace {
// The alias TEMPLATE a template-id's head names, when its pattern
// computes the type through a `decltype` (null otherwise).
const Node* decltype_alias_template_of(const Node& n, const Node** pattern) {
    if (n.kind != NodeKind::TemplateId || n.children.size() < 2
        || !n.children[0] || !n.children[1]
        || n.children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    const Node& head = *n.children[0];
    const Declaration* hd = head.resolved_decl;
    if (!hd && head.kind == NodeKind::QualifiedName && !head.children.empty()
        && head.children.back()) {
        hd = head.children.back()->resolved_decl;
    }
    const Node* td = hd ? hd->template_decl_node : nullptr;
    const Node* wrapped = td ? template_wrapped_decl(*td) : nullptr;
    if (!td || td->kind != NodeKind::TemplateDecl || !wrapped
        || wrapped->kind != NodeKind::UsingAliasDecl
        || wrapped->children.size() < 2 || !wrapped->children[1]
        || !subtree_has_decltype(*wrapped->children[1])) {
        return nullptr;
    }
    if (pattern) *pattern = wrapped->children[1].get();
    return td;
}

// The class template-id a type names once references, cv and (for `->`)
// one pointer level are peeled; null otherwise.
const Node* class_tid_of_type(const Node* t, bool peel_pointer) {
    while (t) {
        if (t->kind == NodeKind::ReferenceType
            || t->kind == NodeKind::QualifiedType) {
            t = t->children.empty() ? nullptr : t->children[0].get();
        } else if (peel_pointer && t->kind == NodeKind::PointerType) {
            peel_pointer = false;
            t = t->children.empty() ? nullptr : t->children[0].get();
        } else {
            break;
        }
    }
    return (t && t->kind == NodeKind::TemplateId) ? t : nullptr;
}
}  // namespace

bool constraint_reaches_decltype(const Node& n) {
    if (n.kind == NodeKind::DecltypeExpr) return true;
    if (decltype_alias_template_of(n, nullptr)) return true;
    for (const auto& c : n.children) {
        if (c && constraint_reaches_decltype(*c)) return true;
    }
    return false;
}

namespace {
thread_local long g_class_requests_waited_for = 0;
thread_local long g_nameless_requests = 0;
}  // namespace

long class_requests_waited_for() { return g_class_requests_waited_for; }
void note_class_request_waited_for() { ++g_class_requests_waited_for; }

long nameless_requests() { return g_nameless_requests; }
bool note_nameless_request() { ++g_nameless_requests; return false; }

bool explicit_member_class_of(SymbolTable& st, const Declaration* primary, const Node& head,
                              std::string_view name, const Node*& spec) {
    spec = nullptr;
    if (!nested_class_member_specialized(st, primary, name, /*in_plain_class=*/!primary))
        return true;
    if (!primary || head.kind != NodeKind::TemplateId || head.children.size() < 2
        || !head.children[1]) return false;
    std::vector<const Node*> args;
    for (const auto& a : head.children[1]->children) args.push_back(a.get());
    return explicit_member_class_spec_for(st, *primary, head, args, name, spec);
}

namespace {
bool mapping_binds_unresolved_name(const SubstitutionMap& mapping, const SubstitutionPackMap& pack_mapping);
}  // namespace

bool request_class_instance(const Node& tid, SymbolTable& st) {
    const InstanceRegistry* const registry = st.instance_registry();
    if (!registry || tid.kind != NodeKind::TemplateId || tid.children.size() < 2
        || !tid.children[0] || !tid.children[1]
        || tid.children[1]->kind != NodeKind::TemplateArgList
        || !args_are_concrete(*tid.children[1])) {
        return false;
    }
    const Node& head = *tid.children[0];
    const Declaration* hd = head.resolved_decl;
    if (!hd && head.kind == NodeKind::QualifiedName
        && !head.children.empty() && head.children.back()) {
        hd = head.children.back()->resolved_decl;
    }
    const Node* td = hd ? hd->template_decl_node : nullptr;
    const Node* wrapped = td ? template_wrapped_decl(*td) : nullptr;
    if (!td || td->kind != NodeKind::TemplateDecl || !wrapped
        || wrapped->kind != NodeKind::ClassDecl) {
        return false;
    }
    // build_mapping fills defaults in place. The arguments may be as the program writes them:
    // `pair<unique_ptr<V>, int>` is `pair<unique_ptr<V, default_delete<V>>, int>` and has no instance of its own.
    const NodePtr filled = deep_copy(tid);
    complete_default_arguments(*filled, st);
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    if (!build_mapping(*td, *filled, mapping, packs, st)
        || mapping_binds_unresolved_name(mapping, packs)   // `materialize_one` would refuse it
        || find_existing_instance(*td, mapping, packs, nullptr, st, *registry)
        || !defer_object_call_request(st, *td, mapping, packs, nullptr)) {
        return false;
    }
    ++g_class_requests_waited_for;
    return true;
}

bool names_member_of_base_to_be_made(const Node& n, SymbolTable& st) {
    if (n.kind == NodeKind::QualifiedName && n.children.size() >= 2 && n.children.back() && !n.children.back()->resolved_decl) {
        const Node* const owner = n.children[n.children.size() - 2].get();
        const Declaration* const cls = owner ? owner->resolved_decl : nullptr;
        bool unknown = false;
        if (cls && cls->kind == DeclKind::Type && !cls->is_template
            && (uninstantiated_base_member(st, cls, n.children.back()->text, &unknown) || unknown)) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && names_member_of_base_to_be_made(*c, st); });
}

void request_measured_classes(const Node& n, SymbolTable& st) {
    if ((n.kind == NodeKind::SizeofType || n.kind == NodeKind::SizeofExpr) && !n.children.empty() && n.children[0])
        (void)request_class_instance(*n.children[0], st);
    for (const NodePtr& c : n.children) if (c) request_measured_classes(*c, st);
}

bool request_qualifying_classes(const Node& n, SymbolTable& st) {
    bool waiting = false;
    if (n.kind == NodeKind::QualifiedName) {
        for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
            const Node* q = n.children[i].get();
            // `PT::rebind<char>` with `using PT = Traits<P>;`.
            for (int hop = 0; q && q->kind == NodeKind::NameRef && hop < 8; ++hop) {
                const Declaration* const d = q->resolved_decl;
                q = d && !d->is_template && d->ast_node ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
            }
            if (q && q->kind == NodeKind::TemplateId && !class_instance_for_layout(*q, st))
                waiting |= request_class_instance(*q, st);
        }
    }
    for (const auto& c : n.children)
        if (c) waiting |= request_qualifying_classes(*c, st);
    return waiting;
}

bool request_constraint_decltype_classes(const Node& tree, SymbolTable& st,
                                         const Scope* scope) {
    const InstanceRegistry* registry = st.instance_registry();
    if (!registry) return false;
    bool pending = false;
    std::vector<NodePtr> owned;   // alias expansions and inferred types
    constexpr int kMaxAliasDepth = 8;
    // A class whose COMPLETENESS the operand needs: request its instance.
    auto need = [&](const Node& tid) {
        if (request_class_instance(tid, st)) pending = true;
    };
    auto need_type_of = [&](const Node& expr, const Scope* sc, bool peel_ptr) {
        UnevaluatedOperandScope unevaluated(sc);
        NodePtr ty = infer_type(expr, st, sc, registry);
        if (!ty) return;
        owned.push_back(std::move(ty));
        if (const Node* tid = class_tid_of_type(owned.back().get(), peel_ptr)) {
            need(*tid);
        }
    };
    std::function<void(const Node&, bool, int, const Scope*)> walk =
        [&](const Node& n, bool in_decltype, int alias_depth, const Scope* sc) {
        if (n.kind == NodeKind::DecltypeExpr) in_decltype = true;
        const Node* pattern = nullptr;
        if (alias_depth < kMaxAliasDepth && n.children.size() >= 2
            && n.children[1] && args_are_concrete(*n.children[1])) {
            if (const Node* td = decltype_alias_template_of(n, &pattern)) {
                // The substituted pattern, walked in the alias's own
                // scope (the arm-A rule of `scan_for_requests`).
                SubstitutionMap mapping;
                SubstitutionPackMap pack_mapping;
                owned.push_back(deep_copy(n));
                if (build_mapping(*td, *owned.back(), mapping, pack_mapping, st)) {
                    SubstitutionResult sub = substitute(*pattern, mapping,
                                                        pack_mapping, st.target_info());
                    if (sub.ok && sub.tree) {
                        const Scope* def = st.scope_for(td);
                        if (!def) def = st.scope_for(template_wrapped_decl(*td));
                        owned.push_back(std::move(sub.tree));
                        walk(*owned.back(), in_decltype, alias_depth + 1,
                             def ? def : sc);
                    }
                }
            }
        }
        if (in_decltype) {
            // [temp.inst]/2–3: only an operand that needs the class
            // COMPLETE instantiates it — a member access on an object of
            // that type, a name qualified by it, `sizeof` of it. A
            // pointer or reference to it, or a mention as a template
            // argument, does not.
            if (n.kind == NodeKind::MemberAccess && !n.children.empty()
                && n.children[0]) {
                need_type_of(*n.children[0], sc,
                             n.punct_id == PunctuatorId::Arrow);
            } else if (n.kind == NodeKind::QualifiedName) {
                for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
                    if (n.children[i]
                        && n.children[i]->kind == NodeKind::TemplateId) {
                        need(*n.children[i]);
                    }
                }
            } else if (n.kind == NodeKind::SizeofType && !n.children.empty()
                       && n.children[0]) {
                if (const Node* tid = class_tid_of_type(n.children[0].get(),
                                                        false)) {
                    need(*tid);
                }
            } else if (n.kind == NodeKind::SizeofExpr && !n.children.empty()
                       && n.children[0]) {
                need_type_of(*n.children[0], sc, false);
            }
        }
        for (const auto& c : n.children) {
            if (c) walk(*c, in_decltype, alias_depth, sc);
        }
    };
    walk(tree, false, 0, scope);
    return pending;
}

namespace {

// #1027 — a PLAIN (non-template) type alias whose target is a
// class-template TemplateId (`using NP = std::unique_ptr<N>;`).
//
// `spell_impl`'s NameRef peel walks the alias chain and then spells the
// target VERBATIM. That target's own TemplateArgList is only completed
// with the primary's DEFAULT arguments as a side effect of
// `build_mapping` mutating the node in place, the first time the
// instantiator materialises it — so what a use site spells depends on
// DOCUMENT ORDER. A lambda's closure class is hoisted to the front of
// the Root, ahead of the alias's own declaration, so
// `[]() -> std::vector<NP>` is spelled before anything filled
// `unique_ptr<N>`'s `default_delete<N>`, minting a DECOY key
// `vector<std::unique_ptr<N>, allocator<std::unique_ptr<N>>>` beside
// the engine-spelled one. Under `--program` that decoy is a second
// ir::Class for one specialization and other TUs resolve against it
// (#1018 mechanism 2).
//
// Re-canonicalise here instead of peeling one hop: run the same
// default-arg fill a direct use of the TemplateId gets, on a PRIVATE
// copy (a spelling path must never mutate the alias declaration's
// AST), and hand the completed tree back only when it actually GREW —
// so every already-complete spelling keeps its existing key byte for
// byte.
NodePtr try_reduce_plain_alias_tid(const Node& a, SymbolTable& st) {
    const Node* leaf = nullptr;
    if (a.kind == NodeKind::NameRef) {
        leaf = &a;
    } else if (a.kind == NodeKind::QualifiedName
               && !a.children.empty()
               && a.children.back()
               && a.children.back()->kind == NodeKind::NameRef) {
        // #1029 — hand `peel_alias_target` the QualifiedName NODE, not
        // its leaf: a namespace-qualified alias (`app::NP`) carries its
        // `resolved_decl` on the QualifiedName and leaves the leaf
        // NameRef unstamped, so the leaf alone never looked like an
        // alias and the decoy key survived.
        leaf = &a;
    }
    if (!leaf) return nullptr;
    // `peel_alias_target` already bounds the chain (4 hops) and
    // refuses a target carrying an unbound template parameter.
    const Node* tgt = canonical::peel_alias_target(*leaf);
    if (!tgt || tgt->kind != NodeKind::TemplateId
        || tgt->children.size() < 2 || !tgt->children[0]
        || !tgt->children[1]) {
        return nullptr;
    }
    const Node& head = *tgt->children[0];
    const Declaration* d = nullptr;
    if (head.kind == NodeKind::NameRef) {
        d = head.resolved_decl;
    } else if (head.kind == NodeKind::QualifiedName
               && !head.children.empty()
               && head.children.back()) {
        d = head.resolved_decl;
        if (!d) d = head.children.back()->resolved_decl;
    }
    if (!d || !d->template_decl_node) return nullptr;
    // Alias TEMPLATES belong to the other leg
    // (`try_reduce_alias_template_id`); this one only completes a
    // CLASS template's default arguments.
    if (d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl) {
        return nullptr;
    }
    const Node& tdecl = *d->template_decl_node;
    if (tdecl.kind != NodeKind::TemplateDecl || tdecl.children.empty()) {
        return nullptr;
    }
    const std::size_t before = tgt->children[1]->children.size();
    NodePtr tid_owned = deep_copy(*tgt);
    if (!tid_owned || tid_owned->children.size() < 2
        || !tid_owned->children[1]) {
        return nullptr;
    }
    DefaultFillScratch scratch{tid_owned.get()};
    SubstitutionMap mapping;
    SubstitutionPackMap pack_map;
    if (!build_mapping(tdecl, *tid_owned, mapping, pack_map, st)) {
        return nullptr;
    }
    if (tid_owned->children[1]->children.size() <= before) {
        return nullptr;  // nothing was missing — keep the existing key
    }
    if (!tree_is_fully_reduced(*tid_owned, &st)) return nullptr;
    std::string probe;
    if (!canonical::spell(*tid_owned, probe, st.target_info()) || probe.empty()) return nullptr;
    return tid_owned;
}

}  // namespace

// #1066 / C-2 — the reduce hook is RE-ENTRANT and had no cycle cut.
// Every reducer below can hand back a tree whose own argument
// positions the canonical speller then spells THROUGH this same hook
// (canonical_name.cpp `spell_arg_via_hook`), so a CIRCULAR alias
// recurses until the stack dies: `using R = typename ct<R>::type;`
// reduces `R` to a shape containing `R`, which reduces again.
//
// Such an alias was not hypothetical. A function-template instance
// keyed on a dependent alias NAME (`lcm<R>` — the #854 SCOPE-2 "bare
// renaming" hatch, written when a dependent NameRef could only be a
// template PARAMETER and later also admitting a dependent alias)
// substituted `M -> R` into the very body that declares `R`, and the
// substituted alias named itself. #1201 retired SCOPE 2, so that
// decoy is no longer filed at all; refusing to loop on a circular
// alias stays this function's job, because the speller reaches the
// same shape from a key that IS fileable.
//
// The cut is `canonical::AliasExpansionGuard` — ONE mechanism shared
// with the speller's own peel, which is re-entrant for exactly the
// same reason. It is keyed on the alias DECLARATION and has no depth
// backstop on purpose (a silent depth cut would spell a bare alias
// name into a key, i.e. mint a decoy); the key is sufficient because
// every leg left below carries its own bound
// (`try_reduce_alias_template_id_impl` depth 8,
// `try_reduce_plain_alias_tid` through `peel_alias_target`'s 4 hops,
// `try_reduce_decltype_arg` no alias chase). C-5a retired the one leg
// that recursed back into spelling, `try_reduce_alias_nameref`; that
// recursion now runs through the ONE engine's instance-member leg and
// is cut by the SAME rule as here — one re-entry key, no depth
// backstop, loud when it cuts — in `canonical::MemberExpansionGuard`,
// held at the top of `try_reduce_qname_member`. See canonical_name.h.
canonical::PreSpellHook alias_reduce_hook(SymbolTable& st) {
    return [&st](const Node& a) -> NodePtr {
        canonical::ReductionInProgress reducing;   // time6
        canonical::AliasExpansionGuard guard(a.resolved_decl);
        if (!guard.entered()) return nullptr;
        // Type intrinsics must reduce before specialization matching and
        // identity spelling, just like aliases and decltype (#2313).
        if (const Node* arg = semantics::underlying_type_intrinsic_arg(a)) {
            if (NodePtr r = semantics::underlying_type_for(*arg, st.target_info())) return r;
        }
        g_alias_tid_depth_cut = false;
        if (NodePtr r = try_reduce_alias_template_id(a, st)) return r;
        if (g_alias_tid_depth_cut) {
            // C-5 — the alias-template chain was cut by the depth
            // budget. Hand the speller a marker instead of letting it
            // fall back to the verbatim (decoy-minting) spelling.
            // Same per-alias distinctness rule as the peel cut: a
            // shared marker would file every over-budget chain under
            // ONE key (round-2 review). The node carries the alias's
            // own name; the speller adds the marker wrapper.
            canonical::note_spell_event();   // time6: not memoised
            static std::deque<std::string> markers;
            std::string m;
            canonical::spell_alias_depth_marker(a, m);
            markers.push_back(std::move(m));
            auto marker = std::make_unique<Node>();
            marker->kind = NodeKind::NameRef;
            marker->text = markers.back();
            marker->start_loc = a.start_loc;
            marker->end_loc = a.end_loc;
            return marker;
        }
        if (NodePtr r = try_reduce_decltype_arg(a, st)) return r;
        return try_reduce_plain_alias_tid(a, st);
    };
}

// `Opt<V>` in the body of a function template, with `using V = int;` in that body: the type is
// written in the instance, whose copies have no pin to a name in another template.
static bool names_block_alias_of_template(const Node& n) {
    const Declaration* const d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    const Scope* const in = d && d->ast_node && !d->is_template ? d->owning_scope : nullptr;
    if (!in || (in->kind != ScopeKind::Function && in->kind != ScopeKind::Block) || !scope_inside_template(in)) return false;
    const Node* const target = ast_helpers::alias_target_of(*d->ast_node);
    return target && !tree_has_dependent_name_ref(*target) && !subtree_has_decltype(*target);
}

static bool has_block_alias_of_template(const Node& n) {
    return names_block_alias_of_template(n)
        || std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && has_block_alias_of_template(*c); });
}

static void write_block_aliases_out(NodePtr& n) {
    for (int hop = 0; hop < 16 && names_block_alias_of_template(*n); ++hop)
        n = deep_copy(*ast_helpers::alias_target_of(*n->resolved_decl->ast_node));
    for (NodePtr& c : n->children)
        if (c) write_block_aliases_out(c);
}

NodePtr collapsed_reference_argument(const Node& arg, SymbolTable& st, const Scope* scope) {
    if (arg.kind == NodeKind::PointerType && arg.children.size() == 1 && arg.children[0]
        && arg.children[0]->kind == NodeKind::QualifiedType) {
        NodePtr pointee = collapsed_reference_argument(*arg.children[0], st, scope);
        if (!pointee || pointee->kind != NodeKind::FunctionType) return nullptr;
        NodePtr out = deep_copy(arg);
        out->children[0] = std::move(pointee);
        return out;
    }
    // `G` with `using G = const F;`.
    if (arg.kind == NodeKind::NameRef || arg.kind == NodeKind::QualifiedName) {
        const Node* t = &arg;
        const Declaration* d = nullptr;
        for (int hop = 0; t && hop < 16 && (t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName); ++hop) {
            d = t->kind == NodeKind::NameRef || t->resolved_decl || t->children.empty() || !t->children.back()
                ? t->resolved_decl : t->children.back()->resolved_decl;
            t = d && d->ast_node && !d->is_template ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        }
        return t && t->kind == NodeKind::QualifiedType ? collapsed_reference_argument(*t, st, d->owning_scope) : nullptr;
    }
    if (arg.kind != NodeKind::ReferenceType && arg.kind != NodeKind::QualifiedType) return nullptr;
    std::vector<NodePtr> held;
    const Node* function = nullptr;   // the function type that a cv in `arg` is written on
    // The reference that `t` names, through cv, which it drops ([dcl.ref]/1).
    const auto named_reference = [&](const Node* t) -> const Node* {
        bool cv = false;
        for (int hop = 0; t && hop < 16; ++hop) {
            cv = cv || t->kind == NodeKind::QualifiedType;
            t = ast_helpers::peel_cv(t);
            if (!t || t->kind == NodeKind::ReferenceType) return t;
            if (cv && t->kind == NodeKind::FunctionType) function = t;
            if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName
                && t->kind != NodeKind::TemplateId && t->kind != NodeKind::DecltypeExpr) return nullptr;
            const Node* next = t->kind == NodeKind::DecltypeExpr ? t
                : peel_type_alias_chain(t, st, scope ? scope : &st.root(), st.instance_registry());
            if (!next || next == t) {
                NodePtr reduced = t->kind == NodeKind::QualifiedName && args_are_concrete(*t)
                    ? try_reduce_qname_member(*t, st) : nullptr;
                if (!reduced) reduced = alias_reduce_hook(st)(*t);
                if (!reduced) return nullptr;
                next = reduced.get();
                held.push_back(std::move(reduced));
            }
            t = next;
        }
        return nullptr;
    };
    const Node* to = &arg;
    bool rvalue = true;
    int references = 0;
    while (const Node* ref = named_reference(to)) {
        rvalue = rvalue && ref->punct_id == PunctuatorId::LogicalAnd;
        to = ref->children.empty() ? nullptr : ref->children[0].get();
        ++references;
    }
    const int written = arg.kind == NodeKind::ReferenceType ? 1 : 0;
    if (function) to = function;
    if ((references == written && !function) || !to || !args_are_concrete(*to)) return nullptr;
    if (references == 0) return deep_copy(*to);
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::ReferenceType;
    out->punct_id = rvalue ? PunctuatorId::LogicalAnd : PunctuatorId::Amp;
    out->start_loc = arg.start_loc;
    out->end_loc = arg.end_loc;
    out->children.push_back(deep_copy(*to));
    return out;
}

bool template_arg_is_default_filled(const Node& arg) {
    // The per-argument flag alone (`fill` sets it on every argument it
    // appends, and copies carry it), as `canonical::arg_is_default_filled`
    // reads it since A9. The pointer set of `is_default_filled` answers a
    // different question about a TemplateId: "its OWN list was completed".
    // Read as this one, `ratio<86400>` completed to `ratio<86400, 1>` was
    // taken for a defaulted argument of `duration<long, ratio<86400>>` and
    // stripped with it: the matcher then saw `hours` and `seconds` as one
    // type, `common_type<T, T>` tied with the specialisation for two
    // durations, and the lowering silently read the first argument.
    return arg.is_default_filled_arg;
}

InstanceRegistry::~InstanceRegistry() {
    if (!keydbg::enabled()) return;
    std::fprintf(stderr, "[key-stat] %zu instances, %zu distinct keys\n",
                 entries_.size(), keys_.size());
}

const Instance* InstanceRegistry::find(std::string_view canonical_name) const {
    // #1049 A7 — the CPPLET_DBG_KEYS miss explainer. Only the by-NAME
    // view is hooked: a `find_for_template` bucket miss is the ordinary
    // "this overload has not been materialised yet" answer that
    // `materialize_one` asks on every instantiation, so reporting it
    // would bury the real drifts. Both arms are one branch on a cached
    // static bool when the env var is unset.
    auto it = by_name_.find(canonical_name);
    if (it != by_name_.end()) {
        if (keydbg::enabled()) keydbg::note_hit();
        return it->second;
    }
    if (keydbg::enabled()) keydbg::report_miss(*this, canonical_name);
    return nullptr;
}

const Instance* InstanceRegistry::find_for_template(
    const Node* template_decl,
    std::string_view canonical_name) const {
    if (!template_decl) return find(canonical_name);
    // Lookup ONLY in this template_decl's bucket. Returning a
    // by-name hit from a different template_decl's bucket would
    // alias overloaded function-template instances together
    // (`mismatch<int*, int*>` from 3-arg vs 4-arg overloads).
    // A cache miss here forces a fresh instantiation, which
    // populates this template_decl's bucket and gives the second
    // overload its own Instance.
    auto it_td = by_template_decl_.find(template_decl);
    if (it_td == by_template_decl_.end()) return nullptr;
    auto it = it_td->second.find(canonical_name);
    if (it == it_td->second.end()) return nullptr;
    return it->second;
}

Instance* InstanceRegistry::add(std::string name, NodePtr tree, int depth,
                                 const Node* template_decl) {
    auto entry = std::make_unique<Instance>();
    entry->name = std::move(name);
    entry->key = keys_.intern(entry->name);
    entry->tree = std::move(tree);
    entry->depth = depth;
    Instance* raw = entry.get();
    if (std::getenv("CPPLET_DBG_CHAIN")) {
        std::fprintf(stderr, "[inst-add] depth=%d key=%s\n", depth, raw->name.c_str());
    }
    // Map key uses the moved-in name's storage — stable for the
    // entry's lifetime.
    std::string_view name_sv(raw->name);
    by_name_[name_sv] = raw;
    if (const std::size_t open = name_sv.find('<'); open != std::string_view::npos)
        by_head_[name_sv.substr(0, open)].push_back(raw);
    if (template_decl) {
        by_template_decl_[template_decl][name_sv] = raw;
    }
    entries_.push_back(std::move(entry));
    return raw;
}

namespace {

// #556 — explicit specializations of a SINGLE class-template member
// (`template <> int C<int>::f() { … }`). There is no `C<int>` ClassBody
// in the source for the merge pass to splice into, so the definitions
// are collected here (refreshed at the top of every `instantiate_all`
// round, since earlier rounds can rewrite the TU) and applied to each
// freshly substituted class tree in `materialize_one`, just before that
// tree reaches the scope builder — so the specialized body is scoped,
// resolved and lowered exactly like an in-class member of the instance.
thread_local std::vector<semantics::MemberSpecialization> g_member_specs;
// Whether any of them specialises a member variable template (#3337).
thread_local bool g_member_variable_specs = false;

// The last name of a class name or a template-id's head.
std::string_view template_id_leaf_name(const Node& n) {
    const Node* h = &n;
    while (h && (h->kind == NodeKind::TemplateId
                 || h->kind == NodeKind::QualifiedName)
           && !h->children.empty()) {
        h = h->kind == NodeKind::TemplateId ? h->children.front().get()
                                            : h->children.back().get();
    }
    return h && h->kind == NodeKind::NameRef ? h->text : std::string_view{};
}

// Is the head of the template-id `tid` pinned to a template other than
// the one `template_decl` declares?
bool names_another_template(const Node& tid, const Node& template_decl,
                            const SymbolTable& st) {
    const Node* head = tid.kind == NodeKind::TemplateId && !tid.children.empty()
        ? tid.children[0].get() : nullptr;
    const Declaration* d = head ? head->resolved_decl : nullptr;
    if (!d && head && head->kind == NodeKind::QualifiedName
        && !head->children.empty() && head->children.back()) {
        d = head->children.back()->resolved_decl;
    }
    if (!d || !d->template_decl_node || d->specialization_of) return false;
    const Declaration* named = st.primary_for_template_decl(d->template_decl_node);
    const Declaration* own = st.primary_for_template_decl(&template_decl);
    return named && own && named != own && named->name == own->name;
}

// `c::`, for a qualifier `O<int>::M<char>` whose `O` is a template of the
// namespace `c`: the key of a member of an instance starts with it.
std::string namespace_of_qualifier(const Node& qualifier) {
    const Node* first = &qualifier;
    while ((first->kind == NodeKind::QualifiedName || first->kind == NodeKind::TemplateId)
           && !first->children.empty() && first->children[0]) {
        first = first->children[0].get();
    }
    std::string out;
    const Declaration* d = first->resolved_decl;
    if (!d || d->kind != DeclKind::Type) return out;
    for (const Scope* s = d->owning_scope; s && s->kind == ScopeKind::Namespace;
         s = s->parent) {
        if (s->name.empty()) return {};
        out.insert(0, "::");
        out.insert(0, std::string(s->name));
    }
    return out;
}

// An unqualified name in an explicit specialization of a member may be a member of the instance
// that the template does not have: one of a base, or of a partial specialization.
void unbind_unqualified_names(Node& n) {
    const Declaration* const d = n.resolved_decl;
    if (n.kind == NodeKind::NameRef && d && d->owning_scope
        && (d->owning_scope->kind == ScopeKind::Namespace || d->owning_scope->kind == ScopeKind::Global))
        n.resolved_decl = nullptr;
    // `n::x` names a member of `n` alone, `o.x` one of the class of `o`.
    const std::size_t last = n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess
        ? 1 : n.children.size();
    for (std::size_t i = 0; i < last && i < n.children.size(); ++i)
        if (n.children[i]) unbind_unqualified_names(*n.children[i]);
}
// The names in the copy `n` of an explicit specialization of a member are looked up again, in the
// instance: they were bound to the members of the template and to the locals of the definition.
void bind_names_in_the_instance(Node& n, const InjectedClassNameMap& injected, SymbolTable& st) {
    SubstitutionResult own = substitute(n, SubstitutionMap{}, SubstitutionPackMap{}, injected, st.target_info());
    if (own.tree) n.children = std::move(own.tree->children);
    unbind_unqualified_names(n);
}

// Apply every collected specialization whose qualifier spells the same
// canonical name as this instance. Runs BEFORE `register_declaration`:
// splicing afterwards would leave the bodiless declaration's
// `Declaration` in the class scope alongside the new one.
// The instance is offered under two spellings because `materialize_one`
// may decorate its own: `bare` is what `spell_canonical` produced,
// `canonical` may carry the #357 namespace prefix. The qualifier in the
// source (`C<int>`) spells like the bare one — but so does the qualifier
// of another template of that name, so the bare match counts only for a
// class that is no member of another instance (`R<int>::In<char>` is not
// the `In<char>` of the global `In`), and not against the qualifier's pin.
void apply_member_specializations(SymbolTable& st,
                                  const Node& template_decl,
                                  bool member_of_instance,
                                  const std::string& canonical,
                                  const std::string& bare,
                                  const InjectedClassNameMap& injected,
                                  NodePtr& class_tree,
                                  std::vector<const Node*>& spliced) {
    if (g_member_specs.empty()) return;
    if (!class_tree || class_tree->kind != NodeKind::ClassDecl) return;
    const semantics::ParamTypeSpeller speller =
        [&st](const Node& type, std::string& out) {
            return spell_with_st(type, out, st);
        };
    for (const semantics::MemberSpecialization& ms : g_member_specs) {
        if (!ms.qualifier || !ms.def) continue;
        // #1228: an unspellable qualifier names no instance. It used to
        // spell as `<expr>`, which could match a filed `<expr>` key and
        // splice a specialization into an unrelated instance; declining
        // is the same answer the registry would give.
        auto names_instance = [&](const Node& qualifier) {
            std::string key;
            return spell_with_st(qualifier, key, st)
                   && (key == canonical
                       || (member_of_instance
                           && namespace_of_qualifier(qualifier) + key == canonical)
                       || (key == bare && !member_of_instance
                           && !names_another_template(qualifier,
                                                      template_decl, st)));
        };
        if (!names_instance(*ms.qualifier)) {
            // As the instance's key has it: `R<1 + 1>` is `R<2>`, and
            // `In<char>` is `In<char, 2>` for `class U, int N = 2`.
            const NodePtr valued = deep_copy(*ms.qualifier);
            const DefaultFillScratch scratch{valued.get()};
            const InstanceRegistry* reg = st.instance_registry();
            semantics::fold_template_arg_constants(*valued, st);
            fold_nttp_args_in_instance_body(*valued, st,
                                            reg ? reg->root_ast() : nullptr);
            const Node* declared = template_wrapped_decl(template_decl);
            if (declared && declared->kind == NodeKind::ClassDecl
                && !declared->children.empty() && declared->children[0]
                && template_id_leaf_name(*valued)
                       == template_id_leaf_name(*declared->children[0])) {
                SubstitutionMap fill_only;
                SubstitutionPackMap fill_only_packs;
                build_mapping(template_decl, *valued, fill_only,
                              fill_only_packs, st);
            }
            if (!names_instance(*valued)) continue;
        }
        if (ms.replaces_class) {
            NodePtr replacement = deep_copy(*ms.def);
            bind_names_in_the_instance(*replacement, injected, st);
            replacement->children[0] = std::move(class_tree->children[0]);
            class_tree = std::move(replacement);
            spliced.push_back(class_tree.get());
            continue;
        }

        if (Node* const sp =
                semantics::splice_member_specialization(*class_tree, *ms.def,
                                                        ms.member_template,
                                                        &speller)) {
            bind_names_in_the_instance(*sp, injected, st);
            sp->is_concrete_member_specialization = true;
            spliced.push_back(sp);
        }
    }
}

// Walk a subtree and replace any NameRef whose `text` matches a key
// in `field_map` AND whose `resolved_decl` is one of the parameter
// declarations the closure captured-by-pack, with the corresponding
// closure-field Declaration. Skips nested LambdaExprs (their own
// captures live in a different closure class). Used to retarget the
// substituted body of a pack-capture lambda away from the outer
// function's params and onto the new closure's fields.
void retarget_pack_body(
        Node& n,
        const std::unordered_map<std::string_view, Declaration*>& field_map,
        const std::unordered_set<const Declaration*>& source_params,
        SymbolTable& st, bool constant = false) {
    if (n.kind == NodeKind::LambdaExpr) {
        // The initializer of `[z = v]` is evaluated in this body.
        if (n.children.empty() || !n.children[0] || n.children[0]->kind != NodeKind::CaptureList) return;
        for (auto& cap : n.children[0]->children) {
            if (!cap || cap->punct_id == PunctuatorId::Ellipsis) continue;
            for (std::size_t i = 1; i < cap->children.size(); ++i)
                if (cap->children[i]) retarget_pack_body(*cap->children[i], field_map, source_params, st);
        }
        return;
    }
    if (n.kind == NodeKind::NameRef) {
        auto it = field_map.find(n.text);
        if (it != field_map.end()
            && n.resolved_decl
            && source_params.count(n.resolved_decl)) {
            const Declaration* variable =
                constant ? constant_behind_capture(st, *it->second, n.tu_order) : nullptr;
            n.resolved_decl = variable ? const_cast<Declaration*>(variable) : it->second;
        }
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (n.children[i])
            retarget_pack_body(*n.children[i], field_map, source_params, st,
                               constant || ast_helpers::requires_constant(n, i));
    }
}

// True when `t` is a still-unresolved `auto` type slot (bare, or
// wrapped in the reference/qualifier layers a capture field can carry).
bool is_auto_type_node(const Node& t) {
    if (t.kind == NodeKind::BuiltinType) {
        return t.keyword_id == KeywordId::Auto;
    }
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType) {
        return !t.children.empty() && t.children[0]
            && is_auto_type_node(*t.children[0]);
    }
    return false;
}

// The lambda of the pattern that `lower_lambdas` tagged `tag`: substitution copies the tag. A lambda
// of an instance that the pattern does not have came in with a template argument, and is no lambda of
// the instance.
const Node* find_primary_lambda(const Node& pattern,
                                 std::string_view tag) {
    if (pattern.kind == NodeKind::LambdaExpr && pattern.text == tag) {
        return &pattern;
    }
    for (const auto& c : pattern.children) {
        if (!c) continue;
        if (const Node* hit = find_primary_lambda(*c, tag)) return hit;
    }
    return nullptr;
}

// The per-instance `operator()` body is a DEEP COPY of the instance
// LambdaExpr's body, and a deep copy keeps every `resolved_decl` —
// so a NameRef naming a local of the lambda body (`Arg<T> z; z.n()`)
// still pointed at the Declaration of the ORIGINAL body's VarDecl,
// a node that is not in this function. The lowerer binds a local by
// its Declaration's AST node, found no slot for it in `operator()`,
// and lowered every use to `<untyped>` / "ambiguous or unresolved
// name: z" — for EVERY per-instance closure, capturing ones
// included (CB-189(c) never had a body local that was used).
// The copy needs what scope_builder gives any function body: one
// Scope per scope-introducing node, re-parented onto the copy, and
// one Declaration per name declared there, over the COPY's node;
// then every pin into the original body is moved onto its twin.
// Structure is identical by construction (deep_copy), so the walk
// pairs nodes by position.
// The Scopes and Declarations are copied WHOLE (`SymbolTable::
// clone_scope` / `clone_declaration`: the struct's own copy, complete by
// construction — round 1 copied a hand-picked field list and dropped
// `enumerator_value`, so `enum { q = 5 }; return q;` read 0 in every
// instance lambda), then every LINK into the original body — a node, a
// Declaration or a Scope of the region — is moved onto its twin by the
// struct's own list (`remap_scope_links` / `remap_declaration_links`,
// next to each struct, pinned by a sizeof check so a new field cannot be
// forgotten). A link OUT of the region (an enclosing class, a namespace
// Declaration) is kept.
void clone_body_scopes(SymbolTable& st, const Node& orig, Node& copy,
                       Scope* outer) {
    std::unordered_map<const Node*, Node*> node_map;
    std::function<void(const Node&, Node&)> pair =
        [&](const Node& o, Node& c) {
        node_map[&o] = &c;
        const std::size_t k = std::min(o.children.size(),
                                       c.children.size());
        for (std::size_t i = 0; i < k; ++i) {
            if (o.children[i] && c.children[i]) {
                pair(*o.children[i], *c.children[i]);
            }
        }
    };
    pair(orig, copy);
    std::unordered_map<const Scope*, Scope*> scope_map;
    std::unordered_map<const Declaration*, Declaration*> decl_map;
    std::vector<std::pair<const Scope*, Scope*>> order;
    // Pre-order, so a parent scope is cloned before its children.
    std::function<void(const Node&)> clone_scopes = [&](const Node& o) {
        Scope* s = st.scope_for(&o);
        if (s && s->ast_node == &o && !scope_map.count(s)) {
            auto pit = scope_map.find(s->parent);
            Scope* parent = pit != scope_map.end() ? pit->second : outer;
            Node* c = node_map[&o];
            Scope* ns = st.clone_scope(*s, parent, c);
            st.bind_node_scope(c, ns);
            scope_map[s] = ns;
            order.push_back({s, ns});
        } else if (s && s->ast_node != &o) {
            // The initializer of a capture belongs to the scope around its lambda.
            if (const auto around = scope_map.find(s); around != scope_map.end())
                st.bind_node_scope(node_map[&o], around->second);
        }
        for (const auto& ch : o.children) {
            if (ch) clone_scopes(*ch);
        }
    };
    clone_scopes(orig);
    std::vector<std::pair<const Declaration*, Declaration*>> decl_order;
    for (auto& [os, ns] : order) {
        for (const auto& [nm, decls] : os->by_name) {
            for (const Declaration* d : decls) {
                if (!d || !d->ast_node) continue;
                auto nit = node_map.find(d->ast_node);
                if (nit == node_map.end()) continue;
                Declaration* nd =
                    st.clone_declaration(*d, ns, nit->second);
                decl_map[d] = nd;
                decl_order.push_back({d, nd});
            }
        }
    }
    auto map_node = [&](const Node* n) -> const Node* {
        auto it = node_map.find(n);
        return it != node_map.end() ? it->second : n;
    };
    // A region Declaration's twin, null for any other (the link stays).
    auto twin_decl = [&](const Declaration* d) -> Declaration* {
        auto it = decl_map.find(d);
        return it != decl_map.end() ? it->second : nullptr;
    };
    auto map_scope = [&](Scope* s) -> Scope* {
        auto it = scope_map.find(s);
        return it != scope_map.end() ? it->second : s;
    };
    for (auto& [os, ns] : order) {
        remap_scope_links(*ns, *os, twin_decl, map_scope);
    }
    for (auto& [od, nd] : decl_order) {
        remap_declaration_links(*nd, *od, map_node, twin_decl,
                                map_scope);
    }
    // Every pin into the region moves onto its twin. A pin OUT of the
    // region was made by the instance resolver on the INLINE LambdaExpr,
    // whose body it resolved through plain parents — no closure edge, so
    // no [basic.scope.pdecl] on the instance's blocks: `[]{ Node n; };
    // struct Node {…};` pinned `Node` to the LATER local class, and this
    // copy is what lowers (the primary closure, which main lowered, was
    // resolved through the edge and was right). Such a pin is re-derived
    // by lookup itself from the copy's own scope, i.e. across the edge
    // with all its rules (`LambdaEdgeWalk`, lookup.h): one candidate is
    // the answer, anything else leaves the name unpinned for the later
    // rounds rather than naming a declaration the lambda cannot see.
    std::function<void(Node&, Scope*)> repin = [&](Node& n, Scope* cur) {
        if (Scope* own = st.scope_for(&n)) cur = own;
        if (n.resolved_decl) {
            auto it = decl_map.find(n.resolved_decl);
            if (it != decl_map.end()) {
                n.resolved_decl = it->second;
            } else if (n.kind == NodeKind::NameRef && cur) {
                LambdaEdgeWalk edge;
                if (edge.pin_declared_after(cur, n.resolved_decl)) {
                    LookupRequest req;
                    req.path.push_back(n.text);
                    req.from_scope = cur;
                    req.tu = n.tu_index;
                    LookupResult r = lookup(st, req);
                    n.resolved_decl = r.candidates.size() == 1
                                          ? r.candidates.front()
                                          : nullptr;
                }
            }
        }
        for (auto& ch : n.children) {
            if (ch) repin(*ch, cur);
        }
    };
    repin(copy, outer);
    // The closures of the lambdas in the body were made before the one around them: they too name
    // what is declared in the copy, a local class for one.
    const std::function<void(Node&)> follow = [&](Node& n) {
        if (n.kind == NodeKind::LambdaExpr && !n.text.empty()) {
            const auto* const named = st.root().find_direct(n.text);
            Node* const closure = named && named->size() == 1 && named->front()->ast_node != &n
                ? const_cast<Node*>(named->front()->ast_node) : nullptr;
            Scope* const members = closure && closure->kind == NodeKind::ClassDecl ? st.scope_for(closure) : nullptr;
            if (members) {
                if (const auto around = scope_map.find(members->lambda_enclosing); around != scope_map.end())
                    members->lambda_enclosing = around->second;
                const std::function<void(Node&)> move = [&](Node& m) {
                    if (const auto twin = decl_map.find(m.resolved_decl); twin != decl_map.end())
                        m.resolved_decl = twin->second;
                    for (auto& c : m.children)
                        if (c) move(*c);
                };
                move(*closure);
            }
        }
        for (auto& c : n.children)
            if (c) follow(*c);
    };
    follow(copy);
}

// Synthesize a per-instance closure class for one pack-capture
// LambdaExpr. The instance tree already has the substituted body
// (the `(xs + ...)` fold is expanded; `xs` names point at outer
// function params). We mint a fresh class, build VarDecl fields
// matching the expanded capture, register Declarations in a
// freshly-made class scope, and re-target the body's NameRefs at
// the new fields so the lower-pass synthesises `this->vs_N`
// accesses uniformly.
//
// Returns true when the LambdaExpr was rewritten, false otherwise.
// The innermost scope of `root` (an instance tree) that encloses `le`:
// the nearest proper ancestor of the LambdaExpr that owns a bound Scope.
// Null when none is bound (the edge is then simply absent).
Scope* instance_enclosing_scope(SymbolTable& st, const Node& root,
                                const Node& le) {
    Scope* found = nullptr;
    std::function<bool(const Node&, Scope*)> walk =
        [&](const Node& n, Scope* inner) -> bool {
        if (&n == &le) { found = inner; return true; }
        Scope* s = st.scope_for(&n);
        if (s && s->ast_node == &n) inner = s;
        for (const auto& c : n.children) {
            if (c && walk(*c, inner)) return true;
        }
        return false;
    };
    walk(root, nullptr);
    return found;
}

// The names in `n` of the explicit object parameter `param` of a lambda, `this auto&& self`, name
// `self`, the declaration that stands for it in the body of the call operator.
void name_explicit_object(Node& n, const Node& param, const Declaration& self) {
    if (n.kind == NodeKind::NameRef && n.resolved_decl && n.resolved_decl->ast_node == &param)
        n.resolved_decl = &self;
    for (auto& c : n.children)
        if (c) name_explicit_object(*c, param, self);
}

// The member-template `operator()` of a per-instance closure: the
// scope builder has just built the copy's own scopes and Declarations
// (`register_declaration`), but the body — deep-copied out of the
// instance's LambdaExpr — still pins the INSTANCE's body locals and the
// lambda's own parameters there. Pair the two bodies node by node
// (structure is identical by construction, as in `clone_body_scopes`)
// and move every pin to a declaration of the ORIGINAL region onto the
// declaration the builder made for the twin node under the same name.
// A pin to a parameter of the same name that is not the copy's own is
// moved onto the copy's. A pin out of the region (a closure field, an
// enclosing instance member, a namespace entity) is left alone.
void repin_copied_body(SymbolTable& st, const Node& orig_body,
                       Node& op_fd) {
    // (return type, name, parameters, body), then the noexcept-specifier and
    // the requires-clause.
    if (op_fd.children.size() < 4 || !op_fd.children[3]) return;
    Node& copy_body = *op_fd.children[3];
    std::unordered_map<const Node*, Node*> node_map;
    std::function<void(const Node&, Node&)> pair =
        [&](const Node& o, Node& c) {
        node_map[&o] = &c;
        const std::size_t k = std::min(o.children.size(),
                                       c.children.size());
        for (std::size_t i = 0; i < k; ++i) {
            if (o.children[i] && c.children[i]) {
                pair(*o.children[i], *c.children[i]);
            }
        }
    };
    pair(orig_body, copy_body);
    std::unordered_map<const Declaration*, Declaration*> decl_map;
    auto twin_in = [&](const Scope* os, Scope* ns) {
        for (const auto& [nm, decls] : os->by_name) {
            for (const Declaration* d : decls) {
                if (!d || !d->ast_node) continue;
                auto nit = node_map.find(d->ast_node);
                if (nit == node_map.end()) continue;
                auto cit = ns->by_name.find(nm);
                if (cit == ns->by_name.end()) continue;
                for (Declaration* nd : cit->second) {
                    if (nd && nd->ast_node == nit->second) {
                        decl_map[d] = nd;
                        break;
                    }
                }
            }
        }
    };
    std::function<void(const Node&)> scopes = [&](const Node& o) {
        const Scope* os = st.scope_for(&o);
        auto nit = node_map.find(&o);
        if (os && os->ast_node == &o && nit != node_map.end()) {
            Scope* ns = st.scope_for(nit->second);
            if (ns && ns->ast_node == nit->second) twin_in(os, ns);
        }
        for (const auto& ch : o.children) {
            if (ch) scopes(*ch);
        }
    };
    scopes(orig_body);
    std::unordered_map<std::string_view, Declaration*> params;
    if (Scope* fs = st.scope_for(&op_fd);
        fs && op_fd.children[2]
        && op_fd.children[2]->kind == NodeKind::ParamList) {
        for (const auto& pd : op_fd.children[2]->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.size() < 2 || !pd->children[1]) continue;
            auto it = fs->by_name.find(pd->children[1]->text);
            if (it == fs->by_name.end()) continue;
            for (Declaration* d : it->second) {
                if (d && d->ast_node == pd.get()) {
                    params[pd->children[1]->text] = d;
                }
            }
        }
    }
    // A pin OUT of the region that the lambda cannot see — reached
    // across the closure edge, declared AFTER the lambda — is
    // re-derived by lookup from the copy's own scope, exactly as
    // `clone_body_scopes` does for the non-template copy (the instance
    // resolver pinned the inline body through plain parents).
    std::function<void(Node&, Scope*)> repin = [&](Node& n, Scope* cur) {
        if (Scope* own = st.scope_for(&n)) {
            if (own->ast_node == &n) cur = own;
        }
        if (n.resolved_decl) {
            auto it = decl_map.find(n.resolved_decl);
            if (it != decl_map.end()) {
                n.resolved_decl = it->second;
            } else if (n.kind == NodeKind::NameRef) {
                const Declaration* d = n.resolved_decl;
                auto pit = params.find(n.text);
                LambdaEdgeWalk edge;
                if (pit != params.end() && d != pit->second
                    && d->kind == DeclKind::Variable && d->ast_node
                    && d->ast_node->kind == NodeKind::ParamDecl) {
                    n.resolved_decl = pit->second;
                } else if (cur && edge.pin_declared_after(cur, d)) {
                    LookupRequest req;
                    req.path.push_back(n.text);
                    req.from_scope = cur;
                    req.tu = n.tu_index;
                    LookupResult r = lookup(st, req);
                    n.resolved_decl = r.candidates.size() == 1
                                          ? r.candidates.front()
                                          : nullptr;
                }
            }
        }
        for (auto& ch : n.children) {
            if (ch) repin(*ch, cur);
        }
    };
    for (std::size_t i = 3; i < op_fd.children.size(); ++i)
        if (op_fd.children[i]) repin(*op_fd.children[i], st.scope_for(&op_fd));
}

// Is there a name in this type that nothing binds, or a template parameter?
bool names_template_parameter(const Node& type) {
    if (type.kind == NodeKind::NameRef
        && (!type.resolved_decl || type.resolved_decl->kind == DeclKind::TemplateParam)) return true;
    return std::any_of(type.children.begin(), type.children.end(), [](const NodePtr& c) {
        return c && names_template_parameter(*c); });
}

// The member `name` of the closure whose operator() has a lambda written at `from`.
const Node* member_of_enclosing_closure(const Scope* from, std::string_view name) {
    while (from && from->kind != ScopeKind::Class) from = from->parent;
    if (!from || !from->ast_node || !is_closure_class_decl(*from->ast_node)) return nullptr;
    const auto* const found = from->find_direct(name);
    const Declaration* const d = found && found->size() == 1 ? found->front() : nullptr;
    const Node* const field = d ? d->ast_node : nullptr;
    return field && field->kind == NodeKind::VarDecl && !field->children.empty()
        && field->children[0] && !names_template_parameter(*field->children[0]) ? field : nullptr;
}

// The type of `*this` in the call operator of a closure whose member `__this` has the
// type `field`: a pointer, or with `[*this]` the object, const as the operator is.
NodePtr this_object_type(const Node& field, bool const_operator) {
    const Node* t = &field;
    while (t->kind == NodeKind::QualifiedType && !t->children.empty() && t->children[0]
           && t->children[0]->kind != NodeKind::NameRef && t->children[0]->kind != NodeKind::TemplateId)
        t = t->children[0].get();
    if (t->kind == NodeKind::PointerType)
        return t->children.empty() || !t->children[0] ? nullptr : deep_copy(*t->children[0]);
    if (!const_operator || (t->kind == NodeKind::QualifiedType && t->keyword_id == KeywordId::Const))
        return deep_copy(*t);
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedType;
    q->keyword_id = KeywordId::Const;
    q->start_loc = field.start_loc;
    q->end_loc = field.end_loc;
    q->children.push_back(deep_copy(*t));
    return q;
}

void rescope_decltypes(SymbolTable& st, Node& n, Scope* at) {
    if (Scope* s = st.scope_for(&n); s && s->ast_node == &n) at = s;
    if (n.kind == NodeKind::DecltypeExpr) n.decltype_definition_scope = at;
    for (const auto& c : n.children)
        if (c) rescope_decltypes(st, *c, at);
}

bool synthesize_for_lambda(Node& le, SymbolTable& st, Node& root,
                              int& fresh_id) {
    if (le.text.empty()) return false;
    if (le.children.empty()
        || le.children[0]->kind != NodeKind::CaptureList) return false;
    Node& caps = *le.children[0];

    const ReadThroughCaptures nested;
    // The captures in order. The resolved_decl of each names the source
    // function param that provides this slot's value at construct time.
    struct CapEntry {
        std::string_view name;
        Declaration* src_decl;
        // `Capture::is_pack` is the BY-REF marker on a capture
        // (lambda_expr.cpp:342; pack-ness is `punct_id == Ellipsis`).
        // It decides the field's SHAPE — see `capture_field_type`.
        bool by_ref;
        // #870 — the `this` / `*this` capture: ONE field `__this`, at
        // the capture's own POSITION in the list (lower_expr.cpp fills
        // the closure `Construct` slot i from capture entry i).
        // `by_ref` is unused for it; `star_this` is `[*this]`.
        bool is_this = false;
        bool star_this = false;
        // #1703 — an init-capture's initializer (`[v = e]`, `[&r = e]`):
        // the field's type is deduced from it, never looked up by name.
        const Node* init = nullptr;
    };
    std::vector<CapEntry> entries;
    // Walk caps.children in their original order so closure-field
    // order matches the LambdaExpr's capture-list order — the
    // post-instantiation `Construct` call (built from the primary
    // closure's field layout) hands arguments positionally, so
    // mismatched order silently writes f-ptr into the wrong slot
    // and the body's call dispatches through whatever bytes
    // happen to land in `this->f`. CB-183.
    for (const auto& cap_owned : caps.children) {
        const Node* cap = cap_owned.get();
        if (!cap) continue;
        if (cap->keyword_id == KeywordId::This) {
            // `Capture::is_pack` on a this-capture is the `[*this]`
            // marker (lambda_expr.cpp), as `resolve_for_lambda` reads it.
            entries.push_back({std::string_view("__this"), nullptr, false,
                               /*is_this=*/true, cap->is_pack});
            continue;
        }
        // A pack without elements (`walk_lambda_with_packs`, substitute.cpp).
        if (cap->punct_id == PunctuatorId::Ellipsis) continue;
        // First non-null NameRef child
        // pins the captured entity. By-ref `[&x]` and by-value
        // `[x]` share the same AST shape here, but NOT the same
        // field type — `cap->is_pack` (the by-ref marker) is carried
        // on the entry and applied by `capture_field_type` below.
        // Reading the source param's declared type verbatim was
        // #1058.
        //
        // #1703 — an init-capture (`[v = e]`: the name, then the
        // initializer, the shape `bind_capture_types` tests) declares
        // its own variable; a same-named local or parameter is not the
        // entity, so the entry carries the initializer instead.
        if (cap->children.size() >= 2 && cap->children[0]
            && cap->children[0]->kind == NodeKind::NameRef
            && cap->children[1]) {
            const Node& v = *cap->children[0];
            entries.push_back({v.text,
                               const_cast<Declaration*>(v.resolved_decl),
                               cap->is_pack, false, false,
                               cap->children[1].get()});
            continue;
        }
        const Node* nm = nullptr;
        for (const auto& c : cap->children) {
            if (c && c->kind == NodeKind::NameRef) {
                nm = c.get(); break;
            }
        }
        if (!nm) continue;
        if (!nm->resolved_decl) {
            // No pinned resolution — likely a substitute-introduced
            // bare NameRef. Look up the name in the surrounding
            // function's ParamList below; we still add the entry
            // with a null src_decl placeholder.
            entries.push_back({nm->text, nullptr, cap->is_pack});
            continue;
        }
        entries.push_back({nm->text,
                            const_cast<Declaration*>(nm->resolved_decl),
                            cap->is_pack});
    }
    // Mint a fresh class name unique per pack-lambda instance.
    std::string raw = std::string(le.text) + "_" + std::to_string(fresh_id++);
    std::string_view class_name = st.intern(raw);

    // Synthesize the ClassDecl/ClassBody/FuncDef tree. The
    // operator() body is the LambdaExpr's existing body — already
    // pack-expanded by substitution.
    auto class_decl = std::make_unique<Node>();
    class_decl->kind = NodeKind::ClassDecl;
    class_decl->lambda_pointer_conversion = classify_lambda_pointer_conversion(le);
    // Pack expansion has produced actual capture entries in this instance.
    if (!entries.empty() && class_decl->lambda_pointer_conversion
            == LambdaPointerConversion::DependentCapturePack) {
        class_decl->lambda_pointer_conversion = LambdaPointerConversion::Unavailable;
    }
    class_decl->keyword_id = KeywordId::Struct;
    class_decl->start_loc = le.start_loc;
    class_decl->end_loc = le.end_loc;

    auto name_n = std::make_unique<Node>();
    name_n->kind = NodeKind::NameRef;
    name_n->text = class_name;
    name_n->start_loc = le.start_loc;
    name_n->end_loc = le.end_loc;
    class_decl->children.push_back(std::move(name_n));

    auto body = std::make_unique<Node>();
    body->kind = NodeKind::ClassBody;
    body->keyword_id = KeywordId::Struct;
    body->start_loc = le.start_loc;
    body->end_loc = le.end_loc;

    // Build a class scope so name lookup inside the operator() body
    // finds the fields by name. We register Declarations onto this
    // scope directly; scope_builder doesn't see synthesized
    // post-instantiation classes.
    Scope* class_scope = st.make_scope(ScopeKind::Class,
                                         &st.root(),
                                         class_decl.get());
    st.bind_node_scope(class_decl.get(), class_scope);
    // [expr.prim.lambda.closure]/2 + [basic.lookup.unqual]: the lambda
    // body is in the scope the lambda was WRITTEN in — here, inside THIS
    // instance (the member function of `S<int>`, the body of `f<int>`),
    // so an unqualified name the body does not declare continues outward
    // from there: the instance's blocks, its class (a static member, a
    // member type, an enumerator shadowing a same-named global), then
    // the namespace. The class is registered at namespace scope (its
    // `parent`), exactly like the primary closure `lower_lambdas` parks
    // there, and the primary gets the same edge from scope_builder
    // (#1397, `Scope::lambda_enclosing`); lookup crosses it with the
    // capture filter — an automatic local or parameter that would need a
    // capture stays unreachable (the field, one scope earlier, is what a
    // capture names), and a declaration written after the lambda is not
    // seen. Without the edge the walk went body → closure → namespace,
    // and a member that shadows a global silently bound the GLOBAL.
    class_scope->lambda_enclosing = instance_enclosing_scope(st, root, le);

    // One VarDecl field per capture entry, named identically. Type
    // slot is a deep-copy of the source param's declared type.
    std::unordered_map<std::string_view, Declaration*> field_map;
    // Look up each capture name in the enclosing function's
    // ParamList — the source-of-truth for the type and a stable
    // Declaration to add to `source_params` for the body retarget.
    // We accept any ascending scope walk from the lambda site, but
    // the immediate ParamList is where pack-expanded param decls
    // live.
    auto find_param_in_root = [&](std::string_view nm,
                                    const Node*& out_type,
                                    Declaration*& out_decl) -> bool {
        // BFS for a FuncDef ancestor containing this name in its
        // ParamList. The root passed here is the instance tree (a
        // FuncDef); checking it directly is enough.
        std::function<bool(const Node&)> walk_param =
            [&](const Node& node) -> bool {
            // FuncDef has ParamList at index 2 (ReturnType, NameRef,
            // ParamList, Block). CtorDef has it at index 1 (NameRef,
            // ParamList, [MemInitList], Block) — CB-189(c).
            const Node* pl_ptr = nullptr;
            if (node.kind == NodeKind::FuncDef
                && node.children.size() >= 3) {
                pl_ptr = node.children[2].get();
            } else if (node.kind == NodeKind::CtorDef
                && node.children.size() >= 2) {
                pl_ptr = node.children[1].get();
            }
            if (pl_ptr) {
                const Node& pl = *pl_ptr;
                if (pl.kind == NodeKind::ParamList) {
                    for (const auto& pd : pl.children) {
                        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                        if (pd->children.size() < 2) continue;
                        const Node& nm_n = *pd->children[1];
                        if (nm_n.kind != NodeKind::NameRef) continue;
                        if (nm_n.text != nm) continue;
                        out_type = pd->children[0].get();
                        // ParamDecl is the AST. We need the matching
                        // Declaration in scope. The instance's scope
                        // for the FuncDef has Variable decls for
                        // each param.
                        if (Scope* fs = st.scope_for(&node)) {
                            const auto* found = fs->find_direct(nm);
                            if (found) {
                                for (Declaration* d : *found) {
                                    if (d->ast_node == pd.get()) {
                                        out_decl = d;
                                        break;
                                    }
                                }
                            }
                        }
                        return true;
                    }
                }
            }
            for (const auto& c : node.children) {
                if (c && walk_param(*c)) return true;
            }
            return false;
        };
        return walk_param(root);
    };
    // A captured entity that is a LOCAL of the enclosing function
    // rather than a parameter. Its VarDecl in the INSTANCE tree is the
    // same source of truth the parameter walk uses: instantiation has
    // already re-pinned the type's names onto the INSTANCE's
    // declarations. The primary-closure fallback below has not — the
    // primary's field type still names the PRIMARY template's members,
    // and a nested class of a class template has no ir::Class under
    // that key, so `[c]` over a `W<X>::Ctx` local lowered to
    // `(Field c ?)` and every `c.k` to
    // `Placeholder "member-access on non-class type"` (#1315, the
    // #1058 family).
    //
    // The ancestor chain root → … → LambdaExpr, computed once: only
    // the Blocks ON it scope over the capture, and inside each of them
    // only the declarations that PRECEDE the child the lambda sits in.
    std::vector<const Node*> le_path;
    {
        std::function<bool(const Node&)> build_path =
            [&](const Node& node) -> bool {
            le_path.push_back(&node);
            if (&node == &le) return true;
            for (const auto& c : node.children) {
                if (c && build_path(*c)) return true;
            }
            le_path.pop_back();
            return false;
        };
        build_path(root);
    }
    auto find_local_in_root = [&](std::string_view nm,
                                    const Node*& out_type,
                                    Declaration*& out_decl) -> bool {
        // Innermost block FIRST: an inner declaration shadows an outer
        // one of the same name, and the capture names the shadowing
        // entity.
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (node.kind != NodeKind::Block) continue;
            std::size_t upto = node.children.size();
            if (i + 1 < le_path.size()) {
                for (std::size_t j = 0; j < node.children.size(); ++j) {
                    if (node.children[j].get() == le_path[i + 1]) {
                        upto = j + 1;
                        break;
                    }
                }
            }
            for (std::size_t j = 0; j < upto; ++j) {
                const auto& vd = node.children[j];
                if (!vd || vd->kind != NodeKind::VarDecl) continue;
                if (vd->children.size() < 2 || !vd->children[0]
                    || !vd->children[1]) continue;
                if (vd->children[1]->kind != NodeKind::NameRef) continue;
                if (vd->children[1]->text != nm) continue;
                // An `auto` slot is not a type yet (a local closure, a
                // deduced init). This declaration is still the one the
                // capture names, so stop rather than reach past it —
                // the primary-closure fallback takes over.
                if (is_auto_type_node(*vd->children[0])) return false;
                out_type = vd->children[0].get();
                if (Scope* bs = st.scope_for(&node)) {
                    if (const auto* found = bs->find_direct(nm)) {
                        for (Declaration* d : *found) {
                            if (d->ast_node == vd.get()) {
                                out_decl = d;
                                break;
                            }
                        }
                    }
                }
                return true;
            }
        }
        return false;
    };
    // The local variable `nm` names where the lambda is written, read from the
    // scopes of this instance, innermost first: also one declared with
    // specifiers (`constexpr T k = 1;`), in a header (`if (T x = t)`), with
    // `auto`, or as a structured binding. A lambda's own parameters and
    // init-captures are not looked at (`find_enclosing_lambda_entity`).
    auto find_visible_local = [&](std::string_view nm, NodePtr& out_type,
                                  Declaration*& out_decl) -> bool {
        const std::function<bool(const Node&, const Node*)> holds =
            [&](const Node& n, const Node* wanted) {
            if (&n == wanted) return true;
            for (const auto& c : n.children)
                if (c && holds(*c, wanted)) return true;
            return false;
        };
        for (std::size_t i = le_path.size() - 1; i-- > 0;) {
            const Node& node = *le_path[i];
            if (node.kind == NodeKind::FuncDef || node.kind == NodeKind::CtorDef
                || node.kind == NodeKind::ClassDecl) return false;
            Scope* s = st.scope_for(&node);
            if (!s || s->ast_node != &node) continue;
            const auto* found = s->find_direct(nm);
            if (!found) continue;
            for (Declaration* d : *found) {
                if (!d || d->kind != DeclKind::Variable || !d->ast_node) continue;
                const Node& decl = *d->ast_node;
                if (decl.kind != NodeKind::VarDecl
                    && decl.kind != NodeKind::StructuredBindingDecl
                    && (decl.kind != NodeKind::ParamDecl || node.kind == NodeKind::LambdaExpr)) continue;
                // Declared before the lambda, in this instance.
                bool before = false;
                for (const auto& c : node.children) {
                    if (c && holds(*c, &decl)) { before = true; break; }
                    if (c.get() == le_path[i + 1]) break;
                }
                if (!before) continue;
                NodePtr t;
                if (decl.kind != NodeKind::StructuredBindingDecl && !decl.children.empty()
                    && decl.children[0] && !type_contains_auto_anchor(*decl.children[0])) {
                    t = deep_copy(*decl.children[0]);
                } else {
                    Node name;
                    name.kind = NodeKind::NameRef;
                    name.text = nm;
                    name.resolved_decl = d;
                    t = infer_type(name, st, s);
                }
                if (t && !type_contains_auto_anchor(*t)) {
                    qualify_constexpr_object(t, *d, st, s, nullptr);
                } else if (!tree_has_dependent_name_ref(decl)) {
                    // `auto x = f(t);` before overload resolution: the member
                    // is typed with `x` (`resolve_capture_auto_types`).
                    if (decl.kind == NodeKind::StructuredBindingDecl) {
                        t = std::make_unique<Node>();
                        t->kind = NodeKind::BuiltinType;
                        t->keyword_id = KeywordId::Auto;
                        t->start_loc = decl.start_loc;
                        t->end_loc = decl.end_loc;
                    } else {
                        t = deep_copy(*decl.children[0]);
                    }
                    st.note_untyped_instance_capture();
                }
                if (!t || tree_has_dependent_name_ref(*t)) return false;
                out_type = std::move(t);
                out_decl = d;
                return true;
            }
        }
        return false;
    };
    // #1707 — a capture of an ENCLOSING LAMBDA's own entity: one of its
    // parameters (`[=](T p) { [=] { return p; }; }`) or one of its
    // init-captures (`[v = base + 1] { [v] { return v; }; }`). Neither
    // is a parameter of a FuncDef nor a block VarDecl, so the two
    // searches above miss it, and the primary closure's field — the
    // fallback — was typed in the TEMPLATE: `T p` gave the instance's
    // closure a `T` field and every read of it went untyped. The
    // instance's own LambdaExpr is the source of truth, as the
    // enclosing function's ParamList is for its parameters: its
    // ParamList is substituted (`int p`), and an init-capture is
    // `auto v = e;` ([expr.prim.lambda.capture]/6), deduced from the
    // initializer where that lambda was written in this instance.
    // Walked innermost-first along the path to `le`: a block local
    // declared before the path (the searches above own it) or the
    // enclosing FuncDef ends the walk with `None`; a simple capture of
    // the enclosing lambda (`[p]`, `[&p]`) names an entity further out,
    // so the walk goes on past it.
    enum class LambdaEntity { None, Typed, Untyped };
    auto find_enclosing_lambda_entity =
        [&](std::string_view nm, NodePtr& out_type,
            Declaration*& out_decl) -> LambdaEntity {
        auto decl_over = [&](const Node& lambda,
                             const Node* ast) -> Declaration* {
            Scope* ls = st.scope_for(&lambda);
            if (!ls || ls->ast_node != &lambda) return nullptr;
            if (const auto* found = ls->find_direct(nm)) {
                for (Declaration* d : *found) {
                    if (d && d->ast_node == ast) return d;
                }
            }
            return nullptr;
        };
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (&node == &le) continue;
            if (node.kind == NodeKind::FuncDef
                || node.kind == NodeKind::CtorDef) {
                return LambdaEntity::None;
            }
            if (node.kind == NodeKind::Block) {
                for (const auto& vd : node.children) {
                    if (i + 1 < le_path.size()
                        && vd.get() == le_path[i + 1]) {
                        break;
                    }
                    if (vd && vd->kind == NodeKind::VarDecl
                        && vd->children.size() >= 2 && vd->children[1]
                        && vd->children[1]->kind == NodeKind::NameRef
                        && vd->children[1]->text == nm) {
                        return LambdaEntity::None;
                    }
                }
                continue;
            }
            if (node.kind != NodeKind::LambdaExpr) continue;
            // In the initializer of one of its captures: outside of it.
            if (i + 1 < le_path.size() && le_path[i + 1] == node.children[0].get()) continue;
            for (const auto& c : node.children) {
                if (!c || c->kind != NodeKind::ParamList) continue;
                for (const auto& pd : c->children) {
                    if (!pd || pd->kind != NodeKind::ParamDecl
                        || pd->children.size() < 2 || !pd->children[0]
                        || !pd->children[1]
                        || pd->children[1]->kind != NodeKind::NameRef
                        || pd->children[1]->text != nm) {
                        continue;
                    }
                    out_decl = decl_over(node, pd.get());
                    const Node& t = *pd->children[0];
                    if (is_auto_type_node(t) || type_contains_auto_anchor(t)
                        || tree_has_dependent_name_ref(t)) {
                        return LambdaEntity::Untyped;
                    }
                    out_type = deep_copy(t);
                    return LambdaEntity::Typed;
                }
                break;
            }
            if (node.children.empty() || !node.children[0]
                || node.children[0]->kind != NodeKind::CaptureList) {
                continue;
            }
            for (const auto& cap : node.children[0]->children) {
                if (!cap || cap->children.size() < 2 || !cap->children[0]
                    || !cap->children[1]
                    || cap->punct_id == PunctuatorId::Ellipsis
                    || cap->children[0]->kind != NodeKind::NameRef
                    || cap->children[0]->text != nm) {
                    continue;
                }
                out_decl = decl_over(node, cap.get());
                NodePtr t = infer_type(*cap->children[1], st,
                                       instance_enclosing_scope(st, root,
                                                                node));
                if (t && t->kind == NodeKind::ReferenceType
                    && !t->children.empty()) {
                    NodePtr referent = std::move(t->children[0]);
                    t = std::move(referent);
                }
                if ((!t || type_contains_auto_anchor(*t))
                    && !tree_has_dependent_name_ref(*cap->children[1])) {
                    // `[v = f(a)]` before overload resolution: the member is
                    // typed with `v`, as the one of a block's `auto x = f(a);`.
                    t = std::make_unique<Node>();
                    t->kind = NodeKind::BuiltinType;
                    t->keyword_id = KeywordId::Auto;
                    t->start_loc = cap->start_loc;
                    t->end_loc = cap->end_loc;
                    st.note_untyped_instance_capture();
                    out_type = std::move(t);
                    return LambdaEntity::Typed;
                }
                if (!t || type_contains_auto_anchor(*t)
                    || tree_has_dependent_name_ref(*t)) {
                    return LambdaEntity::Untyped;
                }
                // `[&v = e]` is `auto& v`: the entity is e's object
                // (the field shape is the capturing lambda's to pick);
                // `[v = e]` is `auto v`, a decayed copy.
                if (!cap->is_pack) t = decay_auto_inference(std::move(t));
                if (!t) return LambdaEntity::Untyped;
                out_type = std::move(t);
                return LambdaEntity::Typed;
            }
        }
        return LambdaEntity::None;
    };
    // Wave d13 residue — `nm`, captured by reference by `le`, names
    // the by-copy capture of an enclosing lambda whose `operator()` is
    // const: walked innermost-first along the path to `le`, the
    // nearest lambda capturing `nm` BY COPY (explicitly, by `[=]`, or
    // as a by-copy init-capture) decides by its operator's `const`;
    // one capturing it by reference hands the question outward. A
    // scope declaring `nm` (a block local before the path, a lambda
    // parameter, a by-reference init-capture, the enclosing function)
    // ends the walk with no. The caller asks only for an entity of
    // automatic storage duration (a `static` local is named directly
    // even under `[=]`). `by_copy`: `le` captures it by copy, and the
    // question is whether its member is const; as in
    // `capture_names_const_copy` (bind_capture_types.cpp).
    auto names_const_copy = [&](std::string_view nm, bool by_copy) -> bool {
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (&node == &le) continue;
            // The call operator of a generic lambda, made for its arguments: `nm` is the
            // member of its closure.
            if (const Node* const member = node.kind == NodeKind::FuncDef
                    ? member_of_enclosing_closure(class_scope->lambda_enclosing, nm) : nullptr) {
                return member->children[0]->kind == NodeKind::ReferenceType
                    ? member->captured_const_added : !by_copy && node.keyword_id == KeywordId::Const;
            }
            if (node.kind == NodeKind::FuncDef
                || node.kind == NodeKind::CtorDef
                || node.kind == NodeKind::ClassDecl
                || node.kind == NodeKind::ClassBody) {
                return false;
            }
            if (node.kind == NodeKind::Block) {
                for (const auto& vd : node.children) {
                    if (i + 1 < le_path.size()
                        && vd.get() == le_path[i + 1]) {
                        break;
                    }
                    if (vd && vd->kind == NodeKind::VarDecl
                        && vd->children.size() >= 2 && vd->children[1]
                        && vd->children[1]->kind == NodeKind::NameRef
                        && vd->children[1]->text == nm) {
                        return false;
                    }
                }
                continue;
            }
            if (node.kind != NodeKind::LambdaExpr) continue;
            // In the initializer of one of its captures: outside of it.
            if (i + 1 < le_path.size() && le_path[i + 1] == node.children[0].get()) continue;
            for (const auto& c : node.children) {
                if (!c || c->kind != NodeKind::ParamList) continue;
                for (const auto& pd : c->children) {
                    if (pd && pd->kind == NodeKind::ParamDecl
                        && pd->children.size() >= 2 && pd->children[1]
                        && pd->children[1]->kind == NodeKind::NameRef
                        && pd->children[1]->text == nm) {
                        return false;
                    }
                }
                break;
            }
            if (node.children.empty() || !node.children[0]
                || node.children[0]->kind != NodeKind::CaptureList) {
                return false;
            }
            const Node& caps = *node.children[0];
            int how = 0;  // 1: by copy, 2: by reference
            bool declares = false;
            for (const auto& c : caps.children) {
                if (!c || c->kind != NodeKind::Capture
                    || c->keyword_id == KeywordId::This
                    || c->children.empty() || !c->children[0]
                    || c->children[0]->kind != NodeKind::NameRef
                    || c->children[0]->text != nm) {
                    continue;
                }
                if (c->punct_id == PunctuatorId::Ellipsis) return false;
                declares = c->children.size() >= 2;
                // An init-capture declares `nm` here: a by-reference
                // one is a reference, whose referent's cv is its own.
                if (c->children.size() >= 2 && c->is_pack) return false;
                how = c->is_pack ? 2 : 1;
                break;
            }
            if (how == 0) {
                how = caps.punct_id == PunctuatorId::Assign ? 1
                    : caps.punct_id == PunctuatorId::Amp ? 2 : 0;
            }
            if (how == 0) return false;
            if (how == 1 && !by_copy && lambda_call_operator_is_const(node)) return true;
            if (declares) return false;
            by_copy = how == 1;
        }
        return false;
    };
    // Wave d13 residue — the `this` `le` captures as a pointer points
    // to the copy of the nearest enclosing `[*this]` lambda, a `const`
    // object when that lambda's call operator is const
    // ([expr.prim.lambda.closure]/12): walked innermost-first along the
    // instance's path to `le`, a lambda capturing the pointer passes
    // the question on; a `mutable` `[*this]` (its copy keeps the
    // member function's cv, which `infer_this_type` gives), the
    // enclosing function or a class answers no.
    auto this_points_to_const_copy = [&]() -> bool {
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (&node == &le) continue;
            if (node.kind == NodeKind::FuncDef
                || node.kind == NodeKind::CtorDef
                || node.kind == NodeKind::ClassDecl
                || node.kind == NodeKind::ClassBody) {
                return false;
            }
            if (node.kind != NodeKind::LambdaExpr) continue;
            // In the initializer of one of its captures: outside of it.
            if (i + 1 < le_path.size() && le_path[i + 1] == node.children[0].get()) continue;
            if (node.children.empty() || !node.children[0]
                || node.children[0]->kind != NodeKind::CaptureList) {
                return false;
            }
            for (const auto& c : node.children[0]->children) {
                if (c && c->kind == NodeKind::Capture
                    && c->keyword_id == KeywordId::This && c->is_pack) {
                    return lambda_call_operator_is_const(node);
                }
            }
        }
        return false;
    };
    // Type slot of the primary closure class's field for `nm`, or
    // nullptr. `lower_lambdas` emits one field per named capture and
    // `bind_capture_types` splices the captured entity's real type in,
    // so this is the fallback source of truth for a capture that is
    // not a parameter of the enclosing function.
    auto primary_field_type = [&](std::string_view nm) -> const Node* {
        const Node* primary = nullptr;
        // Declared in the namespace the lambda is written in.
        for (const Scope* s = class_scope->lambda_enclosing ? class_scope->lambda_enclosing : &st.root();
             s && !primary; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
            const auto* hit = s->find_direct(le.text);
            if (!hit) continue;
            for (Declaration* d : *hit) {
                if (d && d->kind == DeclKind::Type && d->ast_node
                    && d->ast_node->kind == NodeKind::ClassDecl) {
                    primary = d->ast_node;
                    break;
                }
            }
        }
        if (!primary || primary->children.size() < 2
            || !primary->children[1]) return nullptr;
        const Node& cb = *primary->children[1];
        if (cb.kind != NodeKind::ClassBody) return nullptr;
        for (const auto& f : cb.children) {
            if (!f || f->kind != NodeKind::VarDecl) continue;
            if (f->children.size() < 2 || !f->children[0]
                || !f->children[1]) continue;
            if (f->children[1]->kind != NodeKind::NameRef) continue;
            if (f->children[1]->text != nm) continue;
            if (is_auto_type_node(*f->children[0])) return nullptr;
            return f->children[0].get();
        }
        return nullptr;
    };
    // [expr.prim.lambda.capture]/10 — a capture names the ENTITY, not
    // the reference that denotes it: the closure member's type is the
    // REFERENCED type for a by-copy capture and a reference to the same
    // object for a by-reference one (a reference to a reference does
    // not exist). `bind_capture_types` applies exactly this to the
    // PRIMARY closure's field (#395), but the per-instance synthesis
    // below used to deep-copy the enclosing parameter's declared type
    // VERBATIM — so `[u]` inside
    // `template <class U> int wrap(const U& u)` produced a `T&` field
    // and the by-value "copy" silently aliased the caller's object:
    // clang runs one copy constructor, cpplet ran none (#1058). The
    // shape is decided here, from the entry's by-ref bit, exactly as
    // `build_closure_class` decides it for the primary.
    auto capture_field_type = [&](const Node& entity_type,
                                    bool by_ref) -> NodePtr {
        const Node* peeled = &entity_type;
        if (peeled->kind == NodeKind::ReferenceType
            && !peeled->children.empty() && peeled->children[0]) {
            peeled = peeled->children[0].get();
        }
        NodePtr t = deep_copy(*peeled);
        if (!by_ref || !t) return t;
        auto rt = std::make_unique<Node>();
        rt->kind = NodeKind::ReferenceType;
        rt->punct_id = PunctuatorId::Amp;    // #1227 — `[&x]` is `T&`
        rt->start_loc = t->start_loc;
        rt->end_loc = t->end_loc;
        rt->children.push_back(std::move(t));
        return rt;
    };
    std::unordered_set<const Declaration*> source_params;
    // #870 — the class whose `this` the lambda captures: the nearest
    // enclosing class of the site the lambda was WRITTEN at in this
    // instance ([expr.prim.lambda.capture]/7 — the innermost enclosing
    // non-static member function's class), i.e. the INSTANCE
    // (`Ctx<int>`), never the bare template the primary closure's
    // `__this` is typed with. A hoisted closure class there would mean
    // the site is inside the `operator()` of a generic lambda, made for
    // its arguments: the class is the one that lambda was written in.
    const Scope* this_class_scope = nullptr;
    Declaration* this_field_decl = nullptr;
    NodePtr outer_this;   // the type of `*this` in the call operator of a lambda around
    bool this_star = false;
    for (const CapEntry& e : entries) {
        if (!e.is_this) continue;
        const Scope* s = class_scope->lambda_enclosing;
        const Node* op = nullptr;
        while (s) {
            for (; s && s->kind != ScopeKind::Class; s = s->parent)
                if (s->kind == ScopeKind::Function && s->ast_node
                    && s->ast_node->kind == NodeKind::FuncDef) op = s->ast_node;
            if (!s || !s->ast_node || !is_closure_class_decl(*s->ast_node)) break;
            // In the call operator of a generic lambda: `this` is what that one captured.
            const auto* const held = s->find_direct("__this");
            const Node* const field = held && held->size() == 1 ? held->front()->ast_node : nullptr;
            if (!field || field->children.empty() || !field->children[0] || !op) return false;
            if (!outer_this) outer_this = this_object_type(*field->children[0], op->keyword_id == KeywordId::Const);
            s = s->lambda_enclosing;
        }
        if (!s || !s->ast_node || !s->owning_decl
            || s->ast_node->children.empty() || !s->ast_node->children[0]
            || s->ast_node->children[0]->kind != NodeKind::NameRef) {
            return false;
        }
        this_class_scope = s;
        this_star = e.star_this;
    }
    for (const CapEntry& e : entries) {
        if (e.is_this) {
            // `[this]` → `Cls* __this;`, `[*this]` → `Cls __this;` —
            // the shape `resolve_for_lambda` gives the primary's field.
            const Node& cls_name = *this_class_scope->ast_node->children[0];
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = cls_name.text;
            name->resolved_decl = this_class_scope->owning_decl;
            name->start_loc = le.start_loc;
            name->end_loc = le.end_loc;
            NodePtr ftype;
            if (e.star_this && outer_this) {
                ftype = std::move(outer_this);
            } else if (e.star_this) {
                // A `const T` copy in a const member function, as the
                // primary closure's field (bind_capture_types).
                ftype = star_this_capture_type(std::move(name), le,
                                               class_scope->lambda_enclosing);
            } else {
                // #2195: preserve the instance member's cv exactly as
                // the primary capture and ordinary `this` inference do.
                if (outer_this) {
                    ftype = std::make_unique<Node>();
                    ftype->kind = NodeKind::PointerType;
                    ftype->start_loc = le.start_loc;
                    ftype->end_loc = le.end_loc;
                    ftype->children.push_back(std::move(outer_this));
                } else {
                    ftype = infer_this_type(le, class_scope->lambda_enclosing);
                }
                if (!ftype) return false;
                if (this_points_to_const_copy()) {
                    // Wave d13 residue — as `bind_capture_types` types
                    // the primary closure's `__this`: the copy of an
                    // enclosing non-`mutable` `[*this]` lambda is const.
                    Node* pointee = ftype->kind == NodeKind::PointerType
                            && !ftype->children.empty()
                        ? ftype->children[0].get() : nullptr;
                    bool has_const = false;
                    for (const Node* q = pointee;
                         q && q->kind == NodeKind::QualifiedType;
                         q = q->children.empty()
                             ? nullptr : q->children[0].get()) {
                        if (q->keyword_id == KeywordId::Const)
                            has_const = true;
                    }
                    if (pointee && !has_const) {
                        auto q = std::make_unique<Node>();
                        q->kind = NodeKind::QualifiedType;
                        q->keyword_id = KeywordId::Const;
                        q->start_loc = pointee->start_loc;
                        q->end_loc = pointee->end_loc;
                        q->children.push_back(std::move(ftype->children[0]));
                        ftype->children[0] = std::move(q);
                    }
                }
            }
            auto vd = std::make_unique<Node>();
            vd->kind = NodeKind::VarDecl;
            vd->start_loc = le.start_loc;
            vd->end_loc = le.end_loc;
            vd->children.push_back(std::move(ftype));
            auto fn = std::make_unique<Node>();
            fn->kind = NodeKind::NameRef;
            fn->text = e.name;
            fn->int_value = e.star_this ? 1 : 0;   // as `build_capture_field`
            fn->start_loc = le.start_loc;
            fn->end_loc = le.end_loc;
            vd->children.push_back(std::move(fn));
            this_field_decl = st.make_declaration(e.name, DeclKind::Variable,
                                                  class_scope, vd.get());
            body->children.push_back(std::move(vd));
            continue;
        }
        if (e.init) {
            // #1703 — `[v = e]` is `auto v = e;`, `[&v = e]` is
            // `auto& v = e;` ([expr.prim.lambda.capture]/6), the
            // initializer read where the lambda was WRITTEN — this
            // instance (`*this` is `C<int>`), the deduction
            // `sync_for_lambda` gives the primary closure's field. The
            // primary's own field is no answer here: it was deduced in
            // the template, and for a name it is still `auto`.
            NodePtr t = infer_type(*e.init, st, class_scope->lambda_enclosing);
            if (t) reduce_inferred_alias_ids(t, st);
            if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
                NodePtr referent = std::move(t->children[0]);
                t = std::move(referent);
            } else if (t && !type_contains_auto_anchor(*t)
                       && !(t->kind == NodeKind::QualifiedType
                            && t->keyword_id == KeywordId::Const)
                       && names_member_of_const_object(
                              *e.init, class_scope->lambda_enclosing, root)) {
                // Wave d13 residue — as `sync_for_lambda` deduces the
                // primary closure's field: a member read through a
                // `const` implicit object is a `const` lvalue
                // (`[&b = m]` in a `const` member function of a class
                // template, or in a `const` member function template).
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = KeywordId::Const;
                q->start_loc = t->start_loc;
                q->end_loc = t->end_loc;
                q->children.push_back(std::move(t));
                t = std::move(q);
            }
            if (t && type_contains_auto_anchor(*t)) t.reset();
            // A call that overload resolution has not reached: the member is
            // `auto` or `auto&` until `resolve_capture_auto_types` types it.
            const bool later = !t && !tree_has_dependent_name_ref(*e.init);
            if (later) {
                t = std::make_unique<Node>();
                t->kind = NodeKind::BuiltinType;
                t->keyword_id = KeywordId::Auto;
                t->start_loc = le.start_loc;
                t->end_loc = le.end_loc;
                st.note_untyped_instance_capture();
            }
            if (t && e.by_ref) {
                auto rt = std::make_unique<Node>();
                rt->kind = NodeKind::ReferenceType;
                rt->punct_id = PunctuatorId::Amp;   // #1227 — `auto&`
                rt->start_loc = le.start_loc;
                rt->end_loc = le.end_loc;
                rt->children.push_back(std::move(t));
                t = std::move(rt);
            } else if (t && !later) {
                t = decay_auto_inference(std::move(t));
            }
            if (t) {
                auto vd = std::make_unique<Node>();
                vd->kind = NodeKind::VarDecl;
                vd->start_loc = le.start_loc;
                vd->end_loc = le.end_loc;
                vd->children.push_back(std::move(t));
                auto fn = std::make_unique<Node>();
                fn->kind = NodeKind::NameRef;
                fn->text = e.name;
                fn->start_loc = le.start_loc;
                fn->end_loc = le.end_loc;
                vd->children.push_back(std::move(fn));
                vd->captured_as = Node::CapturedAs::Own;
                Declaration* fd = st.make_declaration(
                    e.name, DeclKind::Variable, class_scope, vd.get());
                field_map[e.name] = fd;
                if (e.src_decl) source_params.insert(e.src_decl);
                body->children.push_back(std::move(vd));
                continue;
            }
        }
        const Node* src_type = nullptr;
        Declaration* src_decl_real = nullptr;
        // True while `src_type` is the captured ENTITY's declared type
        // and still needs the /10 transform; the primary-closure
        // fallback below is already a finished FIELD type.
        bool src_is_entity_type = true;
        NodePtr lambda_entity_type;
        const LambdaEntity le_hit = find_enclosing_lambda_entity(
            e.name, lambda_entity_type, src_decl_real);
        // Wave d13 residue — whether the entity is one a lambda can
        // capture BY COPY ([expr.prim.lambda.capture]/7: automatic
        // storage duration): an enclosing lambda's parameter or
        // init-capture, a parameter of the enclosing function, or a
        // block local that is not `static` / `thread_local` / `extern`.
        bool src_automatic = false;
        if (le_hit == LambdaEntity::Typed) {
            src_type = lambda_entity_type.get();
            src_automatic = true;
        } else if (le_hit == LambdaEntity::Untyped) {
            // An enclosing lambda's entity the instance cannot type
            // (a generic lambda's `auto` parameter): no other source
            // names THIS entity, so only the primary's field is left.
            src_type = primary_field_type(e.name);
            if (!src_type) return false;
            src_is_entity_type = false;
        } else if (find_visible_local(e.name, lambda_entity_type, src_decl_real)) {
            src_type = lambda_entity_type.get();
            src_automatic = !src_decl_real->is_static_local;
        } else if ((!find_param_in_root(e.name, src_type, src_decl_real)
             || !src_type)
            && (src_type = nullptr,
                !find_local_in_root(e.name, src_type, src_decl_real)
                || !src_type)) {
            // Not a parameter of the enclosing function. A capture
            // list may legitimately mix a pack with a capture of an
            // enclosing LOCAL (`[xs..., y]` where `y` is a block-scope
            // variable); bailing here dropped the per-instance closure
            // entirely and left the field-less primary behind, so the
            // pack captures lowered to nothing. `bind_capture_types`
            // has already typed the primary closure's field for that
            // name — reuse that type slot.
            src_type = primary_field_type(e.name);
            src_is_entity_type = false;
            // That type can name the `T` of the function around a lambda around
            // this one, whose closure has the capture as a member. Without one, the
            // member is `auto` until a call is resolved (`auto v = f(1);`).
            const bool later = !src_type || type_contains_auto_anchor(*src_type);
            const Node* const outer = later || names_template_parameter(*src_type)
                ? member_of_enclosing_closure(class_scope->lambda_enclosing, e.name) : nullptr;
            if (!src_type && !outer) return false;
            if (later) st.note_untyped_instance_capture();
            if (outer) {
                lambda_entity_type = ast_helpers::captured_entity_type(*outer);
                if (!lambda_entity_type) lambda_entity_type = deep_copy(*outer->children[0]);
                src_type = lambda_entity_type.get();
                src_is_entity_type = true;
                src_automatic = true;
            }
        } else {
            src_automatic = src_decl_real
                && !src_decl_real->is_static_local;
        }
        if (src_decl_real) source_params.insert(src_decl_real);
        // Also include the entry's stale resolved_decl in case the
        // body's NameRefs still carry it.
        if (e.src_decl) source_params.insert(e.src_decl);

        auto vd = std::make_unique<Node>();
        vd->kind = NodeKind::VarDecl;
        vd->start_loc = le.start_loc;
        vd->end_loc = le.end_loc;
        // [dcl.fct]/5: a parameter declared with an array type (its
        // DECLARED type, before `capture_field_type` peels a
        // reference) is a pointer, and so is the closure member that
        // copies or refers to it — as `bind_capture_types` types the
        // primary closure's field.
        const NodePtr by_decltype = src_is_entity_type ? declared_by_decltype(*src_type, src_decl_real, st, true) : nullptr;
        if (by_decltype) src_type = by_decltype.get();
        NodePtr param_ptr_t;
        if (src_is_entity_type && src_decl_real && src_decl_real->ast_node
            && src_decl_real->ast_node->kind == NodeKind::ParamDecl) {
            param_ptr_t = deep_copy(*src_type);
            if (adjust_array_parameter_type(param_ptr_t, *src_decl_real, st,
                                            class_scope->lambda_enclosing,
                                            nullptr)) {
                src_type = param_ptr_t.get();
            }
        }
        NodePtr field_t = src_is_entity_type
            ? capture_field_type(*src_type, e.by_ref)
            : deep_copy(*src_type);
        if (e.init) vd->captured_as = Node::CapturedAs::Own;
        else if (src_is_entity_type) note_captured_as(*vd, *src_type, src_decl_real);
        NodePtr* const held = !field_t || field_t->kind != NodeKind::ReferenceType ? &field_t
            : !field_t->children.empty() ? &field_t->children[0] : nullptr;
        if (src_is_entity_type && src_automatic && held && *held
            && e.by_ref == (held != &field_t)
            && !((*held)->kind == NodeKind::QualifiedType
                 && (*held)->keyword_id == KeywordId::Const)
            && names_const_copy(e.name, !e.by_ref)) {
            // Wave d13 residue — as `bind_capture_types` types the
            // primary closure's field: a by-reference capture of an
            // enclosing non-`mutable` lambda's by-copy capture refers
            // to that closure's member, a `const` lvalue in its call
            // operator ([expr.prim.lambda.capture]/11) — `[=] { [&] {
            // g(loc); } }` in a function template calls
            // `g(const int&)`.
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = KeywordId::Const;
            q->start_loc = (*held)->start_loc;
            q->end_loc = (*held)->end_loc;
            q->children.push_back(std::move(*held));
            *held = std::move(q);
            vd->captured_const_added = true;
        }
        vd->children.push_back(std::move(field_t));
        auto fn = std::make_unique<Node>();
        fn->kind = NodeKind::NameRef;
        fn->text = e.name;
        fn->start_loc = le.start_loc;
        fn->end_loc = le.end_loc;
        vd->children.push_back(std::move(fn));

        Declaration* fd = st.make_declaration(e.name,
                                                 DeclKind::Variable,
                                                 class_scope, vd.get());
        // Map source-param-name → field decl for body retarget.
        field_map[e.name] = fd;
        body->children.push_back(std::move(vd));
    }

    // Pull the body out of the LambdaExpr so we can repoint it onto
    // the closure fields and reuse it as `operator()`'s body. The
    // LambdaExpr's structure stays — its body slot becomes an empty
    // Block so the source AST keeps its arity, but lowering reads
    // the closure class's operator() body anyway.
    NodePtr op_body;
    const Node* orig_body = nullptr;
    if (!le.children.empty() && le.children.back()
        && le.children.back()->kind == NodeKind::Block) {
        orig_body = le.children.back().get();
        op_body = deep_copy(*orig_body);
        record_lambda_static_copies(*orig_body, *op_body, st);   // #3152
    }
    if (!op_body) return false;

    // `source_params` is already populated above (instance ParamDecl
    // Declarations + each entry's stale resolved_decl, when set).
    // The NameRefs that point at outer-param Declarations go to the
    // matching closure-field decl.
    retarget_pack_body(*op_body, field_map, source_params, st);
    // #870 — the body copied out of the instance's LambdaExpr is the RAW
    // body: `this` in it still denotes whatever encloses the LambdaExpr,
    // and a bare member name (`base`, `get()`, the implicit `this` of a
    // `[=]` / `[&]` that `expand_default_captures` turned into an
    // explicit capture) names the enclosing object's member. Inside the
    // closure's `operator()` both must read through the captured
    // pointer: the ONE rewriter the primary closure's body goes through
    // (`bind_capture_types`), run here on this copy, with the instance
    // class as the outer class and the field this closure owns.
    if (this_class_scope) {
        const Node* le_param_list = nullptr;
        for (const auto& c : le.children) {
            if (c && c->kind == NodeKind::ParamList) {
                le_param_list = c.get();
                break;
            }
        }
        rewrite_closure_member_refs(this_class_scope, le_param_list, *body,
                                    op_body, /*qualify_statics=*/false,
                                    /*has_this_cap=*/true, this_star,
                                    this_field_decl,
                                    class_scope->lambda_enclosing, le, st);
    }

    // operator(): (auto-return-type, OperatorName "()", ParamList, Body).
    auto op_fd = std::make_unique<Node>();
    op_fd->kind = NodeKind::FuncDef;
    if (lambda_call_operator_is_const(le)) op_fd->keyword_id = KeywordId::Const;
    op_fd->is_noexcept = le.is_noexcept;
    op_fd->start_loc = le.start_loc;
    op_fd->end_loc = le.end_loc;
    // The explicit return type (`[]() -> long`) rides along, as in
    // build_closure_class (lower_lambdas.cpp `inspect_lambda`: the
    // node between the ParamList and the body). It used to be
    // dropped for `auto`, so `[t]() -> long { return t; }` in a
    // template instance returned `int`.
    const Node* explicit_ret = nullptr;
    const Node* requires_clause = nullptr;
    const Node* noexcept_spec = nullptr;
    bool after_params = false;
    for (std::size_t i = 1; i + 1 < le.children.size(); ++i) {
        const Node* const c = le.children[i].get();
        if (!c) continue;
        if (!after_params) after_params = c->kind == NodeKind::ParamList;
        else if (c->kind == NodeKind::RequiresClause) requires_clause = c;
        else if (c->kind == NodeKind::NoexceptSpec) noexcept_spec = c;
        else explicit_ret = c;
    }
    NodePtr ret_t;
    if (explicit_ret) {
        ret_t = deep_copy(*explicit_ret);
    } else {
        ret_t = std::make_unique<Node>();
        ret_t->kind = NodeKind::BuiltinType;
        ret_t->keyword_id = KeywordId::Auto;
        ret_t->start_loc = le.start_loc;
        ret_t->end_loc = le.end_loc;
    }
    op_fd->children.push_back(std::move(ret_t));
    auto op_name = std::make_unique<Node>();
    op_name->kind = NodeKind::OperatorName;
    op_name->punct_id = PunctuatorId::LeftParen;
    op_name->start_loc = le.start_loc;
    op_name->end_loc = le.end_loc;
    op_fd->children.push_back(std::move(op_name));
    // #570 — the lambda's own parameter list must ride along. This
    // synth path used to emit an EMPTY ParamList, so every explicit
    // param (`[&pred](int x)`) vanished from the instance closure and
    // the body's references to it lowered to a Placeholder. Mirror
    // build_closure_class (lower_lambdas.cpp): deep-copy the
    // LambdaExpr's ParamList; the matching scope Declarations are
    // registered below, next to the fn_scope they live in.
    const Node* le_params = nullptr;
    for (const auto& c : le.children) {
        if (c && c->kind == NodeKind::ParamList) { le_params = c.get(); break; }
    }
    NodePtr pl;
    if (le_params) {
        pl = deep_copy(*le_params);
    } else {
        pl = std::make_unique<Node>();
        pl->kind = NodeKind::ParamList;
        pl->start_loc = le.start_loc;
        pl->end_loc = le.end_loc;
    }
    // `this auto&& self` is a declaration of the body, as in the primary closure.
    bool takes_const_closure = false;
    NodePtr self = take_explicit_object(*pl, class_name, le, takes_const_closure);
    if (takes_const_closure) op_fd->keyword_id = KeywordId::Const;
    op_fd->children.push_back(std::move(pl));
    op_fd->children.push_back(std::move(op_body));
    if (noexcept_spec) op_fd->children.push_back(deep_copy(*noexcept_spec));
    if (requires_clause) op_fd->children.push_back(deep_copy(*requires_clause));
    // [expr.prim.lambda.closure]/4 — a GENERIC lambda's call operator is
    // a member TEMPLATE: `[]<class U>(U u)` over its written list, and
    // every `auto` parameter adds an invented template parameter. The
    // primary closure gets that shape from `build_closure_class` and the
    // `abbreviate_function_templates` pass; this copy is built after the
    // pass ran, so it takes the same two steps here — the SAME wrap and
    // the pass's own per-declaration step. Before this the copied
    // `auto y` stayed a plain `auto` parameter of a non-template
    // `operator()`: `(Param y ?)`, every read of `y` untyped (#1606 R2).
    // Only the enclosing template's parameters are substituted in the
    // copy; the operator's own parameters stay dependent, so each CALL
    // instantiates it like any member template.
    const Node* le_tparams = nullptr;
    for (const auto& c : le.children) {
        if (!c) continue;
        if (c->kind == NodeKind::TemplateParamList) le_tparams = c.get();
        if (c->kind == NodeKind::ParamList) break;
    }
    NodePtr op_node = wrap_call_operator(std::move(op_fd), le_tparams, le);
    abbreviate_function_template(st, op_node);
    Node* op_template =
        op_node->kind == NodeKind::TemplateDecl ? op_node.get() : nullptr;
    // Below a template head and a `static`.
    Node* op_fd_for_decl = op_node.get();
    while (op_fd_for_decl->kind != NodeKind::FuncDef) op_fd_for_decl = op_fd_for_decl->children.back().get();
    body->children.push_back(std::move(op_node));

    class_decl->children.push_back(std::move(body));

    // Register the class Declaration on root so qualified-name /
    // ordinary lookup of the closure name succeeds. We also keep
    // the ClassDecl AST in root.children so `collect_classes` in
    // the IR pass picks it up alongside source-level classes.
    Declaration* cls_decl_obj = st.make_declaration(
        class_name, DeclKind::Type, &st.root(), class_decl.get());
    cls_decl_obj->introduced_scope = class_scope;
    class_scope->owning_decl = cls_decl_obj;

    // A member-template `operator()` is registered by the scope
    // builder's own TemplateDecl handler — template-parameter scope,
    // the function Declaration, its parameters and the body's scopes —
    // exactly what a template written in source gets; the body's pins
    // into the instance's copy of the lambda body then move onto the
    // copy's twins (`repin_copied_body`).
    if (op_template) {
        ChildList& statements = op_fd_for_decl->children[3]->children;
        const Node* const declared = self.get();
        if (self) statements.insert(statements.begin(), std::move(self));
        register_declaration(st, *op_template, class_scope);
        // The copy is the original node for node without it.
        if (declared) {
            self = std::move(statements.front());
            statements.erase(statements.begin());
        }
        if (orig_body) {
            repin_copied_body(st, *orig_body, *op_fd_for_decl);
        }
        if (declared) {
            const Scope* const in = st.scope_for(op_fd_for_decl->children[3].get());
            const auto* const found = in ? in->find_direct(declared->children[1]->text) : nullptr;
            if (found && found->size() == 1)
                name_explicit_object(*op_fd_for_decl->children[3], *le_params->children.front(), *found->front());
            statements.insert(statements.begin(), std::move(self));
        }
    } else {
    // Register an operator() Declaration in the class scope. The
    // body uses unqualified `f(...)` which resolves to `f`'s class
    // `operator()` via the callable-object dispatch — that path
    // walks the closure's class scope, so the method has to be
    // registered there for IR lookup.
        Declaration* op_decl = st.make_declaration(st.intern("operator()"),
                             DeclKind::Function,
                             class_scope, op_fd_for_decl);
        op_decl->is_const_method = op_fd_for_decl->keyword_id == KeywordId::Const;
        op_decl->is_static_member = le.keyword_id == KeywordId::Static;
        op_decl->is_noexcept = op_fd_for_decl->is_noexcept;
        for (const auto& c : op_fd_for_decl->children)
            if (c && c->kind == NodeKind::RequiresClause) op_decl->trailing_constraint_holder = c.get();
        // The lowering of operator()'s body reads `current_scope_`
        // via `scope_for(fn_ast)` — without a bound scope it falls
        // through to a "no enclosing scope" placeholder. Build a
        // Function scope hanging off the class scope and a Block
        // scope inside that for the body, mirroring what
        // scope_builder does for normal methods.
        Scope* fn_scope = st.make_scope(ScopeKind::Function,
                                          class_scope, op_fd_for_decl);
        st.bind_node_scope(op_fd_for_decl, fn_scope);
        if (op_fd_for_decl->children.size() >= 4
            && op_fd_for_decl->children[3]
            && op_fd_for_decl->children[3]->kind == NodeKind::Block) {
            Node* block = op_fd_for_decl->children[3].get();
            // The body's locals get Declarations over the COPY
            // (`clone_body_scopes`).
            Scope* orig_scope = orig_body ? st.scope_for(orig_body)
                                          : nullptr;
            if (orig_scope && orig_scope->ast_node == orig_body) {
                clone_body_scopes(st, *orig_body, *block, fn_scope);
            } else {
                Scope* block_scope = st.make_scope(ScopeKind::Block,
                                                     fn_scope, block);
                st.bind_node_scope(block, block_scope);
            }
        }
        // #570 — register the copied params as Variable declarations
        // in fn_scope (what scope_builder does for normal methods),
        // then re-pin the body's references to them. The body was
        // deep-copied out of the substituted LambdaExpr, so its param
        // NameRefs still carry the PRIMARY closure's param
        // Declarations — pins into a different function that the
        // lowerer can't map onto this operator()'s frame. The gate is
        // deliberately tight: only a NameRef whose current pin is a
        // Variable over a ParamDecl outside this closure (or no pin
        // at all) is re-pointed; closure-field pins (retargeted
        // above) and any non-param resolution stay untouched.
        std::unordered_map<std::string_view, Declaration*> param_map;
        if (op_fd_for_decl->children.size() >= 3
            && op_fd_for_decl->children[2]
            && op_fd_for_decl->children[2]->kind == NodeKind::ParamList) {
            for (auto& pd : op_fd_for_decl->children[2]->children) {
                if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                if (pd->children.size() < 2 || !pd->children[1]) continue;
                const Node& nm_n = *pd->children[1];
                if (nm_n.kind != NodeKind::NameRef) continue;
                param_map[nm_n.text] = st.make_declaration(
                    nm_n.text, DeclKind::Variable, fn_scope, pd.get());
            }
        }
        Scope* const in_body = self ? st.scope_for(op_fd_for_decl->children[3].get()) : nullptr;
        if (in_body && self->children[1]->kind == NodeKind::NameRef)
            param_map[self->children[1]->text] = st.make_declaration(
                self->children[1]->text, DeclKind::Variable, in_body, self.get());
        if (!param_map.empty()) {
            std::function<void(Node&)> repin = [&](Node& n) {
                if (n.kind == NodeKind::LambdaExpr) {
                    // `[z = p]` reads `p` in this body.
                    if (n.children.empty() || !n.children[0]
                        || n.children[0]->kind != NodeKind::CaptureList) return;
                    for (auto& cap : n.children[0]->children)
                        for (std::size_t i = 1; cap && i < cap->children.size(); ++i)
                            if (cap->children[i]) repin(*cap->children[i]);
                    return;
                }
                if (n.kind == NodeKind::NameRef) {
                    auto it = param_map.find(n.text);
                    if (it != param_map.end()) {
                        const Declaration* d = n.resolved_decl;
                        const bool stale_param_pin =
                            d && d->kind == DeclKind::Variable
                            && d->owning_scope != class_scope
                            && d->ast_node
                            && d->ast_node->kind == NodeKind::ParamDecl
                            && d->ast_node
                                   != it->second->ast_node;
                        if (!d || stale_param_pin) {
                            n.resolved_decl = it->second;
                        }
                    }
                }
                for (auto& c : n.children) {
                    if (c) repin(*c);
                }
            };
            for (std::size_t i = 3; i < op_fd_for_decl->children.size(); ++i)
                if (op_fd_for_decl->children[i]) repin(*op_fd_for_decl->children[i]);
        }
        if (in_body) {
            ChildList& statements = op_fd_for_decl->children[3]->children;
            statements.insert(statements.begin(), std::move(self));
        }
    }

    // The name of a capture stands for the member in the initializer of a nested
    // init-capture, `[w = f(v)]`: an lvalue of the member's type, const as the
    // call operator is.
    if (const Scope* own = st.scope_for(&le))
        for (const auto& f : class_decl->children[1]->children) {
            if (!f || f->kind != NodeKind::VarDecl || f->children.size() < 2 || !f->children[0]
                || !f->children[1] || type_contains_auto_anchor(*f->children[0])) continue;
            const auto* named = own->find_direct(f->children[1]->text);
            Declaration* d = named && named->size() == 1 ? named->front() : nullptr;
            if (!d || !d->ast_node || d->ast_node->kind != NodeKind::Capture || d->synthesized_type) continue;
            NodePtr type = deep_copy(*f->children[0]);
            if (type->kind != NodeKind::ReferenceType && lambda_call_operator_is_const(le)) {
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = KeywordId::Const;
                q->start_loc = type->start_loc;
                q->end_loc = type->end_loc;
                q->children.push_back(std::move(type));
                q->captured_const_added = true;   // not what a nested lambda copies
                type = std::move(q);
            }
            d->synthesized_type = std::move(type);
        }
    // A `decltype` in the copy is written in this class: `decltype((v))` is
    // const for a by-copy `v` unless the lambda is mutable.
    rescope_decltypes(st, *op_fd_for_decl, class_scope);

    // Move the ClassDecl into root so the IR collector visits it.
    root.children.push_back(std::move(class_decl));
    bump_named_node_epoch();   // #3296 — with the aliases in its body

    // Repoint the LambdaExpr at the per-instance class.
    le.text = class_name;
    return true;
}

// Counter shared across every `synthesize_pack_capture_closures` call
// of one compilation: per-lambda fresh suffix prevents collisions when
// the same pack lambda template is instantiated multiple times. At
// namespace scope (not function-local static) so
// `reset_instantiation_process_state` can zero it between the
// sequential compilations of one multi-input process (#291) — a
// carried-over counter renamed run 2's closures `__lambda_0_2...`
// instead of `__lambda_0_0...`, breaking N-processes bit-identity.
int g_pack_closure_fresh_id = 0;

// c6f5 — the primary closure tags (`__lambda_N`) some instance has
// REPLACED with a per-instance closure (`synthesize_for_lambda`
// returned true). Recorded here, where the per-instance decision is
// made, and read once per lowering by
// `mark_superseded_pattern_closures`. Process state for the same
// reason as the counter above (reset in
// `reset_instantiation_process_state`).
std::unordered_set<std::string> g_synthesized_closure_tags;

// Does a template argument in `n` spell a `decltype`?
bool has_decltype_template_argument(const Node& n, bool in_arguments) {
    if (in_arguments && n.kind == NodeKind::DecltypeExpr) return true;
    in_arguments = in_arguments || n.kind == NodeKind::TemplateArgList;
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && has_decltype_template_argument(*c, in_arguments);
    });
}

// Does `n` name a local alias or constant, or something that is not bound?
bool names_something_local(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        const Declaration* const d = n.resolved_decl;
        if (!d) return true;
        return (d->kind == DeclKind::Variable || (d->ast_node && ast_helpers::alias_target_of(*d->ast_node)))
            && d->owning_scope && (d->owning_scope->kind == ScopeKind::Block || d->owning_scope->kind == ScopeKind::Function);
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && names_something_local(*c); });
}

// Is there an id of a variable template in `n`, outside the templates that it declares,
// with such a name in its arguments?
bool has_variable_template_id_over_local_names(const Node& n) {
    if (n.kind == NodeKind::TemplateDecl) return false;
    if (n.kind == NodeKind::TemplateId && n.children.size() > 1 && n.children[0] && n.children[1]) {
        const Node* head = n.children[0].get();
        if (head->kind == NodeKind::QualifiedName && !head->children.empty() && head->children.back())
            head = head->children.back().get();
        const Declaration* const d = head->resolved_decl;
        if (d && d->is_template && d->kind == DeclKind::Variable && names_something_local(*n.children[1])) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [](const NodePtr& c) { return c && has_variable_template_id_over_local_names(*c); });
}

void synthesize_pack_capture_closures(SymbolTable& st, Node& root,
                                      const Node* pattern) {
    int& fresh_id = g_pack_closure_fresh_id;
    // Nesting depth of TemplateDecls strictly INSIDE this instance
    // (a member template of a class instance): a lambda there is
    // still in a dependent context and gets its per-instance closure
    // when THAT template is instantiated, with its own pattern.
    int inner_template_depth = 0;
    // Inside `template <> int C<int>::f() {...}`, which the pattern does not have.
    bool in_member_specialization = false;
    // Walk a copy-list of pointers — `synthesize_for_lambda` adds
    // ClassDecls to `root.children`, and mutating during iteration
    // is unsafe. We scan first into `pending`, then process.
    std::vector<Node*> pending;
    std::function<void(Node&)> visit = [&](Node& n) {
        // Pushed AFTER the children are visited (post-order), below.
        bool push_self = false;
        if (n.kind == NodeKind::LambdaExpr) {
            if (!n.children.empty()
                && n.children[0]
                && n.children[0]->kind == NodeKind::CaptureList) {
                // A pack of a template in this instance is not expanded yet.
                if (std::any_of(n.children[0]->children.begin(), n.children[0]->children.end(), [](const NodePtr& cap) {
                        return cap && !cap->children.empty() && cap->children.back()
                            && cap->children.back()->kind == NodeKind::PackExpansion;
                    })) {
                    for (auto& c : n.children) if (c) visit(*c);
                    return;
                }
                // [expr.prim.lambda.closure]/1: the type of a lambda-expression is a unique one, so each
                // specialization has its own, `f<int>` and `f<char>` with one `[] { return 1; }` too: a
                // static variable of a template called with it is one for each. The closure that
                // `lower_lambdas` made of the pattern is outside of the template, where its parameters,
                // members and local types have no name; the captures and the body of the instance have
                // concrete types.
                push_self = std::any_of(n.children[0]->children.begin(), n.children[0]->children.end(),
                                        [](const NodePtr& cap) { return cap != nullptr; })
                    || (pattern && inner_template_depth == 0 && !n.text.empty()
                        && (in_member_specialization || find_primary_lambda(*pattern, n.text)));
            }
        }
        const bool inner_td =
            n.kind == NodeKind::TemplateDecl && &n != &root;
        if (inner_td) ++inner_template_depth;
        const bool was_in_member_specialization = in_member_specialization;
        in_member_specialization |= n.is_concrete_member_specialization;
        for (auto& c : n.children) {
            if (c) visit(*c);
        }
        in_member_specialization = was_in_member_specialization;
        if (inner_td) --inner_template_depth;
        // POST-order — a nested lambda before the one enclosing it (the
        // order `lower_lambdas` tags them in, for the same reason),
        // siblings in source order: `synthesize_for_lambda` DEEP-COPIES
        // the lambda's body into the new `operator()`, so an enclosing
        // lambda processed first would copy the nested LambdaExpr still
        // tagged with the primary closure, and the nested per-instance
        // closure would be built for the dead original body instead.
        if (push_self) pending.push_back(&n);
    };
    visit(root);
    for (Node* const le : pending) {
        std::string_view old_text = le->text;
        bool r = synthesize_for_lambda(*le, st, st.root().ast_node
                                  ? const_cast<Node&>(*st.root().ast_node)
                                  : root,
                                fresh_id);
        if (r) {
            g_synthesized_closure_tags.insert(std::string(old_text));
            // Update any NameRef in the tree whose text was the OLD
            // closure name to the new per-instance class name. The
            // type slot of the enclosing VarDecl was set by
            // `resolve_auto` during the original pass to the
            // synthesized closure class name; we rewrite it here so
            // the IR lowering creates a local of the right struct
            // type. We restrict to NameRefs pinned at a `Type`
            // declaration to avoid touching expression-position uses.
            //
            // Then clear `resolved_decl` on call-callee NameRefs that
            // point at the original closure's `operator()`. The
            // callable-object dispatch in `lower_call_expr` finds
            // the new closure's `operator()` through the receiver
            // variable's type — which we've just retyped to the
            // per-instance class. Leaving the stale pin causes
            // dispatch to bind the OLD operator() body, which has
            // the un-expanded pack reference.
            std::string_view new_text = le->text;
            // CB-189(a) — look up the per-instance closure's Type
            // Declaration once so retype can update BOTH the text
            // and the resolved_decl. Without the resolved_decl
            // update, the substituted body of a downstream function-
            // template (e.g. `spawn<C>` calling `entry<C>(p)`)
            // carries `(NameRef "__lambda_0_0" -> resolved_decl=
            // primary "__lambda_0")` — the text-vs-resolved_decl
            // mismatch causes canonical_name to spell the primary
            // and the nested entry-template instance ends up keyed
            // against `__lambda_0` instead of `__lambda_0_0`.
            Declaration* new_type_decl = nullptr;
            if (const auto* hit = st.root().find_direct(new_text)) {
                for (Declaration* d : *hit) {
                    if (d && d->kind == DeclKind::Type) {
                        new_type_decl = d;
                        break;
                    }
                }
            }
            std::function<void(Node&)> retype = [&](Node& n) {
                if (n.kind == NodeKind::NameRef && n.text == old_text) {
                    if (n.resolved_decl
                        && n.resolved_decl->kind == DeclKind::Type) {
                        n.text = new_text;
                        if (new_type_decl) n.resolved_decl = new_type_decl;
                    }
                }
                if (n.kind == NodeKind::CallExpr
                    && !n.children.empty() && n.children[0]) {
                    Node& callee = *n.children[0];
                    if (callee.kind == NodeKind::NameRef
                        && callee.resolved_decl
                        && callee.resolved_decl->kind == DeclKind::Function
                        && callee.resolved_decl->owning_scope
                        && callee.resolved_decl->owning_scope->kind
                             == ScopeKind::Class) {
                        Declaration* owner =
                            callee.resolved_decl->owning_scope->owning_decl;
                        if (owner && owner->name == old_text) {
                            callee.resolved_decl = nullptr;
                            n.resolved_decl = nullptr;
                        }
                    }
                    // CB-189(a) — a TemplateId callee
                    // (`entry<C>(p)`) whose TemplateArgList carries
                    // a NameRef matching the old closure name has a
                    // stale resolution pinned at the entry<primary>
                    // instance's Declaration. Clear the pins so
                    // resolve_callee re-runs against the now-
                    // retyped (`entry<__lambda_0_0>`) shape.
                    if (callee.kind == NodeKind::TemplateId
                        && callee.children.size() >= 2
                        && callee.children[1]) {
                        const Node& args = *callee.children[1];
                        bool has_old_arg = false;
                        for (const auto& a : args.children) {
                            if (a && a->kind == NodeKind::NameRef
                                && a->text == old_text) {
                                has_old_arg = true;
                                break;
                            }
                        }
                        if (has_old_arg) {
                            callee.resolved_decl = nullptr;
                            n.resolved_decl = nullptr;
                            if (!callee.children.empty()
                                && callee.children[0]
                                && callee.children[0]->kind
                                     == NodeKind::NameRef) {
                                callee.children[0]->resolved_decl = nullptr;
                            }
                        }
                    }
                }
                for (auto& c : n.children) if (c) retype(*c);
            };
            retype(root);
        }
    }
}

// #854 — an instance KEY must not be PARTIALLY concrete. A
// SubstitutionMap whose VALUE mixes concrete structure with an
// unbound template parameter is a malformed mapping in exactly the
// sense `materialize_one` already contracts ("nullptr on
// mapping-malformed"): the canonical name it spells bakes an unbound
// parameter into the registry key, so the instance can never be found
// by any use site and is never superseded by the substituted twin.
//
// The shape that motivated the gate (whole-program, 191 TUs):
// `make_move_iterator(v.begin())`'s PRIMARY return type
// `move_iterator<Iter>` reached the picker before `Iter` was pinned,
// and the deduced binding `It -> move_iterator<Iter>` materialised
// `ChildList::insert<move_iterator<Iter>>`. That phantom's body
// re-resolved `data_.insert(pos, first, last)` against the WRONG
// `vector::insert` overload (the count one — `first` as `size_type
// n`, `&last` as `const T& x`), which made `vector<unique_ptr<Node>>`'s
// deleted copy-ctor reachable from main and fired a false
// "call to deleted constructor" through the #493 deferral machinery.
// Beyond the diagnostic the phantom is a miscompile risk: a call
// dispatched to it passes a pointer where a count is expected.
//
// SCOPE 1 — the mapping (the KEY) only. instantiate.cpp deliberately
// keeps instances whose BODIES still carry the primary's dependent
// spelling (see the class-scope-alias note above); this gate never
// looks at a body. `args_are_concrete` re-derives dependency from
// the live `resolved_decl` pin plus the leaf `is_dependent` flag
// (which `substitute` clears on every leaf it replaces), so a fully
// substituted argument passes even when the stale subtree flag says
// otherwise.
//
// SCOPE 2 — RETIRED by #1201. The gate used to let a "bare renaming"
// through (`U -> T`: a value that is nothing but ONE unbound
// parameter name, deducing a member template's parameter from the
// enclosing template's), on the argument that the resulting body is
// the primary's with one unbound name swapped for another, so nothing
// in it can mis-resolve that would not already mis-resolve in the
// primary. Its stated reason was that std leaned on those —
// `unique_ptr<T[]>`'s `~unique_ptr` binds `del_(ptr_)` to
// `default_delete::operator()<T>` and, at the time, no concrete twin
// was ever built for it (tests/unit/tree_interp/
// cb130_unique_ptr_array_form.in).
//
// That reason DIED with C-1a / C-2 (326b2f38, 7425e7b8): an instance
// now owns its own declarations and its grafted body requests the
// CONCRETE twin itself, so cb130 passes with the hatch gone (and
// tests/unit/instantiations/c4_array_deleter_concrete_twin (a
// miniature of cb130) pins the twin `Del<int[]>::operator()<int>` that
// it binds to, so
// a future loss is visible instead of hidden behind the hatch).
// Measured on the corpus with SCOPE 2 deleted: unit and the full std
// suite green, `[key-stat]` on the spellers probe 368 instances / 367
// keys -> 315 / 315, and the #1179 `dependent` bucket 35 -> 0 with
// `concrete` unchanged — every one of those 53 lost entries was a
// renaming decoy (`unique<FwdIt>`, `swap<T1>`, `sort<FwdIt>`,
// `reverse<ForwardIt>`, `__swap_fn::operator()<U>`, ...) whose body
// lowered with every type still dependent.
//
// So the rule is now the whole rule, with no hatch: a key that names
// an unbound parameter is not filed. What SCOPE 1 always caught — the
// MIXED spelling `move_iterator<Iter>`, `T*`, `Wrap<T*>`, concrete
// ENOUGH to drive overload resolution inside the substituted body and
// pick a candidate the real type never would — is the same defect one
// notch less visible.

// #1036 — the IDENTITY mapping (`T -> T`, `N -> N`, …: every parameter
// bound to a bare dependent name spelled EXACTLY like the parameter it
// binds) asks to materialise a copy of the primary template under the
// primary's own spelling (`array<T, N>`): the "instance" IS the
// primary, so it adds nothing a use site could ever want, and no object
// can have that type because the key names unbound parameters.
//
// #1201 asked whether the dependent rule (now hatchless) subsumes this
// one. IT DOES NOT, and the difference is the UNRESOLVED name.
// `args_are_concrete` reads a NameRef with no `resolved_decl` and no
// `is_dependent` flag as CONCRETE on purpose (a lambda closure type, an
// enum type, a nested class all reach it that way — eight tree_interp
// tests trap when they are refused, run/local/991-appendix.md §1),
// while `renames_itself` below accepts exactly that unpinned leaf. So
// an identity mapping over unpinned names — `array<remove_cv_t<T>, N>`
// reduced inside `to_array`'s own uninstantiated body — passes the
// dependent rule and is caught only here. Measured with SCOPE 2 gone:
// 643 `reject identity-key` lines survive on the unit corpus and 5 159
// on the full std suite, so this predicate is load-bearing and stays.
//
// What it costs is not neutral. The registry entry is collected by
// src/ir/lower_collect.cpp like any other instance and its member
// bodies are lowered, with every member type still dependent: `T
// elems[N]` becomes `(Field elems ?)` and each `elems[i]` becomes
// `Placeholder "subscript: base has no type: elems"`. On the
// whole-program ladder that single `std::array<T, N>` entry accounts
// for 11 `elems` + 17 `ambiguous or unresolved name: N` sites (see
// docs/design/consolidation/untyped.md, family C: the #854 gate is
// "one-sided — dependent bodies still reach IR").
//
// It stays a SILENT refusal, unlike the dependent rule's armed
// assertion: an identity request is raised off ordinary valid code
// (that `to_array` body) thousands of times per std-including TU, and
// nothing downstream loses anything by not getting a copy of the
// primary under the primary's own name.
bool mapping_is_identity(const SubstitutionMap& mapping,
                         const SubstitutionPackMap& pack_mapping) {
    if (mapping.empty() && pack_mapping.empty()) return false;
    auto renames_itself = [](std::string_view param, const Node& v) {
        if (v.kind != NodeKind::NameRef || v.text != param) return false;
        // A bare name spelled like the parameter is the identity only
        // while it does NOT name something else: `struct T {}; S<::T>`
        // spells the same key `S<T>` but is a real instantiation, so a
        // NameRef pinned to a non-`TemplateParam` Declaration is not an
        // identity. Unpinned / dependent leaves are — that is the shape
        // `array<remove_cv_t<T>, N>` reduces to inside `to_array`'s
        // own (uninstantiated) body.
        return !v.resolved_decl
            || v.resolved_decl->kind == DeclKind::TemplateParam;
    };
    for (const auto& kv : mapping) {
        if (!kv.second) return false;
        if (!renames_itself(kv.first, *kv.second)) return false;
    }
    for (const auto& kv : pack_mapping) {
        // A pack that expanded to itself is a single element spelled
        // like the pack; anything else (empty, several elements, a
        // concrete one) makes the request a real instantiation.
        if (kv.second.size() != 1) return false;
        const Node* elem = kv.second.front();
        if (!elem || !renames_itself(kv.first, *elem)) return false;
    }
    return true;
}

// C-4 rule (a), the SPELLABILITY arm — asked ONLY about a NON-TYPE
// argument position (see the loop in `materialize_one`). An argument the
// canonical speller cannot spell has no value identity at all: the key it
// produces carries the literal `<expr>` placeholder, so EVERY request
// that fails to spell that position collapses onto ONE registry entry.
// The shape it is for is a non-type argument that never folded inside a
// PRIMARY: a deduction guide (`basic_fixed_string(const CharT (&)[N]) ->
// basic_fixed_string<CharT, N - 1>`, std/string:1445) does not fold into
// a declaration at all, so its `N - 1` reaches the gate as a live
// BinaryOp over names the resolver never pinned, `args_are_concrete`
// calls it CONCRETE (#1179's corrected comment) and the primary is
// materialised as `basic_fixed_string<CharT, <expr>>` — the decoy whose
// body requests `reverse_iterator<const CharT*>` and the two #991
// compound-assign Placeholders under it.
//
// THREE narrowings, each measured, each paid for by a suite:
//  * NOT #1179's "an unresolved NameRef reads dependent" any more:
//    that was true until #1192 pinned the three kinds that left
//    `resolved_decl` null on concrete argument names. The rule now
//    lives one function up, in `mapping_binds_unresolved_name`, and
//    this predicate keeps its own narrower job (an UNSPELLABLE
//    argument at a NON-TYPE position).
//  * NOT unspellability alone: the speller has real gaps (a char /
//    floating NTTP literal, a `decltype` argument) and refusing those
//    fails nttp_literal_template_arg_in_call and
//    decltype_template_arg_is_reduced.
//  * NOT type positions — the round-3 server gate's finding. A type
//    parameter deduced from `decltype(vis(v.__store_.head_))` is an
//    unspellable node over unpinned names, so asking this question about
//    `__variant_detail::vrun<V, R, Head, Tail...>`'s `R` refused the
//    whole variant `visit` chain and trapped tests/std/variant/
//    visit_basic. A TYPE argument's identity IS the type; only a NON-TYPE
//    argument must be a VALUE ([temp.type]/1) — the same rule (b)
//    enforces one function down, so both now live in one loop.
bool arg_has_no_identity(const Node& v, const target::TargetInfo& ti) {
    // A bare NAME always has an identity — its own spelling — even when
    // the resolver could not pin it and `canonical::spell` declines it.
    if (v.kind == NodeKind::NameRef || v.kind == NodeKind::QualifiedName) {
        return false;
    }
    std::string probe;
    if (canonical::spell(v, probe, ti)) return false;
    return !args_are_concrete_at(v, /*unresolved_is_concrete=*/false);
}

// C-4 rule (a) of docs/design/consolidation/instance-aliases.md, in
// its FULL form: an UNRESOLVED NameRef in a key is a refusal, never a
// filed key. #1179 found that `args_are_concrete`'s comment claimed the
// walk already read an unpinned name as dependent and the code did the
// opposite; C-4 decided the rule and #1192 made it reachable, by
// pinning the three CONCRETE declaration kinds phase 1 had been leaving
// unpinned (a lambda closure type, an enum type, a class whose name
// arrived through a base's constructor set). Split from
// `request_key_is_dependent` only so the DBG_CHAIN line can say which
// rule fired; the QualifiedName / MemberAccess / decltype-operand
// exemptions live in `args_are_concrete_at` and are measured there.
//
// It only ever sees names that already passed the DEPENDENT rule: a
// bare parameter name is refused at the request ROOT since #1201 (the
// SCOPE 2 hatch and its `is_bare_dependent_name` exemption are gone),
// so this arm is exactly "pinned nowhere", not "pinned to a parameter".
bool mapping_binds_unresolved_name(const SubstitutionMap& mapping,
                                   const SubstitutionPackMap& pack_mapping) {
    auto bad = [](const Node& v) {
        return !args_are_concrete_at(v, /*unresolved_is_concrete=*/false);
    };
    for (const auto& kv : mapping) {
        if (kv.second && bad(*kv.second)) return true;
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* elem : kv.second) {
            if (elem && bad(*elem)) return true;
        }
    }
    return false;
}

// C6 family A — the MIRROR of `request_needs_outer_instance` below,
// asked about the ARGUMENT instead of the template. A type declared in
// the body of a class-template PRIMARY (`chunk_view<V>::outer_iterator
// ::value_type`, std/ranges:1126) is a MEMBER OF THE CURRENT
// INSTANTIATION ([temp.dep.type]/1): it is a DIFFERENT class in every
// specialization of the enclosing template, and outside one it names no
// entity at all. Filing `view_interface<value_type>` therefore files a
// key that (a) no use site can ever find — every real use spells the
// class through its outer instance — and (b) COLLIDES: std/ranges has
// two unrelated `value_type`s under `lazy_split_view` and `chunk_view`,
// and both would land on that one key.
//
// This is the same decoy family #1201 retired at the request root, one
// step further out: #1201 refuses a key holding an unbound template
// PARAMETER, this refuses a key holding a type whose identity depends on
// one. The scope walk is `request_needs_outer_instance`'s, verbatim: a
// class scope directly under a TemplateParams wrapper is a primary, and
// an INSTANCE's class scope (`is_specialization`) is fine — a base
// `crtp_base<inner>` raised from inside `outer<int>` still files, which
// is what makes the shape work at all.
bool type_decl_is_member_of_primary_class_template(const Declaration& d) {
    for (const Scope* s = d.owning_scope; s; s = s->parent) {
        if (scope_pred::is_namespace_like(s)) return false;
        if (!scope_pred::is_class(s)) continue;
        if (s->owning_decl && s->owning_decl->is_specialization) return false;
        if (s->parent && scope_pred::is_template_params(s->parent)) return true;
    }
    return false;
}

// Does this argument NAME such a type? Only a BARE NameRef counts, with
// the same exemptions `args_are_concrete_at` measures for its own
// unpinned-name rule: a QualifiedName component (`Outer<int>::Inner` —
// the qualifier IS the outer identity, so the leaf pins to the primary's
// member and means the right thing), a MemberAccess member slot and a
// `decltype` operand are all positions phase 1 deliberately resolves
// elsewhere or not at all.
bool names_primary_member_type(const Node& n, bool qualified) {
    if (n.kind == NodeKind::NameRef) {
        if (qualified) return false;
        const Declaration* d = n.resolved_decl;
        if (!d) return false;
        // A class name is normally pinned to its `DeclKind::Type`
        // declaration. The ONE other pin that still means "this class"
        // is #1192's: unqualified lookup of a class's own name from
        // inside its body reaches the CONSTRUCTOR set first, so
        // `struct value_type : view_interface<value_type>` pins the
        // argument to the ctor. That pin is why only the ctor-carrying
        // one of std/ranges' two `value_type`s was ever filed (the
        // other left the name unresolved and #1192's rule refused it
        // already) — reading it as the class is what makes this rule
        // see the same set of arguments in both shapes.
        //
        // `DeclKind::Type` also covers a class-scope TYPEDEF / alias,
        // and those must NOT be read as "a class of the current
        // instantiation": `substitute`'s CB-75 rule deliberately drops
        // an alias pin back onto the PRIMARY's class-body declaration
        // (#1067), so inside `vector<int>` the argument of
        // `reverse_iterator<iterator>` is still pinned at
        // `vector<T>`'s `using iterator = pointer;` — a live instance
        // this rule would otherwise refuse. Only a CLASS or an ENUM
        // declared there is the entity this rule is about.
        const bool names_a_class =
            (d->kind == DeclKind::Type && d->ast_node
             && (d->ast_node->kind == NodeKind::ClassDecl
                 || d->ast_node->kind == NodeKind::EnumDecl))
            || (d->kind == DeclKind::Function && d->ast_node
                && d->ast_node->kind == NodeKind::CtorDef);
        return names_a_class
            && type_decl_is_member_of_primary_class_template(*d);
    }
    const bool q = qualified
                || n.kind == NodeKind::QualifiedName
                || n.kind == NodeKind::MemberAccess
                || n.kind == NodeKind::DecltypeExpr;
    for (const auto& c : n.children) {
        if (c && names_primary_member_type(*c, q)) return true;
    }
    return false;
}

bool mapping_binds_primary_member_type(
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping) {
    for (const auto& kv : mapping) {
        if (kv.second && names_primary_member_type(*kv.second, false)) {
            return true;
        }
    }
    for (const auto& kv : pack_mapping) {
        for (const Node* elem : kv.second) {
            if (elem && names_primary_member_type(*elem, false)) return true;
        }
    }
    return false;
}

// F5 / C-4 rule (a). True when `template_decl` is declared inside the
// body of a CLASS TEMPLATE (its enclosing class scope sits under a
// template-parameter scope) and that enclosing class is a PRIMARY, not
// an instance. A request for such a template carries its identity in
// the outer instance, so materialising it with none produces a key
// with no owner at all.
bool request_needs_outer_instance(const Node& template_decl,
                                  const SymbolTable& st) {
    const Scope* sc = st.scope_for(&template_decl);
    for (; sc; sc = sc->parent) {
        if (!scope_pred::is_class(sc)) continue;
        // An INSTANCE's class scope is fine — CB-206's local-template
        // swap hands those out and their bodies are already
        // substituted; only a primary's body has no owner to name.
        if (sc->owning_decl && sc->owning_decl->is_specialization) {
            return false;
        }
        if (sc->parent && scope_pred::is_template_params(sc->parent)) {
            return true;
        }
    }
    return false;
}

// #1940 — [temp.dep]/3: "In the definition of a class or class
// template, the scope of a dependent base class is not examined during
// unqualified name lookup". Substitution makes every base concrete
// (`B<T>` -> `B<int>`, `Bs...` -> `B<int>, E`), so the fact lives only
// on the PATTERN; this records it per instance BaseSpec node in
// `SymbolTable::mark_dependent_base_spec`, read by the lowerer into
// `ir::Class::base_is_dependent`.
//
// Pairing: the pattern's base-specifiers are taken BEFORE pack
// expansion. A `PackExpansion` of a base (`Bs...`) is dependent by
// definition — every instance base it produced is marked. Ordinary
// pattern bases pair one for one with the instance's from the front
// (before the first pack) and from the back (after the last); the
// instance bases between the first and the last pack came from the
// pack(s) or from an ordinary base BETWEEN two packs, whose exact
// position cannot be recovered, so they are all marked (one-sided:
// "dependent" makes unqualified lookup skip that base — what clang
// does for a dependent base — while a missed mark would bind the
// base's member silently). A count that cannot fit leaves nothing
// recorded (the old lookup-everything behaviour).
//
// Member classes (`template<class T> struct O { struct D : B<T> … }`)
// are part of the enclosing instance's tree: each nested ClassDecl of
// the instance body is paired with the pattern's nested ClassDecl of
// the same name and recorded by the same rule, recursively.
static void record_dependent_base_specs(const Node& pat_cls,
                                        const Node& ins_cls,
                                        SymbolTable& st) {
    struct PatBase { const Node* spec; bool pack; };
    std::vector<PatBase> pat;
    std::vector<const Node*> ins;
    auto collect_pat = [&](const Node& c) {
        if (c.kind == NodeKind::BaseSpec) {
            pat.push_back({&c, false});
        } else if (c.kind == NodeKind::PackExpansion) {
            pat.push_back({&c, true});
        }
    };
    for (const auto& c : pat_cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) if (b) collect_pat(*b);
        } else if (c->kind == NodeKind::BaseSpec) {
            collect_pat(*c);
        }
    }
    auto collect_ins = [&](const Node& c) {
        if (c.kind == NodeKind::BaseSpec) ins.push_back(&c);
    };
    for (const auto& c : ins_cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpecList) {
            for (const auto& b : c->children) if (b) collect_ins(*b);
        } else if (c->kind == NodeKind::BaseSpec) {
            collect_ins(*c);
        }
    }
    auto dependent = [](const PatBase& p) {
        return p.pack || tree_has_dependent_name_ref(*p.spec);
    };
    std::size_t first_pack = pat.size(), last_pack = pat.size();
    for (std::size_t i = 0; i < pat.size(); ++i) {
        if (!pat[i].pack) continue;
        if (first_pack == pat.size()) first_pack = i;
        last_pack = i;
    }
    if (first_pack == pat.size()) {
        if (pat.size() == ins.size()) {
            for (std::size_t i = 0; i < pat.size(); ++i) {
                if (dependent(pat[i])) st.mark_dependent_base_spec(ins[i]);
            }
        }
    } else {
        const std::size_t lead = first_pack;
        const std::size_t trail = pat.size() - 1 - last_pack;
        if (lead + trail <= ins.size()) {
            for (std::size_t i = 0; i < lead; ++i) {
                if (dependent(pat[i])) st.mark_dependent_base_spec(ins[i]);
            }
            for (std::size_t j = 0; j < trail; ++j) {
                if (dependent(pat[pat.size() - 1 - j])) {
                    st.mark_dependent_base_spec(ins[ins.size() - 1 - j]);
                }
            }
            for (std::size_t i = lead; i < ins.size() - trail; ++i) {
                st.mark_dependent_base_spec(ins[i]);
            }
        }
    }
    // Nested member classes, paired by name.
    auto body_of = [](const Node& cls) -> const Node* {
        for (const auto& c : cls.children) {
            if (c && c->kind == NodeKind::ClassBody) return c.get();
        }
        return nullptr;
    };
    auto class_name = [](const Node& cls) -> std::string_view {
        if (!cls.children.empty() && cls.children[0]
            && cls.children[0]->kind == NodeKind::NameRef) {
            return cls.children[0]->text;
        }
        return {};
    };
    auto nested = [](const Node& body) {
        std::vector<const Node*> out;
        for (const auto& m : body.children) {
            if (!m) continue;
            if (m->kind == NodeKind::ClassDecl) {
                out.push_back(m.get());
            } else if (m->kind == NodeKind::DeclModifierList) {
                for (const auto& mc : m->children) {
                    if (mc && mc->kind == NodeKind::ClassDecl) {
                        out.push_back(mc.get());
                    }
                }
            }
        }
        return out;
    };
    const Node* pb = body_of(pat_cls);
    const Node* ib = body_of(ins_cls);
    if (!pb || !ib) return;
    const auto pn = nested(*pb);
    const auto in = nested(*ib);
    for (const Node* pc : pn) {
        const std::string_view name = class_name(*pc);
        if (name.empty()) continue;
        const Node* match = nullptr;
        bool unique = true;
        for (const Node* ic : in) {
            if (class_name(*ic) != name) continue;
            if (match) { unique = false; break; }
            match = ic;
        }
        if (match && unique) record_dependent_base_specs(*pc, *match, st);
    }
}

// #3002 #2918 — the request loops' progress-gated wait for a
// specialisation pick that rests on an UNDECIDED constraint
// (`SpecMatch::constraint_undecided`): a loop that can still retry the
// request later points this at its flag for ONE `materialize_one`
// call, which takes it at entry (so a nested materialisation never
// sees it) and, when its pick guessed, sets the flag and files
// nothing. The loop pushes the request to the back of the queue, so
// the classes the atom needs complete — `Box<int>` for `sizeof(T) > 4`,
// the `UP<int>` subobject of the class a trait asks about, both
// requested by the same scan — are materialised first, as
// [temp.inst]/2 instantiates them when the constraint is checked.
// No caller set → the pick is kept, as before (fail-open).
namespace {
bool* g_spec_pick_wait_out = nullptr;
// The last try of the pass: set when the constraint has asked for a class that the next round makes.
bool* g_spec_pick_asks_out = nullptr;
// Has the pass made an instance, so that another one follows? Then the pick also waits where the undecided
// constraint leaves several specialisations: the primary template, which they would give, is right for none of them.
bool g_spec_pick_pass_follows = false;
// The same for a request with an argument whose type is not known yet (`holds_type_not_known_yet`), when
// nothing else in the queue gets on.
struct ArgumentWait {
    bool may_wait = false;     // in: file nothing for such a request
    bool not_known = false;    // out: it is one
};
ArgumentWait* g_argument_wait = nullptr;
}  // namespace

// Does an expansion in the member template `member`, or in the member of a member class
// template with the parameters `of_class`, run over a pack of its own and over a function
// parameter pack that `packs` has beside `outer`, as `f(a, x)...`?
static bool expands_with_own_pack(const Node& member, const Node* of_class, const SubstitutionPackMap& packs,
                                  const SubstitutionPackMap& outer) {
    std::unordered_set<std::string_view> own;
    const std::function<void(const Node&)> collect = [&](const Node& n) {
        if (n.is_pack && (n.kind == NodeKind::ParamDecl || n.kind == NodeKind::TemplateTypeParam
                          || n.kind == NodeKind::TemplateNonTypeParam
                          || n.kind == NodeKind::TemplateTemplateParam))
            for (const auto& c : n.children)
                if (c && c->kind == NodeKind::NameRef) own.insert(c->text);
        for (const auto& c : n.children)
            if (c) collect(*c);
    };
    collect(member);
    if (of_class) collect(*of_class);
    const std::function<bool(const Node&, bool, std::string_view&)> names =
        [&](const Node& n, bool of_outer, std::string_view& other) {
            if (n.kind == NodeKind::NameRef && n.text != other
                && (of_outer ? packs.count(n.text) && !outer.count(n.text) : own.count(n.text) != 0)) {
                other = n.text;
                return true;
            }
            return std::any_of(n.children.begin(), n.children.end(),
                               [&](const NodePtr& c) { return c && names(*c, of_outer, other); });
        };
    const std::function<bool(const Node&)> mixed = [&](const Node& n) {
        std::string_view name;
        if ((n.kind == NodeKind::PackExpansion || n.kind == NodeKind::FoldExpr)
            && names(n, true, name) && names(n, false, name)) return true;
        return std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && mixed(*c); });
    };
    return mixed(member);
}

// Does `n` name a type that a later round knows? An id of an alias template that cannot be replaced by its
// type yet; `Diff<It>::type` while the specialization of `Diff` waits for the members of `It`: that class
// is asked for.
bool holds_type_not_known_yet(const Node& n, SymbolTable& st, int depth) {
    if (depth > 8) return false;
    // `tuple<difference_type, int&>`: the key has what the member alias stands for.
    if (n.kind == NodeKind::NameRef) {
        const Declaration* const d = n.resolved_decl;
        const Node* const target = d && d->ast_node && !d->is_template && !n.is_dependent
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        return target && holds_type_not_known_yet(*target, st, depth + 1);
    }
    if (n.kind == NodeKind::TemplateId && template_id_names_alias_template(n) && args_are_concrete(n)) {
        const NodePtr type = try_reduce_alias_template_id(n, st);
        return !type || subtree_has_decltype(*type) || holds_type_not_known_yet(*type, st, depth + 1);
    }
    if (n.kind == NodeKind::QualifiedName && args_are_concrete(n) && qualified_name_head_unmaterialized(n, st, nullptr)
        && !names_member_class(n)) {
        if (const NodePtr type = try_reduce_qname_member(n, st)) return holds_type_not_known_yet(*type, st, depth + 1);
        if (request_class_instance(*n.children[n.children.size() - 2], st)) return true;
    }
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && holds_type_not_known_yet(*c, st, depth); });
}

// `template <> int f(char*, int n) {…}` cannot say it ([temp.expl.spec]), but `n` has the default
// argument that `template <class T> int f(T*, int n = 4)` gives it.
void take_default_arguments(Node& specialisation, const Node& primary, const SubstitutionMap& mapping,
                            const SubstitutionPackMap& packs, const target::TargetInfo& ti) {
    const auto parameters = [](const Node& fn) -> const Node* {
        const bool named_first = fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::CtorDecl;
        if (!named_first && fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl) return nullptr;
        const std::size_t at = named_first ? 1 : 2;
        return fn.children.size() > at && fn.children[at] && fn.children[at]->kind == NodeKind::ParamList
            ? fn.children[at].get() : nullptr;
    };
    const Node* const from = parameters(primary);
    Node* const to = const_cast<Node*>(parameters(specialisation));
    if (!from || !to) return;
    for (std::size_t i = 0; i < from->children.size() && i < to->children.size(); ++i) {
        const Node* const given = from->children[i].get();
        Node* const param = to->children[i].get();
        if (!given || !param || given->is_pack) return;
        if (given->children.size() < 3 || !given->children[2] || param->children.size() > 2) continue;
        NodePtr value = fill_default_arg(*given->children[2], mapping, &packs, *given->children[2], ti);
        if (!value) continue;
        if (param->children.size() == 1) {   // unnamed
            param->children.push_back(std::make_unique<Node>());
            param->children.back()->kind = NodeKind::NameRef;
        }
        param->children.push_back(std::move(value));
    }
}

thread_local int g_layout_instances_deep = 0;

// The instances whose bodies are written now, the innermost last.
class InstanceBeingMade {
public:
    InstanceBeingMade(const Node& of, const std::string& key) { active().emplace_back(&of, key); }
    ~InstanceBeingMade() { active().pop_back(); }
    InstanceBeingMade(const InstanceBeingMade&) = delete;
    InstanceBeingMade& operator=(const InstanceBeingMade&) = delete;
    static bool has(const Node& of, const std::string& key) {
        return std::any_of(active().begin(), active().end(),
                           [&](const auto& a) { return a.first == &of && a.second == key; });
    }

private:
    static std::vector<std::pair<const Node*, std::string>>& active() {
        static thread_local std::vector<std::pair<const Node*, std::string>> list;
        return list;
    }
};

// Does the template belong to one translation unit: a `static` function, a member of an unnamed
// namespace or of a class there, the call operator of a closure?
static bool of_one_unit(const Declaration* d) {
    while (d && d->tu_local_index == 0) {
        const Scope* home = d->owning_scope;
        while (home && home->kind == ScopeKind::TemplateParams) home = home->parent;
        if (!home || home->kind != ScopeKind::Class) return false;
        if (home->lambda_enclosing) return true;
        d = home->owning_decl;
    }
    return d != nullptr;
}

// Single-instance materialisation: substitute, register, alias. Does
// NOT scan the new instance body for nested instantiations — that's
// the caller's job. Returns the materialised Instance (which the
// caller can inspect for pruning / Declaration / tree), or nullptr
// on depth-overflow / mapping-malformed / cache-hit-not-real-decl.
Instance* materialize_one(const Node& template_decl,
                          const SubstitutionMap& mapping,
                          const SubstitutionPackMap& pack_mapping,
                          SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          int depth,
                          int max_depth,
                          const Declaration* outer_class_inst = nullptr,
                          bool find_only = false) {
    bool* const spec_pick_wait = g_spec_pick_wait_out;   // #3002
    bool* const spec_pick_asks = g_spec_pick_asks_out;
    const bool pass_follows = g_spec_pick_pass_follows;
    g_spec_pick_wait_out = g_spec_pick_asks_out = nullptr;
    g_spec_pick_pass_follows = false;
    ArgumentWait* const argument_wait = std::exchange(g_argument_wait, nullptr);
    // #1701 — a request raised while resolving an instance BODY is one
    // level deeper than that instance, whatever depth the raising site
    // passed (the overload picker passes the default 1), and the cap is
    // the run's `--max-instantiation-depth`, not the parameter default.
    // Without both, a body that names itself at `N + 1` filed every
    // `f<k>` at depth 1 and the registry walk never ended.
    depth = std::max(depth, g_enclosing_instance_depth + 1);
    max_depth = std::min(max_depth, g_instantiation_depth_cap);
    if (depth > max_depth) {
        if (g_enclosing_instance_depth > 0) g_instantiation_depth_exceeded = true;
        diagnostics.error({},
            "instantiation depth exceeded (max=" + std::to_string(max_depth)
            + "); aborting expansion of further requests in this chain");
        return nullptr;
    }
    if (template_decl.children.size() < 2) return nullptr;
    // #854 — mapping-malformed: a still-dependent argument in the KEY.
    // Since #1201 this is an ASSERTION, not a filter: `request_key_is_
    // dependent` is asked at every site that RAISES a request, so a
    // `true` here means a raising site skipped the question. Reported
    // through the same channel as the #298 / #316 parser fatals — "the
    // tree is unfinished", never "your code is wrong" — and, like
    // them, it stops the pipeline at the next segment gate instead of
    // filing a phantom the registry can never serve.
    const bool reject_dependent =
        request_key_is_dependent(mapping, pack_mapping);
    // C-4 rule (a), FULL form (#1192): a key is never filed holding an
    // UNRESOLVED NameRef. Measured separately from `reject_dependent`
    // only so `CPPLET_DBG_CHAIN` can name which rule fired; unlike it,
    // this one stays a SILENT refusal (the name has no identity to
    // have — #1194's cross-TU `using QT` conflict — so the request is
    // not a compiler invariant violation).
    const bool reject_unresolved =
        !reject_dependent
        && mapping_binds_unresolved_name(mapping, pack_mapping);
    // C6 family A — a key holding a type declared in a class-template
    // PRIMARY body. SILENT like `reject_unresolved` and for the same
    // reason: the name has no identity OF ITS OWN to file under, and the
    // request is a scan artefact (the root scan queues a base-spec
    // `view_interface<value_type>` it meets inside a primary), never a
    // compiler invariant violation.
    const bool reject_primary_member =
        !reject_dependent && !reject_unresolved
        && mapping_binds_primary_member_type(mapping, pack_mapping);
    // #1036 — the degenerate member of SCOPE 2, rejected too.
    const bool reject_identity =
        !reject_dependent && !reject_unresolved && !reject_primary_member
        && mapping_is_identity(mapping, pack_mapping);
    // C-4 rule (b) — a key is NEVER filed holding a NameRef that
    // denotes a per-instance OBJECT. [temp.type]/1 says two template-
    // ids name the same entity iff their non-type arguments have
    // identical VALUES, so an integral non-type argument still spelled
    // as the NAME of a constant object means C-3b's fold could not
    // produce that value — and filing it gives EVERY instance the same
    // key. `Box<int>` and `Box<char>` then share one `Arr<n>` and the
    // second silently runs the first's body with the first's size
    // (#1189: `static constexpr int n = f(sizeof(T));` for a constexpr
    // `f`, and `Other<T>::n + 1`; #1187 was the enumerator flavour,
    // which the fold now handles). The shapes the folder CAN reach —
    // a named constant object, `sizeof`, a cast to an integral type
    // around either, an enumerator's own initialiser — are folded one
    // layer up in `fold_template_arg_constants` before the request
    // gets here, so reaching this point means the value is genuinely
    // out of the folder's reach and a silent wrong answer is the only
    // alternative. Restricted to parameters declared with a BUILTIN
    // integral type: a reference / pointer NTTP (`Ref<slot>`,
    // `Ptr<&slot>`) legitimately names the object itself.
    std::string bad_arg, bad_param;
    bool reject_no_identity = false;
    if (!reject_dependent) {
        const Node& tparams = *template_decl.children[0];
        if (tparams.kind == NodeKind::TemplateParamList) {
            for (const auto& p : tparams.children) {
                if (!p || p->kind != NodeKind::TemplateNonTypeParam) continue;
                if (p->children.size() < 2 || !p->children[0]
                    || !p->children[1]) {
                    continue;
                }
                auto it = mapping.find(p->children[1]->text);
                if (it == mapping.end() || !it->second) continue;
                const Node& v = *it->second;
                if (v.kind != NodeKind::NameRef
                    && v.kind != NodeKind::QualifiedName) {
                    // C-4 rule (a) at a NON-TYPE position: an unspellable
                    // expression over names with no identity. Asked for
                    // EVERY non-type parameter, whatever its declared
                    // type is spelled as — `basic_fixed_string<class
                    // CharT, size_t N>`'s `N` is an ALIAS, not a
                    // BuiltinType, and it is the #991 decoy.
                    if (arg_has_no_identity(v, st.target_info())) {
                        // SILENT, unlike rule (b) below: this request was
                        // raised off a PRIMARY that the scan should never
                        // have treated as concrete, and the program that
                        // contains it is perfectly valid — a bare
                        // `#include <array>` reaches it through
                        // std/string's deduction guide. Refusing it
                        // loudly rejects the translation unit.
                        reject_no_identity = true;
                        break;
                    }
                    continue;
                }
                // Rule (b) below is about an integral VALUE the fold
                // should have produced, so it keeps the builtin-type
                // requirement rule (a) does not need: a reference /
                // pointer NTTP legitimately names its object.
                const Node* ty = p->children[0].get();
                for (int hop = 0; ty && hop < 64; ++hop) {
                    ty = ast_helpers::peel_cv(ty);
                    const Node* const next = value_category::alias_hop_through_pin(ty);
                    if (!next) break;   // `std::size_t N`
                    ty = next;
                }
                if (!ty || ty->kind != NodeKind::BuiltinType) continue;
                const Declaration* d = v.resolved_decl;
                if (!d && !v.children.empty() && v.children.back()) {
                    d = v.children.back()->resolved_decl;
                }
                if (!d) continue;
                if (d->kind != DeclKind::Variable
                    && d->kind != DeclKind::Enumerator) {
                    continue;
                }
                // PER-INSTANCE only. A namespace- or block-scope
                // constant names ONE value for the whole program, so a
                // key holding its name collides with nothing, and the
                // BACKEND folder (`fold_template_arg_constants_with_
                // backend`, a later pass than this one) still turns
                // `const int a2 = twice(3);` into a literal —
                // tests/unit/tree_interp/nttp_const_constexpr_
                // initializer_folds is exactly that and must keep
                // passing. Only a class-scope member of a TEMPLATE has
                // a different value per instance, which is what makes
                // the shared name wrong rather than merely ugly.
                const Scope* home = d->owning_scope;
                if (!home || !scope_pred::is_class(home)) continue;
                const bool per_instance =
                    scope_inside_template(home)
                    || (home->owning_decl
                        && home->owning_decl->is_specialization);
                if (!per_instance) continue;
                if (std::string value; canonical::spell_nttp_argument(v, *p, value, st.target_info())) continue;
                bad_param.assign(p->children[1]->text);
                std::string spelled;
                if (!canonical::spell(v, spelled, st.target_info())) spelled = "<unspellable>";
                bad_arg = std::move(spelled);
                break;
            }
        }
    }
    if (reject_no_identity) {
        registry.note_refused_no_identity(&template_decl);
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::string key;
            if (!spell_canonical(template_decl, mapping, st, pack_mapping,
                                  key)) {
                key = "<unspellable>";
            }
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject no-identity"
                          " %s\n", key.c_str());
        }
        return nullptr;
    }
    if (!bad_arg.empty()) {
        std::string key;
        if (!spell_canonical(template_decl, mapping, st, pack_mapping, key)) {
            key = "<unspellable>";
        }
        diagnostics.error({std::string(),
                           static_cast<std::uint32_t>(
                               template_decl.start_loc.line),
                           static_cast<std::uint32_t>(
                               template_decl.start_loc.column)},
            "non-type template argument `" + bad_arg + "` for parameter `"
            + bad_param + "` of `" + key
            + "` names a constant object instead of its value: it could not"
              " be folded, so this key would be shared by every instance"
              " ([temp.type]/1)");
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject per-instance-arg"
                          " %s\n", key.c_str());
        }
        return nullptr;
    }
    if (reject_dependent || reject_identity || reject_unresolved
        || reject_primary_member) {
        std::string key;
        if (!spell_canonical(template_decl, mapping, st, pack_mapping, key)) {
            key = "<unspellable>";
        }
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject %s %s\n",
                          reject_unresolved ? "unresolved-name"
                              : (reject_primary_member ? "primary-member-arg"
                              : (reject_identity ? "identity-key"
                                                 : "dependent-key")),
                          key.c_str());
        }
        if (reject_dependent) {
            // ARMED (#1201, C-4 rule (a)). Every raising site asks
            // `request_key_is_dependent` first, so reaching here is a
            // COMPILER invariant violation: some path built a mapping
            // that still binds an unbound template parameter and asked
            // to file it anyway.
            diagnostics.error({},
                "internal: instantiation requested with a still-dependent"
                " key `" + key + "` — the tree is unfinished at this point"
                " and filing it would create an instance no use site can"
                " find (#854 / #1201); this is a compiler defect, not an"
                " error in the input");
        }
        return nullptr;
    }

    // CB-83 (perf): cache hits in the registry are the dominant
    // pattern in heavy-template tests (chrono / ratio — a single
    // `ratio<60, 1>` is requested 60+ times during a single
    // duration_basic.in compile). The full `synth_template_id`
    // builds a fresh Node tree (deep_copy of each mapped arg)
    // before we even consult the registry — wasted on hits. Try
    // the fast path: `spell_canonical` writes the canonical name
    // directly into a string without allocating any Node.
    // Falls back to `synth_template_id` only when the fast path
    // bails (unnamed-defaulted params that need substitution).
    std::string canonical;
    NodePtr synth;
    NoIdentityArg noid;
    // #1228 — C-4 rule (a), the KEY-SPELLING arm. Until now an argument
    // the engine could not spell was filled with the bare string
    // `<expr>` at BOTH the fast and the slow path, so every unspellable
    // argument in the TU produced the SAME key and collided onto one
    // instance. `spell_with_st` now declines instead, and a declined
    // key is a REFUSED request: no body, no `static`, no members
    // shared with an unrelated instantiation — the use site becomes a
    // Placeholder carrying this location. `noid.hit` separates it from
    // `spell_canonical`'s ordinary shape bail, which still falls back
    // to `synth_template_id`.
    auto refuse_no_identity = [&](const NoIdentityArg& n) {
        // `M<I>::type` may be the type of an expression over a class that another
        // request makes: this one waits as long as the others get on.
        if (spec_pick_wait) {
            *spec_pick_wait = true;
            return nullptr;
        }
        registry.note_refused_no_identity(&template_decl);
        if (std::getenv("CPPLET_DBG_CHAIN")) {
            std::fprintf(stderr,
                          "[DBG-CHAIN] materialize_one reject no-identity"
                          " <%s> (template at %u:%u)\n",
                          n.desc.c_str(),
                          static_cast<unsigned>(template_decl.start_loc.line),
                          static_cast<unsigned>(
                              template_decl.start_loc.column));
        }
        return nullptr;
    };
    // Filed now, `tuple<range_difference_t<V>, int&>` would be an instance beside `tuple<long, int&>` that no use
    // of the type finds.
    if (spec_pick_wait || argument_wait) {
        const auto waits = [&](const Node* arg) { return arg && holds_type_not_known_yet(*arg, st); };
        if (std::any_of(mapping.begin(), mapping.end(), [&](const auto& bound) { return waits(bound.second); })
            || std::any_of(pack_mapping.begin(), pack_mapping.end(), [&](const auto& bound) {
                   return std::any_of(bound.second.begin(), bound.second.end(), waits);
               })) {
            if (spec_pick_wait) *spec_pick_wait = true;
            else argument_wait->not_known = true;
            if (spec_pick_wait || argument_wait->may_wait) return nullptr;
        }
    }
    if (!spell_canonical(template_decl, mapping, st, pack_mapping, canonical,
                          &noid)) {
        if (noid.hit) return refuse_no_identity(noid);
        synth = synth_template_id(template_decl, mapping, st, pack_mapping,
                                   registry.root_ast());
        if (!synth) return nullptr;
        canonical.clear();
        // #359: spell through the alias-reduce hook, exactly like
        // the fast path above. A hookless spelling here keys the
        // registry under an alias-bearing name (`Box<int, Id<int>>`
        // when an unnamed defaulted param's default is an alias-TID
        // that `build_mapping` substitutes verbatim) — a spelling no
        // hooked consumer (lookup.cpp / lower_type.cpp) ever
        // produces, so every use-site lookup misses and lowers as a
        // Placeholder.
        //
        // #1228, THE LAST HOLE, now CLOSED. The slow path is reached
        // only for an UNNAMED defaulted parameter (`template <class T,
        // class = enable_if_t<P<T>>>`), whose default is substituted
        // DURING `instantiate_all` and therefore never seen by the
        // `fold_variable_templates` / `fold_template_arg_constants`
        // STEPs that run before it (compiler.cpp run_pipeline):
        // `!std::is_integral_v<float>` used to reach the speller as a
        // live UnaryOp over a variable template, decline, and get
        // filled with the bare `<expr>` — ONE key for every slow-path
        // failure in the TU, so `A<void, decltype(f())>` and `B<void,
        // decltype(f())>` collapsed onto one instance, one body, one
        // `static`. `synth_template_id` now runs those same two folds
        // over that one argument (`fold_substituted_default`), so the
        // engine spells `g<float, std::enable_if_t<true>>` and the
        // fallback is unreachable rather than guarded — it is gone.
        //
        // What is left is a genuine no-identity key, and it is refused
        // exactly like the fast path's. The refusal is ATTRIBUTED
        // first: `spell_with_st` on the whole TemplateId can only name
        // the TemplateId, which says nothing in the Placeholder that
        // follows, so each ARGUMENT is re-asked through the SAME engine
        // (the fast path asks argument by argument for this very
        // reason) and the first one that declines names the refusal.
        if (!spell_with_st(*synth, canonical, st, &noid)) {
            if (synth->children.size() >= 2 && synth->children[1]) {
                for (const auto& a : synth->children[1]->children) {
                    if (!a) continue;
                    std::string probe;
                    NoIdentityArg arg_noid;
                    if (!spell_with_st(*a, probe, st, &arg_noid)
                        && arg_noid.hit) {
                        noid = std::move(arg_noid);
                        break;
                    }
                }
            }
            return refuse_no_identity(noid);
        }
    }
    // Save the unprefixed (bare) function-template name so the new
    // method instance's IR Function gets `fn->name = "eb<int, int>"`
    // when the outer class instance owns it — the IR dump prepends
    // `owning_class.name::` automatically, so a prefixed canonical
    // here would print as `V<int>::V<int>::eb<int, int>`.
    const std::string bare_canonical = canonical;
    // The same registry owner prefix is used when lookup reads a filed
    // member-template instance (#2261); type-argument qualification
    // deliberately has a different rule for dependent owner chains.
    std::string owner_prefix;
    canonical::spell_member_template_owner_prefix(
        st.primary_for_template_decl(&template_decl), outer_class_inst,
        owner_prefix);
    canonical.insert(0, owner_prefix);
    // #357 — namespace disambiguation. `spell_canonical` names the
    // instance after the template's own leaf name, so `A::X<int>` and
    // `B::X<int>` both key as `X<int>`: the second `add` overwrites the
    // by-name view and every later name-only consumer (member-call
    // resolution, IR class lookup) reuses the wrong body. When the bare
    // key is already held by an instance of a DIFFERENT template_decl,
    // qualify this one with its enclosing namespace — that is exactly
    // the spelling `canonical::spell` produces for a qualified use site
    // (`B::X<int>`), which consumers try before falling back to the
    // bare name. Gated on a real cross-namespace clash so an
    // unambiguous TU keys (and dumps) byte-identically to before, and
    // so the function-template overloads that intentionally share a
    // canonical name (see the dedup note below) keep sharing it.
    if (const Node* ns_wrapped = template_wrapped_decl(template_decl)) {
        if (template_name_is_ambiguous(template_decl_name(*ns_wrapped))
            && registry.find(canonical)
            && !registry.find_for_template(&template_decl, canonical)) {
            const std::string ns = namespace_prefix_of(&template_decl);
            if (!ns.empty()) canonical = ns + "::" + canonical;
        }
    }
    // Function-template overload-aware dedup. Two function-template
    // primaries can share a name AND produce the same canonical
    // for the same args: `mismatch(I1,I1,I2)` and
    // `mismatch(I1,I1,I2,I2)` both yield `mismatch<int*, int*>`.
    // The plain by-name lookup would alias the second onto the
    // first instance, dropping its body (4-arg calls would route
    // into the 3-arg body — a use-after-free on the dropped 4th
    // arg's storage at runtime). `find_for_template` keys on
    // (template_decl, canonical) so each overload gets its own
    // cache slot while the canonical name (used by the
    // `--dump-instantiations` golden output and downstream name-
    // only consumers like `resolve_member_call`) stays unchanged.
    // SIGSEGV repro: tests/std/algorithm/mismatch.in.
    if (Instance* existing = const_cast<Instance*>(
            registry.find_for_template(&template_decl, canonical))) {
        return existing;
    }
    // c6f4b — `find_existing_instance`: the key above is the ONE
    // spelling a request files under; a lookup-only caller stops here
    // rather than filing (the #854 rule: an inference never raises a
    // request).
    if (find_only) return nullptr;
    // `U<int>` asked for by a constant in the body of `U<int>`: it is made already.
    if (g_layout_instances_deep && InstanceBeingMade::has(template_decl, canonical)) {
        note_class_request_waited_for();
        return nullptr;
    }
    const InstanceBeingMade being_made(template_decl, canonical);

    // Cache miss — now we genuinely need the `synth` TemplateId
    // tree (used by `substitute` as the self-reference for
    // injected-class-name substitution, plus stashed on the new
    // Instance as `synth_args_tree`). Build it now if the
    // fast-path `spell_canonical` skipped it.
    if (!synth) {
        synth = synth_template_id(template_decl, mapping, st, pack_mapping,
                                   registry.root_ast());
        if (!synth) return nullptr;
    }
    if (synth->children.size() >= 2 && synth->children[1]) write_block_aliases_out(synth->children[1]);

    // Specialisation lookup: if the primary template has an explicit
    // or partial specialisation matching this mapping, materialise
    // from the spec's body instead of the primary's. The canonical
    // name (`f<int>`, `Box<int*>`) stays the same — only the body
    // (and the substitution map applied to it) changes.
    //
    // For an explicit spec, the returned spec_mapping is empty —
    // substitute deep-copies the spec body verbatim.
    // For a partial spec, the returned spec_mapping holds bindings
    // for the spec's own template parameters (e.g. `T → int` when
    // a `template<T> struct Box<T*>` matched `Box<int*>`).
    const Node* body_source = template_wrapped_decl(template_decl);
    if (!body_source) return nullptr;
    // Forward-decl-as-primary recovery: a class template can be split
    // across a forward declaration and the body-bearing redeclaration
    // (e.g. `<chrono>`'s `template<class Rep, class Period = ratio<1>>
    // class duration;` ahead of `template<class Rep, class Period>
    // class duration { … };` to break the time_point<duration<…>>
    // cycle). `collect_templates` keys by template name and keeps
    // first-seen, so the request here may point at the body-less
    // forward; substituting that yields a method-less ClassDecl and
    // breaks member lookup (CB-48). Swap in the body-bearing sibling
    // for the substitute step while leaving the primary's identity
    // intact — `mapping` is keyed by template-param NAME, which
    // matches across redeclarations of the same template, and specs
    // stay attached to whichever primary `scope_builder` linked them
    // to (typically the forward, since it appears first).
    if (body_source->kind == NodeKind::ClassDecl
        && !class_template_has_body(*body_source)) {
        if (Declaration* prim =
                st.primary_for_template_decl(&template_decl)) {
            if (prim->owning_scope) {
                if (const auto* siblings =
                        prim->owning_scope->find_direct(prim->name)) {
                    for (Declaration* sib : *siblings) {
                        if (!sib || sib == prim) continue;
                        if (!sib->is_template
                            || !sib->template_decl_node) continue;
                        const Node* sw =
                            template_wrapped_decl(*sib->template_decl_node);
                        if (sw && sw->kind == NodeKind::ClassDecl
                            && class_template_has_body(*sw)) {
                            body_source = sw;
                            break;
                        }
                    }
                }
            }
        }
    }
    SubstitutionMap effective_mapping = mapping;
    SubstitutionPackMap effective_pack_mapping = pack_mapping;
    SpecMatch spec_match;
    if (Declaration* primary =
            st.primary_for_template_decl(&template_decl)) {
        // Spec matching runs against the user's actual arg list (the
        // synthesised TemplateArgList we just built for canonical
        // naming carries that information). For variadic primaries
        // this list has pack elements already inlined.
        std::vector<const Node*> requested_args;
        if (synth && synth->children.size() >= 2
            && synth->children[1]->kind == NodeKind::TemplateArgList) {
            for (const auto& c : synth->children[1]->children) {
                requested_args.push_back(c.get());
            }
        }
        EnclosingInstance enclosing;
        enclosing.instance = outer_class_inst;
        const long asked = class_requests_waited_for();
        spec_match = select_specialization(st, *primary, requested_args,
                                           enclosing);
        if (!spec_match.spec && primary->kind == DeclKind::Function) {
            if (const Declaration* declared =
                    specialized_declaration_of(st, *primary)) {
                spec_match =
                    select_specialization(st, *declared, requested_args,
                                          enclosing);
            }
        }
        if (spec_match.constraint_undecided && spec_pick_wait) {
            *spec_pick_wait = true;   // #3002 — see g_spec_pick_wait_out
            return nullptr;
        }
        if (spec_match.constraint_undecided && spec_pick_asks
            && (class_requests_waited_for() != asked || (spec_match.ambiguous && pass_follows))) {
            *spec_pick_asks = true;
            return nullptr;
        }
        if (spec_match.ambiguous && std::getenv("CPPLET_DBG_CHAIN")) {
            // [temp.spec.partial.match]/1.3 makes this use ill-formed
            // when the class is implicitly instantiated; cpplet still
            // uses the PRIMARY, silently, as before — arming the
            // diagnostic needs the [temp.inst] consumer points and the
            // alias-spelled ordering misses first (#1598).
            std::string key;
            if (!spell_canonical(template_decl, mapping, st, pack_mapping,
                                 key)) {
                key = "<unspellable>";
            }
            std::fprintf(stderr,
                         "[DBG-CHAIN] ambiguous partial specializations of"
                         " %s (primary used, #1598)\n",
                         key.c_str());
        }
        if (spec_match.spec) {
            body_source = spec_match.spec->ast_node;
            effective_mapping = std::move(spec_match.spec_mapping);
            effective_pack_mapping = std::move(spec_match.spec_pack_mapping);
        }
    }

    // From here on, instead of `pack_mapping` use
    // `effective_pack_mapping` (might have been replaced with the
    // matched spec's pack bindings).
    (void)pack_mapping;

    // Outer-class-template binding (member-template-of-class-template
    // path). When `outer_class_inst` is supplied, augment the
    // effective mapping with the outer template's params bound to
    // the outer instance's specialisation args — so the substituted
    // body sees `T → P` alongside the inner `Args → int, int`.
    // Without this, field references in the body (`_size`, `_cap`)
    // would stay pinned to the primary's slots and lower as
    // "ambiguous or unresolved name" at the IR phase.
    // Owns the outer arguments the bindings below point into (#2127).
    std::vector<NodePtr> outer_binding_storage;
    augment_class_template_bindings(outer_class_inst, effective_mapping,
        effective_pack_mapping, outer_binding_storage, st, &registry);
    // Function parameter pack expansion: when the wrapped decl is a
    // FuncDef / FuncDecl (or a member ctor/dtor of a class instance)
    // whose ParamList contains a pack ParamDecl, expand that
    // ParamDecl into N concrete ParamDecls with fresh identifier
    // names (`<orig>_0`, `<orig>_1`, …), and add a function-pack
    // binding (`<orig>` → list of fresh-name NameRefs). Subsequent
    // substitute() then expands any `args...` body references via
    // the combined map.
    //
    // The expansion mutates a deep-copy of the body — we never touch
    // the source template tree.
    NodePtr local_body = deep_copy(*body_source);
    if (spec_match.spec)
        take_default_arguments(*local_body, *template_wrapped_decl(template_decl), mapping, pack_mapping,
                               st.target_info());
    SubstitutionPackMap combined_pack = effective_pack_mapping;
    // Helper: expand pack ParamDecl(s) inside a ParamList at
    // `params_idx` of `fn_node` (a FuncDef/FuncDecl/CtorDef/CtorDecl).
    // Bindings are accumulated into `out_pack` so the caller's
    // subsequent substitute() can rewrite `args...` references in
    // the body.
    auto expand_fn_pack_params = [&](Node& fn_node,
                                      std::size_t params_idx,
                                      SubstitutionPackMap& out_pack) {
        if (fn_node.children.size() <= params_idx) return;
        if (!fn_node.children[params_idx]
            || fn_node.children[params_idx]->kind != NodeKind::ParamList) {
            return;
        }
        Node& pl = *fn_node.children[params_idx];
        std::vector<NodePtr> new_children;
        new_children.reserve(pl.children.size());
        for (auto& pd_ptr : pl.children) {
            if (!pd_ptr || pd_ptr->kind != NodeKind::ParamDecl
                || !pd_ptr->is_pack) {
                new_children.push_back(std::move(pd_ptr));
                continue;
            }
            Node& pd = *pd_ptr;
            if (pd.children.size() < 1) {
                new_children.push_back(std::move(pd_ptr));
                continue;
            }
            const Node& pack_type_raw = *pd.children[0];
            const Node* pack_type_ptr = &pack_type_raw;
            std::vector<const Node*> pack_wrappers;
            while (pack_type_ptr
                   && (pack_type_ptr->kind == NodeKind::ReferenceType
                       || pack_type_ptr->kind == NodeKind::QualifiedType
                       || pack_type_ptr->kind == NodeKind::PointerType)
                   && !pack_type_ptr->children.empty()) {
                pack_wrappers.push_back(pack_type_ptr);
                pack_type_ptr = pack_type_ptr->children[0].get();
            }
            // #2813 — a COMPOUND pattern (`const S<T>&...`, `P<T, U>&...`)
            // expands per element through the shared function-type arm
            // of substitute ([temp.variadic]/5), which binds every pack
            // the pattern names to its i-th element; the NameRef-core
            // path below replays only wrappers around a bare pack name.
            std::vector<NodePtr> compound_types;
            if (pack_type_ptr && pack_type_ptr->kind != NodeKind::NameRef) {
                Node signature;
                signature.kind = NodeKind::FunctionType;
                auto spl = std::make_unique<Node>();
                spl->kind = NodeKind::ParamList;
                auto spd = std::make_unique<Node>();
                spd->kind = NodeKind::ParamDecl;
                spd->is_pack = true;
                spd->children.push_back(deep_copy(pack_type_raw));
                spl->children.push_back(std::move(spd));
                signature.children.push_back(std::move(spl));
                SubstitutionResult expanded = substitute(
                    signature, effective_mapping, effective_pack_mapping, st.target_info());
                bool usable = expanded.ok && expanded.tree
                    && !expanded.tree->children.empty() && expanded.tree->children[0];
                if (usable) {
                    for (auto& epd : expanded.tree->children[0]->children) {
                        if (!epd || epd->kind != NodeKind::ParamDecl || epd->is_pack
                            || epd->children.empty() || !epd->children[0]
                            || epd->children[0]->kind == NodeKind::PackExpansion) {
                            usable = false;
                            break;
                        }
                        compound_types.push_back(std::move(epd->children[0]));
                    }
                }
                if (!usable) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
            } else if (!pack_type_ptr) {
                new_children.push_back(std::move(pd_ptr));
                continue;
            }
            const std::vector<const Node*>* elements = nullptr;
            if (compound_types.empty() && pack_type_ptr->kind == NodeKind::NameRef) {
                auto pit = effective_pack_mapping.find(pack_type_ptr->text);
                if (pit == effective_pack_mapping.end()) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
                elements = &pit->second;
            }
            const std::size_t element_count =
                elements ? elements->size() : compound_types.size();
            std::string_view func_pack_name;
            if (pd.children.size() >= 2
                && pd.children[1]->kind == NodeKind::NameRef) {
                func_pack_name = pd.children[1]->text;
            }
            std::vector<const Node*> fresh_refs;
            for (std::size_t e = 0; e < element_count; ++e) {
                auto npd = std::make_unique<Node>();
                npd->kind = NodeKind::ParamDecl;
                npd->start_loc = pd.start_loc;
                npd->end_loc = pd.end_loc;
                NodePtr elem_type = elements ? deep_copy(*(*elements)[e])
                                             : std::move(compound_types[e]);
                // Replay the complete declarator, including Ts*&...
                // and deeper pointer/cv layers, with the shared payload
                // copy contract (in particular the & versus && stamp).
                // A compound element is already the whole substituted
                // pattern.
                for (auto it = pack_wrappers.rbegin();
                     elements && it != pack_wrappers.rend(); ++it) {
                    auto wrap = std::make_unique<Node>();
                    copy_node_payload(*wrap, **it, CopyResolvedDecl::No);
                    wrap->children.push_back(std::move(elem_type));
                    elem_type = std::move(wrap);
                }
                npd->children.push_back(std::move(elem_type));
                if (!func_pack_name.empty()) {
                    std::string fresh_str;
                    fresh_str.reserve(func_pack_name.size() + 4);
                    fresh_str.append(func_pack_name.data(),
                                      func_pack_name.size());
                    fresh_str.push_back('_');
                    fresh_str += std::to_string(e);
                    auto fresh_name = std::make_unique<Node>();
                    fresh_name->kind = NodeKind::NameRef;
                    fresh_name->text = st.intern(fresh_str);
                    fresh_name->start_loc = pd.start_loc;
                    fresh_name->end_loc = pd.end_loc;
                    fresh_refs.push_back(fresh_name.get());
                    npd->children.push_back(std::move(fresh_name));
                }
                new_children.push_back(std::move(npd));
            }
            if (!func_pack_name.empty()) {
                auto& list = out_pack[func_pack_name];
                for (const Node* n : fresh_refs) list.push_back(n);
            }
        }
        pl.children = std::move(new_children);
    };
    // Top-level FuncDef/FuncDecl: params at children[2].
    if (local_body->kind == NodeKind::FuncDef
        || local_body->kind == NodeKind::FuncDecl) {
        expand_fn_pack_params(*local_body, 2, combined_pack);
    }
    // CB-189(c) — Top-level CtorDef/CtorDecl: params at children[1].
    // Pack expansion previously only fired for FuncDef/FuncDecl, so a
    // canonical `template<class F, class... Args> thread(F, Args...)`
    // ctor kept `args` as a single unexpanded `(ParamDecl pack)` and
    // the closure inside its body had only `f` as a captured field —
    // missing `args_0, args_1, …`. Routing CtorDef through the same
    // helper expands the pack params and seeds `combined_pack` so
    // `args...` references in the ctor body / closure body substitute
    // properly. Same params index (children[1]) as in
    // `find_param_in_root` above.
    if (local_body->kind == NodeKind::CtorDef
        || local_body->kind == NodeKind::CtorDecl) {
        expand_fn_pack_params(*local_body, 1, combined_pack);
    }
    // CB-183.d — Class instance: walk ClassBody methods and expand
    // each method's pack ParamDecls SEPARATELY (each method gets its
    // own per-method pack_mapping so different methods' `args` packs
    // don't collide). Substitute then runs once over the whole class
    // body using effective_pack_mapping; the per-method PackExpansion
    // references in bodies have been pre-substituted inline by
    // walking each method with its own combined map.
    // The members of a nested class (`struct N { void f(A... a); };`) and of a class within a function the same.
    // `heading_of_class`: the template parameters of the class, where it is a member template.
    std::function<void(Node&, const Node*)> expand_members;
    const std::function<void(Node&)> expand_local_classes = [&](Node& n) {
        for (auto& c : n.children) {
            if (c && c->kind == NodeKind::ClassDecl) expand_members(*c, nullptr);
            else if (c) expand_local_classes(*c);
        }
    };
    expand_members = [&](Node& cls, const Node* heading_of_class) {
        Node* class_body = nullptr;
        for (auto& c : cls.children) {
            if (c && c->kind == NodeKind::ClassBody) {
                class_body = c.get();
                break;
            }
        }
        if (class_body) {
            for (auto& member : class_body->children) {
                if (!member) continue;
                if (member->kind == NodeKind::ClassDecl) {
                    expand_members(*member, heading_of_class);
                    continue;
                }
                // Find the inner fn-like node (peeling
                // DeclModifierList without losing the wrapper).
                Node* fn_node = member.get();
                if (fn_node->kind == NodeKind::DeclModifierList) {
                    for (auto& mc : fn_node->children) {
                        if (!mc) continue;
                        NodeKind kk = mc->kind;
                        if (kk == NodeKind::FuncDef
                            || kk == NodeKind::FuncDecl
                            || kk == NodeKind::CtorDef
                            || kk == NodeKind::CtorDecl) {
                            fn_node = mc.get();
                            break;
                        }
                    }
                }
                // Of a member template too: `template <class X> int call(X, A... a)`
                // of `S<int, char>` has a parameter for each argument of its class.
                NodePtr member_template;
                if (fn_node->kind == NodeKind::TemplateDecl) {
                    const Node& heading = *fn_node;
                    fn_node = const_cast<Node*>(template_wrapped_decl(heading));
                    if (!fn_node) continue;
                    // The functions of a member class template: `call(A... a)` of
                    // `template <class F> struct Impl` in `S<int, char>`.
                    if (fn_node->kind == NodeKind::ClassDecl) {
                        expand_members(*fn_node, heading.children[0].get());
                        continue;
                    }
                    member_template = deep_copy(*member);
                } else if (heading_of_class) {
                    member_template = deep_copy(*member);
                }
                const NodeKind k = fn_node->kind;
                std::size_t params_idx = SIZE_MAX;
                if (k == NodeKind::FuncDef
                    || k == NodeKind::FuncDecl) {
                    params_idx = 2;
                } else if (k == NodeKind::CtorDef
                           || k == NodeKind::CtorDecl) {
                    params_idx = 1;
                }
                if (params_idx == SIZE_MAX) continue;
                expand_local_classes(*fn_node);
                // Per-method local pack mapping starts from the
                // outer class's mapping. Mutates `fn_node` in place
                // (expanding its pack ParamDecls) and records the
                // function-pack binding so the body's `args...`
                // expansions can find their fresh names.
                SubstitutionPackMap per_method = effective_pack_mapping;
                expand_fn_pack_params(*fn_node, params_idx, per_method);
                // If per-method gained a new function-pack binding
                // (vs the outer pack mapping), pre-substitute the
                // OUTER member node (DeclModifierList if any) with
                // the per-method mapping so `args...` body refs
                // rewrite to the fresh per-method names AND the
                // wrapping modifiers (`virtual`, `constexpr`) stay
                // attached.
                if (member_template
                    && expands_with_own_pack(*member, heading_of_class, per_method, effective_pack_mapping)) {
                    member = std::move(member_template);   // it waits for that pack
                    continue;
                }
                if (per_method.size() > effective_pack_mapping.size()) {
                    SubstitutionResult pre =
                        substitute(*member, effective_mapping,
                                    per_method, st.target_info());
                    if (pre.ok && pre.tree) {
                        member = std::move(pre.tree);
                    }
                }
            }
        }
    };
    if (local_body->kind == NodeKind::ClassDecl) expand_members(*local_body, nullptr);
    else if (!effective_pack_mapping.empty()) expand_local_classes(*local_body);

    // Injected-class-name expansion: when materialising a class
    // template, bare NameRef references to the class itself inside
    // the body (`Box`, with no `<…>`) refer to the current
    // specialisation per [class.pre]/2. Substitute rewrites those
    // into the synth TemplateId so the post-substitution AST
    // carries `Box<P>` everywhere the source spelled bare `Box`.
    // Without this, the IR lowerer hits the primary class
    // template's Declaration (kind=Type but no concrete IR Class)
    // and lowers reference / value types of the bare name as
    // null-pointee.
    InjectedClassNameMap injected;
    // A requires-clause may stand between the parameters and the class.
    if (template_decl.children.size() >= 2
        && template_decl.children.back()
        && template_decl.children.back()->kind == NodeKind::ClassDecl) {
        if (Declaration* primary =
                st.primary_for_template_decl(&template_decl)) {
            if (primary->kind == DeclKind::Type && synth) {
                injected.synth_template_id = synth.get();
                injected.name = primary->name;
                injected.decls[primary] = synth.get();
                // CB-75's `injected.primary_class_scope` used to be
                // computed here — `scope_for(primary->ast_node)` drilled
                // through the interposed TemplateParams wrapper so
                // substitute could compare an inner Decl's owning scope
                // against the primary's class BODY. C-2 replaced that
                // one-scope comparison with `scope_inside_template`
                // (scope.h), which needs no anchor: the TemplateParams
                // wrapper this code drilled PAST is exactly what the
                // predicate looks for.
                // The class scope also holds Function-kind Declarations
                // for the ctors, all registered under the class's bare
                // name. Inside the body, lookup of `Box` from a method
                // / param type walks class scope first and binds the
                // NameRef's `resolved_decl` to a ctor Decl rather than
                // the class type one (the latter lives in the outer
                // scope). Map those Function entries to the same synth
                // TemplateId so the type-context use sites get the
                // same rewrite. Ctor name slots in CtorDef / CtorDecl
                // never carry `resolved_decl` (the resolver leaves
                // them unbound), so this map can't accidentally
                // rewrite the ctor's own name.
                // `primary->introduced_scope` is the TemplateParams
                // scope (interposed between the outer scope and the
                // class body); the ctor Decls live in the class scope
                // nested under it. Look the class scope up directly
                // by its AST node — `register_struct_decl` binds it
                // via `bind_node_scope(&sd, class_scope)`.
                //
                // w19 — a PARTIAL specialisation's body (`body_source`
                // = `spec_match.spec->ast_node`) has its OWN class
                // scope, not the primary's: its injected-class-name is that scope's
                // `owning_decl` (the lookup's `inject_candidate` puts
                // exactly that Declaration into the set, and since
                // #1727 strips the own ctors it is the ONLY candidate,
                // so the NameRef pins to it), and its ctors are filed
                // there. Map both, exactly as the primary's — else a
                // member's `expected` return type stays the
                // specialisation's template Declaration and the call's
                // result is untyped.
                auto map_class_scope = [&](const Scope* class_scope) {
                    if (!class_scope) return;
                    if (const Declaration* own = class_scope->owning_decl;
                        own && own->kind == DeclKind::Type
                        && own->name == primary->name) {
                        injected.decls[own] = synth.get();
                    }
                    if (const auto* hit =
                            class_scope->find_direct(primary->name)) {
                        for (Declaration* d : *hit) {
                            if (d && d->kind == DeclKind::Function) {
                                injected.decls[d] = synth.get();
                            }
                        }
                    }
                };
                const Scope* primary_scope = st.scope_for(primary->ast_node);
                map_class_scope(primary_scope);
                if (spec_match.spec && spec_match.spec->ast_node) {
                    const Scope* spec_scope =
                        st.scope_for(spec_match.spec->ast_node);
                    if (spec_scope && spec_scope != primary_scope) {
                        map_class_scope(spec_scope);
                    }
                }
            }
        }
    }
    // CB-212 Phase 4: alias-template-reduce the mapping VALUES
    // before substituting the body. Without this, when the
    // call chain reaches this materialiser via a substituted
    // outer body (`operator|<vector<int>&>(...)` whose body
    // calls `ref_view<remove_cvref_t<R>>(...)` with
    // R = vector<int>&), the input mapping carries
    // `[R → remove_cvref_t<vector<int>&>]` — an alias-TID.
    // Substituting the ref_view body with that mapping types
    // `r_` as `remove_cvref_t<vector<int>&>&`, the body's
    // `ranges::size(*r_)` then fails to instantiate
    // `__size_fn::operator()<vector<int>&>` (the picker can't
    // match a templated operator() against an alias-TID arg),
    // and the runtime falls into the CPO primary's recursive
    // stub. Phase 3's hook only canonicalised the registry KEY;
    // body substitution needs the reduced VALUES too. Storage
    // for the reduced trees lives in `mapping_reduced_storage`
    // for the rest of this scope.
    SubstitutionMap reduced_mapping;
    std::vector<NodePtr> mapping_reduced_storage;
    // `Block<decltype(p), D>`: `p` is a local of whoever wrote the argument.
    const auto with_named_decltypes = [&](const Node* v) -> const Node* {
        if (v && has_block_alias_of_template(*v)) {
            NodePtr written = deep_copy(*v);
            write_block_aliases_out(written);
            mapping_reduced_storage.push_back(std::move(written));
            v = mapping_reduced_storage.back().get();
        }
        if (!v || v->kind == NodeKind::DecltypeExpr || !subtree_has_decltype(*v)) return v;
        NodePtr named = deep_copy(*v);
        if (!name_nested_decltypes(*named, st)) return v;
        mapping_reduced_storage.push_back(std::move(named));
        return mapping_reduced_storage.back().get();
    };
    for (const auto& kv : effective_mapping) {
        const Node* v = with_named_decltypes(kv.second);
        if (NodePtr collapsed = v ? collapsed_reference_argument(*v, st) : nullptr) {
            mapping_reduced_storage.push_back(std::move(collapsed));
            reduced_mapping[kv.first] = mapping_reduced_storage.back().get();
            continue;
        }
        if (v && v->kind == NodeKind::TemplateId) {
            if (NodePtr reduced = try_reduce_alias_template_id(*v, st)) {
                // aliasdecl — an alias template whose type-id IS a
                // `decltype` (`it_t<V> = decltype(beg(dv<V&>()))`)
                // reduces to that DecltypeExpr. The KEY does not stop
                // there (`spell_arg_via_hook` re-runs the hook, whose
                // `try_reduce_decltype_arg` leg infers the type), so
                // neither may the body: the #1481 arm below, for the
                // same node reached one hop later. Unanswered, the
                // DecltypeExpr is kept as before.
                if (reduced->kind == NodeKind::DecltypeExpr) {
                    if (NodePtr denoted = try_reduce_decltype_arg(*reduced, st)) {
                        reduced = std::move(denoted);
                    }
                }
                mapping_reduced_storage.push_back(std::move(reduced));
                reduced_mapping[kv.first] =
                    mapping_reduced_storage.back().get();
                continue;
            }
        }
        // Same treatment for a class-scope alias NameRef whose chain
        // ends in `Cls<args>::member` (`map<int,int>::iterator`).
        // C-5a: the registry KEY no longer needs this — the ONE engine
        // peels it — but the BODY does. Retiring this site alone left
        // `reverse_iterator`'s `(Field current ?)` untyped and minted
        // `allocation_result<char*, size_type>`: the instance's fields
        // stay typed through the alias NameRef and member access
        // through them has no class to look the member up in. A
        // speller cannot type a field.
        if (v && v->kind == NodeKind::NameRef) {
            if (NodePtr reduced = try_reduce_alias_nameref(*v, st)) {
                mapping_reduced_storage.push_back(std::move(reduced));
                reduced_mapping[kv.first] =
                    mapping_reduced_storage.back().get();
                continue;
            }
        }
        // #1861 — a QUALIFIED alias-member argument
        // (`Val<O::al::value_type>`) reaches the body as the type the
        // KEY already spelled it as (`Val<int>`), reduced ONCE here by
        // the same reducer the key path uses (`try_reduce_qname_member`,
        // whose #1496 r2 walk starts at the FIRST component's pin — the
        // name as the resolver bound it where it was WRITTEN, for every
        // owner kind: namespace, class, local class, member class).
        // Without this the body kept the written spelling and the
        // lowerer's alias chase re-looked `O` up BY NAME from the
        // instance's scope chain (the template's), where a global
        // twin `::O` shadows a local / member / nested-namespace `O`,
        // and typed `Val<int>`'s field through the twin. A dependent
        // spelling is left alone (the primary's own body), and a
        // partial reduction is not taken.
        if (v && v->kind == NodeKind::QualifiedName && args_are_concrete(*v)) {
            if (NodePtr reduced = try_reduce_qname_member(*v, st)) {
                if (tree_is_fully_reduced(*reduced)) {
                    mapping_reduced_storage.push_back(std::move(reduced));
                    reduced_mapping[kv.first] =
                        mapping_reduced_storage.back().get();
                    continue;
                }
            }
        }
        // #1481 - a `decltype(expr)` argument must reach the BODY as
        // the type it DENOTES, not as the DecltypeExpr node. The
        // registry KEY already reduces it (`alias_reduce_hook` ->
        // `try_reduce_decltype_arg`), so without this the two
        // disagree: `forward<decltype(x)>(x)` inside a generic
        // lambda's instance was filed as `forward<int&>` while its
        // body substituted `T&&` to `ReferenceType(DecltypeExpr)` -
        // a shape [dcl.ref]/6's collapser (substitute.cpp) cannot see
        // through, because the collapse test asks whether the
        // SUBSTITUTED child is a `ReferenceType`. The uncollapsed
        // `decltype(x) &&` then read as an RVALUE reference and an
        // LVALUE argument picked `f(int&&)` - a silent wrong value.
        // Same authority as the key (#1203 `infer_decltype_type`), so
        // key and body agree by construction.
        if (v && v->kind == NodeKind::DecltypeExpr) {
            if (NodePtr reduced = try_reduce_decltype_arg(*v, st)) {
                mapping_reduced_storage.push_back(std::move(reduced));
                reduced_mapping[kv.first] =
                    mapping_reduced_storage.back().get();
                continue;
            }
        }
        reduced_mapping[kv.first] = v;
    }
    effective_mapping = std::move(reduced_mapping);
    for (auto& pack : combined_pack) {
        for (const Node*& v : pack.second) {
            v = with_named_decltypes(v);
            NodePtr collapsed = v ? collapsed_reference_argument(*v, st) : nullptr;
            if (!collapsed) continue;
            mapping_reduced_storage.push_back(std::move(collapsed));
            v = mapping_reduced_storage.back().get();
        }
    }
    // w11-r2 — [temp.arg.nontype]/2: the value a non-type parameter
    // stands for in the BODY is a converted constant expression of the
    // PARAMETER's type. An integer-literal argument is filed as written
    // (`S<2147483647>` for `template<long N>`) and a literal is typed
    // by its suffix and value, so the body's `N + 1` read an `int` and
    // wrapped — in the folder and in the IR alike. The body gets a copy
    // stamped with the parameter's type; the KEY is untouched (the
    // speller reads a literal's value only, and the key was spelled
    // above). Parameter lists: the matched partial specialisation's (or
    // the primary's) and, for a member template, the enclosing class
    // template's; a parameter typed by an earlier type parameter
    // (`template<class T, T v>`) reads that parameter's argument.
    {
        std::vector<const Node*> param_lists;
        auto add_list = [&](const Node* td) {
            if (td && td->kind == NodeKind::TemplateDecl
                && !td->children.empty() && td->children[0]
                && td->children[0]->kind == NodeKind::TemplateParamList) {
                param_lists.push_back(td->children[0].get());
            }
        };
        if (spec_match.spec) add_list(spec_match.spec->template_decl_node);
        else add_list(&template_decl);
        if (outer_class_inst && outer_class_inst->specialization_of) {
            add_list(outer_class_inst->specialization_of->template_decl_node);
        }
        stamp_nttp_arguments(param_lists, effective_mapping,
                             mapping_reduced_storage, st.target_info(), &combined_pack);
    }

    SubstitutionResult sub_result =
        substitute(*local_body, effective_mapping, combined_pack,
                    injected, st.target_info());
    // Canonicalise the substituted body's template arguments: a
    // `typename Trait<A>::type` argument is now
    // `typename Trait<int>::type`, which must reduce to `int` before
    // the next `instantiate_all` round keys a nested instance off it.
    const long no_verdict = semantics::variable_picks_without_a_verdict();
    const long no_type = semantics::arguments_without_a_type();
    if (sub_result.tree) {
        reduce_typename_member_aliases_in_template_args(*sub_result.tree, st);
        // …and the sibling-alias arguments this body still spells in
        // the primary's own vocabulary (`Rev<iterator>`), which would
        // otherwise be filed as a decoy instance. #517 item 3.
        reduce_sibling_alias_template_args(*sub_result.tree, *local_body);
        // …and its non-type arguments folded to their values, #2033.
        const ClassInstancesForLayout sizes(registry, diagnostics);
        semantics::convert_objects_to_constants(*sub_result.tree, st);
        if (registry.root_ast()) {
            fold_nttp_args_in_instance_body(*sub_result.tree, st,
                                            registry.root_ast());
            // …and each variable-template specialisation it names that
            // is an object (`counter<T>` → `counter<int>`), a name of
            // that one variable — #2791.
            semantics::materialize_var_template_objects_in(
                *sub_result.tree, st, registry.root_ast());
        }
        // …and each `T a[] = {x, y}` / `int a[] = {xs...}` the pattern
        // could not bound is an array of the instance's own element
        // count ([dcl.array]/3, #2599).
        complete_array_bounds_in_instance(st, *sub_result.tree);
    }
    Instance* inst = registry.add(std::move(canonical),
                                   std::move(sub_result.tree),
                                   depth, &template_decl);
    inst->awaits_variable_pick = semantics::variable_picks_without_a_verdict() != no_verdict
        || semantics::arguments_without_a_type() != no_type;
    // Stash the synth TemplateArgList so a downstream member-
    // template instantiation under this class instance can read
    // the outer args without re-deducing them — see the
    // outer-class-inst augment branch above.
    if (synth && synth->children.size() >= 2 && synth->children[1]) {
        inst->synth_args_tree = std::move(synth->children[1]);
    }
    if (spec_match.spec && spec_match.spec->template_decl_node) {
        const Node& head = *spec_match.spec->template_decl_node;
        inst->explicit_specialization = !head.children.empty()
            && head.children[0]
            && head.children[0]->kind == NodeKind::TemplateParamList
            && head.children[0]->children.empty();
    }

    // SFINAE-shape failure. Per [temp.deduct]/8, "deduction failure"
    // makes a candidate non-viable — this is *normal* template overload
    // resolution flow, not a diagnostic. Keep the instance entry so
    // `--dump-instantiations` can show the ill-formed tree under
    // `== Pruned: name ==`, but emit no stderr note: the SFINAE prune
    // is silent, like the standard requires.
    if (!sub_result.ok) {
        inst->pruned = true;
        (void)diagnostics;
        return inst;
    }

    // Expression SFINAE in a trailing return type, the same prune one
    // level up: `-> decltype(T().mem(), int())` is part of the
    // signature, so a `T` without `mem` makes this specialisation
    // non-viable rather than ill-formed. `substitute` alone can't see
    // it — the shape stays structurally well-formed, only the member
    // lookup fails — so the instance was materialised, registered
    // under the bare function name, and then WON overload resolution
    // as a concrete (non-template) candidate against the `(...)`
    // fallback. Pruning here is what removes it from the candidate
    // set; `rank_template_candidate` performs the matching check for
    // the primary so the arm can't come back on a later round. #681.
    if (inst->tree
        && (inst->tree->kind == NodeKind::FuncDef
             || inst->tree->kind == NodeKind::FuncDecl)
        && !inst->tree->children.empty()
        && inst->tree->children[0]
        && inst->tree->children[0]->kind == NodeKind::DecltypeExpr
        && inst->tree->children[0]->children.size() == 1
        && inst->tree->children[0]->children[0]) {
        const Scope* probe_scope = &st.root();
        if (Declaration* fd = st.primary_for_template_decl(&template_decl)) {
            if (fd->owning_scope) probe_scope = fd->owning_scope;
        }
        // The instance's ParamList already carries substituted
        // (concrete) types, so it can bind the decltype's references
        // to the function's own parameters directly.
        const Node* subbed_params = nullptr;
        if (inst->tree->children.size() >= 3 && inst->tree->children[2]
            && inst->tree->children[2]->kind == NodeKind::ParamList) {
            subbed_params = inst->tree->children[2].get();
        }
        if (!expression_well_formed(*inst->tree->children[0]->children[0],
                                     st, probe_scope, subbed_params)) {
            inst->pruned = true;
            return inst;
        }
    }

    // The outer scope is the same scope the original TemplateDecl
    // lived in — for this slice templates live at file scope (Root).
    // When templates appear inside a namespace, the instance should
    // land in the same namespace; deferred.
    //
    // Mirror the primary's owning scope so name resolution at instance
    // bodies (and qualified-name lookups from other instances looking
    // for *this* one) finds the new Declaration in the same namespace
    // / class the source template was declared in.
    //   - Member templates (primary in a Class scope) → instance
    //     parks under the enclosing class so member references in
    //     the body (`v` in `template<T> int mul(T x) { return v*x; }`)
    //     bind without a qualifier.
    //   - Namespace-scoped templates (`std::allocator_traits`,
    //     `std::vector`, …) → instance lands in *that* namespace, so
    //     a `using` directive (`std::`) or sibling lookups inside
    //     the namespace find the instance under its canonical name.
    //     Before this, all instances landed at root, and a
    //     QualifiedName resolver looking for `allocator_traits
    //     <allocator<int>>` from inside `vector<int>`'s body
    //     couldn't walk the std namespace chain to discover it.
    //   - Anything else (defensive) → root.
    Scope* outer = &st.root();
    if (outer_class_inst && outer_class_inst->introduced_scope) {
        // Member-template-of-class-template: park the new method
        // instance in the SUBSTITUTED class's scope so that
        // downstream `collect_functions` (in the IR phase) walks
        // it as a method of the right class instance, threading
        // `owning_class` + `this` correctly. Skipping this in
        // favour of the primary's class scope would create a
        // dangling instance with no IR class binding.
        outer = outer_class_inst->introduced_scope;
    } else if (Declaration* func_decl =
                st.primary_for_template_decl(&template_decl)) {
        if (func_decl->owning_scope
            && (func_decl->owning_scope->kind == ScopeKind::Class
                || func_decl->owning_scope->kind == ScopeKind::Namespace)) {
            outer = func_decl->owning_scope;
        }
    }

    // Rewrite the wrapped declaration's name slot to a plain NameRef
    // carrying the canonical mangled name. This serves two purposes:
    //   - The scope builder registers the Declaration under the
    //     right (mangled) name.
    //   - For specs whose source body had a TemplateId name slot
    //     (`f<int>` / `Box<int>`), collapsing it to a NameRef stops
    //     `scan_for_requests` from treating the instance's own head
    //     as a re-instantiation request and recursing forever.
    // When this is a member-template-of-class-template instance
    // routed via `outer_class_inst`, register the new method under
    // its BARE function-template name (`eb<int, int>`) inside the
    // substituted class's scope — the way a regular non-template
    // method of `V<int>` registers under its bare name. The
    // registry's `inst->name` keeps the prefix for cache uniqueness.
    // Intern the bare canonical so its storage outlives this
    // function (the AST NameRef and Declaration both hold string_view
    // into the interned text).
    const std::string_view name_for_decl = outer_class_inst
        ? st.intern(bare_canonical)
        : std::string_view(inst->name);
    auto rewrite_name = [&](std::size_t idx) {
        if (inst->tree->children.size() <= idx) return;
        Node& slot = *inst->tree->children[idx];
        if (slot.kind == NodeKind::NameRef) {
            slot.text = name_for_decl;
        } else if (slot.kind == NodeKind::TemplateId
                    || slot.kind == NodeKind::OperatorName
                    || (slot.kind == NodeKind::QualifiedName
                        && inst->tree->kind == NodeKind::ClassDecl)) {
            // Replace the original name (TemplateId for class
            // partial-spec heads, OperatorName for generic-lambda
            // `operator()`, QualifiedName for a class template defined
            // through a qualified name — #1229) with a fresh NameRef
            // carrying the canonical instance name.
            auto fresh_name = std::make_unique<Node>();
            fresh_name->kind = NodeKind::NameRef;
            fresh_name->text = name_for_decl;
            fresh_name->start_loc = slot.start_loc;
            fresh_name->end_loc = slot.end_loc;
            inst->tree->children[idx] = std::move(fresh_name);
        }
    };
    const NodeKind wk = inst->tree->kind;
    if (wk == NodeKind::FuncDef || wk == NodeKind::FuncDecl) {
        rewrite_name(1);
    } else if (wk == NodeKind::ClassDecl) {
        rewrite_name(0);
    } else if (wk == NodeKind::CtorDef || wk == NodeKind::CtorDecl) {
        // Ctor template: name slot at children[0] is the class
        // name. Leave it intact — `register_ctor_or_dtor` adds the
        // Decl under the class's bare name, and we recover the
        // matching Decl by ast_node identity below. CB-72.
        // An explicit specialisation has the arguments, `S<char>(char)`.
        NodePtr& slot = inst->tree->children[0];
        if (slot && slot->kind == NodeKind::TemplateId && !slot->children.empty()) {
            NodePtr bare = std::move(slot->children[0]);
            slot = std::move(bare);
        }
    }

    // #556: an explicit specialization of one member replaces that
    // member's substituted body before anything downstream sees it.
    inst->explicit_member_specializations.clear();
    if (!g_member_specs.empty() && synth && synth->children.size() >= 2 && inst->synth_args_tree)
        synth->children[1] = deep_copy(*inst->synth_args_tree);       // `injected` names it
    apply_member_specializations(st, template_decl, outer_class_inst != nullptr,
                                 inst->name, bare_canonical, injected, inst->tree,
                                 inst->explicit_member_specializations);

    register_declaration(st, *inst->tree, outer);
    if (Scope* const body = st.scope_for(inst->tree.get())) {
        const Declaration* const primary = st.primary_for_template_decl(&template_decl);
        body->is_shared_instance = !of_one_unit(primary);
        // A friend defined in a class belongs to the namespace, and its names are looked up from the class
        // ([class.friend]/7), as those of a friend that is no template (scope_builder.cpp).
        const Scope* const head = primary && primary->declared_as_friend ? st.scope_for(&template_decl) : nullptr;
        if (wk == NodeKind::FuncDef && head && head->parent && head->parent->kind == ScopeKind::Class && body->parent) {
            std::vector<Scope*>& siblings = body->parent->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), body), siblings.end());
            body->parent = head->parent;
            head->parent->children.push_back(body);
        }
    }

    // Recover the freshly-added Declaration so the Instance has a
    // back-pointer. find_direct returns the per-name overload set;
    // the last entry is the one we just added. Look up under the
    // registered name (bare for outer-class-inst, full canonical
    // otherwise).
    // For ctor templates, the substituted CtorDef registers under
    // the class's bare name (e.g. "refwrap"), not under the
    // canonical instance name. Locate by ast_node match within the
    // class scope's bucket for the class name. CB-72.
    if (!inst->decl
        && (wk == NodeKind::CtorDef || wk == NodeKind::CtorDecl)
        && !inst->tree->children.empty()
        && inst->tree->children[0]
        && inst->tree->children[0]->kind == NodeKind::NameRef) {
        const std::string_view ctor_name = inst->tree->children[0]->text;
        if (const auto* hit = outer->find_direct(ctor_name)) {
            for (Declaration* d : *hit) {
                if (d && d->ast_node == inst->tree.get()) {
                    inst->decl = d;
                    d->is_specialization = true;
                    d->specialization_of =
                        st.primary_for_template_decl(&template_decl);
                    break;
                }
            }
        }
    }
    if (const auto* hit = outer->find_direct(name_for_decl);
            hit && !hit->empty()) {
        inst->decl = hit->back();
        // Mark the instance Decl as a specialization so the slice-7
        // overload picker can prefer user-written concrete decls
        // over auto-generated ones on a tie.
        inst->decl->is_specialization = true;
        // Back-pointer to the primary template Declaration. C++26
        // reflection's `template_of(^^Spec)` reads this to recover
        // the primary — without it, the Tier 12 fold returns the
        // spec itself and `template_of(substitute(^^Tmpl,…)) ==
        // ^^Tmpl` fails at runtime. Resolved through the same
        // `template_ast_to_primary_` map the spec-matcher above uses.
        Declaration* primary_dd =
            st.primary_for_template_decl(&template_decl);
        inst->decl->specialization_of = primary_dd;
        // CB-211: register the instance in a side table keyed by
        // primary. Used by ADL to walk hidden-friend declarations
        // whose param types depend on the class template's params
        // (the CRTP-injected `operator|` pattern). The partial-
        // spec picker keeps consulting only `specializations_of`,
        // which doesn't include implicit instances.
        if (primary_dd) {
            st.register_instance(primary_dd, inst->decl);
        }
    }

    // w85 — [dcl.fct.spec]/4, [temp.spec.general]: a specialisation
    // of an `explicit` member function template (a constructor or a
    // conversion function) is itself explicit. `inst->tree` is the
    // WRAPPED declaration (`template_wrapped_decl` peels the
    // `DeclModifierList`), so `register_declaration` above never saw the
    // `explicit` keyword and the specialisation's Declaration came out
    // converting: once `std::string_view c = "ab";` had materialised
    // `basic_string_view(R&&) [R = const char(&)[3]]`, every later
    // [over.match.copy] reader (`converting_ctor_accepts`) found TWO
    // equally good one-argument constructors for a `const char*` and
    // answered "ambiguous" — `k ? sv : "?"` lost its [expr.cond]/4.3
    // composite type and `os << (k ? sv : "?")` became a built-in shift.
    // Plain explicit inherits the primary's verdict. A dependent
    // explicit(condition), however, must be evaluated after substituting
    // this specialization's arguments (#2021), by the same evaluator.
    if (inst->decl && inst->decl->specialization_of) {
        inst->decl->is_explicit = template_specialization_is_explicit(template_decl,
            inst->decl->specialization_of->is_explicit, effective_mapping,
            combined_pack, st, inst->decl->owning_scope);
    }

    // [dcl.constexpr]/1, [temp.spec.general] — likewise a specialisation
    // of a `constexpr` / `consteval` function template is itself
    // constexpr / consteval. Same peel as above: the keyword sits on the
    // pattern's `DeclModifierList`, which `inst->tree` no longer carries
    // (constructor templates included: `template<class U> constexpr
    // duration(const duration<U, P>&)`),
    // so read it off the TemplateDecl (and off the primary's Declaration
    // when the scope builder hoisted it there). The lowerer stamps
    // `Function::is_constexpr` from this (`collect_one_function`).
    if (inst->decl && inst->tree
        && (inst->tree->kind == NodeKind::FuncDef
            || inst->tree->kind == NodeKind::FuncDecl
            || inst->tree->kind == NodeKind::CtorDef
            || inst->tree->kind == NodeKind::CtorDecl)) {
        bool cx = inst->decl->specialization_of
                  && inst->decl->specialization_of->is_constexpr;
        bool ce = inst->decl->specialization_of
                  && inst->decl->specialization_of->is_consteval;
        for (const auto& tc : template_decl.children) {
            for (const Node* m = tc.get();
                 m && m->kind == NodeKind::DeclModifierList;
                 m = m->children.empty() ? nullptr
                                         : m->children.back().get()) {
                for (const auto& kw : m->children) {
                    if (!kw || kw->kind != NodeKind::TokenKw) continue;
                    if (kw->keyword_id == KeywordId::Constexpr) cx = true;
                    if (kw->keyword_id == KeywordId::Consteval) ce = true;
                }
            }
        }
        if (cx) inst->decl->is_constexpr = true;
        if (ce) inst->decl->is_consteval = true;
    }

    // #1940 — [temp.dep]/3: record, per instance BaseSpec, that the
    // pattern's base-specifier was DEPENDENT (see
    // `record_dependent_base_specs`). The pattern is the body actually
    // substituted (`local_body`: the matched partial specialisation's
    // or the primary's, BEFORE substitution expanded its base packs),
    // never `template_decl` itself — a partial specialisation's bases
    // are not the primary's.
    if (wk == NodeKind::ClassDecl && local_body
        && local_body->kind == NodeKind::ClassDecl && inst->tree
        && inst->tree->kind == NodeKind::ClassDecl) {
        record_dependent_base_specs(*local_body, *inst->tree, st);
    }

    // Expose the instance under the bare template name too so an
    // `f(x)` call (which looks up `f`, not `f<int>`) finds the
    // deduced specialization in its candidate set. The alias Decl
    // shares the instance's `ast_node` so dedup-by-ast_node logic
    // in the picker still works.
    const Node& wrapped_orig = *template_decl.children[1];
    std::string_view bare_name;
    if (wrapped_orig.kind == NodeKind::FuncDef
        || wrapped_orig.kind == NodeKind::FuncDecl) {
        if (wrapped_orig.children.size() >= 2
            && wrapped_orig.children[1]->kind == NodeKind::NameRef) {
            bare_name = wrapped_orig.children[1]->text;
        }
    } else if (wrapped_orig.kind == NodeKind::ClassDecl) {
        if (!wrapped_orig.children.empty()
            && wrapped_orig.children[0]->kind == NodeKind::NameRef) {
            bare_name = wrapped_orig.children[0]->text;
        }
    }
    const auto own_the_arguments = [&] {
        if (inst->spec_args_owned) return;
        NodePtr args_owner = synth_template_id(template_decl, mapping,
                                                st, pack_mapping);
        if (args_owner
            && args_owner->kind == NodeKind::TemplateId
            && args_owner->children.size() >= 2
            && args_owner->children[1]
            && args_owner->children[1]->kind
                  == NodeKind::TemplateArgList) {
            inst->spec_args_owned =
                std::move(args_owner->children[1]);
        }
    };
    if (!bare_name.empty() && bare_name != std::string_view(inst->name)) {
        DeclKind dk = DeclKind::Variable;
        if (wrapped_orig.kind == NodeKind::FuncDef
            || wrapped_orig.kind == NodeKind::FuncDecl) {
            dk = DeclKind::Function;
        } else if (wrapped_orig.kind == NodeKind::ClassDecl) {
            dk = DeclKind::Type;
        }
        Declaration* alias = st.make_declaration(bare_name, dk,
                                                 outer, inst->tree.get());
        alias->is_specialization = true;
        // Same back-pointer to the primary template that the
        // canonical-name spec carries. Reflection's `template_of`
        // walks `specialization_of` to recover the primary, so the
        // alias (returned by `instantiate_on_demand` for class
        // templates) must thread it too.
        alias->specialization_of =
            st.primary_for_template_decl(&template_decl);
        // CB-200 — pin a synthesised TemplateArgList onto both
        // the mangled spec (when caller resolved it via the
        // `outer->find_direct(name_for_decl)` lookup above) and
        // the bare-name alias. The picker's `spec_args_match`
        // filter compares this against the call site's `<…>` to
        // accept/drop the spec — without it, the alias (whose
        // bare-name lookup is what unqualified `any_cast<int>(b)`
        // surfaces) sails through the filter regardless of args
        // and the wrong-T instance gets picked. Built fresh via
        // `synth_template_id`: the local `synth` (if any) has its
        // children moved into the new instance tree by now.
        own_the_arguments();
        if (inst->spec_args_owned) {
            alias->specialization_args = inst->spec_args_owned.get();
            if (inst->decl
                && !inst->decl->specialization_args) {
                inst->decl->specialization_args =
                    inst->spec_args_owned.get();
            }
        }
        alias->location = inst->tree->start_loc;
        inst->bare_name_alias = alias;
    }
    // Of `template <typename T> requires (C) struct S` the second child is
    // the constraint. `S<int>` is found by its arguments too where there is
    // no scope to look its name up in (`find_instance_structural`).
    if (wrapped_orig.kind == NodeKind::RequiresClause && inst->decl
        && !inst->decl->specialization_args
        && inst->tree->kind == NodeKind::ClassDecl) {
        own_the_arguments();
        inst->decl->specialization_args = inst->spec_args_owned.get();
    }

    // Resolve any Ambiguous and re-mark dependent inside the instance.
    // Usually a no-op (substituted args are concrete) but matters when
    // the args themselves contained dependent shapes the outer
    // template's resolver hadn't seen.
    resolve_ambiguous(st, *inst->tree);
    // #2729 — a `decltype` the PATTERN stamped dependent arrives here
    // still stamped, its operand still pinned to the pattern's
    // declaration, so the substituted-body reductions above
    // (`reduce_typename_member_aliases_in_template_args`,
    // `fold_nttp_args_in_instance_body`) refused every argument that
    // holds one (`args_are_concrete`). The re-mark below re-pins the
    // operand to this instance's own declaration and re-decides the
    // stamp; the same two reductions then get their turn on exactly
    // those arguments — `Rc<decltype(y)>::type` reduced through the
    // instance's `const int y`, `BTag<__is_same(decltype(u), int)>`
    // folded to `BTag<true>` before the next round keys it.
    // In the closure made for one instance of a template the parameter `a` of
    // the operator() is bound to nothing before the re-mark, and `decltype(a)`
    // has no stamp.
    std::function<bool(const Node&)> names_unbound =
        [&](const Node& n) -> bool {
        if (n.kind == NodeKind::NameRef && !n.resolved_decl) return true;
        for (const auto& c : n.children) {
            if (c && names_unbound(*c)) return true;
        }
        return false;
    };
    std::function<bool(const Node&)> has_dependent_decltype =
        [&](const Node& n) -> bool {
        if (n.kind == NodeKind::DecltypeExpr
            && (n.is_dependent || names_unbound(n))) return true;
        for (const auto& c : n.children) {
            if (c && has_dependent_decltype(*c)) return true;
        }
        return false;
    };
    const bool redo_arg_reductions = has_dependent_decltype(*inst->tree);
    const long still_no_verdict = semantics::variable_picks_without_a_verdict();
    const long still_no_type = semantics::arguments_without_a_type();
    const std::size_t member_reads = st.member_variable_template_reads;
    std::optional<semantics::ClosuresAreOfThePattern> closures(std::in_place);
    mark_dependent_names(st, *inst->tree);
    const ClassInstancesForLayout sizes(registry, diagnostics);
    if (redo_arg_reductions) {
        reduce_typename_member_aliases_in_template_args(*inst->tree, st);
        if (registry.root_ast()) {
            fold_nttp_args_in_instance_body(*inst->tree, st,
                                            registry.root_ast());
            semantics::materialize_var_template_objects_in(   // #2791
                *inst->tree, st, registry.root_ast());
        }
    }
    // `x.template vt<4>` has just become a name (#3128); `T::template vt<4>`
    // names a class now, and a deduced return type is asked next.
    if (registry.root_ast()
        && (st.member_variable_template_reads != member_reads
            || (!st.member_variable_template_names.empty()
                && names_member_variable_template(*inst->tree, st)))) {
        semantics::fold_variable_templates_in(
            *inst->tree, {registry.root_ast()}, &st);
    }
    // #3337 — `vt<long>` in this instance of `R` names the member variable
    // template's specialisation placed in THIS class (`template <> template
    // <> constexpr int R<int>::vt<long> = 7;`), so it is read now that the
    // class is registered and its names are bound to its own members.
    // Likewise its object: `b<int> = 1` in a member function of `H<char>`
    // writes the one that `H<char>` has.
    if ((g_member_variable_specs || !st.member_variable_template_names.empty())
        && registry.root_ast()) {
        semantics::materialize_var_template_objects_in(
            *inst->tree, st, registry.root_ast(), g_member_variable_specs);
    }

    semantics::apply_ctad_in_instance(st, *inst->tree);

    // #1186 (C-3b) — fold this instance's NON-TYPE template arguments
    // to their values BEFORE its body is scanned for requests. The
    // primary's body ran through the same folder once, in
    // run_pipeline's `fold_template_arg_constants` STEP; an instance
    // body is a fresh tree that pass never saw, and inside it a name
    // like `Arr<n>` (`static constexpr int n = sizeof(T);`) has just
    // been re-resolved above to THIS instance's member, whose
    // initializer is now `sizeof(char)`. Without the fold every
    // instance of the enclosing template files the same key `Arr<n>`
    // — one instance for two values, and since C-1b the second one
    // silently runs the first's body. [temp.type]/1: the identity of
    // a non-type argument is its VALUE, and the name is only a
    // stand-in for it. ONE folder serves both sides.
    if (registry.root_ast()) {
        name_decltypes_of_constant_members(*inst->tree, st);
        fold_per_instance_member_args(*inst->tree, st, registry.root_ast());
    }
    {
        const semantics::ArgumentsWrittenIn body(nullptr);
        semantics::fold_template_arg_constants(*inst->tree, st);
    }
    inst->awaits_variable_pick |= semantics::variable_picks_without_a_verdict() != still_no_verdict
        || semantics::arguments_without_a_type() != still_no_type;
    semantics::decide_explicit_conditions(*inst->tree, st);

    // C++20 pack-capture lambdas — per-instance closure synthesis.
    // The original closure class lives at root with no fields (we
    // didn't know N at lower-lambdas time). After this substitution
    // the `[xs...]` Capture has expanded to a Capture node with N
    // NameRef children (each pointing at a function param of this
    // instance). The LambdaExpr's body is similarly expanded. We
    // now synthesize a per-instance closure class with N concrete
    // fields, repoint the body's NameRefs at those fields, and
    // retag the LambdaExpr.
    // The pattern the dependence detector reads is the one this
    // instance was SUBSTITUTED FROM: the primary's TemplateDecl, or —
    // when a partial specialisation matched — the spec's own body
    // (`body_source`), whose lambdas `lower_lambdas` tagged separately.
    // Reading the primary there found no lambda with the spec's tag, and
    // a dependent lambda in a partial-spec member kept the primary
    // closure (`sizeof: type unresolved`).
    synthesize_pack_capture_closures(
        st, *inst->tree, spec_match.spec ? body_source : &template_decl);
    closures.reset();
    // `Same<decltype(k), T>` in the body of `[k]`, or `Same<decltype(a), T>` in
    // the one of `[k](auto a)`: the type is known since the member is typed and
    // `a` is bound to this instance's parameter.
    // `same<R, int>` after `using R = T;` waits in the same way: `R` is bound now.
    if (registry.root_ast()
        && (has_decltype_template_argument(*inst->tree, false) || has_variable_template_id_over_local_names(*inst->tree)))
        semantics::fold_variable_templates_in(*inst->tree, {registry.root_ast()}, &st);

    return inst;
}

}  // namespace

void reset_instantiation_process_state() {
    semantics::reset_evaluate_first_pick_memo();   // #2171
    // #291 — this TU's cross-pass mutable state outlives the Compiler
    // (function-local static / namespace scope / thread_local), so a
    // second compilation in the same process would start from the
    // first one's leftovers. Reset everything here, once per Compiler
    // (run_pipeline head), so N inputs behave exactly like N
    // sequential processes.
    //   * default_filled_tids — NodeKeys into the previous
    //     compilation's freed AST. The serial half of NodeKey (CB-215)
    //     already makes a stale entry unmatchable, so this is a leak
    //     fix, not an output fix.
    //   * g_pack_closure_fresh_id — the `__lambda_X_<seq>` suffix
    //     counter; carrying it over renames run 2's synthesized
    //     closures (observable in --dump-instantiations /
    //     --dump-instance-symbols / --dump-tree-ir).
    //   * g_member_specs — borrowed Node* into the previous root;
    //     cleared at each `instantiate_all` head anyway, but a stale
    //     table must not be readable even before that.
    default_filled_tids().clear();
    g_pack_closure_fresh_id = 0;
    g_synthesized_closure_tags.clear();
    g_member_specs.clear();
    g_member_variable_specs = false;
}

namespace {
// c6f5 — an instance BELONGS to a closure of `closures` when it is a
// member of it (`__lambda_N::operator()<int>`, the pattern's own
// `g(1)`) or its registry KEY names it (`dispatch<__lambda_N>`,
// `Box<__lambda_N>`, `__thread_entry<__lambda_N>` — the pattern's own
// non-dependent calls, resolved before any instance existed). The key
// is the identity contract (`registry_key`), and a closure name is a
// reserved identifier unique in the TU, so an identifier of the key
// equal to a closure's name IS that closure.
bool instance_belongs_to_closure(
        const Instance& inst,
        const std::unordered_map<std::string_view, Declaration*>& closures) {
    const Scope* os = inst.decl ? inst.decl->owning_scope : nullptr;
    const Declaration* od = os && os->kind == ScopeKind::Class
        ? os->owning_decl : nullptr;
    if (od) {
        auto it = closures.find(od->name);
        if (it != closures.end() && it->second == od) return true;
    }
    const std::string& k = inst.name;
    auto ident = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_';
    };
    for (std::size_t i = 0; i < k.size();) {
        if (!ident(k[i])) { ++i; continue; }
        std::size_t j = i;
        while (j < k.size() && ident(k[j])) ++j;
        if (closures.count(std::string_view(k).substr(i, j - i))) {
            return true;
        }
        i = j;
    }
    return false;
}
}  // namespace

// #2568 — bumped on every write of `Declaration::superseded_pattern_
// closure` (this file is its only writer); `ClosureDecoyIndex` is valid
// only while it reads the generation it last saw.
static std::uint64_t g_superseded_closure_generation = 0;

void stamp_superseded_closure_decoys(SymbolTable& st, const Node* root,
                                     const InstanceRegistry& registry) {
    stamp_superseded_closure_decoys(st, root, registry, nullptr);
}

void stamp_superseded_closure_decoys(SymbolTable& st, const Node* root,
                                     const InstanceRegistry& registry,
                                     ClosureDecoyIndex* index) {
    const auto& decls = st.all_decls();
    // #2568 — with an index whose generation is current, the dead set
    // is the remembered one plus the flagged declarations appended since
    // (the same first-by-name emplace, in the same declaration order, so
    // the same map a full scan builds). Without one, or after a
    // `mark_superseded_pattern_closures`, scan from the first.
    if (index && (index->st != &st
                  || index->generation != g_superseded_closure_generation
                  || index->decls_scanned > decls.size())) {
        index->st = &st;
        index->generation = g_superseded_closure_generation;
        index->decls_scanned = 0;
        index->dead.clear();
        index->entries_closed = 0;
    }
    std::unordered_map<std::string_view, Declaration*> local_dead;
    std::unordered_map<std::string_view, Declaration*>& dead =
        index ? index->dead : local_dead;
    for (std::size_t i = index ? index->decls_scanned : 0;
         i < decls.size(); ++i) {
        Declaration* d = decls[i].get();
        if (d && d->superseded_pattern_closure) dead.emplace(d->name, d);
    }
    if (index) index->decls_scanned = decls.size();
    auto stamp = [&](std::size_t from = 0) {
        for (std::size_t i = from; i < registry.entries().size(); ++i) {
            const auto& inst = registry.entries()[i];
            if (!inst) continue;
            inst->superseded_closure_decoy =
                !dead.empty() && instance_belongs_to_closure(*inst, dead);
        }
    };
    // The entries the last stamp of this lowering already closed over.
    const std::size_t closed = index && root && index->dead_stamped == dead.size()
                                       && index->entries_closed <= registry.entries().size()
                                   ? index->entries_closed : 0;
    stamp(closed);
    if (dead.empty() || !root) return;
    // Every closure class of the TU by name (a closure name is a
    // reserved identifier unique in the TU) — where a tag found in a
    // decoy's tree is looked up when it joins `dead`. Read only here,
    // for a tag that could join, so it is built only then.
    std::unordered_map<std::string_view, Declaration*> closures;
    bool closures_built = false;
    const auto closures_by_name = [&]() -> const auto& {
        if (closures_built) return closures;
        closures_built = true;
        for (const auto& up : decls) {
            Declaration* d = up.get();
            if (!d) continue;
            if (d->kind == DeclKind::Type && d->ast_node
                && is_closure_class_decl(*d->ast_node)) {
                closures.emplace(d->name, d);
            }
        }
        return closures;
    };
    // c6f5 r2 — the dead set is CLOSED. A decoy's tree is never
    // lowered, so every closure it constructs (a LambdaExpr in it: the
    // per-instance closure `materialize_one` synthesized for the decoy,
    // `__lambda_0_2` of `dispatch<__lambda_1>`) and every closure
    // ClassDecl inside it is as dead as the decoy — and so is every
    // instance keyed on one of those (`entry<__lambda_0_2>`,
    // `__thread_entry<__lambda_0_2>`), which would otherwise be lowered
    // against a closure no lowered code builds. The same reachability
    // rule as the LIVE side of `mark_superseded_pattern_closures`,
    // applied to the DEAD side: a closure whose tag is still
    // constructed by lowered code — the source tree outside every
    // TemplateDecl, a non-decoy instance, the body of a closure that is
    // not dead — stays live (an "independent" lambda of the pattern
    // keeps its shared tag in the decoy AND in the live instances).
    // Monotone: `dead` only grows, the lowered set only shrinks;
    // iterated until the decoy set stops growing.
    std::unordered_set<std::string_view> live_seen;
    std::unordered_set<std::string_view> decoy_seen;
    std::unordered_set<std::string_view>* sink = &live_seen;
    std::function<void(const Node&)> scan = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateDecl) return;
        if (n.kind == NodeKind::ClassDecl && is_closure_class_decl(n)) {
            std::string_view nm = n.children[0]->text;
            auto it = dead.find(nm);
            if (it != dead.end() && it->second->ast_node == &n) return;
            // A closure class declared INSIDE a decoy's tree.
            if (sink == &decoy_seen) decoy_seen.insert(nm);
        }
        if (n.kind == NodeKind::LambdaExpr && !n.text.empty()) {
            sink->insert(n.text);
        }
        for (const auto& c : n.children) {
            if (c) scan(*c);
        }
    };
    const auto scan_entry = [&](const Instance* inst) {
        if (!inst || inst->pruned || !inst->tree) return;
        sink = inst->superseded_closure_decoy ? &decoy_seen : &live_seen;
        scan(*inst->tree);
    };
    const auto remember = [&] {
        if (!index) return;
        index->generation = g_superseded_closure_generation;
        index->dead_stamped = dead.size();
        index->entries_closed = registry.entries().size();
        index->live = std::move(live_seen);
        index->decoy = std::move(decoy_seen);
    };
    if (closed != 0) {
        live_seen = std::move(index->live);
        decoy_seen = std::move(index->decoy);
        for (std::size_t i = closed; i < registry.entries().size(); ++i)
            scan_entry(registry.entries()[i].get());
        const bool grows = std::any_of(decoy_seen.begin(), decoy_seen.end(), [&](std::string_view tag) {
            return !live_seen.count(tag) && !dead.count(tag) && closures_by_name().count(tag);
        });
        if (!grows) return remember();
    }
    for (bool grew = true; grew;) {
        grew = false;
        live_seen.clear();
        decoy_seen.clear();
        sink = &live_seen;
        scan(*root);
        for (const auto& inst : registry.entries()) scan_entry(inst.get());
        for (std::string_view tag : decoy_seen) {
            if (live_seen.count(tag) || dead.count(tag)) continue;
            auto it = closures_by_name().find(tag);
            if (it == closures_by_name().end()) continue;
            it->second->superseded_pattern_closure = true;
            ++g_superseded_closure_generation;
            dead.emplace(it->first, it->second);
            grew = true;
        }
        if (grew) stamp();
    }
    // The flags written above are already in `dead`: the index stays
    // valid across its own writes.
    remember();
}

std::vector<const Node*> revive_pattern_closures(SymbolTable& st,
                                                 const InstanceRegistry& registry,
                                                 std::size_t from) {
    std::vector<const Node*> revived;
    std::unordered_map<std::string_view, Declaration*> dead;
    std::function<bool(const Node&)> has_lambda = [&](const Node& n) {
        return n.kind == NodeKind::LambdaExpr
            || std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && has_lambda(*c); });
    };
    if (std::any_of(registry.entries().begin() + std::min(from, registry.entries().size()),
                    registry.entries().end(), [&](const auto& inst) {
                        return inst && !inst->pruned && inst->tree && has_lambda(*inst->tree);
                    })) {
        for (const auto& d : st.all_decls()) {
            if (d && d->superseded_pattern_closure && d->ast_node
                && is_closure_class_decl(*d->ast_node)) dead.emplace(d->name, d.get());
        }
    }
    if (dead.empty()) return revived;
    std::function<void(const Node&)> scan = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateDecl) return;
        if (n.kind == NodeKind::LambdaExpr) {
            // The body runs as the closure's `operator()`.
            if (!n.children.empty() && n.children[0]) scan(*n.children[0]);
            const auto it = n.text.empty() ? dead.end() : dead.find(n.text);
            if (it == dead.end()) return;
            Declaration* d = it->second;
            dead.erase(it);
            d->superseded_pattern_closure = false;
            revived.push_back(d->ast_node);
            scan(*d->ast_node);
            return;
        }
        for (const auto& c : n.children) {
            if (c) scan(*c);
        }
    };
    // An instance keyed on a closure revived here is lowered too.
    std::size_t before;
    do {
        before = revived.size();
        for (std::size_t i = from; i < registry.entries().size(); ++i) {
            const auto& inst = registry.entries()[i];
            if (inst && !inst->pruned && inst->tree && !instance_belongs_to_closure(*inst, dead))
                scan(*inst->tree);
        }
    } while (revived.size() != before);
    if (!revived.empty()) ++g_superseded_closure_generation;
    return revived;
}

void mark_superseded_pattern_closures(SymbolTable& st, const Node& root,
                                      const InstanceRegistry& registry) {
    // Idempotent — every lowering (`lower_to_ir`, `lower_to_ir#2`)
    // re-derives the verdict from the current tree and registry.
    std::unordered_map<std::string_view, Declaration*> cand;
    ++g_superseded_closure_generation;   // #2568: every flag is rewritten
    // #3155 — the tags of the lambdas written in a template PATTERN of
    // the source tree. A closure of one that no instance synthesized a
    // copy of (its template was never instantiated) was never a
    // candidate, so it stayed live and was lowered as an ordinary
    // class with its capture fields typed by the pattern's dependent
    // types: `[&] { return a[0]; }` in an uncalled `template<int N> int
    // first(int (&a)[N])` gave a field `int (&)[N]` whose bound the
    // lowering refused. Such a closure is a pattern, never lowered
    // ([temp.res.general]/6, [temp.inst]/2). It is only a CANDIDATE:
    // the fixpoint below keeps it live wherever lowered code still
    // builds it (an instance that kept the shared tag).
    // One outside of a pattern's BODY, in a default template argument or a
    // signature, may name its closure TYPE in an instance that builds no
    // lambda of it: the name keeps it too.
    std::unordered_set<std::string_view> pattern_tags;
    std::unordered_set<std::string_view> named_tags;
    {
        std::function<void(const Node&, bool, bool)> walk =
            [&](const Node& n, bool in_pattern, bool in_body) {
                if (n.kind == NodeKind::TemplateDecl) in_pattern = true;
                if (in_pattern && n.kind == NodeKind::Block) in_body = true;
                if (in_pattern && n.kind == NodeKind::LambdaExpr
                    && !n.text.empty()) {
                    pattern_tags.insert(n.text);
                    if (!in_body) named_tags.insert(n.text);
                }
                for (const auto& c : n.children) {
                    if (c) walk(*c, in_pattern, in_body);
                }
            };
        walk(root, false, false);
    }
    for (const auto& up : st.all_decls()) {
        Declaration* d = up.get();
        if (!d || d->kind != DeclKind::Type || !d->ast_node) continue;
        d->superseded_pattern_closure = false;
        if (!is_closure_class_decl(*d->ast_node)) continue;
        // #3152 — and the closure of a lambda written in a discarded
        // `if constexpr` arm ([stmt.if]/2: never executed), whether the
        // arm was an instance's or a plain function's.
        if (g_synthesized_closure_tags.count(std::string(d->name))
            || pattern_tags.count(d->name)
            || st.discarded_lambda_tags.count(std::string(d->name))) {
            cand.emplace(d->name, d);
        }
    }
    if (cand.empty()) {
        stamp_superseded_closure_decoys(st, &root, registry);
        return;
    }
    // A closure made for a lambda in an instance that dies with a candidate
    // (the pattern's own `__lambda_2::operator()<int>`) is one too, and so are
    // the instances of that closure.
    for (bool more = true; more;) {
        more = false;
        std::unordered_set<const Node*> bodies;
        for (const auto& inst : registry.entries())
            if (inst && !inst->pruned && inst->tree && instance_belongs_to_closure(*inst, cand))
                bodies.insert(inst->tree.get());
        if (bodies.empty()) break;
        for (const auto& up : st.all_decls()) {
            Declaration* d = up.get();
            if (!d || d->kind != DeclKind::Type || !d->ast_node || !d->introduced_scope
                || !is_closure_class_decl(*d->ast_node) || cand.count(d->name)) continue;
            const Scope* s = d->introduced_scope->lambda_enclosing;
            while (s && !bodies.count(s->ast_node)) s = s->parent;
            if (!s) continue;
            cand.emplace(d->name, d);
            more = true;
        }
    }
    // A candidate stays LIVE while any LambdaExpr carrying its tag is
    // reachable from code that is lowered: the source tree outside
    // every TemplateDecl (a pattern is never lowered), every
    // non-pruned instance tree outside its own nested TemplateDecls
    // (a member template of a class instance is still a pattern), and
    // the body of every closure class that is itself live (a nested
    // lambda in a lambda whose own closure is kept). In an instance a
    // lambda that got its per-instance closure carries the NEW tag, so
    // a primary tag still found there is an instance that kept the
    // shared closure (the detector said "independent", or the
    // synthesis could not rebuild it) — the primary is then live.
    // Monotone fixpoint: reviving a candidate exposes its body.
    auto belongs_to_candidate = [&](const Instance& inst) {
        return instance_belongs_to_closure(inst, cand);
    };
    std::unordered_set<std::string_view> seen;
    std::function<void(const Node&)> scan = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateDecl) return;
        if (n.kind == NodeKind::ClassDecl && is_closure_class_decl(n)) {
            auto it = cand.find(n.children[0]->text);
            if (it != cand.end() && it->second->ast_node == &n) return;
        }
        if (n.kind == NodeKind::NameRef && named_tags.count(n.text)) seen.insert(n.text);
        if (n.kind == NodeKind::LambdaExpr) {
            if (!n.text.empty()) seen.insert(n.text);
            // A lambda-expression lowers to the CONSTRUCTION of its
            // closure (lower_expr.cpp: one value per capture, the
            // init-capture initializers evaluated here); its body
            // runs only as the closure's `operator()`, a copy in the
            // closure class that this scan reaches on its own (the
            // class at namespace scope, or the instance of a generic
            // `operator()`). So the body left in the expression is
            // not lowered, and a nested lambda in it — the dead
            // user-code copy `lower_lambdas` leaves behind, still
            // carrying a tag the per-instance synthesis replaced in
            // the live copy — must not revive that closure (#1525: a
            // lambda nested in a generic lambda kept its superseded
            // closure, whose field is typed by the `auto` parameter,
            // alive and lowered).
            if (!n.children.empty() && n.children[0]) scan(*n.children[0]);
            return;
        }
        for (const auto& c : n.children) {
            if (c) scan(*c);
        }
    };
    for (bool changed = true; changed && !cand.empty();) {
        changed = false;
        seen.clear();
        scan(root);
        for (const auto& inst : registry.entries()) {
            if (!inst || inst->pruned || !inst->tree) continue;
            // A member instance of a candidate closure (the pattern's
            // own call `g(1)` resolved to `__lambda_N::operator()<int>`
            // before any instance existed) dies with its class.
            if (belongs_to_candidate(*inst)) continue;
            // The instance ROOT may itself be a TemplateDecl-free
            // FuncDef / ClassDecl; its nested TemplateDecls are
            // patterns and `scan` stops at them.
            scan(*inst->tree);
        }
        for (auto it = cand.begin(); it != cand.end();) {
            if (seen.count(it->first)) {
                it = cand.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }
    for (auto& kv : cand) kv.second->superseded_pattern_closure = true;
    ++g_superseded_closure_generation;
    stamp_superseded_closure_decoys(st, &root, registry);
}

// #1700 — [stmt.if]/2: the classes a discarded `if constexpr` arm of an
// instance names are not instantiated by it. Before the scan for requests,
// where the substituted condition is already a constant.
static void drop_discarded_arms(Instance& inst, SymbolTable& st) {
    semantics::evaluate_if_constexpr_literal_conditions(*inst.tree, st);
}

namespace {
// The names in the body of `cls` bound to a declaration around the class that a
// member of a base hides ([basic.lookup.unqual]): the next marking binds them.
void unpin_names_hidden_by_bases(Node& n, const Declaration& cls) {
    if (n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess) {
        if (!n.children.empty() && n.children[0] && !n.is_global_qualified)
            unpin_names_hidden_by_bases(*n.children[0], cls);
        for (std::size_t i = 1; i < n.children.size(); ++i)
            if (n.children[i] && n.children[i]->kind != NodeKind::NameRef)
                unpin_names_hidden_by_bases(*n.children[i], cls);
        return;
    }
    if (n.kind == NodeKind::NameRef && n.resolved_decl && !n.is_global_qualified) {
        const Scope* around = cls.introduced_scope->parent;
        while (around && around != n.resolved_decl->owning_scope) around = around->parent;
        std::vector<Declaration*> members;
        bool ambiguous = false;
        if (around) collect_class_base_members(&cls, n.text, members, ambiguous);
        if (!members.empty()) n.resolved_decl = nullptr;
    }
    for (const auto& c : n.children)
        if (c) unpin_names_hidden_by_bases(*c, cls);
}

// #3048 — `struct A : pick<true>::type {}` for `using type = row<short>`: the
// base is the instance `row<short>`, which no scope walk can name before it exists.
void name_bases_of_instances(SymbolTable& st, const InstanceRegistry& registry) {
    auto& waiting = st.classes_with_unnamed_base;
    const auto named = [&](Declaration* cls) {
        if (cls->template_decl_node || !cls->ast_node || !cls->introduced_scope
            || scope_inside_template(cls->owning_scope)) return true;
        std::vector<const Node*> specs;
        for (const auto& c : cls->ast_node->children) {
            if (!c) continue;
            if (c->kind == NodeKind::BaseSpec) specs.push_back(c.get());
            if (c->kind != NodeKind::BaseSpecList) continue;
            for (const auto& bs : c->children)
                if (bs && bs->kind == NodeKind::BaseSpec) specs.push_back(bs.get());
        }
        if (specs.size() != cls->bases.size()) return true;
        bool all = true, some = false;
        for (std::size_t i = 0; i < specs.size(); ++i) {
            const Declaration* now = cls->bases[i];
            if (now && !(now->ast_node && ast_helpers::alias_target_of(*now->ast_node))) continue;
            const long guesses = g_undecided_alias_picks;
            const Declaration* inst = specs[i]->children.empty() || !specs[i]->children[0]
                ? nullptr : class_instance_for_type(*specs[i]->children[0], st,
                                                    cls->owning_scope, &registry);
            // `If<bool(T::value), A, B>::type` while the base of `T` waits here, too.
            if (g_undecided_alias_picks != guesses) inst = nullptr;
            if (inst && inst != cls && !inst->template_decl_node && inst->introduced_scope) {
                cls->bases[i] = const_cast<Declaration*>(inst);
                some = true;
            } else {
                all = false;
            }
        }
        if (some)
            for (const auto& c : cls->ast_node->children)
                if (c && c->kind == NodeKind::ClassBody) unpin_names_hidden_by_bases(*c, *cls);
        return all;
    };
    waiting.erase(std::remove_if(waiting.begin(), waiting.end(), named), waiting.end());
}
}  // namespace

void convert_objects_to_constants(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics, Node& root) {
    // For the classes made here alone: a fold before the instantiator tells by the root that it is one.
    const Node* const outside = registry.root_ast();
    registry.set_root_ast(&root);
    g_member_specs.clear();
    semantics::collect_member_specializations(root, g_member_specs);
    const ClassInstancesForLayout classes(registry, diagnostics);
    semantics::convert_objects_to_constants(root, st);
    registry.set_root_ast(outside);
    st.constants_wait_for_classes = false;
}

int instantiate_all(SymbolTable& st,
                    InstanceRegistry& registry,
                    Diagnostics& diagnostics,
                    Node& root,
                    int max_depth) {
    // #3296 — this pass writes into the root only arguments (a filled
    // default, a folded value: `edited` / a destroyed node reports the
    // ones the maps read) and the closure classes of
    // `synthesize_for_lambda` (`bump_named_node_epoch`); instances are
    // filed in the registry, never under the root.
    semantics::FoldMapWindow fold_maps(st, "instantiate_all");
    // CB-183.c — cache root on the registry so on-demand callers
    // can drain nested TemplateId requests without an explicit
    // root parameter.
    registry.set_root_ast(&root);
    // #556 — refresh the member-specialization table for this round.
    // Shallow (declaration lists only) and re-collected each call: the
    // resolve/instantiate fixpoint keeps rewriting `root`, and the
    // entries are borrowed pointers into it.
    g_member_specs.clear();
    semantics::collect_member_specializations(root, g_member_specs);
    g_member_variable_specs = std::any_of(
        g_member_specs.begin(), g_member_specs.end(),
        [](const semantics::MemberSpecialization& ms) {
            return ms.variable_template;
        });
    // A per-round `reduce_member_alias_args_walk(root, …)` used to run
    // here, so the `Tmpl<Args>::alias` args of USER-written code
    // (`is_same_v<duration<float, milli>::rep, float>`) reduced before
    // the request/spec matching read them (#494).
    // C-5 (instance-aliases.md §4): this pre-reduction was RETIRED on
    // measurement — the A9 recipe, one site at a time, 0 diffs on the
    // 1567-file unit+probe capture and 0 on the 373-file std capture
    // (`CPPLET_DBG_CHAIN=1 CPPLET_DBG_KEYS=all --dump-tree-ir`), and
    // `[key-stat]` unmoved on the three probes. The ONE surviving
    // caller is the `reduce_member_alias_args` STEP in
    // `Compiler::run_pipeline` (compiler.cpp), which by itself
    // reproduces every capture byte for byte; without it four
    // `static_assert`s of tests/unit/tree_interp/
    // {member_alias_as_template_arg,partial_spec_alias_pack_identity}
    // fail (#494's shape), so the STEP stays.
    std::unordered_map<std::string_view, const Node*> templates;
    g_fn_overloads.clear();  // #742
    collect_templates(root, templates);
    // #357 — the namespace-aware view of the same declarations. Owned
    // here; `g_ns_templates` points at it for the duration of the pass.
    const NsTemplateIndex ns_templates = build_ns_template_index(root);
    NsTemplateScope ns_scope(&ns_templates);
    std::unordered_map<std::string_view, const Node*> alias_templates;
    collect_alias_templates(root, alias_templates);
    // Storage for substituted alias-template bodies — keeps the
    // synthesised nodes alive across the whole instantiate_all
    // walk. Local `NodePtr`s would dangle after each
    // scan_for_requests call returned.
    std::vector<NodePtr> alias_expanded_storage;

    std::deque<Request> queue;
    // Only explicit-TemplateId requests are pre-materialised here.
    // Implicit deduction from `f(args)` calls is handled later by the
    // C3 overload picker through `instantiate_on_demand`, so partial-
    // ordering tie-breaks across overloaded function templates work
    // uniformly (an earlier batch-pass version pre-picked one template
    // by name and hid the rest from the picker).
    if (std::exchange(st.constants_wait_for_classes, false)) {
        const ClassInstancesForLayout classes(registry, diagnostics);
        semantics::fold_template_arg_constants(root, st);
    }
    scan_for_requests(root, templates, /*depth=*/1, queue, st,
                       &alias_templates, &alias_expanded_storage);

    // Pick up instances created previously (e.g. by the C3 picker
    // through `instantiate_on_demand` during a prior
    // `resolve_overloads` cycle) whose substituted bodies haven't yet
    // been scanned for nested explicit TemplateIds. Without this an
    // instance like `wrap<int>` — created on-demand from a call
    // `wrap(1, 2)` — would never trigger materialisation of nested
    // class-template references such as `LessTmpl<int>` in the body,
    // leaving the IR's class lookup unable to resolve the variable's
    // type. Scanning here is idempotent: the `scan_done` flag prevents
    // a second pass on the same instance.
    // By index: a scanned body can ask for the size of a class, and the class
    // is added (`ClassInstancesForLayout`), to be scanned in turn.
    const ClassInstancesForLayout sizes(registry, diagnostics);
    std::size_t scanned_entries = 0;
    const std::size_t entries_before = registry.entries().size();
    const auto scan_new_instances = [&] {
    for (std::size_t& entry = scanned_entries; entry < registry.entries().size(); ++entry) {
        Instance* const inst = registry.entries()[entry].get();
        if (!inst || inst->pruned || !inst->tree
            || (inst->scan_done && !(inst->scan_waits_for_locals && entry < entries_before))) {
            continue;
        }
        inst->scan_done = true;
        drop_discarded_arms(*inst, st);
        // CB-206: collect class-template declarations LOCAL to the
        // instance's substituted body. A nested `template<int N>
        // class Iter { … }` inside `Wrap<int>` carries the outer
        // substitution already (e.g. `Iter`'s body sees `V→int`),
        // so a TemplateId like `Iter<1>` encountered inside the
        // instance must instantiate from THIS local version rather
        // than from the primary (where V is still dependent and the
        // produced inner instance's fields land typed `?`).
        std::unordered_map<std::string_view, const Node*>
            inst_local_templates;
        collect_templates(*inst->tree, inst_local_templates);
        scan_body_for_requests(*inst, templates, inst->depth + 1, queue, st,
                               &alias_templates, &alias_expanded_storage, &inst_local_templates);
    }
    };
    scan_new_instances();

    // #2141 — requests a previous pass could not key yet go first.
    for (auto& d : registry.deferred_requests()) {
        const Node* tid = d.template_id.get();
        queue.push_back(Request{d.template_decl, tid,
                                std::move(d.template_id), d.depth});
    }
    registry.deferred_requests().clear();

    int created = 0;
    bool arguments_are_final = false;   // a request got on without the type of an argument: all do now
    for (;;) {
        if (queue.empty()) scan_new_instances();
        if (queue.empty()) break;
        Request req = std::move(queue.front());
        queue.pop_front();

        // #1175 — ORDER. `scan_for_requests` pushes a TemplateId's own
        // request BEFORE it recurses into the head, so the inner
        // request of `Outer<int>::Box<int*>` is dequeued while
        // `Outer<int>` is still further down the queue. The CB-214
        // block below then looked the outer up, missed, and left
        // `outer_class_inst` null — so the key lost the outer
        // INSTANCE's identity and both `Outer<int>::Box<int*>` and
        // `Outer<char>::Box<int*>` were filed under the one key
        // `Outer::Box<int*, eq<void>>` (the else-branch owner walk
        // spells the primary's NAME), the second silently reusing the
        // first's body. Let the outer go first: push this request to
        // the back ONCE. It is a wait, not a dependency — an outer
        // that never materialises just runs this request unchanged on
        // the second visit.
        if (req.outer_waited_at != created && req.outer_use_site
            && req.outer_use_site->kind == NodeKind::TemplateId
            && !queue.empty()) {
            std::string wait_canon;
            spell_with_st(*req.outer_use_site, wait_canon, st);
            if (!wait_canon.empty() && !registry.find(wait_canon)) {
                req.outer_waited_at = created;
                queue.push_back(std::move(req));
                continue;
            }
        }
        // #845 — nested arg TIDs get their defaults BEFORE the outer's
        // key is first spelled (see prefill_nested_arg_defaults).
        if (req.template_id && req.template_id->children.size() >= 2
            && req.template_id->children[1]) {
            for (const auto& arg : req.template_id->children[1]->children) {
                if (arg) prefill_nested_arg_defaults(*arg, templates, st);
            }
        }

        // Default arguments of one function overload are never written
        // back as explicit arguments of the source call (#2267).
        NodePtr function_id;
        const Node* request_id = req.template_id;
        const Node* wrapped = template_wrapped_decl(*req.template_decl);
        if (wrapped && (wrapped->kind == NodeKind::FuncDef
                        || wrapped->kind == NodeKind::FuncDecl)) {
            function_id = deep_copy(*request_id);
            request_id = function_id.get();
        }
        DefaultFillScratch scratch{function_id.get()};
        // [temp.inst]/2 — the classes whose size a non-type argument reads
        // are instantiated here, and the argument is its value.
        fold_nttp_args_reading_sizes(*req.template_decl, *request_id, st, registry.root_ast(),
                                     alias_expanded_storage);
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        if (!build_mapping(*req.template_decl, *request_id,
                            mapping, pack_mapping, st)) {
            // Malformed request — count mismatch, etc. Silent skip.
            continue;
        }
        // G1 — a non-type default just appended is a VALUE in the key.
        if (fold_default_filled_nttp_args(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)
            | fold_args_asking_requirements(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)) {
            mapping.clear();
            pack_mapping.clear();
            if (!build_mapping(*req.template_decl, *request_id,
                                mapping, pack_mapping, st)) {
                continue;
            }
        }
        if (argument_has_no_verdict(*req.template_decl, *request_id, registry)) {
            wait_for_verdict(registry, req);
            continue;
        }

        // CB-214 step 3: resolve `outer_use_site` to a registered
        // outer class instance so `materialize_one` can thread
        // the outer template's args (V, F) into the inner
        // instance's substitution. Spell the outer use site as
        // a canonical name and look it up in the registry; if
        // the outer instance is materialised, prefer ITS LOCAL
        // copy of the inner template (whose body already has
        // V, F substituted from the outer materialisation) over
        // the global primary. Without the local-template swap,
        // the inner template's typedefs that reference the
        // outer's injected class name (`using Parent =
        // conditional_t<Const, const Outer, Outer>`) stay
        // pinned at the unsubstituted primary's `Outer` and
        // lower as `(Reference ?)`.
        const Declaration* outer_class_inst = nullptr;
        const Node* effective_template_decl = req.template_decl;
        if (req.outer_use_site
            && req.outer_use_site->kind == NodeKind::TemplateId) {
            std::string outer_canon;
            // #359: the registry is keyed through the alias-reduce
            // hook (both `spell_canonical` and the slow path above);
            // spelling the outer use site hookless here makes this
            // lookup miss whenever the use site carries an alias-TID
            // arg the key spelling reduced (e.g. an appended
            // `= Id<T>` default) — silently skipping the CB-214
            // local-template swap.
            spell_with_st(*req.outer_use_site, outer_canon, st);
            keydbg::Context kctx(req.outer_use_site, &st,
                                 "engine spell_with_st (CB-214 outer use site)");
            if (!outer_canon.empty()) {
                if (const Instance* o = registry.find(outer_canon)) {
                    if (o->decl && o->decl->is_specialization) {
                        outer_class_inst = o->decl;
                    }
                    // Local-template swap: find the inner template
                    // matching `nm` inside `o->tree`'s class body
                    // and use its TemplateDecl instead of the
                    // global primary's.
                    if (o->tree) {
                        const std::string_view nm =
                            template_name_of(*req.template_id);
                        std::unordered_map<std::string_view, const Node*>
                            local_templates;
                        collect_templates(*o->tree, local_templates);
                        auto it = local_templates.find(nm);
                        if (it != local_templates.end()) {
                            effective_template_decl = it->second;
                        }
                    }
                }
            }
        }
        SubstitutionMap effective_mapping_seed;
        SubstitutionPackMap effective_pack_seed;
        if (effective_template_decl != req.template_decl) {
            // Rebuild mapping against the local template (its
            // params are the inner's only, V/F come via the
            // outer-augment branch in materialize_one).
            if (!build_mapping(*effective_template_decl,
                                *request_id,
                                effective_mapping_seed,
                                effective_pack_seed, st)) {
                effective_template_decl = req.template_decl;
                effective_mapping_seed = std::move(mapping);
                effective_pack_seed = std::move(pack_mapping);
            }
        } else {
            effective_mapping_seed = std::move(mapping);
            effective_pack_seed = std::move(pack_mapping);
        }
        // F5 / C-4 rule (a) — a member template of a CLASS TEMPLATE
        // whose request carries no outer instance would be filed
        // OWNERLESS: `Outer::Box<int*>` beside the correct
        // `Outer<int>::Box<int*>` (run/local/1175rv/p6-neverouter,
        // where the head is written inside another primary — `Holder<
        // U>`'s `typename Outer<U>::template Box<int*> b;` — so the
        // outer TID's own argument is still `U` and CB-214's registry
        // probe above has nothing to find). The ownerless twin then
        // WINS the receiver lookup over the correctly owned one and
        // runs a body whose `id<O>::v()` never resolved. There is no
        // instance identity to file: the request is dependent on an
        // outer template nobody has instantiated yet.
        if (!outer_class_inst
            && request_needs_outer_instance(*effective_template_decl, st)) {
            // Review note N2 asked for this refusal to be as LOUD as
            // rule (b)'s. MEASURED AND REVERTED: a `diagnostics.error`
            // here costs 58 unit tests, because a member template of a
            // class template legitimately reaches this loop with no
            // outer use site all over ordinary std code (`vector<T>`'s
            // member templates, every `program/` and `multi_input/`
            // case). The discriminator the note wants — "this refusal
            // actually cost the use site its type" — is not knowable
            // here; it needs the Placeholder-at-the-request-site
            // mechanism (an IR-side signal, like rule (b)'s consumers
            // get), not a Diagnostics error from the instantiator. The
            // trace line stays. (`using OI = Outer<int>; OI::Box<char>`
            // names its outer instance: `path_behind_alias`.)
            if (std::getenv("CPPLET_DBG_CHAIN")) {
                std::fprintf(stderr,
                    "[DBG-CHAIN] materialize_one reject ownerless-key %s\n",
                    std::string(template_name_of(*req.template_id)).c_str());
            }
            continue;
        }
        // #1201 — a request root. The scan queues a TemplateId whose
        // own arguments looked concrete at the WRITTEN site; the
        // mapping `build_mapping` derives from it can still bind an
        // unbound parameter (a defaulted argument spelled in the
        // primary's own parameters, a pack element). Ask before asking.
        if (request_key_is_dependent(effective_mapping_seed,
                                     effective_pack_seed)) {
            continue;
        }
        std::vector<NodePtr> answered_arguments;
        // #2141 — see `local_decltype_alias_state`.
        if (const LocalAliasState las = mapping_local_decltype_alias_state(
                effective_mapping_seed, effective_pack_seed, st);
            las != LocalAliasState::None) {
            if (las == LocalAliasState::Dependent) {
                if (std::getenv("CPPLET_DBG_CHAIN")) {
                    std::fprintf(stderr,
                        "[DBG-CHAIN] materialize_one reject"
                        " dependent-local-alias %s\n",
                        std::string(template_name_of(*req.template_id))
                            .c_str());
                }
                continue;
            }
            if (req.alias_waited_at != created && !queue.empty()) {
                req.alias_waited_at = created;
                queue.push_back(std::move(req));
                continue;
            }
            // The queue is quiet and the operand still has no answer
            // (an overloaded call no resolve round has pinned yet):
            // keep the request for the next pass, never the decoy.
            if (!local_decltype_alias_answerable(effective_mapping_seed,
                                                 effective_pack_seed, st)) {
                defer_alias_request(registry, req);
                continue;
            }
            reduce_answered_arguments(effective_mapping_seed, st, answered_arguments);
        }
        bool spec_pick_waits = false;   // #3002 — see g_spec_pick_wait_out
        bool spec_pick_asks = false;
        ArgumentWait argument;
        // First the requests that wait for something else: one of them can be the class it waits for.
        const bool argument_turn = req.argument_waited_at != created && !queue.empty();
        if (req.spec_waited_at != created && !queue.empty()) {
            g_spec_pick_wait_out = &spec_pick_waits;
        } else {
            g_spec_pick_asks_out = &spec_pick_asks;
            g_spec_pick_pass_follows = created > 0;
            // Without a new instance or a class asked for, this can be the last round.
            argument.may_wait = !arguments_are_final && (argument_turn || has_object_call_requests(st)
                                                         || registry.entries().size() > entries_before);
            g_argument_wait = &argument;
        }
        Instance* inst = materialize_one(*effective_template_decl,
                                          effective_mapping_seed,
                                          effective_pack_seed, st,
                                          registry, diagnostics,
                                          req.depth, max_depth,
                                          outer_class_inst);
        g_spec_pick_wait_out = g_spec_pick_asks_out = nullptr;
        g_argument_wait = nullptr;
        if (argument.not_known && argument.may_wait) {
            if (argument_turn) {
                req.argument_waited_at = created;
                queue.push_back(std::move(req));
            } else {
                defer_alias_request(registry, req, "argument-without-type");
            }
            continue;
        }
        arguments_are_final = arguments_are_final || argument.not_known;
        if (spec_pick_waits) {
            req.spec_waited_at = created;
            queue.push_back(std::move(req));
            continue;
        }
        if (spec_pick_asks) {
            defer_alias_request(registry, req, "unanswered-constraint");
            continue;
        }
        if (!inst) continue;
        ++created;
        if (inst->pruned) continue;

        // Rescan the substituted subtree for nested explicit TemplateIds.
        // Implicit-deduction calls inside the body are handled by the
        // C3 picker when resolve_overloads walks this instance.
        //
        // Guard against re-scanning a cached instance: when an instance's
        // body still contains a TemplateId that canonicalises to the
        // same instance (e.g. `pair<T1,T2>` has a member-template ctor
        // mentioning `pair<U1,U2>` where U1/U2 aren't seen as dependent),
        // every cache hit would otherwise re-queue the same children and
        // grow the worklist by a constant forever.
        // #3158 — an instance whose scan deferred a member pointee is
        // scanned again, in full, when it is requested from shallower
        // than `kPointeeDeferDepth` (a type named directly restarts
        // the chain there).
        if (inst->scan_done
            && !(inst->scan_deferred_pointees
                 && req.depth < kPointeeDeferDepth)) {
            continue;
        }
        inst->scan_done = true;
        drop_discarded_arms(*inst, st);
        // CB-206 — same local-template override as the seed
        // instance-scan loop above. Nested class templates in the
        // substituted body carry the outer mapping already; a
        // TemplateId reference inside the body should instantiate
        // from THIS local version rather than from the global
        // primary.
        std::unordered_map<std::string_view, const Node*>
            inst_local_templates;
        collect_templates(*inst->tree, inst_local_templates);
        // #3158 — a deep chain of self-specialisations named only
        // through a member pointer stops here (see above).
        std::unordered_set<const Node*> deferred_pointees;
        if (req.depth >= kPointeeDeferDepth && req.template_id
            && req.template_id->kind == NodeKind::TemplateId
            && req.template_id->children.size() >= 2
            && template_has_no_specialization(st,
                                              effective_template_decl)) {
            collect_deferred_pointee_ids(*inst->tree,
                                         template_name_of(*req.template_id),
                                         req.template_id->children[1].get(),
                                         deferred_pointees);
        }
        inst->scan_deferred_pointees = !deferred_pointees.empty();
        const std::unordered_set<const Node*>* saved_deferred =
            g_deferred_pointee_ids;
        if (!deferred_pointees.empty())
            g_deferred_pointee_ids = &deferred_pointees;
        scan_body_for_requests(*inst, templates, req.depth + 1, queue, st,
                               &alias_templates, &alias_expanded_storage, &inst_local_templates);
        g_deferred_pointee_ids = saved_deferred;
    }

    name_bases_of_instances(st, registry);
    return created;
}

void drain_pending_instances(SymbolTable& st,
                              InstanceRegistry& registry,
                              Diagnostics& diagnostics,
                              int depth,
                              int max_depth) {
    const Node* root_ast = registry.root_ast();
    if (!root_ast) return;
    // time3 — the root's index is built ONCE per `instantiate_all` (whose
    // `set_root_ast` drops it) and reused by every later drain; the
    // lowerer drains after each late member-template / ctor-template
    // instantiation, and rebuilding walked the whole root each time
    // (9.8 % of src/compiler.cpp's compile). What the index reads cannot
    // change between drains: instances are filed in the registry, never
    // under the root, and their own inner templates are indexed per
    // instance tree. The shape check is the backstop — a pass that DID
    // add or remove a namespace-scope declaration rebuilds the index,
    // `g_fn_overloads`' root arms with it (the walk fills both; with the
    // root unchanged since `instantiate_all` refilled them it adds none).
    std::size_t decls = 0, template_decls = 0;
    root_template_shape(*root_ast, decls, template_decls);
    InstanceRegistry::RootTemplateIndex& cache = registry.root_templates();
    if (cache.root != root_ast || cache.decls != decls
        || cache.template_decls != template_decls) {
        cache.root = root_ast;
        cache.decls = decls;
        cache.template_decls = template_decls;
        cache.templates.clear();
        collect_templates(*root_ast, cache.templates);
    }
    const std::unordered_map<std::string_view, const Node*>& templates =
        cache.templates;
    // An alias-template id in a late instance's body requests what its
    // alias denotes, as in `instantiate_all` — a constructor template
    // instantiated while lowering a conversion (`p = v` through
    // `variant(T&&)`) is drained only here, and its block-scope
    // `using J = alt_t<T, Ts...>;` named an instance nothing requested.
    // The index is empty: a head in an instance body is pinned to its
    // alias template (#1496), which is all the expansion needs, and the
    // root's index is not rebuilt per drain (see the cache above). The
    // expansions live as long as the queue that points into them.
    const std::unordered_map<std::string_view, const Node*> no_alias_index;
    std::vector<NodePtr> alias_expanded_storage;
    std::deque<Request> queue;
    // Seed: every registered instance whose body still has
    // unscanned nested TemplateIds. Restricted to fn-shape trees
    // (FuncDef/CtorDef/DtorDef variants) so cached class bodies
    // that downstream passes haven't normalised aren't re-walked
    // (`std::queue<int>` default-container shorthand regressed
    // when class trees went through this).
    for (const auto& entry : registry.entries()) {
        if (!entry || entry->pruned || !entry->tree
            || (entry->scan_done && !entry->scan_waits_for_locals)) {
            continue;
        }
        const NodeKind k = entry->tree->kind;
        const bool is_fn_shape =
            k == NodeKind::FuncDef
            || k == NodeKind::FuncDecl
            || k == NodeKind::CtorDef
            || k == NodeKind::CtorDecl
            || k == NodeKind::DtorDef
            || k == NodeKind::DtorDecl;
        if (!is_fn_shape) continue;
        entry->scan_done = true;
        drop_discarded_arms(*entry, st);
        scan_body_for_requests(*entry, templates, depth + 1, queue, st, &no_alias_index, &alias_expanded_storage);
    }
    // #2141 — requests a previous pass could not key yet.
    for (auto& d : registry.deferred_requests()) {
        const Node* tid = d.template_id.get();
        queue.push_back(Request{d.template_decl, tid,
                                std::move(d.template_id), d.depth});
    }
    registry.deferred_requests().clear();
    int drained = 0;   // #2141 — progress counter for the alias wait
    while (!queue.empty()) {
        Request req = std::move(queue.front());
        queue.pop_front();
        // #845 — same nested-arg default pre-fill as the main loop.
        if (req.template_id && req.template_id->children.size() >= 2
            && req.template_id->children[1]) {
            for (const auto& arg : req.template_id->children[1]->children) {
                if (arg) prefill_nested_arg_defaults(*arg, templates, st);
            }
        }
        // Default arguments of one function overload are never written
        // back as explicit arguments of the source call (#2267).
        NodePtr function_id;
        const Node* request_id = req.template_id;
        const Node* wrapped = template_wrapped_decl(*req.template_decl);
        if (wrapped && (wrapped->kind == NodeKind::FuncDef
                        || wrapped->kind == NodeKind::FuncDecl)) {
            function_id = deep_copy(*request_id);
            request_id = function_id.get();
        }
        DefaultFillScratch scratch{function_id.get()};
        // [temp.inst]/2 — the classes whose size a non-type argument reads
        // are instantiated here, and the argument is its value.
        const ClassInstancesForLayout sizes(registry, diagnostics);
        fold_nttp_args_reading_sizes(*req.template_decl, *request_id, st, registry.root_ast(),
                                     alias_expanded_storage);
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        if (!build_mapping(*req.template_decl, *request_id,
                            mapping, pack_mapping, st)) continue;
        // G1 — see the main queue loop above.
        if (fold_default_filled_nttp_args(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)
            | fold_args_asking_requirements(*req.template_decl, *request_id, st, registry.root_ast(), alias_expanded_storage)) {
            mapping.clear();
            pack_mapping.clear();
            if (!build_mapping(*req.template_decl, *request_id,
                                mapping, pack_mapping, st)) {
                continue;
            }
        }
        if (argument_has_no_verdict(*req.template_decl, *request_id, registry)) {
            wait_for_verdict(registry, req);
            continue;
        }
        // #1201 — a request root (see the main queue loop above).
        if (request_key_is_dependent(mapping, pack_mapping)) continue;
        std::vector<NodePtr> answered_arguments;
        // #2141 — the main loop's local-alias wait.
        if (const LocalAliasState las =
                mapping_local_decltype_alias_state(mapping, pack_mapping, st);
            las != LocalAliasState::None) {
            if (las == LocalAliasState::Dependent) continue;
            if (req.alias_waited_at != drained && !queue.empty()) {
                req.alias_waited_at = drained;
                queue.push_back(std::move(req));
                continue;
            }
            if (!local_decltype_alias_answerable(mapping, pack_mapping, st)) {
                defer_alias_request(registry, req);
                continue;
            }
            reduce_answered_arguments(mapping, st, answered_arguments);
        }
        bool spec_pick_waits = false;   // #3002 — see g_spec_pick_wait_out
        bool spec_pick_asks = false;
        if (req.spec_waited_at != drained && !queue.empty()) {
            g_spec_pick_wait_out = &spec_pick_waits;
        } else {
            g_spec_pick_asks_out = &spec_pick_asks;
            g_spec_pick_pass_follows = drained > 0;
        }
        Instance* sub = materialize_one(*req.template_decl, mapping,
                                          pack_mapping, st, registry,
                                          diagnostics, req.depth, max_depth);
        g_spec_pick_wait_out = g_spec_pick_asks_out = nullptr;
        if (spec_pick_waits) {
            req.spec_waited_at = drained;
            queue.push_back(std::move(req));
            continue;
        }
        if (spec_pick_asks) {
            defer_alias_request(registry, req, "unanswered-constraint");
            continue;
        }
        if (sub) ++drained;
        if (!sub || sub->pruned) continue;
        if (sub->scan_done) continue;
        sub->scan_done = true;
        drop_discarded_arms(*sub, st);
        scan_body_for_requests(*sub, templates, req.depth + 1, queue, st, &no_alias_index, &alias_expanded_storage);
    }
}

namespace {
thread_local InstanceRegistry* g_layout_registry = nullptr;
thread_local Diagnostics* g_layout_diagnostics = nullptr;
}  // namespace

static long operands_in(const Node& n) {
    long count = n.kind == NodeKind::NoexceptExpr || n.kind == NodeKind::RequiresExpr;
    for (const auto& c : n.children) if (c) count += operands_in(*c);
    return count;
}

bool refold_waiting_instances(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics, bool* decided) {
    if (!registry.root_ast()) return false;
    const ClassInstancesForLayout sizes(registry, diagnostics);
    const semantics::FoldMapWindow fold_maps(st, "refold_waiting_instances");
    bool waiting = false;
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        Instance* const inst = registry.entries()[i].get();
        if (!inst || inst->pruned || !inst->tree || !inst->awaits_variable_pick) continue;
        const long no_verdict = semantics::variable_picks_without_a_verdict();
        const long no_type = semantics::arguments_without_a_type();
        const long operands = operands_in(*inst->tree);
        fold_nttp_args_in_instance_body(*inst->tree, st, registry.root_ast());
        if (operands_in(*inst->tree) != operands) {
            inst->scan_done = false;   // `Bo<noexcept(e)>` is `Bo<true>` now, which is to be made
            if (decided) *decided = true;
        }
        semantics::materialize_var_template_objects_in(*inst->tree, st, registry.root_ast());
        semantics::fold_variable_templates_in(*inst->tree, {registry.root_ast()}, &st);
        complete_array_bounds_in_instance(st, *inst->tree);
        const bool no_pick = semantics::variable_picks_without_a_verdict() != no_verdict;
        inst->awaits_variable_pick = no_pick || semantics::arguments_without_a_type() != no_type;
        waiting |= no_pick;
    }
    return waiting;
}

ClassInstancesForLayout::ClassInstancesForLayout(InstanceRegistry& registry,
                                                 Diagnostics& diagnostics)
    : prev_registry_(g_layout_registry), prev_diagnostics_(g_layout_diagnostics) {
    g_layout_registry = &registry;
    g_layout_diagnostics = &diagnostics;
}

ClassInstancesForLayout::~ClassInstancesForLayout() {
    g_layout_registry = prev_registry_;
    g_layout_diagnostics = prev_diagnostics_;
}

namespace {
// The class template-id `id` as a request for its instance files it: defaults filled, their values put in.
struct RequestedClass {
    const Node* decl = nullptr;   // null: no class template, or an argument is not known
    NodePtr id;
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    DefaultFillScratch scratch{nullptr};
};

void read_requested_class(const Node& template_id, SymbolTable& st, const InstanceRegistry& registry,
                          RequestedClass& out) {
    const Node* id = &template_id;
    if (id->kind == NodeKind::QualifiedName && !id->children.empty()) id = id->children.back().get();
    if (!id || id->kind != NodeKind::TemplateId || id->children.size() < 2 || !id->children[0]
        || !id->children[1] || !args_are_concrete(*id)) return;
    const Declaration* primary = class_template_primary(*id->children[0]);
    const Node* decl = primary ? primary->template_decl_node : nullptr;
    const Node* cls = decl ? template_wrapped_decl(*decl) : nullptr;
    if (!cls || cls->kind != NodeKind::ClassDecl || request_needs_outer_instance(*decl, st)) return;
    out.id = deep_copy(*id);
    out.scratch.root = out.id.get();
    if (!build_mapping(*decl, *out.id, out.mapping, out.packs, st)) return;
    std::vector<NodePtr> replaced;
    if (fold_default_filled_nttp_args(*decl, *out.id, st, registry.root_ast(), replaced)
        | fold_args_asking_requirements(*decl, *out.id, st, registry.root_ast(), replaced)) {
        out.mapping.clear();
        out.packs.clear();
        if (!build_mapping(*decl, *out.id, out.mapping, out.packs, st)) return;
    }
    if (!request_key_is_dependent(out.mapping, out.packs)) out.decl = decl;
}
}  // namespace

const Declaration* class_instance_for_layout(const Node& template_id, SymbolTable& st) {
    // A size that needs a larger class of the same template, and so on.
    constexpr int kMaxNested = 64;
    if (!g_layout_registry || g_layout_instances_deep >= kMaxNested) return nullptr;
    RequestedClass asked;
    read_requested_class(template_id, st, *g_layout_registry, asked);
    if (!asked.decl) return nullptr;
    if (argument_has_no_verdict(*asked.decl, *asked.id, *g_layout_registry)) {
        note_class_request_waited_for();
        return nullptr;
    }
    struct Deeper {
        Deeper() { ++g_layout_instances_deep; }
        ~Deeper() { --g_layout_instances_deep; }
    } deeper;
    return instantiate_on_demand(*asked.decl, asked.mapping, asked.packs, st, *g_layout_registry,
                                 *g_layout_diagnostics, g_layout_instances_deep);
}

const Declaration* class_instance_with_default_values(const Node& template_id, SymbolTable& st,
                                                      const InstanceRegistry& registry) {
    // The value of a default can ask for the class whose argument it is.
    constexpr int kMaxNested = 4;
    static thread_local int deep = 0;
    if (deep >= kMaxNested || template_id.kind != NodeKind::TemplateId || template_id.children.size() < 2
        || !template_id.children[0] || !template_id.children[1]) return nullptr;
    const Declaration* const primary = class_template_primary(*template_id.children[0]);
    const Node* const params = primary && primary->template_decl_node && !primary->template_decl_node->children.empty()
        ? primary->template_decl_node->children[0].get() : nullptr;
    bool computed = false;
    for (std::size_t i = template_id.children[1]->children.size(); params && i < params->children.size(); ++i) {
        const Node* const p = params->children[i].get();
        const Node* const value = p && p->kind == NodeKind::TemplateNonTypeParam ? ast_helpers::template_param_default(*p) : nullptr;
        computed |= value && holds_template_id(*value);
    }
    if (!computed) return nullptr;
    struct Deeper {
        Deeper() { ++deep; }
        ~Deeper() { --deep; }
    } deeper;
    RequestedClass asked;
    read_requested_class(template_id, st, registry, asked);
    return asked.decl ? find_existing_instance(*asked.decl, asked.mapping, asked.packs, nullptr, st, registry) : nullptr;
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth) {
    SubstitutionPackMap empty_pack;
    return instantiate_on_demand(template_decl, mapping, empty_pack, st,
                                  registry, diagnostics, depth, max_depth);
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth) {
    Instance* inst = materialize_one(template_decl, mapping, pack_mapping, st,
                                      registry, diagnostics,
                                      depth, max_depth);
    if (!inst) return nullptr;
    if (inst->pruned) return nullptr;
    if (inst->bare_name_alias) return inst->bare_name_alias;
    return inst->decl;
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    const Declaration* outer_class_inst,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth,
                                    bool* asks_for_class) {
    g_spec_pick_asks_out = asks_for_class;
    Instance* inst = materialize_one(template_decl, mapping, pack_mapping, st,
                                      registry, diagnostics,
                                      depth, max_depth,
                                      outer_class_inst);
    g_spec_pick_asks_out = nullptr;
    if (!inst) return nullptr;
    if (inst->pruned) return nullptr;
    if (inst->bare_name_alias) return inst->bare_name_alias;
    return inst->decl;
}

const Declaration* find_existing_instance(
        const Node& template_decl,
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping,
        const Declaration* outer_class_inst,
        SymbolTable& st,
        const InstanceRegistry& registry) {
    // A still-dependent mapping has no key to look up (#1201: the
    // question every request site asks first).
    if (request_key_is_dependent(mapping, pack_mapping)) return nullptr;
    // The find-only path never mutates the registry (it returns at the
    // `find_for_template` probe) and its diagnostics are refusals of a
    // request nobody is making: a local sink drops them.
    Diagnostics quiet;
    Instance* inst = materialize_one(
        template_decl, mapping, pack_mapping, st,
        const_cast<InstanceRegistry&>(registry), quiet,
        /*depth=*/1, /*max_depth=*/1024, outer_class_inst,
        /*find_only=*/true);
    if (!inst || inst->pruned) return nullptr;
    if (inst->bare_name_alias) return inst->bare_name_alias;
    return inst->decl;
}

void print_instances(const InstanceRegistry& registry, std::ostream& out) {
    // Successful instances first, then the SFINAE-pruned ones so the
    // healthy-instance section of the dump stays uncluttered.
    for (const auto& entry : registry.entries()) {
        if (entry->pruned) continue;
        out << "== Instance: " << entry->name << " ==\n";
        print_ast(*entry->tree, out);
        out << '\n';
    }
    for (const auto& entry : registry.entries()) {
        if (!entry->pruned) continue;
        out << "== Pruned: " << entry->name << " ==\n";
        print_ast(*entry->tree, out);
        out << '\n';
    }
}

static bool holds_packs_of_two_lengths(const Node& n) {
    return n.pack_length_mismatch || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) {
        return c && holds_packs_of_two_lengths(*c);
    });
}

// The same explicit(condition) answer is needed before overload viability
// and after materialization; the primary's conservative bit is not final.
bool template_specialization_is_explicit(const Node& td, bool written_explicit,
        const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
        SymbolTable& st, const Scope* scope, bool* undecided) {
    const auto& ti = st.target_info();
    if (!written_explicit) return false;
    for (const auto& child : td.children) {
        for (const Node* mods = child.get(); mods && mods->kind == NodeKind::DeclModifierList;
             mods = mods->children.empty() ? nullptr : mods->children.back().get()) {
            for (std::size_t k = 0; k + 2 < mods->children.size(); ++k) {
                const Node* kw = mods->children[k].get();
                const Node* cond = mods->children[k + 1].get();
                if (!kw || kw->kind != NodeKind::TokenKw || kw->keyword_id != KeywordId::Explicit || !cond)
                    continue;
                auto result = substitute(*cond, mapping, packs, ti);
                if (!result.ok || !result.tree) continue;
                // `(is_same_v<U, T> && ...)` for packs of two lengths: there is no such
                // specialization ([temp.variadic]/8), and nothing to wait for.
                if (holds_packs_of_two_lengths(*result.tree)) return true;
                if (semantics::explicit_condition_is_false(*result.tree, ti)) return false;
                const Node* expression = result.tree.get();
                while ((expression->kind == NodeKind::ParenExpr
                        || expression->kind == NodeKind::ParenGroup)
                       && expression->children.size() == 1 && expression->children[0])
                    expression = expression->children[0].get();
                auto value = evaluate_constraint(*expression, {}, {}, st, scope);
                if (value.undecided)
                    if (const auto v = condition_with_all_templates(*expression, st, scope)) value = {*v, nullptr};
                if (value.undecided && undecided) *undecided = true;
                if (!value.undecided && !value.satisfied) return false;
            }
        }
    }
    return true;
}

const Node* instance_argument_list(const Declaration& inst,
                                   const InstanceRegistry* registry) {
    // Auto-generated instances (`vector<P>` from `vector<P> v;`)
    // don't have `specialization_args` set — only user-declared
    // explicit / partial specs do. Fall back to the Instance's
    // stashed `synth_args_tree` from the original materialisation.
    if (inst.specialization_args || !registry) return inst.specialization_args;
    for (const auto& other : registry->entries()) {
        if (other && !other->pruned && other->decl == &inst
            && other->synth_args_tree) {
            return other->synth_args_tree.get();
        }
    }
    return nullptr;
}

void augment_class_template_bindings(const Declaration* outer_class_inst,
        SubstitutionMap& effective_mapping, SubstitutionPackMap& effective_pack_mapping,
        std::vector<NodePtr>& outer_binding_storage, SymbolTable& st,
        const InstanceRegistry* registry) {
    if (outer_class_inst && outer_class_inst->specialization_of) {
        const Declaration* outer_primary = outer_class_inst->specialization_of;
        const Node* outer_tdecl = outer_primary->template_decl_node;
        const Node* outer_args =
            instance_argument_list(*outer_class_inst, registry);
        if (outer_tdecl
            && outer_tdecl->kind == NodeKind::TemplateDecl
            && !outer_tdecl->children.empty()
            && outer_tdecl->children[0]
            && outer_tdecl->children[0]->kind == NodeKind::TemplateParamList
            && outer_args
            && outer_args->kind == NodeKind::TemplateArgList) {
            // The members of an instance of a partial specialization are written
            // in its parameters: `O` of `Q<O*>` is `char` for `Q<char*>`.
            if (!outer_class_inst->template_decl_node && !st.specializations_of(outer_primary).empty()) {
                std::vector<const Node*> requested;
                for (const auto& a : outer_args->children) requested.push_back(a.get());
                EnclosingInstance around;
                if (const Scope* s = class_scope_around(outer_class_inst->owning_scope))
                    around.instance = s->owning_decl;
                SpecMatch m = select_specialization(st, *outer_primary, requested, around);
                if (m.spec && !(m.spec_mapping.empty() && m.spec_pack_mapping.empty())) {
                    for (const auto& [name, arg] : m.spec_mapping)
                        if (!effective_pack_mapping.count(name)) effective_mapping.emplace(name, arg);
                    for (const auto& [name, args] : m.spec_pack_mapping)
                        if (!effective_mapping.count(name)) effective_pack_mapping.emplace(name, args);
                    std::move(m.mapping_storage.begin(), m.mapping_storage.end(),
                              std::back_inserter(outer_binding_storage));
                    return;
                }
            }
            // #2127 — the outer instance's arguments are bound by
            // `build_mapping`, the builder that filed the outer instance
            // itself (and, through its substituted class body, the
            // member templates the member-call route picks — CB-106):
            // head / PACK / tail by [temp.arg]/1's layout. The
            // positional loop this replaced paired a PACK parameter
            // (`template<class... Types> struct V`) with the FIRST
            // argument alone, in the value map, so a member template
            // picked from the PRIMARY — every operator template
            // `try_member_operator` ranks there, `x = 7L` — substituted
            // `is_alt<T, Types...>` as `is_alt<long, PackExpansion(int)>`
            // and the qualified name never resolved (an empty pack left
            // `Types...` unexpanded altogether). The arguments are
            // deep-copied into a TemplateId this function owns, so the
            // builder's default fill (a short explicit-specialisation
            // list) never touches the instance's own list. A name the
            // member template binds itself is never overridden, and
            // an UNNAMED outer parameter binds nothing here (its
            // per-position synthetic key belongs to the list it was
            // built for — the inner template keys its own the same
            // way).
            auto outer_tid = std::make_unique<Node>();
            outer_tid->kind = NodeKind::TemplateId;
            auto outer_head = std::make_unique<Node>();
            outer_head->kind = NodeKind::NameRef;
            outer_head->text = outer_primary->name;
            outer_tid->children.push_back(std::move(outer_head));
            outer_tid->children.push_back(deep_copy(*outer_args));
            SubstitutionMap outer_map;
            SubstitutionPackMap outer_packs;
            (void)build_mapping(*outer_tdecl, *outer_tid, outer_map,
                                outer_packs, st);
            for (const auto& tp : outer_tdecl->children[0]->children) {
                if (!tp) continue;
                const Node* name_node =
                    ast_helpers::template_param_name_node(*tp);
                if (!name_node) continue;
                const std::string_view nm = name_node->text;
                if (effective_mapping.count(nm)
                    || effective_pack_mapping.count(nm)) {
                    continue;
                }
                if (tp->is_pack) {
                    auto pit = outer_packs.find(nm);
                    if (pit != outer_packs.end()) {
                        effective_pack_mapping[nm] = pit->second;
                    }
                    continue;
                }
                auto it = outer_map.find(nm);
                if (it != outer_map.end() && it->second) {
                    effective_mapping[nm] = it->second;
                }
            }
            outer_binding_storage.push_back(std::move(outer_tid));
        }
    }
}
