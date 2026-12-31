// Overload resolution: operator expressions (`resolve_operator`, `try_member_operator`) and literal
// suffixes (`resolve_udl`).
// The other files of the resolver: docs/maps/resolve.md.

#include "semantics/overload_internal.h"

#include "semantics/aggregate.h"
#include "semantics/operand_validity.h"

// Punctuator → operator-function name. Returns empty for puncts
// that aren't overloadable operators (matches the slice-8 operator-
// name rule). Declared in overload.h (w118 r4: deduce_operators.cpp shares it).
std::string_view op_name_for_punct(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Plus:           return "operator+";
        case PunctuatorId::Minus:          return "operator-";
        case PunctuatorId::Star:           return "operator*";
        case PunctuatorId::Slash:          return "operator/";
        case PunctuatorId::Percent:        return "operator%";
        case PunctuatorId::Amp:            return "operator&";
        case PunctuatorId::Pipe:           return "operator|";
        case PunctuatorId::Caret:          return "operator^";
        case PunctuatorId::Tilde:          return "operator~";
        case PunctuatorId::LogicalNot:     return "operator!";
        case PunctuatorId::Assign:         return "operator=";
        case PunctuatorId::Less:           return "operator<";
        case PunctuatorId::Greater:        return "operator>";
        case PunctuatorId::Equal:          return "operator==";
        case PunctuatorId::NotEqual:       return "operator!=";
        case PunctuatorId::LessEqual:      return "operator<=";
        case PunctuatorId::GreaterEqual:   return "operator>=";
        case PunctuatorId::Spaceship:      return "operator<=>";
        case PunctuatorId::LogicalAnd:     return "operator&&";
        case PunctuatorId::LogicalOr:      return "operator||";
        case PunctuatorId::LeftShift:      return "operator<<";
        case PunctuatorId::RightShift:     return "operator>>";
        case PunctuatorId::PlusAssign:     return "operator+=";
        case PunctuatorId::MinusAssign:    return "operator-=";
        case PunctuatorId::StarAssign:     return "operator*=";
        case PunctuatorId::SlashAssign:    return "operator/=";
        case PunctuatorId::PercentAssign:  return "operator%=";
        case PunctuatorId::AmpAssign:      return "operator&=";
        case PunctuatorId::PipeAssign:     return "operator|=";
        case PunctuatorId::CaretAssign:    return "operator^=";
        case PunctuatorId::LeftShiftAssign: return "operator<<=";
        case PunctuatorId::RightShiftAssign: return "operator>>=";
        case PunctuatorId::PlusPlus:       return "operator++";
        case PunctuatorId::MinusMinus:     return "operator--";
        case PunctuatorId::Arrow:          return "operator->";
        case PunctuatorId::ArrowStar:      return "operator->*";
        case PunctuatorId::Comma:          return "operator,";
        default:                           return {};
    }
}

namespace overload_internal {

// Is the operand's static type a class (`struct`/`class`) rather
// than a builtin? Used by the C++20 `!=` rewrite to skip the
// `operator==` retry for `int != int` and other builtin pairs
// where the standard's rewrite doesn't apply.
// `registry` is optional but load-bearing for an operand that is a
// member call on a class-template INSTANCE (`r.begin()`): only the
// structural registry match inside `infer_type` can name the receiver
// class, so without it the inferred type is null, the operand reads as
// non-class, and every user-defined / rewritten candidate path below is
// skipped — `r.begin() == r.end()` silently degraded to a built-in
// struct comparison (#971).
bool operand_is_class_typed(const Node& expr, SymbolTable& st,
                             const Scope* scope,
                             const InstanceRegistry* registry) {
    NodePtr hold;
    const Node* t = infer_type_memo(expr, st, scope, registry, hold);
    if (!t) return false;
    const Node* probe = t;
    // Peel `ReferenceType` / `QualifiedType` wrappers to reach
    // the leaf NameRef / TemplateId / BuiltinType.
    while (probe
           && (probe->kind == NodeKind::ReferenceType
                || probe->kind == NodeKind::QualifiedType
                || probe->kind == NodeKind::PointerType)) {
        if (probe->children.empty() || !probe->children[0]) return false;
        probe = probe->children[0].get();
    }
    if (!probe) return false;
    if (probe->kind == NodeKind::BuiltinType) return false;
    if (probe->kind != NodeKind::NameRef
        && probe->kind != NodeKind::TemplateId
        && probe->kind != NodeKind::QualifiedName) return false;
    // For NameRef / QualifiedName resolve via lookup and check
    // the Declaration's kind. TemplateId we accept as class-typed
    // (it's almost always a class template instance — the picker
    // can still filter mismatched candidates later).
    if (probe->kind == NodeKind::TemplateId) return true;
    // CB-67: a class-scope `using` alias (`using reverse_iterator =
    // std::reverse_iterator<iterator>;` inside `array<T, N>`) gets
    // returned from `auto rb = a.rbegin();` as a bare NameRef whose
    // text is the alias name. The name isn't visible at the
    // outer call site, so ordinary lookup misses; but the deep-
    // copied NameRef still carries the alias's `resolved_decl`
    // pin pointing at the `UsingAliasDecl`. When that alias's
    // target is itself a class-template (TemplateId), honor the
    // pin without going through ordinary lookup. Narrow to this
    // exact shape — broader peeling (e.g. recognising any
    // resolved Type Decl as class-typed) widens the predicate
    // and trips the resolver on `optional<int> <=> std::nullopt`.
    if (probe->kind == NodeKind::NameRef
        && probe->resolved_decl
        && probe->resolved_decl->ast_node
        && probe->resolved_decl->ast_node->kind
                == NodeKind::UsingAliasDecl) {
        const Node& ad = *probe->resolved_decl->ast_node;
        if (ad.children.size() >= 2 && ad.children[1]
            && ad.children[1]->kind == NodeKind::TemplateId) {
            return true;
        }
        // `using List = std::list<T>; using iterator = typename List::iterator;`
        if (ad.children.size() >= 2 && ad.children[1]
            && ad.children[1]->kind == NodeKind::QualifiedName) {
            const Declaration* const named = class_decl_for_type(*probe, st, scope, registry);
            if (named && named->kind == DeclKind::Type) return true;
        }
    }
    // Auto-deduction may stash a NameRef whose `resolved_decl` is
    // pinned to a nested ClassDecl (e.g. `auto it = w.begin()`
    // where `begin` returns the inner `iterator` class of a class
    // template). At the call site `iterator` isn't visible via
    // ordinary lookup — it's nested inside the template instance —
    // so the path-based lookup below would miss. Honor the pin
    // directly when it points at a class. CB-205 follow-on:
    // without this, `it != e` skips the `!=` → `==` rewrite at
    // line 4127 and silently degrades to a bitwise BinaryOp Ne on
    // structs, breaking every view-iterator `while (it != e)`.
    if (probe->kind == NodeKind::NameRef
        && probe->resolved_decl
        && probe->resolved_decl->ast_node
        && probe->resolved_decl->ast_node->kind
                == NodeKind::ClassDecl) {
        return true;
    }
    std::vector<std::string_view> path;
    if (probe->kind == NodeKind::NameRef) {
        path.push_back(probe->text);
    } else {
        for (const auto& c : probe->children) {
            if (c->kind != NodeKind::NameRef) return false;
            path.push_back(c->text);
        }
    }
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return false;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type) return true;
    }
    return false;
}

}  // namespace overload_internal

// See overload.h.
const Declaration* member_in_instance(const Node& name, SymbolTable& st, const Scope* scope) {
    const NodePtr whole = member_asked_in_instance(name);
    if (!whole) return nullptr;
    if (const Declaration* const type = resolve_qname_member(*whole, st, scope)) return type;
    // A member of a class in the instance, or an enumerator.
    const Node* const leaf = whole->children.back().get();
    if (!leaf || leaf->kind != NodeKind::NameRef) return nullptr;
    const std::string_view text = leaf->text;
    whole->children.pop_back();
    const NodePtr owner = whole->children.size() > 1 ? deep_copy(*whole) : deep_copy(*whole->children[0]);
    const Declaration* of = class_instance_for_type(*owner, st, scope, st.instance_registry());
    if (!of) of = enum_decl_of_type_node(owner.get(), false, st, scope);
    const Scope* in = of ? of->introduced_scope : nullptr;
    if (in && in->kind == ScopeKind::TemplateParams) {
        for (const Scope* const c : in->children)
            if (c && c->kind == ScopeKind::Class) { in = c; break; }
    }
    const auto* const found = in ? in->find_direct(text) : nullptr;
    return found && found->size() == 1 ? found->front() : nullptr;
}

namespace overload_internal {
namespace {

// c2-r2 — true when `expr`'s type is provably an ENUMERATION (seen
// through references and cv): the one class-or-enumeration operand
// kind whose operators all have a built-in reading ([over.built]:
// the operand promotes). Unknown / unresolvable → false.
bool operand_is_enum_typed(const Node& expr, SymbolTable& st,
                           const Scope* scope,
                           const InstanceRegistry* registry) {
    NodePtr hold;
    const Node* t = infer_type_memo(expr, st, scope, registry, hold);
    if (!t) return false;
    const Node* probe = t;
    while (probe
           && (probe->kind == NodeKind::ReferenceType
               || probe->kind == NodeKind::QualifiedType)) {
        if (probe->children.empty() || !probe->children[0]) return false;
        probe = probe->children[0].get();
    }
    if (!probe) return false;
    if (probe->kind != NodeKind::NameRef
        && probe->kind != NodeKind::QualifiedName) return false;
    if (probe->resolved_decl && probe->resolved_decl->ast_node) {
        return probe->resolved_decl->ast_node->kind == NodeKind::EnumDecl;
    }
    std::vector<std::string_view> path;
    if (probe->kind == NodeKind::NameRef) {
        path.push_back(probe->text);
    } else {
        for (const auto& c : probe->children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
            path.push_back(c->text);
        }
    }
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return false;
    for (const Declaration* d : res.candidates) {
        if (d->kind == DeclKind::Type && d->ast_node
            && d->ast_node->kind == NodeKind::EnumDecl) {
            return true;
        }
    }
    return false;
}

}  // namespace

// #2906 — is the member `d` of a class-template INSTANCE proven not
// viable for the explicit `args` (`arg_types` the ranker's types,
// parallel)? An unsatisfied associated constraint
// (`constraints_proven_unsatisfied`), the shared S4 proof
// (`candidate_provably_nonviable`: too many arguments, a written type
// that cannot bind), plus one arm that proof does not read because it
// takes only non-template written types: an argument that is a PROVEN lvalue
// of the very class an rvalue-reference parameter refers to
// ([dcl.init.ref]/5.4.4 — a reference-related initializer of an rvalue
// reference shall not be an lvalue; no conversion function is
// considered, /5.3 requires the types to be unrelated). Silence is
// never "viable". #2906 B2 — shared by the operator path
// (`try_member_operator`) and the explicit member call
// (`note_unviable_member_call`). `why` receives the reason in words;
// `by_constraint_only` is set when the associated constraints are the
// ONLY proof (every argument could bind its parameter).
bool instance_member_proven_unviable(
        const Declaration& d, const std::vector<const Node*>& args,
        const std::vector<NodePtr>& arg_types, SymbolTable& st,
        const Scope* scope, std::string* why_out,
        bool* by_constraint_only) {
    if (by_constraint_only) *by_constraint_only = false;
    std::string why;
    if (candidate_provably_nonviable(d, args, arg_types, st, scope, why)) {
        if (why_out) *why_out = std::move(why);
        return true;
    }
    auto constraint_proof = [&] {
        if (!constraints_proven_unsatisfied(d, st, scope)) return false;
        if (why_out) {
            *why_out = "its associated constraints are not satisfied";
        }
        if (by_constraint_only) *by_constraint_only = true;
        return true;
    };
    if (d.kind != DeclKind::Function || d.is_template
        || arg_types.size() != args.size()) {
        return constraint_proof();
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* pt = param_type_at(d, static_cast<int>(i));
        const Node* at = arg_types[i].get();
        if (!pt || !at || !args[i]) continue;
        if (pt->kind != NodeKind::ReferenceType
            || pt->punct_id != PunctuatorId::LogicalAnd
            || pt->children.empty() || !pt->children[0]) {
            continue;
        }
        if (tree_has_dependent_name_ref(*pt) || tree_has_dependent_name_ref(*at)
            || tree_has_dependent_name_ref(*args[i])) {
            continue;
        }
        const Node& referent = strip_cv_ref(*pt->children[0]);
        const Node& arg_t = strip_cv_ref(*at);
        if (!type_names_class_directly(referent)
            || !type_names_class_directly(arg_t)) {
            continue;
        }
        // Reference-related ([dcl.init.ref]/4): the same class, or a
        // class the argument's class provably derives from.
        if (!same_canonical_type(referent, arg_t, st.target_info())) {
            const Declaration* da = class_decl_of_type(arg_t, st, scope);
            std::unordered_set<const Declaration*> seen;
            if (!da || !derives_from_spelled_base(da, referent, st, 0, seen)) {
                continue;
            }
        }
        if (arg_category(*args[i], at, st, scope) != refbind::Category::LValue
            || !lvalue_proven_for_verdict(*args[i], st, scope)) {
            continue;
        }
        if (why_out) {
            *why_out = "argument " + std::to_string(i + 1)
                + " is an lvalue, which cannot bind its rvalue reference "
                  "parameter";
        }
        return true;
    }
    return constraint_proof();
}

namespace {

// Has the member function `d` an explicit object parameter ([dcl.fct]/6)?
static bool takes_an_explicit_object(const Declaration& d, const SymbolTable& st) {
    return st.has_explicit_object_functions() && d.kind == DeclKind::Function && d.ast_node && d.owning_scope
        && d.owning_scope->kind == ScopeKind::Class && ast_helpers::has_explicit_object_parameter(*d.ast_node);
}

// The functions with an explicit object parameter among the members `name` of the class of the
// operand `object`. They are called with every operand, as the non-members are
// ([over.match.funcs.general]/3).
static std::vector<const Declaration*> explicit_object_operators(const Node& object, std::string_view name,
                                                                 SymbolTable& st, const Scope* scope,
                                                                 const InstanceRegistry* registry) {
    if (!st.has_explicit_object_functions()) return {};
    const NodePtr type = infer_operand_type(object, st, scope, registry);
    if (!type) return {};
    const Declaration* const cls = class_decl_for_type(strip_cv_ref(*type), st, scope, registry);
    if (!cls || cls->kind != DeclKind::Type || cls->is_template || !cls->introduced_scope) return {};
    Node named;
    named.kind = NodeKind::NameRef;
    named.text = name;
    const ClassMembers members = class_member_lookup(*cls, named, st);
    std::vector<const Declaration*> out;
    // In an instance `using B<T>::operator++` names the function of the base's instance.
    std::vector<Declaration*> own;
    if (const Scope* const body = members.found && members.holder ? class_scope_of(*members.holder) : nullptr)
        class_own_member_set(body, name, own);
    for (const Declaration* d : own)
        if (d && takes_an_explicit_object(*d, st)) out.push_back(d);
    return out;
}

}  // namespace

// Has the class template `cls`, or a base of it, a base that only an instance names:
// `struct W : T`, `struct N : Skill<N<Skill>>` with a template template parameter?
static bool has_base_named_by_parameter(const Declaration& cls, int depth = 0) {
    const Node* def = cls.ast_node;
    if (def && def->kind == NodeKind::TemplateDecl) def = def->children.empty() ? nullptr : def->children.back().get();
    if (!def || def->kind != NodeKind::ClassDecl) return false;
    const auto named_by_parameter = [](const Node& n, auto&& self) -> bool {
        if (n.kind == NodeKind::NameRef) return n.is_dependent;
        // `Select<T>::type`, and an alias template that may stand for it.
        if (n.kind == NodeKind::QualifiedName) return tree_has_dependent_name_ref(n);
        if (n.kind == NodeKind::TemplateId) {
            const Node* const head = n.children.empty() ? nullptr : n.children[0].get();
            const Declaration* d = head ? head->resolved_decl : nullptr;
            if (head && !d && head->kind == NodeKind::QualifiedName && head->children.back())
                d = head->children.back()->resolved_decl;
            return head && (self(*head, self)
                            || (d && d->ast_node && d->ast_node->kind == NodeKind::UsingAliasDecl
                                && tree_has_dependent_name_ref(n)));
        }
        return (n.kind == NodeKind::BaseSpec || n.kind == NodeKind::PackExpansion || n.kind == NodeKind::BaseSpecList)
            && std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && self(*c, self); });
    };
    return std::any_of(def->children.begin(), def->children.end(), [&](const NodePtr& c) {
        return c && (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList)
            && named_by_parameter(*c, named_by_parameter);
    }) || (depth < 16 && std::any_of(cls.bases.begin(), cls.bases.end(), [&](const Declaration* b) {
        return b && has_base_named_by_parameter(*b, depth + 1);
    }));
}

const Declaration* try_member_operator(SymbolTable& st,
                                        const std::vector<const Node*>& args,
                                        const Scope* scope,
                                        std::string_view name,
                                        InstanceRegistry* registry,
                                        Diagnostics* diagnostics,
                                        PickProbe* outcome,
                                        const Declaration** selected,
                                        const InstanceRegistry* query_registry) {
    const InstanceRegistry* active_registry = registry ? registry : query_registry;
    if (selected) *selected = nullptr;
    if (args.empty()) return nullptr;
    // #971 — the active_registry is what lets `infer_type` name the receiver
    // class of a member call on a class-template INSTANCE, so a
    // prvalue receiver (`r.begin() == …`) reaches its class scope here
    // the same way an lvalue one does.
    NodePtr lhs_hold;
    const Node* lhs_type =
        infer_type_memo(*args[0], st, scope, active_registry, lhs_hold);
    if (!lhs_type) return nullptr;
    // Peel one ReferenceType / QualifiedType wrapper — `v = u` where
    // `v` is `vector<int>&` (an lvalue param) should still find
    // `vector<int>::operator=`. Mirrors the peel in
    // `operand_is_class_typed` / `resolve_member_call`.
    const Node* probe = lhs_type;
    // time7 — the rest (member lookup, `pick_best`, materialisation) does
    // not see the site's memo; `lhs_type` stays owned by it meanwhile.
    OperandTypeMemoSuspend operand_memo_off;
    // Remember the receiver's cv-qualification while peeling — the
    // const/non-const member-overload narrowing below needs it.
    bool lhs_is_const = false;
    while (probe
           && (probe->kind == NodeKind::ReferenceType
                || probe->kind == NodeKind::QualifiedType)) {
        if (probe->kind == NodeKind::QualifiedType
            && probe->keyword_id == KeywordId::Const) {
            lhs_is_const = true;
        }
        if (probe->children.empty() || !probe->children[0]) return nullptr;
        probe = probe->children[0].get();
    }
    if (!probe) return nullptr;
    // Extract the lookup path. NameRef / QualifiedName direct;
    // TemplateId routes through its head (primary template name).
    // Mirrors `resolve_member_call`'s path-extraction so a templated
    // receiver (`vector<int>`) resolves into the primary class scope
    // just like a member-call would.
    // Canonicalize TemplateId components in the lookup path. For
    // `outer<int>::iter` the receiver-type AST is
    // `QualifiedName(TemplateId outer<int>, NameRef iter)`. Plain
    // NameRef extraction gives `["iter"]` (the TemplateId head is
    // skipped) — that misses the surrounding `outer<int>` instance
    // scope, so the lookup never lands on the nested class and the
    // member-operator search returns null. Spelling the TemplateId
    // canonically (`outer<int>`) lets `walk_chain` step into the
    // registered instance and find `iter` inside it. CB-81.
    std::vector<std::string_view> class_path;
    std::vector<std::string> owned_canonical;  // keep storage alive
    auto push_component = [&](const Node& n) -> bool {
        if (n.kind == NodeKind::NameRef) {
            class_path.push_back(n.text);
            return true;
        }
        if (n.kind == NodeKind::TemplateId) {
            std::string canon;
            if (!spell_tid_canonical(n, canon, st.target_info())) return false;
            owned_canonical.push_back(std::move(canon));
            class_path.push_back(st.intern(owned_canonical.back()));
            return true;
        }
        return false;
    };
    // #1235 — the operand's type name may be a type ALIAS (`using
    // NodePtr = std::unique_ptr<Node>;`). The looked-up Declaration is
    // then the alias, which carries no member scope, and this search
    // used to give up right here: `*ty` never pinned
    // `unique_ptr::operator*`, so the expression stayed UNTYPED and
    // `pick_best` declined every overload set with more than one
    // candidate — `canonical::spell(*ty, out)` in cpplet's own
    // instantiate.cpp was left unresolved. Chase the alias target and
    // retry, bounded, exactly like the #729 loop in
    // `resolve_member_call`. Names inside an alias's target are
    // written in the ALIAS'S OWN scope (`using string =
    // basic_string<...>` spells a bare `basic_string` only resolvable
    // from inside std), so each hop looks up from there.
    const Declaration* class_d = nullptr;
    Scope* lookup_from = const_cast<Scope*>(scope);
    // `View<int>::iterator<false>` is spelled `iterator<false>`, and where `*first` is written the word
    // `iterator` may be another name (`std::map::insert(InputIt, InputIt)`): the pinned head says which.
    const auto is_member_template = [](const Node& type) {
        if (type.kind != NodeKind::TemplateId || type.children.empty() || !type.children[0]) return false;
        const Declaration* const primary = class_template_primary(*type.children[0]);
        return primary && primary->owning_scope && primary->owning_scope->kind == ScopeKind::Class;
    };
    const Declaration* concrete_receiver = has_nested_template_head(*probe) || is_member_template(*probe)
        ? class_decl_for_type(*probe, st, scope, active_registry) : nullptr;
    if (concrete_receiver && !concrete_receiver->is_template
        && !concrete_receiver->is_dependent
        && scope_pred::is_class(concrete_receiver->introduced_scope))
        class_d = concrete_receiver;
    // #1910 — identity beats the name for a member class of a concrete
    // class: `g.q() = 5` with `G::Q q();` spelled `Q` names `G::Q`, not
    // a namespace-scope `::Q` the operator's scope sees. The by-name
    // lookup below found `::Q` first and the w31 retry from the
    // function's scope ran only on a MISS.
    if (!class_d) class_d = concrete_member_class_pin(*probe);
    if (!class_d) class_d = block_local_class_pin(*probe);
    if (!class_d) class_d = namespace_class_pin(*probe);
    // An alias Declaration — retarget `probe` at what it names and
    // go around. A TemplateId target also feeds the instance
    // lookup below, which is what lets `NodePtr` reach
    // `unique_ptr<Node>::operator*` rather than the primary's.
    const auto hop_alias = [&](const Declaration& d) -> bool {
        const Node* tgt = d.ast_node ? ast_helpers::alias_target_of(*d.ast_node) : nullptr;
        if (!tgt) return false;
        // Keep the cv-qualification the alias itself adds (`using CP =
        // const P;`) so the const/non-const member narrowing below
        // still sees a const receiver.
        for (const Node* q = tgt;
             q && (q->kind == NodeKind::ReferenceType
                    || q->kind == NodeKind::QualifiedType);
             q = q->children.empty() ? nullptr : q->children[0].get()) {
            if (q->kind == NodeKind::QualifiedType
                && q->keyword_id == KeywordId::Const) {
                lhs_is_const = true;
            }
        }
        probe = &strip_cv_ref(*tgt);
        if (d.owning_scope) lookup_from = const_cast<Scope*>(d.owning_scope);
        return true;
    };
    // Identity beats the name for an alias, at every hop (`alias_pin`).
    const auto follow_pinned_aliases = [&] {
        for (int hop = 0; hop < 8; ++hop) {
            const Declaration* pin = alias_pin(*probe);
            if (!pin || !means_one_type(*probe) || !hop_alias(*pin)) return;
        }
    };
    // The class that `type` names, where a lookup by name does not find it or finds a template.
    const auto take_class_of = [&](const Node& type, const Scope* from) {
        const Declaration* const cls = class_decl_for_type(type, st, from, active_registry);
        if (cls && !cls->is_template && !cls->is_dependent && scope_pred::is_class(cls->introduced_scope))
            class_d = concrete_receiver = cls;
    };
    // `View<V>::Iter<false>::value_type`, an alias over other names of `Iter`.
    if (!class_d && probe->kind == NodeKind::QualifiedName && alias_pin(*probe)) take_class_of(*probe, scope);
    if (!class_d) follow_pinned_aliases();
    // `using W = conditional_t<B, Row<V*>, int>;`: the class that the alias template with these arguments names.
    const Declaration* const head = probe->kind == NodeKind::TemplateId && !probe->children.empty() && probe->children[0]
        ? probe->children[0]->resolved_decl : nullptr;
    if (!class_d && head && head->ast_node && ast_helpers::alias_target_of(*head->ast_node)) take_class_of(*probe, lookup_from);
    for (int hop = 0; !class_d && hop < 4; ++hop) {
        class_path.clear();
        if (probe->kind == NodeKind::NameRef) {
            class_path.push_back(probe->text);
        } else if (probe->kind == NodeKind::QualifiedName) {
            // Multi-component qualified path. Try with TemplateId
            // components canonicalised first (CB-81 — needed for
            // `outer<int>::iter` to land on the nested instance). If
            // that path lookup fails, fall through to the legacy
            // single-component-of-head extraction so existing
            // single-step shapes (`n::size_type`) continue to resolve
            // through the primary-template path.
            for (const auto& c : probe->children) {
                if (!c) { class_path.clear(); break; }
                if (!push_component(*c)) { class_path.clear(); break; }
            }
        } else if (probe->kind == NodeKind::TemplateId
                   && !probe->children.empty()
                   && probe->children[0]) {
            // Plain TemplateId receiver (e.g. `vector<int>`). Use the
            // primary's bare name as the lookup key — mirrors
            // `resolve_member_call`. The picker handles the
            // template-vs-instance ranking when ordinary lookup lands
            // on the primary Type Decl.
            if (probe->children[0]->kind == NodeKind::NameRef) {
                class_path.push_back(probe->children[0]->text);
            } else if (probe->children[0]->kind
                           == NodeKind::QualifiedName) {
                for (const auto& c : probe->children[0]->children) {
                    if (c && c->kind == NodeKind::NameRef) {
                        class_path.push_back(c->text);
                    }
                }
            }
        }
        if (class_path.empty()) break;
        LookupRequest class_req;
        class_req.path = class_path;
        class_req.from_scope = lookup_from;
        class_req.kind = LookupKind::Ordinary;
        LookupResult class_res = lookup(st, class_req);
        class_d = nullptr;
        if (class_res.found_any() && !class_res.is_ambiguous) {
            for (const Declaration* d : class_res.candidates) {
                if (d && d->kind == DeclKind::Type) { class_d = d; break; }
            }
        }
        // w31 — the operand is a call of a MEMBER function (`b[2]`
        // pinned to `B<3>::operator[]`, `v.front()`) whose declared
        // return type `infer_type` hands back as written: a bare
        // `reference` names the member class of the function's OWN
        // class ([basic.lookup.general] — names in a member's
        // declarator are looked up in its class), not anything visible
        // at the operator. Retry from the function's scope, once, on
        // the first hop only (later hops already look up from the
        // alias's own scope). #1515 — the same holds for a NAMESPACE
        // function: `namespace n { S<char>& h(S<char>&); }` spells its
        // return type from inside `n`, so `n::h(s) << 2.5` (and every
        // `os << "s" << 2.5` whose first step is std's free
        // `operator<<` template) found no class at the operator and
        // silently lowered a built-in shift.
        if (!class_d && hop == 0 && args[0]->resolved_decl
            && args[0]->resolved_decl->kind == DeclKind::Function
            && args[0]->resolved_decl->owning_scope
            && (args[0]->resolved_decl->owning_scope->kind
                    == ScopeKind::Class
                || args[0]->resolved_decl->owning_scope->kind
                    == ScopeKind::Namespace)) {
            LookupRequest member_req = class_req;
            member_req.from_scope =
                const_cast<Scope*>(args[0]->resolved_decl->owning_scope);
            LookupResult member_res = lookup(st, member_req);
            if (member_res.found_any() && !member_res.is_ambiguous) {
                for (const Declaration* d : member_res.candidates) {
                    if (d && d->kind == DeclKind::Type) { class_d = d; break; }
                }
            }
            if (class_d) {
                lookup_from =
                    const_cast<Scope*>(args[0]->resolved_decl->owning_scope);
            }
        }
        // Fallback: when ordinary path lookup couldn't find the class
        // (the receiver type is a NameRef pinned to a nested Type
        // inside a class-template primary — `auto b = l.begin();`
        // deduces to the primary's `iter` since the instance
        // instantiates lazily), use the NameRef's `resolved_decl`
        // directly. CB-81 — without this the member-operator dispatch
        // falls through to a primitive struct comparison for any
        // nested-iterator type whose declaration site is inside a
        // class template body.
        if (!class_d
            && probe->kind == NodeKind::NameRef
            && probe->resolved_decl
            && probe->resolved_decl->kind == DeclKind::Type) {
            class_d = probe->resolved_decl;
        }
        if (!class_d && probe->kind == NodeKind::TemplateId) {
            // A deduced return type may retain its declaration's bare
            // template head (e.g. n::make() returns n::iterator<T>).
            // Its pinned type identity survives at a use outside n.
            concrete_receiver = class_decl_for_type(*probe, st, scope, active_registry);
            if (concrete_receiver && !concrete_receiver->is_template
                && !concrete_receiver->is_dependent
                && scope_pred::is_class(concrete_receiver->introduced_scope))
                class_d = concrete_receiver;
            // `ranges::subrange<int*>` as an alias of the class wrote it: the template, whose instance is found below.
            else if (concrete_receiver && concrete_receiver->is_template)
                class_d = std::exchange(concrete_receiver, nullptr);
        }
        if (!class_d) break;
        class_d = template_id_identity(*probe, class_d);
        if (class_d->introduced_scope) break;
        const Declaration* const alias = std::exchange(class_d, nullptr);
        if (!hop_alias(*alias)) break;
        follow_pinned_aliases();
    }
    if (!class_d) take_class_of(*lhs_type, scope);
    if (!class_d || !class_d->introduced_scope) return nullptr;
    // For class templates, `introduced_scope` is the TemplateParams
    // wrapper — the actual member scope is the Class child. Walk one
    // level down to land on the Class scope (mirrors
    // `resolve_member_call`).
    auto class_scope_of = [](const Declaration* cd) -> const Scope* {
        if (!cd || !cd->introduced_scope) return nullptr;
        const Scope* s = cd->introduced_scope;
        if (s->kind != ScopeKind::Class) {
            for (const Scope* c : s->children) {
                if (c && c->kind == ScopeKind::Class) return c;
            }
        }
        return s->kind == ScopeKind::Class ? s : nullptr;
    };
    // Member name lookup walks base classes: a derived instance whose
    // own scope lacks `operator<op>` inherits the base's. Search
    // breadth-first from the most-derived class and stop at the first
    // level that declares the name — derived hides base
    // ([class.member.lookup]). CB-167: `D : Base` with `Base::
    // operator==` and no `D::operator==` must still dispatch the base
    // operator instead of degrading to a default struct compare.
    // w59-r2 (#1515) — a class-template INSTANCE records each base
    // whose specifier names a template (`struct SS<C> : S<C>`) as that
    // template's PRIMARY (scope_builder's CB-211 approximation), so a
    // walk from the instance continued among the primary's members,
    // whose parameter types are still dependent. Its own ClassDecl
    // carries the SUBSTITUTED base specifier (`S<char>`): name the
    // base instance through it, and keep the recorded base when that
    // does not resolve. A primary's own walk is unchanged (its
    // specifiers are dependent).
    auto collect_member_fns =
        [&](const Declaration* root,
            std::vector<const Declaration*>& out) {
        std::unordered_set<const Node*> seen;
        std::vector<const Declaration*> level{root};
        std::unordered_set<const Declaration*> visited{root};
        bool declared = false;
        while (!level.empty() && out.empty() && !declared) {
            std::vector<const Declaration*> next;
            for (const Declaration* cd : level) {
                const Scope* cs = class_scope_of(cd);
                if (cs) {
                    // #2133 — the class's OWN set by the one producer
                    // member access and unqualified lookup read
                    // (lookup.h `class_own_member_set`), never the raw
                    // bucket: [over.match.oper]/3.1 takes the member
                    // candidates by qualified lookup of `operator@` in
                    // the class, so a using-declaration's operators
                    // join it ([namespace.udecl]/15 — own declarations
                    // first, so a same-signature derived member hides
                    // the base's), and a class-template base's
                    // using-declared operators are the base INSTANCE's.
                    // Read raw, an instance's bucket held `using
                    // Bs<T>::operator[]`'s PRIMARY entries, which the
                    // picker cannot score (dependent `this`), so
                    // `d[1]` bound the derived `operator[](double)`.
                    std::vector<Declaration*> own;
                    class_own_member_set(cs, name, own);
                    note_undecided_using(cs, name, *args[0], st.target_info());
                    for (const Declaration* d : own) {
                        if (d->kind != DeclKind::Function) continue;
                        if (d->ast_node
                            && !seen.insert(d->ast_node).second) continue;
                        // Its object is an argument: `explicit_object_operators`.
                        if (takes_an_explicit_object(*d, st)) { declared = true; continue; }
                        out.push_back(d);
                    }
                }
                // #2839 — every class declares a copy assignment
                // operator, implicitly when the user declares none
                // ([class.copy.assign]/2), so lookup of `operator=` in a
                // class always stops there and hides every base
                // `operator=`, a template included ([class.member.lookup],
                // [class.copy.assign]/8). A base's assignment reaches the
                // derived class only through a using-declaration, which
                // the class's own set above already holds.
                if (name == "operator=") continue;
                for (const Declaration* b : concrete_member_bases(cd, st, active_registry)) {
                    if (b && visited.insert(b).second) next.push_back(b);
                }
            }
            // #2935 / #2839 — every class DECLARES its own copy and move
            // assignment operators, implicitly when the user does not
            // ([class.copy.assign]/2, /4), so member lookup of
            // `operator=` always stops at the receiver's class and hides
            // every base `operator=` ([class.member.lookup]/4;
            // [class.copy.assign]/8's note), the template included. Only
            // a using-declaration brings a base's in (`class_own_member_
            // set` above, [namespace.udecl]/4). An empty own set means the
            // implicit copy / move assignment is the whole candidate set,
            // which every later phase reads from an UNPINNED `=`: `d = 3`
            // with `D(int)` is `d.operator=(D(3))`, `d = {}` assigns a
            // value-initialised `D`. Walking on ran `B::operator=(int)`.
            if (name == "operator=") break;
            level = std::move(next);
        }
    };
    // The materialised instance / explicit specialization behind a
    // TemplateId receiver — `complex<double>` is registered under its
    // canonical name in the primary's owning scope. Needed twice: as
    // a fallback member-lookup root here, and as the outer instance
    // `materialise_pick_with_outer` binds the winner into below.
    const Declaration* tid_inst = class_d == concrete_receiver
        && class_d->is_specialization ? class_d : nullptr;
    // #805 — the same instance, found through the active_registry instead of
    // the owning scope. See the note at its assignment below.
    const Declaration* registry_inst = nullptr;
    // `using W = Row<V*>;` in a class template, `Row<class I, class S = I>`: the class is `Row<int*, int*>`.
    const NodePtr completed = !tid_inst && probe->kind == NodeKind::TemplateId
        ? complete_defaulted_template_args(*probe, st.target_info()) : nullptr;
    if (completed) {
        semantics::evaluate_nttp_args_for_key_in(*completed, st);
        probe = completed.get();
    }
    if (!tid_inst && probe->kind == NodeKind::TemplateId
        && !probe->children.empty()
        && probe->children[0]
        && class_d->owning_scope) {
        std::string canon;
        if (spell_tid_canonical(*probe, canon, st.target_info())) {
            if (const auto* bucket =
                    class_d->owning_scope->find_direct(canon)) {
                for (Declaration* inst : *bucket) {
                    if (inst && inst->introduced_scope) {
                        tid_inst = inst;
                        break;
                    }
                }
            }
            // #805 — the scope-bucket probe above misses whenever the
            // receiver is spelled QUALIFIED (`std::map<int,int>`): the
            // canonical spelling then carries the `std::` prefix while
            // the active_registry entry is keyed on the bare template name.
            // Ask the active_registry directly, with the same bare-name retry
            // `resolve_member_call` uses for its CB-106 instance-scope
            // swap. Kept in a SEPARATE variable so every pre-existing
            // `tid_inst` consumer (the CB-107 empty-member_fns rescue,
            // the outer binding for `materialise_pick_with_outer`) sees
            // exactly what it saw before; only the #805 retry below
            // reads it, and only that retry may promote it.
            if (!tid_inst && active_registry) {
                const Instance* inst = active_registry->find(canon);
                if (!inst
                    && probe->children[0]->kind == NodeKind::QualifiedName
                    && !probe->children[0]->children.empty()
                    && probe->children[0]->children.back()) {
                    Node bare;
                    bare.kind = NodeKind::TemplateId;
                    auto leaf = std::make_unique<Node>();
                    leaf->kind = NodeKind::NameRef;
                    leaf->text = probe->children[0]->children.back()->text;
                    bare.children.push_back(std::move(leaf));
                    if (probe->children.size() >= 2 && probe->children[1]) {
                        bare.children.push_back(deep_copy(*probe->children[1]));
                    }
                    std::string bare_canon;
                    if (spell_tid_canonical(bare, bare_canon, st.target_info())) {
                        inst = active_registry->find(bare_canon);
                    }
                }
                if (inst && inst->decl && inst->decl->introduced_scope) {
                    registry_inst = inst->decl;
                }
            }
            // `Row<Base*>` with `using Base = conditional_t<C, const V, V>;`: filed under what the arguments name.
            if (!tid_inst && !registry_inst) registry_inst = class_template_instance_decl(*probe, class_d);
        }
    }
    // w31 — a receiver `Tmpl<args>` that an explicit / partial
    // specialisation matches is an object of THAT class, not of the
    // primary: the walk above landed on the primary's head, whose
    // members belong to a different class ([temp.spec.partial.general]/7).
    // `v[1] = true` on `vector<bool>` pinned the primary's `T&
    // operator[]`, so the `=` read a `bool&` LHS and stayed a builtin
    // assignment onto the `reference` proxy the instance really returns
    // (a trap). Root the search at the materialised instance when there
    // is one (its members carry the substituted types), else at the
    // specialisation's own pattern.
    if (probe->kind == NodeKind::TemplateId) {
        if (const Declaration* spec =
                specialization_for_template_id(st, *class_d, *probe)) {
            const Declaration* inst = tid_inst ? tid_inst : registry_inst;
            class_d = inst ? inst : spec;
            if (inst) tid_inst = inst;
        }
    }
    // `o << endl<char>` before `O<char>` has its members: which function that is depends on the type
    // of the parameter, and here it would be one of the template.
    if (!tid_inst && !registry_inst && class_d->template_decl_node
        && std::any_of(args.begin() + 1, args.end(), names_function_template)) return nullptr;
    std::vector<const Declaration*> member_fns;
    collect_member_fns(class_d, member_fns);
    // The lookup path above names the PRIMARY template, but a
    // user-written specialization (`template<> class complex<double>`)
    // declares its members on itself: the primary walk comes back
    // empty and member-operator dispatch bails out, leaving the
    // IR-layer picker to choose. That picker can rank CONCRETE member
    // overloads, but it cannot instantiate a member TEMPLATE — for
    // `complex<double> += complex<float>` it took the scalar
    // `operator+=(double)` and the compound assignment silently did
    // nothing. So retry from the materialised instance, and keep the
    // rescued set only when it actually contains a member template:
    // a concrete-only set is exactly what the IR layer already
    // handles, and re-ranking it here would change long-settled
    // picks (shared_ptr's copy-/move-assign pair among them).
    // CB-107 / #108.
    // The members of a base that the primary cannot name are no less than
    // its own: the walk from the primary did not see them.
    const Declaration* const instance = tid_inst ? tid_inst : registry_inst;
    if (member_fns.empty() && instance && instance != class_d) {
        std::vector<const Declaration*> from_inst;
        collect_member_fns(instance, from_inst);
        if ((tid_inst && std::any_of(from_inst.begin(), from_inst.end(), [](const Declaration* d) { return d->is_template; }))
            || (name != "operator=" && has_base_named_by_parameter(*class_d)))
            member_fns = std::move(from_inst);
    }
    if (member_fns.empty()) return nullptr;
    std::vector<const Node*> explicit_args(args.begin() + 1, args.end());
    // CB-198 — pass concrete + template member-operators to
    // `pick_best` together so per-arg conversion-rank decides.
    // The previous two-tier approach (concrete-only first; templates
    // only when no concrete exists) silently picked the copy-assign
    // `operator=(const T&)` over a `template<class U> operator=(U)`
    // even when the U-template was an exact match and the copy
    // required a user-defined-conversion sequence on the RHS
    // (`any = 2.5` going through `2.5 → any(double) → const any&`
    // instead of `template<U=double> operator=(double)`). `pick_best`
    // already prefers concrete over template at equal rank — so the
    // historical anchor case (`any = static_cast<any&&>(x)` picking
    // move-assign over a templated forwarding overload) still wins
    // through the tier partition.
    ObjectArg object;
    const bool object_known = expression_object_arg(*args[0], scope, object, &st);
    PickProbe member_probe;
    PickResult pick = pick_best(member_fns, explicit_args, st, scope, nullptr,
                                active_registry, &member_probe, object_known ? &object : nullptr,
                                outcome != nullptr);
    // When the full object cv/category is unknown, retain the older
    // type-only const tie-break. A known object was ranked above by
    // the same implicit-object rule as ordinary member calls (#2260).
    if (!object_known && !pick.concrete && !pick.template_decl
        && member_fns.size() > 1) {
        std::vector<const Declaration*> matched, fallback;
        for (const Declaration* d : member_fns) {
            if (d->is_const_method == lhs_is_const) matched.push_back(d);
            else if (d->is_const_method && !lhs_is_const) fallback.push_back(d);
        }
        const std::vector<const Declaration*>& narrowed =
            !matched.empty() ? matched : fallback;
        if (!narrowed.empty() && narrowed.size() < member_fns.size()) {
            pick = pick_best(narrowed, explicit_args, st, scope, nullptr, active_registry);
        }
    }
    // #805 — the walk above starts at the PRIMARY template, so a member
    // operator whose parameter type is the class template's own parameter
    // (`template<class K> struct Map { T& operator[](K); }` — exactly
    // `std::map::operator[]`) is scored with that parameter still
    // dependent: `conversion_rank(int, K)` is incompatible, `pick_best`
    // returns nothing, and the subscript never gets pinned. The enclosing
    // expression then can't type its operand either, so an outer
    // `o << m[k]` degrades to the BUILT-IN `<<` and silently vanishes.
    // `resolve_member_call` already handles this by re-rooting the member
    // search at the materialised instance (CB-106), whose members carry
    // substituted (`int`) parameter types. Do the same here, but ONLY on
    // the path where the primary produced no candidate at all: a set the
    // picker could rank stays ranked by it, so no settled pick moves.
    //
    // w59-r2 (#1515) — and on EVERY path when the receiver is a
    // class-template instance: the primary scores a member whose
    // parameter is spelled in the class's own parameters (`S<C>::
    // operator<<(Buf<C>*)`) against a DEPENDENT type — incompatible —
    // so a viable but worse member (`operator<<(const void*)`) won
    // alone: `os << in.rdbuf()` printed the buffer's ADDRESS
    // ([over.match.funcs]/1: the candidates are the members of the
    // receiver's class, i.e. of the specialization). One rule: rank
    // the instance's members, whose parameter types are substituted;
    // the primary's pick stands only when the instance ranks nothing.
    const Declaration* retry_root = tid_inst ? tid_inst : registry_inst;
    if (retry_root && retry_root != class_d) {
        std::vector<const Declaration*> from_inst;
        collect_member_fns(retry_root, from_inst);
        if (!from_inst.empty()) {
            PickProbe instance_probe;
            PickResult inst_pick =
                pick_best(from_inst, explicit_args, st, scope, nullptr, active_registry,
                          &instance_probe, object_known ? &object : nullptr,
                          outcome != nullptr);
            member_probe = std::move(instance_probe);
            // A concrete instance's proven ambiguity cannot fall back to
            // a primary whose dependent bases collapsed to one candidate.
            if (member_probe.ambiguous && !member_probe.undecided) {
                pick = PickResult{};
                tid_inst = retry_root;
            }
            if (!object_known && !inst_pick.concrete && !inst_pick.template_decl
                && from_inst.size() > 1) {
                // Same const/non-const tie-break as above — the
                // instance carries the `operator[]` PAIR too.
                std::vector<const Declaration*> matched, fallback;
                for (const Declaration* d : from_inst) {
                    if (d->is_const_method == lhs_is_const) matched.push_back(d);
                    else if (d->is_const_method && !lhs_is_const)
                        fallback.push_back(d);
                }
                const std::vector<const Declaration*>& narrowed =
                    !matched.empty() ? matched : fallback;
                if (!narrowed.empty() && narrowed.size() < from_inst.size()) {
                    inst_pick = pick_best(narrowed, explicit_args, st, scope, nullptr, active_registry);
                }
            }
            const bool primary_ranked = pick.concrete || pick.template_decl;
            if (primary_ranked) {
                // w59-r2 — the primary DID rank a winner: keep pinning a
                // PRIMARY declaration (every downstream consumer —
                // `auto` deduction from its return type, the IR binder's
                // clone-by-position mapping — reads that pin), but the
                // one whose instance CLONE won with substituted types.
                // The clone keeps its declaration's source position.
                //
                // #2127 — and the INSTANCE's verdict decides, whichever
                // kind the primary's was: a member TEMPLATE the
                // instance ranks best is materialised from the
                // instance's clone with the instance as its outer — the
                // pick `resolve_member_call` makes from the same class
                // scope (CB-106). Kept from the primary, its body still
                // named the class's own parameters (`Types...` of
                // `template<class... Types> struct V`), and its
                // requires-clause was judged with them unbound (#1909:
                // `requires (same<T, Types>::value || ...)` read as
                // satisfied, so `x = short(5)` took the constrained
                // template over the copy assignment). A concrete
                // instance winner keeps the primary pin by position, as
                // before — now also when the primary had ranked a
                // template.
                // #2133 — except a winner that is a member of a BASE
                // instance (`using Bs<T>::operator[];` in the receiver,
                // or in a base of it: `TD2<T> : TD<T>` declaring
                // nothing): the winner is no member of the receiver's
                // class scope. A primary
                // pin of a BASE member has no clone in the receiver's
                // class to map to, and the IR's name-only fallback
                // (lower_subscript_expr / find_method) then finds the
                // receiver's own same-name operator, which hides the
                // base's by name: `d[1]` called `operator[](double)`.
                // Pin the base instance's member itself — it is
                // concrete and lowered, as for a non-template receiver
                // (`struct E : Bs<int> { using Bs<int>::operator[]; }`).
                const Scope* recv_cs = class_scope_of(retry_root);
                const bool via_using =
                    inst_pick.concrete && recv_cs
                    && inst_pick.concrete->owning_scope != recv_cs
                    && inst_pick.concrete->owning_scope
                    && inst_pick.concrete->owning_scope->kind
                           == ScopeKind::Class
                    && !scope_pred::is_template_params(
                           inst_pick.concrete->owning_scope->parent);
                if (via_using) {
                    pick = std::move(inst_pick);
                    tid_inst = retry_root;
                } else if (inst_pick.concrete
                           && inst_pick.concrete->ast_node) {
                    const Declaration* by_pos = nullptr;
                    for (const Declaration* d : member_fns) {
                        if (d->is_template || !d->ast_node) continue;
                        if (is_one_declaration(*d->ast_node, *inst_pick.concrete->ast_node)) {
                            by_pos = d;
                            break;
                        }
                    }
                    if (by_pos) {
                        PickResult chosen;
                        chosen.concrete = by_pos;
                        pick = std::move(chosen);
                    } else if (!pick.concrete) {
                        pick = std::move(inst_pick);
                        tid_inst = retry_root;
                    }
                } else if (inst_pick.template_decl) {
                    pick = std::move(inst_pick);
                    tid_inst = retry_root;
                } else if (pick.concrete && pick.concrete->ast_node
                           && !member_probe.undecided
                           && member_probe.viable == 0) {
                    // #2906 — the instance ranked NOTHING viable, yet the
                    // primary ranked a winner: it scored a parameter or a
                    // requires-clause that was still dependent there
                    // (`operator=(W<T>&&)` read as accepting the lvalue
                    // `b`, `operator=(const W&) requires never<T>` read
                    // as satisfied). The instance clone of that winner
                    // carries the substituted declaration; when IT is
                    // PROVEN not viable — its constraint unsatisfied
                    // ([over.match.viable]/3), an argument that cannot
                    // bind its parameter ([over.match.viable]/4,
                    // [dcl.init.ref]/5), an implicit object parameter
                    // the receiver cannot bind — the primary's pick is
                    // no pick at all. Kept, it pinned a declaration the
                    // IR has no viable clone of, and the IR re-picked by
                    // name: the move assignment for an lvalue, or an
                    // implicit member-wise copy that the user-declared
                    // copy assignment suppresses ([class.copy.assign]/2).
                    // The null pick lets the caller's unviable verdict
                    // speak. An unproven refusal keeps the old pick.
                    for (const Declaration* d : from_inst) {
                        if (!d || d->is_template || !d->ast_node
                            || !is_one_declaration(*d->ast_node, *pick.concrete->ast_node)) continue;
                        const bool refused =
                            (object_known
                             && object_param_rank(*d, object) == kRankIncompat)
                            || instance_member_proven_unviable(
                                   *d, explicit_args, member_probe.arg_types,
                                   st, scope, nullptr, nullptr);
                        if (refused) {
                            pick = PickResult{};
                            tid_inst = retry_root;
                        }
                        break;
                    }
                }
            } else if (inst_pick.concrete || inst_pick.template_decl) {
                pick = std::move(inst_pick);
                // The winner came out of the instance, so the outer
                // binding below has to name that instance too.
                tid_inst = retry_root;
            }
        }
    }
    if (outcome) *outcome = std::move(member_probe);
    if (selected) *selected = pick.concrete ? pick.concrete : pick.template_decl;
    if (pick.concrete) return pick.concrete;
    if (registry && diagnostics) {
        // For a templated member belonging to a class template (e.g.
        // `template<class T> struct C { template<class X> C&
        // operator+=(const C<X>&); }`), the substituted method body
        // references the OUTER class's params (T) — pass the
        // canonical class-instance Declaration so
        // `instantiate_on_demand` wires the inner template into the
        // right `C<int>` instance scope. CB-107.
        const Declaration* outer_inst = tid_inst;
        if (outer_inst) {
            return materialise_pick_with_outer(pick, outer_inst, st,
                                                  *registry, *diagnostics, scope);
        }
        return materialise_pick(pick, st, *registry, *diagnostics, scope);
    }
    return nullptr;
}

namespace {

// [over.match.oper]/3 assembles the member and the non-member
// operator candidates into ONE set and lets [over.match.best] decide;
// `resolve_operator` instead pins the member candidate the moment
// `try_member_operator` finds one, so a member reachable only through
// a conversion beat an exact-match free operator (#339).
//
// Merging the two sets outright means teaching `pick_best` about the
// implicit object parameter, so this is the narrow form of the rule:
// the member pick stands unless a free/ADL candidate is a *better
// function* for the explicit arguments. The member's implicit object
// argument is scored optimistically (kRankExact — the best any
// candidate can do), so the free operator must bind the receiver
// through its first parameter with no more than a cv/reference
// adjustment of its own AND beat the member on some explicit argument
// without losing on any. Every shape where the two tie still resolves
// to the member, as before.
//
// Deliberately conservative in two more places: unary operators (no
// explicit argument to differ on) and template members keep the member
// pick. A free operator TEMPLATE competes since #1515.
// H6 r4 — the RECEIVER slot of the merged candidate set, compared by
// rank like every other argument slot ([over.match.oper]/3,
// [over.match.funcs]/5, [over.ics.rank]/4.4) instead of by "does the
// free parameter name the member's own class". The member's implicit
// object parameter binds the receiver exactly when the receiver's class
// IS the member's class (or an instance of its template), and through a
// derived-to-base conversion when the member is INHERITED. The free
// operator's first parameter is not worse there when
//   * it is no worse than a cv / reference adjustment, or
//   * the member is inherited and the free parameter is a derived-to-
//     base binding too, to a class that is NOT a proper base of the
//     member's class: two conversions to unrelated bases (`struct D :
//     B, Other`), or to the same class, are indistinguishable; only a
//     conversion to a base of the member's class is worse (/4.4.2).
// `Unknown` when the receiver's or the free parameter's class cannot be
// read (the caller then keeps the member unless the member won only
// through an enum promotion, which then stays loud). The free
// parameter's class is read through the WHOLE alias chain (the one
// alias peel, `peel_type_alias_chain`, qualified names included).
enum class ReceiverSlot { Better, NotWorse, Worse, Unknown };

// `cls` inherits the member `name` of `base`. One a using-declaration brings
// in is a member of `cls` itself ([over.match.funcs]/4).
static bool inherits_from(const Declaration* cls, const Declaration* base, std::string_view name) {
    if (!cls || !base || cls == base || !cls->introduced_scope || !is_derived_from(cls, base))
        return false;
    const auto* own = cls->introduced_scope->find_direct(name);
    return !own || own->empty();
}

static ReceiverSlot free_receiver_slot(
        const Declaration& member, const Node* p0, const Node& recv,
        int free_rank0, SymbolTable& st, const Scope* scope,
        int* reach = nullptr) {
    if (reach) *reach = -1;
    if (free_rank0 != kRankIncompat && free_rank0 <= kRankCvAdjust) {
        return ReceiverSlot::NotWorse;
    }
    const Declaration* mcls =
        member.owning_scope && member.owning_scope->kind == ScopeKind::Class
            ? member.owning_scope->owning_decl
            : nullptr;
    if (!mcls || !p0) return ReceiverSlot::Unknown;
    auto peel = [](const Node* n) {
        while (n && (n->kind == NodeKind::ReferenceType
                     || n->kind == NodeKind::QualifiedType)
               && !n->children.empty() && n->children[0]) {
            n = n->children[0].get();
        }
        return n;
    };
    // The class (template) a type node names, through its whole alias
    // chain: a TemplateId's primary, or a class name's own declaration.
    auto class_of = [&](const Node* t) -> const Declaration* {
        for (int hop = 0; t && hop < kArgReductionBackstop; ++hop) {
            t = peel(t);
            if (!t) return nullptr;
            if (t->kind == NodeKind::TemplateId && !t->children.empty()
                && t->children[0]) {
                return class_template_primary(*t->children[0]);
            }
            if (t->kind != NodeKind::NameRef
                && t->kind != NodeKind::QualifiedName) {
                return nullptr;
            }
            const Node* u = peel_type_alias_chain(t, st, scope, nullptr);
            if (u && u != t) { t = u; continue; }
            const Node* leaf = t;
            if (t->kind == NodeKind::QualifiedName && !t->children.empty()) {
                leaf = t->children.back().get();
            }
            const Declaration* d = leaf ? leaf->resolved_decl : nullptr;
            if (!d) d = t->resolved_decl;
            if (!d || d->kind != DeclKind::Type || !d->ast_node) return nullptr;
            // Still an alias the peel could not follow: undecided.
            if (ast_helpers::alias_target_of(*d->ast_node)) return nullptr;
            return d;
        }
        return nullptr;
    };
    // `inst` is `tmpl` itself or one of its INSTANCES — filed in the
    // primary's owning scope under its key `[ns::]Name<args>` (the
    // bucket `try_member_operator`'s `tid_inst` probe reads).
    auto same_class_or_instance = [](const Declaration* inst,
                                     const Declaration* tmpl) {
        if (!inst || !tmpl) return false;
        if (inst == tmpl) return true;
        if (!tmpl->template_decl_node || inst->template_decl_node
            || inst->owning_scope != tmpl->owning_scope) {
            return false;
        }
        std::string_view n = inst->name;
        const std::size_t lt = n.find('<');
        if (lt == std::string_view::npos) return false;
        n = n.substr(0, lt);
        const std::size_t colons = n.rfind("::");
        if (colons != std::string_view::npos) n = n.substr(colons + 2);
        return n == tmpl->name;
    };
    NodePtr rt = infer_type(recv, st, scope);
    if (!rt) return ReceiverSlot::Unknown;
    // The receiver's own class: its instance through the one type ->
    // class resolver (alias pins, instance keys), else what its
    // peeled spelling names.
    const Declaration* rcls = nullptr;
    if (const Node* rp = peel(rt.get())) {
        rcls = class_decl_for_type(*rp, st, scope, nullptr);
        if (!rcls) rcls = class_of(rp);
    }
    if (!rcls) return ReceiverSlot::Unknown;
    if (reach) {
        // Probe mode (the undecided-enum check of `better_free_operator`):
        // can the receiver's class provably (not) bind the free first
        // parameter's class — itself or one of its transitive bases?
        const Declaration* fcls = class_of(p0);
        if (!fcls) return ReceiverSlot::Unknown;
        std::vector<const Declaration*> stack{rcls};
        std::unordered_set<const Declaration*> seen;
        while (!stack.empty()) {
            const Declaration* b = stack.back();
            stack.pop_back();
            if (!b || !seen.insert(b).second) continue;
            if (b == fcls || same_class_or_instance(b, fcls)
                || same_class_or_instance(fcls, b)) {
                *reach = 1;
                return ReceiverSlot::Unknown;
            }
            for (const Declaration* bb : b->bases) stack.push_back(bb);
        }
        *reach = 0;
        return ReceiverSlot::Unknown;
    }
    // The member's own class: its implicit object binds exactly, and a
    // free parameter needing more than a cv adjustment is worse.
    if (rcls == mcls || same_class_or_instance(mcls, rcls)
        || same_class_or_instance(rcls, mcls)) {
        return ReceiverSlot::Worse;
    }
    // Inherited member: the free parameter must be a derived-to-base
    // binding itself (never a user-defined conversion).
    if (free_rank0 == kRankIncompat || free_rank0 >= kRankUserConversion
        || free_rank0 < kRankConversion) {
        return ReceiverSlot::Worse;
    }
    const Declaration* fcls = class_of(p0);
    if (!fcls) return ReceiverSlot::Unknown;
    if (same_class_or_instance(mcls, fcls) || same_class_or_instance(fcls, mcls)) {
        return ReceiverSlot::NotWorse;
    }
    // A proper base of the member's class is a worse conversion target
    // ([over.ics.rank]/4.4.2) — read on the concrete member class.
    if (is_derived_from(mcls, fcls)) return ReceiverSlot::Worse;
    // A class between the receiver's and the member's is a better one.
    if (inherits_from(fcls, mcls, member.name)) return ReceiverSlot::Better;
    return ReceiverSlot::NotWorse;
}

}  // namespace
}  // namespace overload_internal

// Contract in overload_internal.h.
bool overload_internal::sees_later_operators(const Node& op, const Scope* scope) {
    if (op.in_instance || g_template_body_depth > 0) return true;
    // What an instance has beside copies came with an argument: `a | b` in `I<decltype(a | b)>`.
    if (g_instance_body_depth > 0) return false;
    for (const Scope* s = scope; s; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        if (s->owning_decl && s->owning_decl->is_specialization) return false;
        // An argument is asked for where the template that takes it is declared.
        if (s->kind == ScopeKind::TemplateParams && (!s->ast_node || semantics::written_within(op, *s->ast_node))) return true;
    }
    return false;
}

// Drops the functions that the place `written` does not see yet, those of `exempt` excepted. An operator whose
// functions are all declared later is the built-in one, where that has a meaning: the comma always
// has, any other unless an operand is of a class that converts to nothing. There cpplet goes on
// accepting the later function, as it accepts a later callee.
static void drop_operators_declared_after(std::vector<const Declaration*>& functions, const Node& written,
                                          const std::unordered_set<const Node*>& exempt, SymbolTable& st,
                                          const std::vector<const Node*>& args, const Scope* scope,
                                          std::string_view name, const InstanceRegistry* registry) {
    const Node place = overload_internal::place_that_sees_friends(written, scope, functions);
    drop_declarations_after(functions, place, NoneVisible::KeepAll, &exempt);
    std::vector<const Declaration*> visible = functions;
    drop_declarations_after(visible, place, NoneVisible::DropLate, &exempt);
    if (visible.size() == functions.size()) return;
    const bool takes_null = name == "operator==" || name == "operator!=" || name == "operator!"
        || name == "operator&&" || name == "operator||";
    for (const Node* const a : args) {
        if (name == "operator,") break;
        if (!a || !operand_is_class_typed(*a, st, scope, registry) || operand_is_enum_typed(*a, st, scope, registry))
            continue;
        const NodePtr type = infer_operand_type(*a, st, scope, registry);
        if (!type || tree_has_dependent_name_ref(*type)
            || type_reaches_no_builtin_operator(st, *type, scope, takes_null)) return;
    }
    functions.swap(visible);
}

// [over.match.oper]/3.2 — the NON-MEMBER candidates of an operator
// expression: unqualified lookup of `operator@` from the use site with
// every class member discarded, merged with argument-dependent lookup over
// the operands (associated namespaces, and the hidden friends of the
// associated classes: a base's, a template argument's, the class an
// enumeration is a member of — adl.cpp). The one assembly the operator
// resolution below uses, so a question about "could a user operator be a
// candidate here" gets the same answer the resolver would.
std::vector<const Declaration*> operator_non_member_candidates(
        SymbolTable& st, const std::vector<const Node*>& args,
        const Scope* scope, std::string_view name,
        const InstanceRegistry* registry,
        const Node* definition_point) {
    LookupRequest req;
    req.path = {name};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    // #2537 (f15) — a requirement's operator: the unqualified half at
    // its definition, kept RAW until the position cut below, exactly as
    // `resolve_operator` keeps it (the forward-redeclaration collapse
    // would discard the early declaration a later definition is visible
    // through).
    const bool positioned = definition_point && definition_point->tu_order;
    LookupResult res = positioned
        ? lookup_visible_at(st, req, definition_point->tu_order)
        : lookup(st, req);
    auto functions = positioned ? function_decls_of(res) : filter_functions(res);
    functions.erase(
        std::remove_if(functions.begin(), functions.end(),
            [](const Declaration* d) {
                return d && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class;
            }),
        functions.end());
    std::unordered_set<const Node*> poi_exempt;
    if (adl_allowed(res)) {
        auto assoc = associated_entities(args, st, scope, registry);
        auto adl = adl_lookup_functions(name, assoc.namespaces, assoc.classes, scope,
                                        definition_point ? unit_of_written(*definition_point) : 0);
        if (!adl.empty()) {
            if (positioned && overload_internal::sees_later_operators(*definition_point, scope)) {
                for (const Declaration* d : adl) {
                    if (d && d->ast_node) poi_exempt.insert(d->ast_node);
                }
            }
            functions = dedupe_by_ast_node(functions, adl);
            if (!positioned)
                drop_forward_redeclarations(functions, &st.target_info());
        }
    }
    if (positioned) {
        drop_operators_declared_after(functions, *definition_point, poi_exempt, st, args, scope, name, registry);
        drop_forward_redeclarations(functions, &st.target_info());
    }
    if (!args.empty() && args[0])
        for (const Declaration* d : explicit_object_operators(*args[0], name, st, scope, registry)) functions.push_back(d);
    return functions;
}

// Viability through the resolver's own argument ranking: a candidate
// counts unless `rank_args_vec` proves an argument incompatible (a
// member ranks the operands after the receiver). A template, or a
// declaration without an AST, is counted as possibly viable.
// #2509 review 11 — the ranker's Incompat is a PROOF of non-viability
// only for types it reads fully: every name in them a class or an
// enumeration (no alias, typedef, template parameter or unresolved
// name — `const BA&` with `using BA = B` read Incompat for a `D : B`).
// Anything else keeps the candidate. Shared by `operator_candidates`
// and the #2786 deleted-selection proof.
// `spec_args` (#3033 round 2): also read a class-template
// specialization whose head is QUALIFIED (`std::chrono::duration<…>`,
// the head pinned on the path or its leaf) and whose arguments may be
// integer / bool constants (`ratio<1, 1>`) — the shape a substituted
// operand carries. Only the template-candidate proof
// (`operator_template_provably_unviable`, whose ranking deduces through
// the argument) asks for it; the non-template rankers keep the narrow
// reading.
bool type_fully_read(const Node* n, bool spec_args) {
    if (!n) return false;
    switch (n->kind) {
    case NodeKind::BuiltinType:
        return true;
    case NodeKind::NameRef:
    case NodeKind::QualifiedName:
    case NodeKind::TemplateId: {
        const Declaration* d = n->resolved_decl;
        if (!d && n->kind == NodeKind::QualifiedName && !n->children.empty()
            && n->children.back())
            d = n->children.back()->resolved_decl;
        // #3029 — a specialization `X<A…>` of a class template is read
        // fully when its head names the class template itself (not an
        // alias template) and every argument is a type read fully.
        if (!d && n->kind == NodeKind::TemplateId && n->children.size() == 2
            && n->children[0] && n->children[1]
            && (n->children[0]->kind == NodeKind::NameRef
                || (spec_args
                    && n->children[0]->kind == NodeKind::QualifiedName))) {
            const Node& head = *n->children[0];
            const Declaration* h = head.resolved_decl;
            if (!h && spec_args && head.kind == NodeKind::QualifiedName
                && !head.children.empty() && head.children.back())
                h = head.children.back()->resolved_decl;
            if (!h || !h->is_template || !h->ast_node
                || h->ast_node->kind != NodeKind::ClassDecl)
                return false;
            for (const auto& a : n->children[1]->children) {
                if (spec_args && a
                    && (a->kind == NodeKind::IntegerLit
                        || a->kind == NodeKind::BoolLit))
                    continue;
                if (!type_fully_read(a.get(), spec_args)) return false;
            }
            return true;
        }
        return d && d->ast_node
            && (d->ast_node->kind == NodeKind::ClassDecl
                || d->ast_node->kind == NodeKind::EnumDecl);
    }
    case NodeKind::QualifiedType:
    case NodeKind::ReferenceType:
    case NodeKind::PointerType:
        for (const auto& c : n->children)
            if (!type_fully_read(c.get(), spec_args)) return false;
        return !n->children.empty();
    default:
        return false;
    }
}

bool operator_args_fully_read(SymbolTable& st,
                              const std::vector<const Node*>& args,
                              const Scope* scope,
                              bool spec_args) {
    for (const Node* a : args) {
        // Residue 289 — the type the rankers read (`rank_args_vec` types
        // an argument through `infer_operand_type`, an alias-template
        // spelling reduced), not the raw spelling: `add_rvalue_reference_t<
        // const E&>` is `const E&`, fully read.
        NodePtr at = a ? infer_operand_type(*a, st, scope) : nullptr;
        // `spec_args`: an operand named through a type alias (`const
        // DR&`, `using DR = duration<R>;`) is read as the type the
        // alias stands for — the template ranking deduces through it.
        if (spec_args && at) {
            const Node* core = at.get();
            while ((core->kind == NodeKind::QualifiedType
                    || core->kind == NodeKind::ReferenceType)
                   && !core->children.empty() && core->children[0])
                core = core->children[0].get();
            if (core->kind == NodeKind::NameRef
                || core->kind == NodeKind::QualifiedName) {
                const Node* target = peel_type_alias_chain(
                    core, st, scope, st.instance_registry());
                if (target && target != core) {
                    if (!type_fully_read(target, spec_args)) return false;
                    continue;
                }
            }
        }
        if (!type_fully_read(at.get(), spec_args)) return false;
    }
    return true;
}

// An operator function other than `operator()` and `operator[]` has no default
// argument ([over.oper.general]/8), a template included: another number of
// parameters than of operands and it is no candidate, whatever the types
// (`-j` beside `template<class T> long operator-(const X<T>&, const X<T>&)`).
// A function of another name may have some: `m.f(1)` calls `f(int, int = 0)`.
static bool operator_arity_refused(const Declaration& d, bool member, std::size_t operands) {
    const std::string_view name = d.name;
    const bool is_operator = name.size() > 8 && name.substr(0, 8) == "operator" && name[8] != '_'
        && !std::isalnum(static_cast<unsigned char>(name[8]));
    if (!is_operator || name == "operator()" || name == "operator[]" || !d.ast_node
        || (d.ast_node->kind != NodeKind::FuncDef && d.ast_node->kind != NodeKind::FuncDecl)
        || decl_has_c_ellipsis(d) || verdict_has_pack_param(d)) return false;
    if (ast_helpers::has_explicit_object_parameter(*d.ast_node)) member = false;
    const int params = param_count(d);
    // `operator-(void)` may be written with one parameter.
    if (params == 1 && operands == (member ? 1u : 0u)) {
        const Node* t = param_type_at(d, 0);
        if (!t || (t->kind == NodeKind::BuiltinType && t->keyword_id == KeywordId::Void))
            return false;
    }
    return params >= 0
        && static_cast<std::size_t>(params) + (member ? 1u : 0u) != operands;
}

// `args` are ALL the operands (a member ranks those after the receiver);
// `args_read` is `operator_args_fully_read(args)`.
bool operator_candidate_may_be_viable(SymbolTable& st,
                                      const Declaration* d, bool member,
                                      const std::vector<const Node*>& args,
                                      bool args_read, const Scope* scope) {
    if (!d || !d->ast_node) return true;
    if (operator_arity_refused(*d, member, args.size())) return false;
    std::vector<const Node*> ranked(args.begin() + (member ? 1 : 0), args.end());
    // Without a use site, rank in the candidate's own scope (where
    // its parameter types are named).
    const Scope* rs = scope ? scope : d->owning_scope;
    if (candidate_substitution_fails(st, d, ranked, rs)) return false;
    if (d->is_template) return true;
    // The ranker takes an array, a function or a pointer to a member for a class whose
    // constructors it does not read, and does not read them as arguments of other types.
    const auto reached = [&] {
        for (std::size_t i = 0; rs && i < ranked.size(); ++i) {
            const Node* const pt = param_type_at(*d, static_cast<int>(i));
            const NodePtr at = pt ? infer_operand_type(*ranked[i], st, scope, st.instance_registry()) : nullptr;
            if (at && (arg_reaches_no_class_param(st, *d, *pt, *at, *ranked[i], rs)
                       || param_provably_unreachable(*pt, *at, *ranked[i], st, rs))) return false;
        }
        return true;
    };
    if (!args_read && !(member && operator_args_fully_read(st, ranked, rs))) return reached();
    // More arguments than parameters, whatever their types: a postfix `x++`
    // passes a second one.
    if (!decl_has_c_ellipsis(*d) && !verdict_has_pack_param(*d)
        && !ast_helpers::has_explicit_object_parameter(*d->ast_node)
        && param_count(*d) >= 0
        && args.size() - (member ? 1 : 0) > static_cast<std::size_t>(param_count(*d))) return false;
    for (std::size_t i = 0; i + (member ? 1 : 0) < args.size(); ++i)
        if (const Node* const pt = param_type_at(*d, static_cast<int>(i)); !type_fully_read(pt)) {
            NodePtr type = pt ? deep_copy(*pt) : nullptr;   // `Id<T>&` is `T&`
            if (type) reduce_inferred_alias_ids(type, st);
            if (!type_fully_read(type.get())) return reached();
        }
    if (!rs) return true;
    // The candidate's scope does not see a local variable that is an operand.
    std::vector<NodePtr> types;
    for (const Node* const a : ranked)
        if (!scope) types.push_back(infer_operand_type(*a, st, nullptr, st.instance_registry()));
    return rank_args_vec(*d, ranked, st, rs, nullptr, scope ? nullptr : &types) != kRankIncompat && reached();
}

// #3027 — overload.h.
bool operator_candidate_may_be_viable(SymbolTable& st, const Declaration* d,
                                      bool member,
                                      const std::vector<const Node*>& args,
                                      const Scope* scope) {
    return operator_candidate_may_be_viable(
        st, d, member, args, operator_args_fully_read(st, args, scope), scope);
}

static bool operands_are_enum_only(const std::vector<const Node*>& args, SymbolTable& st, const Scope* scope,
                                   const InstanceRegistry* registry,
                                   std::vector<const Declaration*>& operand_enums);
static bool enum_only_operator_excludes(const Declaration* fn, const std::vector<const Node*>& args,
                                        const std::vector<const Declaration*>& operand_enums,
                                        SymbolTable& st, const InstanceRegistry* registry);

// Is `d` made by derive_comparison_ops.cpp, beside a comparison of the program or as its default `==`?
bool is_derived_comparison(const Declaration& d) {
    return d.ast_node && d.ast_node->made_comparison == Node::MadeComparison::Function;
}

// An error, or a mark for the lowering where the body counts only if it is called: in a function template, and in the `<`
// that is made of a `<=>` of the program, `(*this <=> o) < 0`.
static void refuse_ambiguous(Node& op_node, const Scope* scope, std::string message) {
    const Scope* in = scope;
    while (in && in->kind != ScopeKind::Function) in = in->parent;
    const Node* const body_of = in ? in->ast_node.get() : nullptr;
    if (g_record_unviable && !(body_of && body_of->made_comparison == Node::MadeComparison::Function))
        record_or_stamp_unviable(op_node, op_node, std::move(message));
    else op_node.operator_proven_ambiguous = true;
}

// Is `d` the function made beside `from`, the comparison that the program declares (or the `==`
// of a defaulted `<=>`)? To call it is to call the rewritten candidate.
static bool is_derived_from(const Declaration& d, const Declaration& from) {
    return is_derived_comparison(d) && from.ast_node && d.ast_node->comparison_source == from.ast_node->comparison_source;
}

namespace {

// The class whose objects the member or friend `fn` compares.
const Declaration* compared_class(const Declaration& d, SymbolTable& st) {
    if (d.owning_scope && d.owning_scope->kind == ScopeKind::Class) return d.owning_scope->owning_decl;
    const Node* const params = d.ast_node->children.size() > 2 ? d.ast_node->children[2].get() : nullptr;
    const Node* const first = params && !params->children.empty() ? params->children[0].get() : nullptr;
    return first && first->kind == NodeKind::ParamDecl && !first->children.empty()
        ? class_decl_for_type(strip_cv_ref(*first->children[0]), st, d.owning_scope, st.instance_registry()) : nullptr;
}

}  // namespace

bool overload_internal::defaulted_comparison_is_deleted(const Declaration& d, SymbolTable& st) {
    const Node* const fn = d.ast_node;
    const bool three_way = d.name == "operator<=>";
    if (d.kind != DeclKind::Function || d.is_template || (!three_way && d.name != "operator==") || !fn
        || fn->kind != NodeKind::FuncDef || fn->children.empty() || !fn->children.back()) return false;
    if (fn->made_comparison == Node::MadeComparison::No) return false;
    const Declaration* const cls = compared_class(d, st);
    const Scope* const body = cls && !cls->is_template && !cls->is_dependent ? class_scope_of(*cls) : nullptr;
    if (!body || !cls->ast_node || cls->ast_node->kind != NodeKind::ClassDecl) return false;
    static thread_local std::vector<const Declaration*> asked;   // `struct S { vector<S> v; … }`
    if (std::find(asked.begin(), asked.end(), &d) != asked.end()) return false;
    asked.push_back(&d);
    struct Leave { ~Leave() { asked.pop_back(); } } leave;

    const bool category_given = fn->made_comparison == Node::MadeComparison::BodyOfWrittenCategory;
    const auto refused = [&](PunctuatorId op, const Node& type) {
        Node e;
        e.kind = NodeKind::BinaryOp;
        e.punct_id = op;
        e.start_loc = fn->start_loc;
        e.end_loc = fn->end_loc;
        e.tu_index = fn->tu_index;
        for (int i = 0; i < 2; ++i) e.children.push_back(declval_expression(type));
        bool waits = false;
        return choose_operator(e, st, body).ill_formed || expression_provably_selects_deleted(e, st, body, body)
            || operands_provably_refused(e, st, body, body, nullptr, waits);
    };
    const auto not_comparable = [&](const Node& written) {
        const Node* type = &written;
        for (;;) {
            type = peel_type_alias_chain(ast_helpers::peel_cv(type), st, body, st.instance_registry());
            if (!type || type->kind != NodeKind::ArrayType || type->children.empty()) break;
            type = type->children[0].get();
        }
        if (!type || tree_has_dependent_name_ref(*type)) return false;
        if (type->kind == NodeKind::ReferenceType) return true;
        auto operand = std::make_unique<Node>();
        operand->kind = NodeKind::ReferenceType;
        operand->punct_id = PunctuatorId::Amp;
        auto constant = std::make_unique<Node>();
        constant->kind = NodeKind::QualifiedType;
        constant->keyword_id = KeywordId::Const;
        constant->children.push_back(deep_copy(*type));
        operand->children.push_back(std::move(constant));
        if (!three_way) return refused(PunctuatorId::Equal, *operand);
        return refused(PunctuatorId::Spaceship, *operand)
            && (!category_given || refused(PunctuatorId::Equal, *operand) || refused(PunctuatorId::Less, *operand));
    };
    for (const Declaration* const base : concrete_member_bases(cls, st, st.instance_registry()))
        if (base && not_comparable(*named_class(*base, *fn))) return true;
    for (const Declaration* const member : semantics::own_data_members(cls, st))
        if (member->ast_node && !member->ast_node->children.empty() && member->ast_node->children[0]
            && not_comparable(*member->ast_node->children[0])) return true;
    return false;
}

bool is_rewrite_target(const Declaration& eq, const Declaration* object, SymbolTable& st) {
    const Scope* home = eq.owning_scope;
    while (home && home->kind == ScopeKind::TemplateParams) home = home->parent;
    if (!home) return true;
    const auto corresponds = [&](const Scope& s) {
        const auto* const found = s.find_direct("operator!=");
        return found && std::any_of(found->begin(), found->end(), [&](const Declaration* ne) {
            return ne && ne->kind == DeclKind::Function && !is_derived_comparison(*ne) && ne->is_template == eq.is_template
                && function_param_lists_equal(&eq, ne, &st.target_info(), /*returns_too=*/false)
                && function_constraints_equivalent(&eq, ne);
        });
    };
    if (home->kind != ScopeKind::Class) return !corresponds(*home);
    std::vector<const Declaration*> work{object ? object : home->owning_decl};
    for (std::size_t i = 0; i < work.size() && i < 64; ++i) {
        const Scope* const body = work[i] ? class_scope_of(*work[i]) : nullptr;
        if (!body) continue;
        if (corresponds(*body)) return false;
        if (const auto* const own = body->find_direct("operator!=");   // hides those of the bases
            own && std::any_of(own->begin(), own->end(), [](const Declaration* d) {
                return d && !is_derived_comparison(*d); })) continue;
        for (const Declaration* b : concrete_member_bases(work[i], st, st.instance_registry())) work.push_back(b);
    }
    return true;
}

void keep_rewrite_targets(OperatorCandidates& c, const Node& first, SymbolTable& st,
                          const Scope* scope, const InstanceRegistry* registry) {
    const NodePtr type = c.any() ? infer_operand_type(first, st, scope, registry) : nullptr;
    const Declaration* const object = type ? class_decl_for_type(*type, st, scope, registry) : nullptr;
    const auto drop = [&](std::vector<const Declaration*>& from) {
        from.erase(std::remove_if(from.begin(), from.end(), [&](const Declaration* d) {
            return d && !is_rewrite_target(*d, object, st); }), from.end());
    };
    drop(c.members);
    drop(c.non_members);
    if (c.non_members.empty()) c.any_non_member_viable = false;
    if (!c.any()) c.any_viable = false;
}

// #2509 — every user-declared candidate of `@x` / `x @ y`
// ([over.match.oper]/3.1-3.2): the members named `operator@` of the first
// operand's class and its bases, and `operator_non_member_candidates`.
// `complete` is false when the set cannot be KNOWN here — an operand whose
// type is unknown, a class operand that does not resolve, is a template or
// has a base that does not resolve, or no use-site scope while the TU
// declares some non-member operator of that name — and a caller must then
// treat any answer as undecided, never as "no user operator".
OperatorCandidates operator_candidates(SymbolTable& st,
                                       const std::vector<const Node*>& args,
                                       const Scope* scope,
                                       std::string_view name,
                                       const InstanceRegistry* registry,
                                       const Node* definition_point) {
    OperatorCandidates out;
    if (args.empty() || !args[0]) { out.complete = false; return out; }
    for (const Node* a : args) {
        if (!a) { out.complete = false; return out; }
        NodePtr t = infer_type(*a, st, scope, registry);
        if (!t || tree_has_dependent_name_ref(*t)) { out.complete = false; return out; }
    }
    // Residue 289 — the first operand's type as the rankers read it
    // (`infer_operand_type`, an alias-template spelling reduced): an
    // enumeration spelled `add_rvalue_reference_t<const E&>` has no
    // members to look up, and is not an unknown class.
    NodePtr t0 = infer_operand_type(*args[0], st, scope, registry);
    const Node* v = t0.get();
    while (v && (v->kind == NodeKind::ReferenceType
                 || v->kind == NodeKind::QualifiedType)
           && !v->children.empty())
        v = v->children[0].get();
    // `P` with `using P = int*;` has no members.
    if (v && (v->kind == NodeKind::NameRef || v->kind == NodeKind::QualifiedName))
        if (const Node* const named = peel_type_alias_chain(v, st, scope, registry))
            v = ast_helpers::peel_cv(named);
    const bool class_shaped = v && (v->kind == NodeKind::NameRef
                                    || v->kind == NodeKind::QualifiedName
                                    || v->kind == NodeKind::TemplateId);
    if (class_shaped) {
        const Declaration* d = v->resolved_decl;
        if (!d && v->kind == NodeKind::QualifiedName && !v->children.empty()
            && v->children.back())
            d = v->children.back()->resolved_decl;
        const bool is_enum = d && d->ast_node
            && d->ast_node->kind == NodeKind::EnumDecl;
        if (!is_enum) {
            const Declaration* cls =
                class_decl_for_type(*v, st, scope, registry);
            if (!cls || cls->is_template || !cls->introduced_scope) {
                out.complete = false;
                return out;
            }
            std::vector<const Declaration*> work{cls}, seen;
            while (!work.empty()) {
                const Declaration* c = work.back();
                work.pop_back();
                if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
                seen.push_back(c);
                // A base whose instance is not made yet is still the primary
                // template, which holds a template-parameter scope, not the
                // instance's members.
                if (!c || !c->introduced_scope || c->is_template
                    || seen.size() > 64) {
                    out.complete = false;
                    return out;
                }
                if (const auto* hit = c->introduced_scope->find_direct(name))
                    for (const Declaration* f : *hit)
                        if (f && f->kind == DeclKind::Function && !takes_an_explicit_object(*f, st))
                            out.members.push_back(f);
                for (const Declaration* b : concrete_member_bases(c, st, registry)) {
                    if (!b) { out.complete = false; return out; }
                    work.push_back(b);
                }
            }
        }
    }
    if (scope) {
        out.non_members = operator_non_member_candidates(
            st, args, scope, name, registry, definition_point);
    } else if (tu_may_declare_nonmember_operator(st, name, args.size())) {
        // No use site to look up from (a decltype typed before its scope
        // is known — the scope-less key hook): the non-member half is
        // bounded by EVERY non-member `name` the TU declares (w118 r7;
        // hidden friends included — they stay in `all_decls`). A superset
        // of the real set: none of it viable proves none of it is.
        for (const Declaration* d : st.operators_named(name)) {
            if (d->kind != DeclKind::Function) continue;
            if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class)
                continue;
            out.non_members.push_back(d);
        }
    }
    if (!scope)
        for (const Declaration* d : explicit_object_operators(*args[0], name, st, scope, registry))
            out.non_members.push_back(d);
    std::vector<const Declaration*> operand_enums;
    if (!out.non_members.empty() && operands_are_enum_only(args, st, scope, registry, operand_enums))
        out.non_members.erase(std::remove_if(out.non_members.begin(), out.non_members.end(), [&](const Declaration* d) {
            return enum_only_operator_excludes(d, args, operand_enums, st, registry); }), out.non_members.end());
    const bool args_read = operator_args_fully_read(st, args, scope);
    for (const Declaration* d : out.members)
        if (operator_candidate_may_be_viable(st, d, true, args, args_read, scope)) {
            out.any_viable = true;
            out.any_member_viable = true;
            break;
        }
    for (const Declaration* d : out.non_members)
        if (operator_candidate_may_be_viable(st, d, false, args, args_read, scope)) {
            out.any_viable = true;
            out.any_non_member_viable = true;
            break;
        }
    return out;
}

// See overload.h.
bool operator_non_members_provably_unviable(SymbolTable& st, const OperatorCandidates& c,
                                            const std::vector<const Node*>& args,
                                            const Scope* scope,
                                            const InstanceRegistry* registry) {
    if (!c.complete) return false;
    if (!c.any_non_member_viable) return true;
    const bool args_read = operator_args_fully_read(st, args, scope);
    for (const Declaration* d : c.non_members) {
        if (!d || !d->is_template) {
            if (operator_candidate_may_be_viable(st, d, false, args, args_read,
                                                 scope)) {
                return false;
            }
            continue;
        }
        if (operator_arity_refused(*d, false, args.size())) continue;
        // A non-member template: the resolver's own ranking, deduction
        // and associated constraints included, refuses it or not.
        if (!operator_template_provably_unviable(st, d, args, scope, registry))
            return false;
    }
    return true;
}

// #3037 — overload.h.
bool operator_order_provably_unviable(SymbolTable& st,
                                      const std::vector<const Node*>& args,
                                      const Scope* scope,
                                      std::string_view name,
                                      const InstanceRegistry* registry) {
    const OperatorCandidates c =
        operator_candidates(st, args, scope, name, registry);
    if (!c.complete) return false;
    if (!c.any_viable) return true;
    const bool args_read = operator_args_fully_read(st, args, scope);
    for (const Declaration* d : c.members) {
        if (operator_candidate_may_be_viable(st, d, true, args, args_read, scope))
            return false;
    }
    return operator_non_members_provably_unviable(st, c, args, scope, registry);
}

// #3033 round 2 — see overload.h.
bool operator_template_provably_unviable(SymbolTable& st, const Declaration* d,
                                         const std::vector<const Node*>& args,
                                         const Scope* scope,
                                         const InstanceRegistry* registry) {
    if (!d || !d->is_template || !scope) return false;
    if (!operator_args_fully_read(st, args, scope, /*spec_args=*/true))
        return false;
    PickProbe probe;
    (void)pick_best({d}, args, st, scope, nullptr, registry, &probe);
    return !probe.undecided && probe.viable == 0 && probe.arity_matches > 0;
}

bool operator_returns_bool(const Declaration& d) {
    const Node* fn = d.template_decl_node
        ? template_wrapped_decl(*d.template_decl_node) : d.ast_node;
    if (fn && fn->kind == NodeKind::TemplateDecl) fn = template_wrapped_decl(*fn);
    if (!fn || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl)
        || fn->children.empty() || !fn->children[0])
        return false;
    const Node* r = fn->children[0].get();
    while (r->kind == NodeKind::QualifiedType && !r->children.empty()
           && r->children[0])
        r = r->children[0].get();
    return r->kind == NodeKind::BuiltinType && r->keyword_id == KeywordId::Bool;
}

// #2869 — see overload.h.
bool operator_may_select_non_bool(SymbolTable& st,
                                  const std::vector<const Node*>& args,
                                  const Scope* scope, std::string_view name,
                                  const InstanceRegistry* registry) {
    const OperatorCandidates cands =
        operator_candidates(st, args, scope, name, registry);
    if (!cands.complete) return true;
    const bool args_read = operator_args_fully_read(st, args, scope);
    for (const Declaration* d : cands.members)
        if (!d || (!operator_returns_bool(*d)
                   && operator_candidate_may_be_viable(st, d, true, args,
                                                       args_read, scope)))
            return true;
    for (const Declaration* d : cands.non_members)
        if (!d || (!operator_returns_bool(*d)
                   && operator_candidate_may_be_viable(st, d, false, args,
                                                       args_read, scope)))
            return true;
    return false;
}

// [over.match.oper]/3.2 — are the operands of an operator expression all
// of a NON-class type (an enumeration, an arithmetic type, a pointer)?
// `operand_enums[i]` is the enumeration operand i names (seen through
// references, cv and aliases), or null. An operand whose type is not
// known answers false: the enumeration-only rule below then does not
// apply.
static bool operands_are_enum_only(const std::vector<const Node*>& args,
                                   SymbolTable& st, const Scope* scope,
                                   const InstanceRegistry* registry,
                                   std::vector<const Declaration*>& operand_enums) {
    bool enum_only = true;
    for (const Node* arg : args) {
        // Residue 289 — the OPERAND's type, as the rankers read it
        // (`infer_operand_type`): through an alias-template spelling, so
        // `std::declval<const E&>()` called through the primary — typed
        // `add_rvalue_reference_t<const E&>` — is an enumeration operand.
        NodePtr type = arg ? infer_operand_type(*arg, st, scope, registry) : nullptr;
        const Node* core = type ? list_type_core(type.get(), st, scope, registry) : nullptr;
        const Declaration* ed = core ? enum_decl_of_type_node(core, true, st, scope) : nullptr;
        operand_enums.push_back(ed);
        if (!core || (core->kind == NodeKind::BuiltinType && core->keyword_id == KeywordId::Auto)
            || (!ed && core->kind != NodeKind::BuiltinType
            && core->kind != NodeKind::PointerType && core->kind != NodeKind::MemberPointerType))
            enum_only = false;
    }
    return enum_only;
}

// [over.match.oper]/3.2 — with no operand of class type, a non-member
// function is a candidate only when a parameter at an ENUMERATION
// operand's position is that enumeration or a reference to it. True when
// the non-template `fn` provably fails that rule (a converting
// constructor of an unrelated class does not make it a candidate); a
// template, a parameter list of another arity or a parameter type this
// cannot read keeps the function.
static bool enum_only_operator_excludes(const Declaration* fn,
                                        const std::vector<const Node*>& args,
                                        const std::vector<const Declaration*>& operand_enums,
                                        SymbolTable& st,
                                        const InstanceRegistry* registry) {
    if (!fn || fn->is_template || param_count(*fn) != static_cast<int>(args.size()))
        return false;
    bool unknown = false;
    for (std::size_t i = 0; i < args.size(); ++i) {
        const Node* pt = param_type_at(*fn, static_cast<int>(i));
        pt = pt ? list_type_core(pt, st, fn->owning_scope, registry) : nullptr;
        if (!pt) { unknown = true; continue; }
        const Declaration* ed = enum_decl_of_type_node(pt, true, st, fn->owning_scope);
        if (ed && ed == operand_enums[i]) return false;
        if (!ed && pt->kind != NodeKind::BuiltinType
            && pt->kind != NodeKind::PointerType && pt->kind != NodeKind::MemberPointerType
            && !class_decl_for_type(*pt, st, fn->owning_scope, registry)) unknown = true;
    }
    return !unknown;
}

// Does the declared signature of the operator function template `d` (its
// return type, trailing return type or parameters) spell a `decltype` or a
// placeholder `auto`? The type of its call is then computed by evaluating
// an expression, not read off a declared type.
static bool operator_signature_spells_deduced_type(const Declaration& d) {
    const Node* fn = d.template_decl_node ? template_wrapped_decl(*d.template_decl_node)
                                          : d.ast_node;
    if (fn && fn->kind == NodeKind::TemplateDecl) fn = template_wrapped_decl(*fn);
    if (!fn) return true;
    std::vector<const Node*> work;
    for (const auto& c : fn->children)
        if (c && c->kind != NodeKind::Block) work.push_back(c.get());
    while (!work.empty()) {
        const Node* n = work.back();
        work.pop_back();
        if (n->kind == NodeKind::DecltypeExpr) return true;
        if (n->kind == NodeKind::BuiltinType && n->keyword_id == KeywordId::Auto)
            return true;
        for (const auto& c : n->children)
            if (c) work.push_back(c.get());
    }
    return false;
}

static bool is_comparison(PunctuatorId op) {
    switch (op) {
    case PunctuatorId::Equal: case PunctuatorId::NotEqual:
    case PunctuatorId::Less: case PunctuatorId::Greater:
    case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual:
    case PunctuatorId::Spaceship:
        return true;
    default:
        return false;
    }
}

// See overload.h.
EnumOperatorReading enum_operator_reading(SymbolTable& st, const Node& op,
                                          const std::vector<const Node*>& args,
                                          const Scope* scope, std::string_view name,
                                          const InstanceRegistry* registry,
                                          const Declaration** selected) {
    if (selected) *selected = nullptr;
    std::vector<const Declaration*> operand_enums;
    if (!operands_are_enum_only(args, st, scope, registry, operand_enums))
        return EnumOperatorReading::NotEnumOnly;
    if (std::none_of(operand_enums.begin(), operand_enums.end(),
                     [](const Declaration* d) { return d != nullptr; }))
        return EnumOperatorReading::NotEnumOnly;
    // No non-member `operator@` of this arity anywhere in the TU (hidden
    // friends included): the set is empty without a lookup.
    if (!tu_may_declare_nonmember_operator(st, name, args.size()))
        return EnumOperatorReading::Builtin;
    // The resolver's position rule: with no operand of class type, a
    // declaration after the operator is no candidate, but for those that
    // argument-dependent lookup finds from an instance ([temp.dep.candidate]).
    const bool instantiated = op.tu_order && overload_internal::sees_later_operators(op, scope);
    const OperatorCandidates cands =
        operator_candidates(st, args, scope, name, registry, instantiated ? &op : nullptr);
    if (!cands.complete || !cands.members.empty()) return EnumOperatorReading::Undecided;
    std::vector<const Declaration*> functions = cands.non_members;
    if (!instantiated) drop_declarations_after(functions, op, NoneVisible::DropLate, nullptr);
    const bool args_read = operator_args_fully_read(st, args, scope);
    // [over.built]: a comparison of two operands of ONE enumeration
    // `T` has the built-in candidate `operator@(T, T)`, an exact match on
    // both — beaten only by a user non-template exact on both too (the
    // built-in with its parameter list is then not a candidate,
    // [over.match.oper]/3.3.4). Every other built-in operator takes the
    // PROMOTED enumeration, which a candidate taking the enumeration
    // itself beats on that operand, so there any viable one is selected
    // or ambiguous — never the built-in.
    const bool same_enum_comparison = args.size() == 2 && operand_enums[0] && operand_enums[0] == operand_enums[1]
        && is_comparison(op.punct_id);
    auto all_exact = [](const std::vector<int>& ranks, std::size_t n) {
        if (ranks.size() != n) return false;
        for (int r : ranks)
            if (r != kRankExact) return false;
        return true;
    };
    // A candidate is selected FOR SURE only when everything about it is
    // read: a non-template whose parameter types and operands the ranker
    // reads fully and ranks viable without an undecided step, or a
    // template the ranker deduces and whose constraints it decides, and
    // whose declared signature names no `decltype` / `auto` (its return
    // type is then read off the pin, never computed by evaluating an
    // expression the template spells). Anything else that may still be
    // viable leaves the reading Undecided.
    bool maybe = false;
    // `selected`: the provably viable candidates, counted to the end.
    const Declaration* viable_one = nullptr;
    bool viable_several = false;
    for (const Declaration* d : functions) {
        if (!d) { maybe = true; continue; }
        if (enum_only_operator_excludes(d, args, operand_enums, st, registry))
            continue;
        // A specialisation is at most as good as the built-in, which is no template.
        if (same_enum_comparison && d->is_template) continue;
        const Scope* rs = scope ? scope : d->owning_scope;
        if (!rs || !d->ast_node) { maybe = true; continue; }
        std::vector<int> ranks;
        bool undecided = false;
        int r = kRankIncompat;
        bool read = args_read;
        if (d->is_template) {
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            bool constraint_undecided = false;
            r = rank_template_candidate(
                *d, args, st, rs, nullptr, mapping, pack_mapping, storage,
                &ranks, registry, &undecided, nullptr, &constraint_undecided);
            undecided = undecided || constraint_undecided;
            read = read && !operator_signature_spells_deduced_type(*d);
        } else {
            // [over.match.viable]/3: a non-template's associated
            // constraints (its trailing requires-clause, substituted in a
            // class template's instance) decide viability as the
            // resolver's #1124 arm decides them — an unsatisfied clause
            // drops the candidate. Only a DECIDED clause is read: one
            // still dependent, or one the evaluator could not decide,
            // leaves the reading Undecided, never User.
            if (d->associated_constraints()) {
                if (associated_constraints_dependent(d->associated_constraints())) {
                    maybe = true;
                    continue;
                }
                const SubstitutionContext written_in(written_scope(*d, st));
                const ConstraintResult cr = evaluate_associated_constraints(
                    d->associated_constraints(), {}, {}, st, rs);
                if (cr.undecided) { maybe = true; continue; }
                if (!cr.satisfied) continue;
            }
            for (std::size_t i = 0; read && i < args.size(); ++i)
                if (!type_fully_read(param_type_at(*d, static_cast<int>(i))))
                    read = false;
            if (!read) {
                // Not read: the shared viability proof decides only
                // "provably not viable".
                if (operator_candidate_may_be_viable(st, d, false, args,
                                                     args_read, scope))
                    maybe = true;
                continue;
            }
            r = rank_args_vec(*d, args, st, rs, &ranks, nullptr, registry,
                              &undecided);
        }
        if (undecided) { maybe = true; continue; }
        if (r == kRankIncompat) continue;
        // [over.built]: anything short of two exact matches loses a
        // same-enumeration comparison to the built-in `operator@(T, T)`.
        if (same_enum_comparison && !all_exact(ranks, args.size())) continue;
        if (!read) { maybe = true; continue; }
        if (!selected) return EnumOperatorReading::User;
        if (viable_one && viable_one != d) viable_several = true;
        viable_one = d;
    }
    if (viable_one) {
        if (!maybe && !viable_several) *selected = viable_one;
        return EnumOperatorReading::User;
    }
    if (maybe) return EnumOperatorReading::Undecided;
    return EnumOperatorReading::Builtin;
}

namespace overload_internal {

// Is `base`, a class or an instance of a class template, an accessible and
// unambiguous base of `cls`?
bool converts_to_base(const Declaration* cls, const Declaration* base, SymbolTable& st) {
    return semantics::derived_to_base_convertible(cls, base)
        || concrete_base_convertible(cls, base, st);
}

namespace {

// `recv`'s class inherits `member`.
static bool member_is_inherited_by(const Declaration& member, const Node& recv,
                                   SymbolTable& st, const Scope* scope) {
    const Declaration* base = member.owning_scope && member.owning_scope->kind == ScopeKind::Class
        ? member.owning_scope->owning_decl : nullptr;
    NodePtr type = infer_type(recv, st, scope);
    const Node* t = type.get();
    while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
           && !t->children.empty())
        t = t->children[0].get();
    return inherits_from(t ? class_decl_for_type(*t, st, scope, nullptr) : nullptr, base,
                         member.name);
}

static const Declaration* better_free_operator_ranked(
        SymbolTable& st, const Node& op_node, const Declaration& member,
        const std::vector<const Node*>& args, const Scope* scope,
        std::string_view name, InstanceRegistry& registry,
        Diagnostics& diagnostics) {
    if (args.empty() || !args[0]) return nullptr;
    if (member.is_template) return nullptr;
    // Where every conversion is known, the whole set has one answer; the ranks below are for the rest.
    const OperatorChoice choice = choose_operator(op_node, st, scope);
    if (choice.function && choice.member && !choice.rewritten) return nullptr;

    // The member ranks only the explicit arguments; args[0] is the
    // receiver, which it takes as its implicit object parameter.
    std::vector<const Node*> explicit_args(args.begin() + 1, args.end());
    std::vector<int> member_ranks;
    if (rank_args_vec(member, explicit_args, st, scope, &member_ranks)
            == kRankIncompat) {
        return nullptr;
    }
    if (member_ranks.size() != explicit_args.size()) return nullptr;

    // Same candidate assembly as the free-operator path below:
    // ordinary lookup minus class members, plus ADL (which is what
    // brings hidden friends back in).
    auto functions =
        operator_non_member_candidates(st, args, scope, name, &registry);
    if (functions.empty()) return nullptr;

    PickResult pick = pick_best(functions, args, st, scope, nullptr, &registry);
    std::vector<int> free_ranks;
    if (pick.concrete) {
        if (rank_args_vec(*pick.concrete, args, st, scope, &free_ranks)
                == kRankIncompat) {
            return nullptr;
        }
    } else if (pick.template_decl) {
        // #1515 — a free operator TEMPLATE is a candidate like any
        // other ([over.match.oper]/3): its specialisation is ranked by
        // the same per-argument sequences, with the arguments it
        // deduced. `os << "hi"` on a `basic_ostream` must pick the
        // exact-match `operator<<(basic_ostream<char, Tr>&, const
        // char*)` over the member `operator<<(const void*)`, and
        // `os << 'c'` the `char` template over the member
        // `operator<<(int)` — [over.match.best]/2.5 prefers the
        // non-template only when neither sequence is better, which is
        // the `strictly_better` test below.
        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        std::vector<NodePtr> storage;
        if (rank_template_candidate(*pick.template_decl, args, st, scope,
                                    nullptr, mapping, pack_mapping, storage,
                                    &free_ranks) == kRankIncompat) {
            return nullptr;
        }
    } else {
        return nullptr;
    }
    const auto selected = [&]() -> const Declaration* {
        if (pick.concrete) return pick.concrete;
        const Declaration* instance = materialise_pick(pick, st, registry, diagnostics, scope);
        operand_type_memo_invalidate();
        return instance;
    };
    if (choice.function && !choice.rewritten
        && choice.function == (pick.concrete ? pick.concrete : pick.template_decl)) return selected();
    if (free_ranks.size() != args.size()) return nullptr;
    // [over.match.viable]/4 + [dcl.init.ref]/5.4 — an rvalue reference
    // parameter does not bind an lvalue receiver. The rankers charge
    // that pair a penalty rather than refusing it (#1943), so without
    // this check the [ostream.rvalue] inserter
    // `operator<<(basic_ostream<C, T>&&, const U&)` "beat" the member
    // manipulator inserter for `std::cout << std::boolalpha` (its
    // `const U&` binds the function exactly, the member needs a
    // function-to-pointer conversion) and recursed forever. A
    // forwarding reference, and a parameter that COLLAPSES to an
    // lvalue reference (deduction's `reference_param_kind`,
    // w59-r3) is not refused.
    const Node* p0 = nullptr;
    {
        const Node* fn_ast = nullptr;
        if (pick.concrete) {
            fn_ast = pick.concrete->ast_node;
        } else if (pick.template_decl->template_decl_node) {
            fn_ast = template_wrapped_decl(*pick.template_decl->template_decl_node);
        }
        if (fn_ast && fn_ast->children.size() >= 3 && fn_ast->children[2]
            && fn_ast->children[2]->kind == NodeKind::ParamList) {
            for (const auto& pd : fn_ast->children[2]->children) {
                if (pd && pd->kind == NodeKind::ParamDecl) {
                    if (!pd->children.empty()) p0 = pd->children[0].get();
                    break;
                }
            }
        }
        if (p0
            && reference_param_kind(
                   pick.concrete ? nullptr
                                 : pick.template_decl->template_decl_node.get(),
                   *p0) == ReferenceParamKind::RValue
            && args[0] && value_category::is_lvalue_expr_shape(*args[0])) {
            return nullptr;
        }
    }
    // Receiver slot: anything beyond a cv/reference adjustment means
    // the free candidate is (at best) no better than the member there,
    // and the member's own object-argument sequence is unknown to us —
    // except for an INHERITED member (w59-r2, [over.match.funcs]/5):
    // when the receiver's class is not the member's class, the
    // member's implicit object parameter binds it through a
    // derived-to-base conversion too, and when the free operator's
    // first parameter names that SAME class (template), the two
    // receiver sequences are the same conversion — indistinguishable
    // ([over.ics.rank]/4.4 orders only conversions to DIFFERENT
    // bases). `ostringstream os; os << "x"` then picks the exact-match
    // `operator<<(basic_ostream<char, Tr>&, const char*)` over the
    // inherited member `operator<<(const void*)`, as it does through a
    // `basic_ostream&`.
    const ReceiverSlot slot = free_receiver_slot(
        member, p0, *args[0], free_ranks[0], st, scope);
    if (slot == ReceiverSlot::Worse) return nullptr;
    if (slot == ReceiverSlot::Unknown) return nullptr;
    bool strictly_better = false;
    const Declaration& free_function = pick.concrete ? *pick.concrete : *pick.template_decl;
    const auto by_value = [](const Node* t) {
        return t && ast_helpers::peel_cv(t)->kind != NodeKind::ReferenceType;
    };
    for (std::size_t i = 1; i < free_ranks.size(); ++i) {
        // Added cv orders two reference bindings only ([over.ics.rank]/3.2.6):
        // `const T&` binds an `int` as well as an `int` parameter takes it.
        if (free_ranks[i] <= kRankCvAdjust && member_ranks[i - 1] <= kRankCvAdjust
            && (by_value(ctor_param_type_at(free_function, i))
                || by_value(ctor_param_type_at(member, i - 1)))) continue;
        if (free_ranks[i] > member_ranks[i - 1]) return nullptr;
        if (free_ranks[i] < member_ranks[i - 1]) strictly_better = true;
    }
    // Equal conversion sequences prefer an ordinary function to a
    // specialization of a function template ([over.match.best.general]).
    ObjectArg receiver;
    const bool receiver_known = expression_object_arg(*args[0], scope, receiver, &st);
    const int member_object_rank =
        receiver_known ? object_param_rank(member, receiver) : kRankIncompat;
    const bool receiver_ties = receiver_known && member_object_rank == free_ranks[0];
    // #2537 — the RECEIVER slot decides too ([over.match.best]/2.1 ranks
    // every argument, the implicit object one included): a non-const
    // lvalue binds the free `operator<(S&, int)` exactly and the member
    // `operator<(int) const`'s implicit object parameter only by adding
    // const ([over.ics.rank]/3.2.6), so with the explicit arguments tied
    // the free operator is the better function. A const receiver never
    // reaches here (the free `S&` is not viable, `pick_best` drops it).
    if (receiver_known && member_object_rank != kRankIncompat
        && member_object_rank != kNoObjectIcs && free_ranks[0] != kRankIncompat
        && free_ranks[0] < member_object_rank)
        strictly_better = true;
    // An inherited member's implicit object parameter converts the receiver
    // to its base ([over.match.funcs]/5): a free `operator-(const D&)` binds
    // the `D` better than `B::operator-` does.
    if (free_ranks[0] != kRankIncompat && free_ranks[0] <= kRankCvAdjust
        && member_is_inherited_by(member, *args[0], st, scope))
        strictly_better = true;
    if (slot == ReceiverSlot::Better) strictly_better = true;
    // [over.ics.rank]/3.2.3 distinguishes rvalue-reference binding
    // even when cv-adjustment gives the two sequences equal numbers.
    const bool member_binds_rvalue_better = receiver.is_rvalue
        && member_ref_qual(&member) == MemberRefQual::Rvalue && p0
        && value_category::return_type_category(p0)
               == value_category::OpCallCategory::LValue;
    const bool free_wins_tie = receiver_ties && !member_binds_rvalue_better
        && member.is_specialization && pick.concrete
        && !pick.concrete->is_specialization;
    return strictly_better || free_wins_tie ? selected() : nullptr;
}

// H6 r4 — the member pick stands when no free operator is proven the
// better function — EXCEPT when the member is viable only through an
// UNSCOPED-ENUM argument's promotion / conversion (ranked since H6; the
// prefix found such a member non-viable) while a free / ADL operator
// takes that very ENUMERATION at the same position: that free candidate
// is the user's inserter for the enum (`operator<<(std::ostream&,
// Color)`), and when the receiver slot could not be proven not worse
// (an alias spelling the ranker cannot see through, an unreadable
// class) a silent member pick would print the number. `*undecided` then
// asks the caller to leave the operator unresolved — loud, as before.
const Declaration* better_free_operator(SymbolTable& st,
                                         const Node& op_node,
                                         const Declaration& member,
                                         const std::vector<const Node*>& args,
                                         const Scope* scope,
                                         std::string_view name,
                                         InstanceRegistry& registry,
                                         Diagnostics& diagnostics,
                                         bool* undecided = nullptr) {
    const Declaration* r = better_free_operator_ranked(
        st, op_node, member, args, scope, name, registry, diagnostics);
    if (r || !undecided || args.size() < 2 || member.is_template) return r;
    std::vector<const Node*> explicit_args(args.begin() + 1, args.end());
    std::vector<int> member_ranks;
    if (rank_args_vec(member, explicit_args, st, scope, &member_ranks)
            == kRankIncompat
        || member_ranks.size() != explicit_args.size()) {
        return nullptr;
    }
    std::vector<std::pair<std::size_t, const Node*>> enum_slots;
    for (std::size_t i = 0; i < explicit_args.size(); ++i) {
        if (!explicit_args[i] || member_ranks[i] < kRankPromotion) continue;
        NodePtr hold;
        const Node* t = infer_type_memo(*explicit_args[i], st, scope,
                                        &registry, hold);
        const Declaration* ed =
            t ? enum_decl_of_type_node(t, true, st, scope) : nullptr;
        if (ed && ed->ast_node
            && ed->ast_node->keyword_id != KeywordId::Class
            && ed->ast_node->keyword_id != KeywordId::Struct) {
            enum_slots.emplace_back(i + 1, ed->ast_node);
        }
        operand_type_memo_invalidate();
    }
    if (enum_slots.empty()) return nullptr;
    LookupRequest req;
    req.path = {name};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    auto functions = filter_functions(res);
    if (adl_allowed(res)) {
        auto assoc = associated_entities(args, st, scope, &registry);
        auto adl = adl_lookup_functions(name, assoc.namespaces, assoc.classes, scope);
        if (!adl.empty()) functions = dedupe_by_ast_node(functions, adl);
    }
    for (const Declaration* f : functions) {
        if (!f || !f->ast_node || f->is_template) continue;
        if (f->owning_scope && f->owning_scope->kind == ScopeKind::Class) {
            continue;
        }
        const Node& fd = *f->ast_node;
        if (fd.children.size() < 3 || !fd.children[2]
            || fd.children[2]->kind != NodeKind::ParamList) {
            continue;
        }
        std::vector<const Node*> ptypes;
        for (const auto& pd : fd.children[2]->children) {
            if (pd && pd->kind == NodeKind::ParamDecl && !pd->children.empty()) {
                ptypes.push_back(pd->children[0].get());
            }
        }
        if (ptypes.size() != args.size()) continue;
        // A free operator whose first parameter provably names a class the
        // receiver is not (nor derives from) is no candidate at all.
        int reach = -1;
        (void)free_receiver_slot(member, ptypes[0], *args[0], kRankIncompat,
                                 st, scope, &reach);
        if (reach == 0) continue;
        for (const auto& [pos, en] : enum_slots) {
            const Declaration* pe = enum_decl_of_type_node(
                ptypes[pos], true, st,
                f->owning_scope ? f->owning_scope : scope);
            if (pe && pe->ast_node == en) {
                *undecided = true;
                return nullptr;
            }
        }
    }
    return nullptr;
}

}  // namespace

// The base `B` of a `using B::operator=;` in `cls` whose implicit assignment takes an object of
// `from`: `from` is `B` or derives from it (`directly`), or the same holds in `B`. As it is written, or
// null. `*barred`: the declaration is not public.
NodePtr base_whose_assignment_takes(const Declaration& cls, const Declaration& from, SymbolTable& st,
                                    const InstanceRegistry& registry, bool& directly,
                                    bool* barred, int depth) {
    const Node* const body = cls.ast_node && cls.ast_node->kind == NodeKind::ClassDecl
            && !cls.ast_node->children.empty() ? cls.ast_node->children.back().get() : nullptr;
    if (!body || body->kind != NodeKind::ClassBody || depth > 16) return nullptr;
    const Node* access = nullptr;
    for (const auto& member : body->children) {
        if (member && member->kind == NodeKind::AccessSpec) access = member.get();
        const Node* const named = member && member->kind == NodeKind::UsingDecl && !member->children.empty()
            ? member->children[0].get() : nullptr;
        if (!named || named->kind != NodeKind::QualifiedName || named->children.size() < 2
            || !named->children.back() || named->children.back()->kind != NodeKind::OperatorName
            || named->children.back()->punct_id != PunctuatorId::Assign) continue;
        NodePtr base = deep_copy(*named);
        base->children.pop_back();
        if (base->children.size() == 1) {
            NodePtr name = std::move(base->children[0]);
            base = std::move(name);
        }
        const Declaration* const owner = class_decl_for_type(*base, st, cls.introduced_scope, &registry);
        if (!owner || owner == &cls) continue;
        directly = &from == owner || class_derives(&from, owner, st);
        bool further = false;
        if (!directly && !base_whose_assignment_takes(*owner, from, st, registry, further, nullptr, depth + 1)) continue;
        if (barred && (access ? access->keyword_id != KeywordId::Public : body->keyword_id == KeywordId::Class))
            *barred = true;
        return base;
    }
    return nullptr;
}

// `using B::operator=;` in the class of `x` for `x = y`: is an implicit operator of `B` better than the declared ones?
bool implicit_of_base_is_chosen(const Node& assignment, SymbolTable& st, const Scope* scope,
                                const InstanceRegistry& registry) {
    NodePtr types[2];
    const Declaration* classes[2] = {};
    for (std::size_t i = 0; i < 2; ++i) {
        const Node* const operand = assignment.children.size() == 2 ? assignment.children[i].get() : nullptr;
        types[i] = operand ? infer_operand_type(*operand, st, scope, &registry) : nullptr;
        classes[i] = types[i] ? class_decl_for_type(strip_cv_ref(*types[i]), st, scope, &registry) : nullptr;
        if (!classes[i]) return false;
        const auto category = arg_category(*operand, types[i].get(), st, scope);
        if (category == refbind::Category::Unknown) return false;
        if (types[i]->kind == NodeKind::ReferenceType) types[i] = NodePtr(std::move(types[i]->children[0]));
        auto reference = std::make_unique<Node>();
        reference->kind = NodeKind::ReferenceType;
        reference->punct_id = category == refbind::Category::LValue ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
        reference->children.push_back(std::move(types[i]));
        types[i] = std::move(reference);
    }
    bool directly = false;
    return base_whose_assignment_takes(*classes[0], *classes[1], st, registry, directly)
        && assigned_by_implicit_of_base(*types[0], *types[1], st, scope);
}

namespace {

// `using P::operator=;` names the assignment operators that `P` declares implicitly too. They have
// no declaration, so `q = p` found none; what one of them takes exactly ([namespace.udecl]/14 keeps
// it, as its parameter is of another class) is written `static_cast<P&>(q) = p`, for an lvalue `q`.
bool assign_to_the_base_of_a_using_declaration(Node& op_node, SymbolTable& st, Scope* scope,
                                               const InstanceRegistry& registry) {
    if (op_node.kind != NodeKind::BinaryOp || op_node.children.size() != 2 || !op_node.children[0]
        || !op_node.children[1] || op_node.is_init_assign) return false;
    const auto class_of = [&](const NodePtr& type) {
        return type ? class_decl_for_type(strip_cv_ref(*type), st, scope, &registry) : nullptr;
    };
    const NodePtr to = infer_operand_type(*op_node.children[0], st, scope, &registry);
    const Declaration* const cls = class_of(to);
    if (!cls || top_cv_quals(*to)) return false;
    const Declaration* const from = class_of(infer_operand_type(*op_node.children[1], st, scope, &registry));
    if (!from || from == cls || class_derives(from, cls, st)) return false;
    bool directly = false;
    NodePtr base = base_whose_assignment_takes(*cls, *from, st, registry, directly);
    if (!base || arg_category(*op_node.children[0], to.get(), st, scope) != refbind::Category::LValue) return false;
    const auto wrap = [&](NodeKind kind, NodePtr child) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = op_node.children[0]->start_loc;
        n->end_loc = op_node.children[0]->end_loc;
        n->tu_index = op_node.tu_index;
        n->tu_order = op_node.tu_order;
        n->children.push_back(std::move(child));
        return n;
    };
    NodePtr to_base = wrap(NodeKind::ReferenceType, std::move(base));
    to_base->punct_id = PunctuatorId::Amp;
    NodePtr cast = wrap(NodeKind::NamedCast, std::move(to_base));
    cast->keyword_id = KeywordId::StaticCast;
    cast->children.push_back(std::move(op_node.children[0]));
    op_node.children[0] = std::move(cast);
    return directly || assign_to_the_base_of_a_using_declaration(op_node, st, scope, registry);
}

}  // namespace

// Resolve an operator-shaped node (BinaryOp / UnaryOp /
// PostfixUnaryOp / SubscriptExpr) by looking up the corresponding
// `operator<X>` function and picking the best overload. Considers
// both free `operator<X>(L, R)` and member `L::operator<X>(R)`
// declarations; the member form is preferred when both yield a
// viable unique candidate (matching the C++ convention that
// member operators "own" the receiver type) unless the free one is a
// better function for the explicit arguments (#339).
static void pick_operator(SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          Node& op_node, Scope* scope,
                          const std::vector<const Node*>& args,
                          std::string_view name, PickProbe& member_probe) {
    if (name.empty()) return;
    const DecltypeAnswersKept one_question;
    // #2714 — `__builtin_addressof(x)`'s fold: the built-in `&` only.
    if (op_node.kind == NodeKind::UnaryOp && op_node.is_builtin_addressof)
        return;
    op_node.operator_proven_ambiguous = false;
    op_node.call_proven_unviable = false;
    // time7 — one memo of the operands' types for this site; every step
    // below that can instantiate or pin (`try_member_operator`,
    // `pick_best`, `materialise_pick`) is followed by an invalidation.
    OperandTypeMemoScope operand_memo(op_node);

    // refbind S2 — [over.match.oper]/3: the candidate set of `x == y`
    // is the member, non-member and built-in candidates of `x == y`
    // TOGETHER with the reversed rewritten candidates `y == x`, ranked
    // in ONE comparison ([over.match.best]/2.1), and only an
    // INDISTINGUISHABLE pair falls to the /2.8 tie-break that prefers
    // the non-rewritten candidate. #404's "an in-order candidate beats
    // any reversed one" took the in-order pick whatever its conversions
    // cost, so `d == x` with `bool operator==(const B&, const P&)` (D →
    // B a derived-to-base conversion) beat the reversed member
    // `x.operator==(const D&)` (two exact matches). The reversed set is
    // read only when the in-order winner is not already an exact match on
    // both operands.
    const bool eq_reversible = ((op_node.punct_id == PunctuatorId::Equal && name == "operator==")
        || (op_node.punct_id == PunctuatorId::Spaceship && name == "operator<=>"))
        && args.size() == 2 && args[0] && args[1]
        && (operand_is_class_typed(*args[0], st, scope, &registry)
            || operand_is_class_typed(*args[1], st, scope, &registry));
    // `x != y` and `x < y` have rewritten candidates too. A function that takes both operands as they
    // are cannot be worse than one of those; the rest, and what derive_comparison_ops.cpp made
    // beside a defaulted operator, competes with them (`rewritten_beats`).
    const PunctuatorId punct = op_node.punct_id;
    const bool rewritable = !eq_reversible && args.size() == 2 && args[0] && args[1]
        && name == op_name_for_punct(punct)
        && (punct == PunctuatorId::NotEqual || punct == PunctuatorId::Less || punct == PunctuatorId::Greater
            || punct == PunctuatorId::LessEqual || punct == PunctuatorId::GreaterEqual)
        && (operand_is_class_typed(*args[0], st, scope, &registry)
            || operand_is_class_typed(*args[1], st, scope, &registry));
    const auto takes_operands_as_they_are = [](const std::vector<int>& ranks) {
        return !ranks.empty() && std::all_of(ranks.begin(), ranks.end(), [](int r) {
            return r != kRankIncompat && r <= kRankCvAdjust; });
    };
    const Declaration* member_in_order = nullptr;
    bool member_in_order_is_free = false;
    const Declaration* member_chosen = nullptr;   // a template, where `m` is a specialization of it
    const Declaration* m = try_member_operator(st, args, scope, name,
                                               &registry, &diagnostics, &member_probe, &member_chosen);
    const bool of_member_template = m && member_chosen && member_chosen->is_template;
    operand_type_memo_invalidate();
    if (name == "operator=" && op_node.punct_id == PunctuatorId::Assign
        && (!m || implicit_of_base_is_chosen(op_node, st, scope, registry))
        && assign_to_the_base_of_a_using_declaration(op_node, st, scope, registry)) {
        operand_type_memo_invalidate();
        return;
    }
    // refbind S4 — a class assignment with no viable `operator=`.
    if (!m && name == "operator=" && op_node.punct_id == PunctuatorId::Assign) {
        note_unviable_assignment(op_node, args, st, scope, &registry);
        operand_type_memo_invalidate();
    }
    if (m) {
        bool undecided = false;
        const Declaration* freer =
            better_free_operator(st, op_node, *m, args, scope, name, registry,
                                 diagnostics, &undecided);
        // H6 r4 — see `free_receiver_slot`: an undecidable receiver slot
        // where the member is viable only through an enum promotion is
        // left unresolved (the built-in-on-a-class Placeholder, loud).
        if (undecided) return;
        // refbind S2 — an in-order `==` competes with its REVERSED
        // rewritten candidates ([over.match.oper]/3.4.4): decided below,
        // once the rewrite machinery exists.
        // A specialization of an operator template is chosen again below, where its template is known.
        const bool freer_is_instance = rewritable && freer && freer->is_specialization;
        bool settled = !eq_reversible;
        // A rewritten candidate that is no template is better than a specialization ([over.match.best.general]/2.5).
        if (settled && rewritable && !freer && of_member_template) {
            settled = false;
        } else if (settled && rewritable) {
            const Declaration& in_order = freer ? *freer : *m;
            const std::vector<const Node*> given(args.begin() + (freer ? 0 : 1), args.end());
            std::vector<int> ranks;
            settled = !is_derived_comparison(in_order) && !freer_is_instance
                && rank_args_vec(in_order, given, st, scope, &ranks) != kRankIncompat
                && takes_operands_as_they_are(ranks);
            operand_type_memo_invalidate();
        }
        if (settled) {
            // #1905 — the implicit copy / move assignment is a candidate
            // `try_member_operator` cannot see (it has no Declaration).
            // When it is the best one, the site is the class's own
            // assignment, which is what an UNPINNED `=` on a class means
            // to every later phase (the synthesized operator, or the
            // trivial / deleted verdict the lowering asks for).
            if (!freer && name == "operator="
                && op_node.punct_id == PunctuatorId::Assign) {
                const ImplicitAssignmentPick implicit =
                    pick_implicit_assignment(op_node, m, st, scope);
                operand_type_memo_invalidate();
                if (implicit.kind != ImplicitAssignmentPick::None) {
                    op_node.resolved_decl = nullptr;
                    op_node.is_reversed_operands = false;
                    return;
                }
                if (implicit.ambiguous && unviable_verdict_wanted() && !g_template_body_depth
                    && !g_requirement_depth && !g_verdict_mute_depth) {
                    refuse_ambiguous(op_node, scope, "call to 'operator=' is ambiguous (the implicit assignment is as good)");
                    return;
                }
            }
            op_node.resolved_decl = freer ? freer : m;
            op_node.is_reversed_operands = false;
            return;
        }
        if (!freer_is_instance) {
            member_in_order = freer ? freer : m;
            member_in_order_is_free = freer != nullptr;
        }
    }

    LookupRequest req;
    req.path = {name};
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    // c2-r2 — [basic.lookup.unqual]/1 + [basic.scope.pdecl]: the
    // unqualified half of an operator's candidate set is looked up AT
    // the operator, the same ONE rule a call's callee uses (#1601 r2
    // `lookup_visible_at` + #682 `drop_declarations_after`, below after
    // the ADL merge). The set is kept RAW until then — the forward-
    // redeclaration collapse would discard the early declaration a
    // later definition is visible through.
    LookupResult res = lookup_visible_at(st, req, op_node.tu_order);
    auto functions = function_decls_of(res);
    // Drop class-member candidates from the free-operator search.
    // `try_member_operator` above already ran the member-operator
    // path against the LHS's class scope; if it didn't pick a
    // target, no class member should hide a built-in primitive
    // operator on a non-class LHS. CB-71: without this filter,
    // ordinary lookup from inside a method body sees the enclosing
    // class's own `operator++` overloads and pick_best happily
    // picks one for `++int_field` — leading to a recursive call
    // with the field's `int*` shoved into a `Class*` `this` slot
    // and the body's next field access fails on a non-struct
    // value.
    functions.erase(
        std::remove_if(functions.begin(), functions.end(),
            [](const Declaration* d) {
                return d && d->owning_scope
                    && d->owning_scope->kind == ScopeKind::Class;
            }),
        functions.end());
    // Built-in / primitive-only fallback (CB-45): when neither
    // operand is class-typed (both are BuiltinType / pointer /
    // etc.) the operator should resolve via the language's
    // built-in operator semantics, not via a user-defined free
    // operator overload. ordinary lookup happily surfaces a
    // `template<class T> X operator+(const X&, const X&)` from
    // some unrelated header; pick_best then fails to reject it
    // cleanly when one side's deduction picks up the int through
    // an SFINAE-trapped substitution path, and the call lowering
    // routes `int + int` through the wrong overload. Restrict the
    // free-operator search to candidate sets that include at
    // least one operand whose type is class-shaped — matching the
    // C++ overload-resolution rule that built-in candidates only
    // compete with user-defined operators when at least one
    // operand is of class / enumeration type ([over.match.oper]/3.4).
    {
        bool any_class_operand = false;
        for (const Node* a : args) {
            if (a && operand_is_class_typed(*a, st, scope, &registry)) {
                any_class_operand = true;
                break;
            }
        }
        if (!any_class_operand) {
            functions.clear();
        }
    }

    // ADL for free operators: `a + b` may find `operator+` in the
    // namespace of `a` or `b`. Same merge-and-dedupe approach as the
    // call-site path, including hidden-friend ADL via associated
    // classes (`friend bool operator==(X, X) { … }` declared inline
    // inside `X` is reachable here even though ordinary lookup
    // doesn't surface it). Operators are always unqualified at the
    // call site (no `ns::operator+` syntax), so the qualification-
    // suppression check used by resolve_callee doesn't apply here.
    //
    // c2-r2 — the position rule covers the ADL half too: outside a
    // template, ADL runs at the operator, and a declaration made after
    // it is not visible there ([basic.lookup.argdep]/4 looks in the
    // associated namespaces as they are at that point). Inside a
    // template (the primary's body, or an instance's copy walked through
    // `resolve_one_instance_tree`, which carries the DEFINITION's
    // `tu_order` — `g_instance_body_depth`) the ADL half is the point-of-
    // instantiation lookup of [temp.dep.candidate] and is exempt, so a
    // dependent `(t, 7)` still finds an `operator,` declared between the
    // template and its instantiation; the ordinary half is filtered at
    // the definition either way. When NOTHING is visible the operator
    // has no user candidate (`NoneVisible::DropLate`, below): the
    // built-in reading — the comma's, an enum's promoted `+`. A
    // later-only operator used to WIN
    // (`a + 1` on an enum returned the later `operator+`; `(c, 42)` the
    // later `operator,`).
    std::unordered_set<const Node*> poi_exempt;
    if (adl_allowed(res)) {
        auto assoc = associated_entities(args, st, scope, &registry);
        auto adl = adl_lookup_functions(name, assoc.namespaces, assoc.classes, scope, unit_of_written(op_node));
        if (!adl.empty()) {
            if (overload_internal::sees_later_operators(op_node, scope)) {
                for (const Declaration* d : adl) {
                    if (d && d->ast_node) poi_exempt.insert(d->ast_node);
                }
            }
            functions = dedupe_by_ast_node(functions, adl);
        }
    }
    drop_operators_declared_after(functions, op_node, poi_exempt, st, args, scope, name, &registry);
    if (args[0])
        for (const Declaration* d : explicit_object_operators(*args[0], name, st, scope, &registry)) functions.push_back(d);
    // The collapse runs once, over the merged set: ADL can re-add a
    // friend forward-declaration (or any free forward decl), re-tying
    // the picker against the body-bearing definition. CB-167.
    drop_forward_redeclarations(functions, &st.target_info());

    // [over.match.oper]/3.2: when no operand is a class, an enum-only
    // nonmember candidate must take the corresponding enumeration (or
    // a reference to it). A converting constructor of an unrelated class
    // does not make that function an eligible operator candidate.
    std::vector<const Declaration*> operand_enums;
    const bool enum_only =
        operands_are_enum_only(args, st, scope, &registry, operand_enums);
    if (enum_only) {
        const std::size_t before_filter = functions.size();
        functions.erase(std::remove_if(functions.begin(), functions.end(),
            [&](const Declaration* fn) {
                return enum_only_operator_excludes(fn, args, operand_enums,
                                                   st, &registry);
            }), functions.end());
        if (functions.empty() && before_filter && args.size() == 2
            && operand_enums[0] != operand_enums[1]) {
            bool scoped_enum = false;
            for (const Declaration* ed : operand_enums)
                scoped_enum |= ed && ed->ast_node
                    && (ed->ast_node->keyword_id == KeywordId::Class
                        || ed->ast_node->keyword_id == KeywordId::Struct);
            const auto p = op_node.punct_id;
            const bool comparison = p == PunctuatorId::Equal || p == PunctuatorId::NotEqual
                || p == PunctuatorId::Less || p == PunctuatorId::Greater
                || p == PunctuatorId::LessEqual || p == PunctuatorId::GreaterEqual
                || p == PunctuatorId::Spaceship;
            if (scoped_enum && comparison && unviable_verdict_wanted()
                && !g_template_body_depth && !g_requirement_depth && !g_verdict_mute_depth) {
                record_or_stamp_unviable(op_node, op_node,
                    "no eligible operator for comparison of a scoped enumeration with a different type");
                return;
            }
        }
    }

    // C++20 [over.match.oper]/3.4 — the REWRITTEN candidates of the six
    // equality / relational operators, ranked in ONE place (#2026 r2).
    //
    //   `x != y`  : `!(x == y)` and the reversed `!(y == x)`;
    //   `x == y`  : the reversed `y == x` (the in-order `==` IS the
    //               non-rewritten set above);
    //   `x @ y`   : `(x <=> y) @ 0` and the reversed `0 @ (y <=> x)`
    //               for `<` `>` `<=` `>=`.
    //
    // They are reached when the non-rewritten user set (`functions` /
    // the member form) has no viable candidate — CB-109: an unrelated
    // template that ranked incompat must not suppress the synthesised
    // path. From there every surviving candidate competes in ONE
    // ranking by its per-argument conversion sequences
    // ([over.match.best]/2.1), with the two C++20 tie-breaks:
    //   /2.8 — a NON-rewritten candidate beats a rewritten one: here the
    //          built-in candidates of [over.built] (reached through a
    //          class operand's conversion function, [over.match.oper]/7)
    //          — `struct S { operator int() const; }; struct Q { Q(S); };
    //          strong_ordering operator<=>(int, const Q&);  s < 5` ties
    //          the built-in `int < int` (S → int user-defined, 5 exact)
    //          with the reversed `0 < (5 <=> Q(s))` (5 exact, S → Q
    //          user-defined), and the BUILT-IN wins (w93rv-r / r2);
    //   /2.9 — among rewritten candidates the in-order one beats the
    //          reversed one.
    // Before, a "try in order, then reversed, then fall to the
    // built-in" LADDER took the first viable rewrite whatever the
    // built-in candidate's conversions were.
    //
    // A built-in candidate is modelled one-sidedly: only arithmetic
    // `operator@(L, R)` over promoted arithmetic types ([over.built]
    // /13–/14), and only when EVERY operand's conversion to one of them
    // is provable (a class operand through a non-explicit conversion
    // function); a pointer / member-pointer / enumeration-pair built-in
    // is never assumed, so such a site keeps the rewritten candidate.

    // One rewritten candidate over one operand order: member form first
    // (receiver = `cand_args[0]`), then ordinary lookup + ADL. Nothing
    // is materialised here — only the ranking's winner is (below).
    // The implicit object parameter of member operator `d` against the
    // receiver EXPRESSION `recv` — `object_param_rank`, the rule every
    // member ranker applies — when the receiver's cv and category are
    // known; otherwise (and for a static member) Exact, the historical
    // stand-in.
    auto receiver_object_rank = [&](const Declaration& d,
                                    const Node& recv) -> int {
        ObjectArg obj;
        if (!expression_object_arg(recv, scope, obj, &st)) return kRankExact;
        const int r = object_param_rank(d, obj);
        if (r == kNoObjectIcs) return kRankExact;
        // [over.match.funcs]/5: the object parameter of an inherited member is a reference to the base.
        return r != kRankIncompat && r <= kRankCvAdjust && member_is_inherited_by(d, recv, st, scope) ? kRankConversion : r;
    };
    // [over.match.best]/2.1 over two per-argument rank vectors in the
    // WRITTEN operand order (a lower rank is a better sequence): +1 when
    // `a` is better, -1 when `b` is, 0 when neither (equal or mixed).
    auto compare_ranks = [](const std::vector<int>& a,
                            const std::vector<int>& b) -> int {
        if (a.empty() || a.size() != b.size()) return 0;
        bool a_better = false, b_better = false;
        for (std::size_t i = 0; i < a.size(); ++i) {
            if (a[i] < b[i]) a_better = true;
            if (b[i] < a[i]) b_better = true;
        }
        if (a_better && !b_better) return 1;
        if (b_better && !a_better) return -1;
        return 0;
    };
    struct RewriteCand {
        bool found = false;
        const Declaration* member = nullptr;  // materialised already
        const Declaration* member_template = nullptr;   // of which `member` is a specialization
        PickResult pick;                      // a free candidate
        std::vector<int> ranks;  // per `cand_args` slot; empty = unknown
    };
    auto find_rewrite_candidate =
            [&](std::string_view target,
                const std::vector<const Node*>& cand_args) -> RewriteCand {
        RewriteCand rc;
        RewriteCand of_member;   // one that converts an operand: a better function may be no member
        const Declaration* chosen = nullptr;
        const Declaration* mem =
            try_member_operator(st, cand_args, scope, target,
                                &registry, &diagnostics, nullptr, &chosen);
        operand_type_memo_invalidate();
        // refbind S2 — a member the receiver cannot bind (a non-const
        // member on a const object, a ref-qualifier against the
        // receiver's category: `object_param_rank`) is no candidate of
        // this order; the non-member candidates are.
        const int mem_obj = mem && !cand_args.empty() && cand_args[0]
            ? receiver_object_rank(*mem, *cand_args[0]) : kRankExact;
        // The class of the first operand, for an `operator==` that is a member.
        const Declaration* object = nullptr;
        if (mem && target == "operator==" && !cand_args.empty() && cand_args[0]) {
            const NodePtr type = infer_operand_type(*cand_args[0], st, scope, &registry);
            object = type ? class_decl_for_type(*type, st, scope, &registry) : nullptr;
        }
        if (mem && mem_obj != kRankIncompat
            && (target != "operator==" || is_rewrite_target(*mem, object, st))) {
            rc.found = true;
            rc.member = mem;
            rc.member_template = chosen && chosen->is_template ? chosen : nullptr;
            if (!mem->is_template && cand_args.size() >= 1) {
                std::vector<const Node*> explicit_args(cand_args.begin() + 1,
                                                       cand_args.end());
                std::vector<int> r;
                if (rank_args_vec(*mem, explicit_args, st, scope, &r)
                        != kRankIncompat
                    && r.size() == explicit_args.size()) {
                    // The implicit object parameter binds the receiver.
                    rc.ranks.push_back(mem_obj);
                    rc.ranks.insert(rc.ranks.end(), r.begin(), r.end());
                }
            }
            operand_type_memo_invalidate();
            if (rc.ranks.empty() || takes_operands_as_they_are(rc.ranks)) return rc;
            of_member = std::move(rc);
            rc = RewriteCand{};
        }
        LookupRequest t_req;
        t_req.path = {target};
        t_req.from_scope = scope;
        t_req.kind = LookupKind::Ordinary;
        // Positioned as the in-order candidates above are.
        LookupResult t_res = lookup_visible_at(st, t_req, op_node.tu_order);
        auto t_fns = function_decls_of(t_res);
        std::unordered_set<const Node*> t_exempt;
        if (adl_allowed(t_res)) {
            auto assoc = associated_entities(cand_args, st, scope, &registry);
            auto adl = adl_lookup_functions(target, assoc.namespaces, assoc.classes, scope, unit_of_written(op_node));
            if (!adl.empty()) {
                if (overload_internal::sees_later_operators(op_node, scope))
                    for (const Declaration* d : adl)
                        if (d && d->ast_node) t_exempt.insert(d->ast_node);
                t_fns = dedupe_by_ast_node(t_fns, adl);
            }
        }
        drop_operators_declared_after(t_fns, op_node, t_exempt, st, args, scope, name, &registry);
        for (const Declaration* d : explicit_object_operators(*cand_args[0], target, st, scope, &registry)) t_fns.push_back(d);
        drop_forward_redeclarations(t_fns, &st.target_info());
        if (target == "operator==")
            t_fns.erase(std::remove_if(t_fns.begin(), t_fns.end(), [&](const Declaration* d) {
                return d && !is_rewrite_target(*d, nullptr, st); }), t_fns.end());
        if (t_fns.empty()) return of_member;
        rc.pick = pick_best(t_fns, cand_args, st, scope, nullptr, &registry);
        operand_type_memo_invalidate();
        if (rc.pick.concrete) {
            rc.found = true;
            if (rank_args_vec(*rc.pick.concrete, cand_args, st, scope,
                              &rc.ranks) == kRankIncompat) {
                rc.ranks.clear();
            }
        } else if (rc.pick.template_decl) {
            rc.found = true;
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            if (rank_template_candidate(*rc.pick.template_decl, cand_args,
                                        st, scope, nullptr, mapping,
                                        pack_mapping, storage, &rc.ranks)
                    == kRankIncompat) {
                rc.ranks.clear();
            }
        }
        operand_type_memo_invalidate();
        if (rc.ranks.size() != cand_args.size()) rc.ranks.clear();
        if (of_member.found && compare_ranks(rc.ranks, of_member.ranks) <= 0) return of_member;
        return rc;
    };
    auto materialise_rewrite = [&](RewriteCand& rc) -> const Declaration* {
        if (!rc.found) return nullptr;
        if (rc.member) return rc.member;
        const Declaration* d =
            materialise_pick(rc.pick, st, registry, diagnostics, scope);
        operand_type_memo_invalidate();
        return d;
    };
    // The best built-in arithmetic candidate's per-operand ranks, in the
    // written order, or empty when one is not provable (see above).
    // `with_enum_family` adds the [over.built]/16 `operator@(T, T)` of an
    // enumeration T — a candidate of the equality / relational operators
    // only; an arithmetic or bitwise operator's built-in candidates are
    // the promoted-arithmetic ones of /13–/14 alone (#2116).
    auto builtin_operand_ranks =
            [&](const std::vector<const RewriteCand*>& user_cands,
                bool with_enum_family)
            -> std::vector<std::vector<int>> {
        // Static-lifetime synthesised types, as `size_t_builtin_node`.
        auto mk = [](KeywordId k, std::uint8_t mods) -> const Node* {
            Node* n = new Node;
            n->kind = NodeKind::BuiltinType;
            n->keyword_id = k;
            n->type_modifiers = mods;
            return n;
        };
        // [over.built]/13: L and R range over the PROMOTED arithmetic
        // types — the targets a scalar operand is ranked against.
        static const std::vector<const Node*> promoted = {
            mk(KeywordId::Int, 0),
            mk(KeywordId::Int, kTypeModUnsigned),
            mk(KeywordId::Int, kTypeModLong),
            mk(KeywordId::Int, kTypeModUnsigned | kTypeModLong),
            mk(KeywordId::Int, kTypeModLongLong),
            mk(KeywordId::Int, kTypeModUnsigned | kTypeModLongLong),
            mk(KeywordId::Float, 0),
            mk(KeywordId::Double, 0),
            mk(KeywordId::Double, kTypeModLong),
        };
        // A class operand reaches them through a conversion function to
        // ANY arithmetic type (a user-defined conversion followed by a
        // promotion / conversion is still user-defined rank), and the
        // conversion-function probe is by the function's target name.
        static const std::vector<const Node*> via_class = {
            mk(KeywordId::Bool, 0),
            mk(KeywordId::Char, 0),
            mk(KeywordId::Char, kTypeModSigned),
            mk(KeywordId::Char, kTypeModUnsigned),
            mk(KeywordId::Short, 0),
            mk(KeywordId::Short, kTypeModUnsigned),
        };
        if (args.size() != 2) return {};
        // [over.built]/16 — `operator@(T, T)` for an enumeration T: an
        // enum operand's own type is a target for BOTH operands (the
        // enum type may be spelled so no promotion to int is provable
        // here; `kind == ObjectLValue` inside the enum's class).
        std::vector<NodePtr> enum_holds;
        std::vector<const Node*> enum_targets;
        for (const Node* a : args) {
            if (!a || !operand_is_enum_typed(*a, st, scope, &registry)) {
                continue;
            }
            NodePtr hold;
            const Node* t = infer_type_memo(*a, st, scope, &registry, hold);
            if (!t) continue;
            if (!hold) {
                enum_holds.push_back(deep_copy(*t));
                t = enum_holds.back().get();
            } else {
                enum_holds.push_back(std::move(hold));
            }
            enum_targets.push_back(t);
        }
        operand_type_memo_invalidate();
        // Per-operand ranks against ONE built-in candidate family: each
        // operand's best conversion to a type of `targets`, or empty when
        // an operand reaches none of them.
        auto rank_family = [&](const std::vector<const Node*>& targets,
                               bool with_via_class) -> std::vector<int> {
            // `with_via_class` marks the promoted-arithmetic family.
            std::vector<int> out;
            for (const Node* a : args) {
                if (!a) return {};
                NodePtr hold;
                const Node* t =
                    infer_type_memo(*a, st, scope, &registry, hold);
                if (!t) return {};
                const bool is_cls =
                    operand_is_class_typed(*a, st, scope, &registry)
                    && !operand_is_enum_typed(*a, st, scope, &registry);
                const refbind::Category cat = arg_category(*a, t, st, scope);
                int best = kRankIncompat;
                auto probe = [&](const std::vector<const Node*>& ts) {
                    for (const Node* p : ts) {
                        // `T` is the enumeration without its cv ([over.built]/16).
                        const Declaration* const pe = with_via_class ? nullptr
                            : enum_decl_of_type_node(p, true, st, scope);
                        const Declaration* const te = pe
                            ? enum_decl_of_type_node(t, true, st, scope) : nullptr;
                        const int r = pe && te && pe->ast_node == te->ast_node ? kRankExact
                            : conversion_rank(*t, *p, st, scope, scope,
                                              /*allow_udc=*/is_cls, cat);
                        if (r == kRankIncompat) continue;
                        if (best == kRankIncompat || r < best) best = r;
                    }
                };
                probe(targets);
                if (is_cls && with_via_class) probe(via_class);
                // #2116 — [conv.prom]/3-/4: an UNSCOPED enumeration
                // operand promotes to an integral type (its promoted
                // underlying type), which is one of the promoted
                // arithmetic targets — so its best conversion into this
                // family is a promotion, whatever spelling the enum's
                // type has here. A scoped enumeration has no implicit
                // conversion at all (/16's `operator@(T, T)` is its only
                // built-in reading).
                if (with_via_class && !is_cls
                    && (best == kRankIncompat || best > kRankPromotion)
                    && operand_is_enum_typed(*a, st, scope, &registry)) {
                    const Declaration* ed =
                        enum_decl_of_type_node(t, true, st, scope);
                    if (ed && ed->ast_node
                        && ed->ast_node->kind == NodeKind::EnumDecl
                        && ed->ast_node->keyword_id != KeywordId::Class
                        && ed->ast_node->keyword_id != KeywordId::Struct) {
                        best = kRankPromotion;
                    }
                }
                operand_type_memo_invalidate();
                if (best == kRankIncompat) return {};
                // A class operand's conversion is user-defined whatever
                // the standard conversion after it ([over.best.ics]/6).
                if (is_cls && best < kRankUserConversion) return {};
                out.push_back(best);
            }
            return out;
        };
        std::vector<std::vector<int>> fams;
        // [over.built]/13-/14: `operator@(L, R)`, L and R promoted
        // arithmetic, chosen independently per operand.
        std::vector<int> arith = rank_family(promoted, true);
        if (!arith.empty()) fams.push_back(std::move(arith));
        // [over.built]/16: `operator@(T, T)`, one enumeration T for BOTH.
        if (!with_enum_family) enum_targets.clear();
        for (const Node* et : enum_targets) {
            // [over.match.oper]/3.3.4: the built-in `operator@(T, T)` is
            // NOT a candidate when a non-member candidate or rewritten
            // non-member candidate that is not a function template
            // specialization has the same parameter-type-list — here a
            // free non-template rewrite target declared `(T, T)` (by
            // value, top-level cv ignored; its reversed synthesis has
            // the same list). A member target, a template, a `const T&`
            // parameter or an unresolvable spelling keeps the built-in.
            const Declaration* ed =
                enum_decl_of_type_node(et, true, st, scope);
            bool same_list = false;
            for (const RewriteCand* rc : user_cands) {
                if (!ed || !rc || !rc->found || rc->member) continue;
                const Declaration* f = rc->pick.concrete;
                if (!f || f->is_template || param_count(*f) != 2) continue;
                if (f->owning_scope
                    && f->owning_scope->kind == ScopeKind::Class) continue;
                const Scope* fs = f->owning_scope ? f->owning_scope : scope;
                const Declaration* p0 = enum_decl_of_type_node(
                    param_type_at(*f, 0), false, st, fs);
                const Declaration* p1 = enum_decl_of_type_node(
                    param_type_at(*f, 1), false, st, fs);
                if (p0 && p1 && p0->ast_node == ed->ast_node
                    && p1->ast_node == ed->ast_node) {
                    same_list = true;
                }
            }
            if (same_list) continue;
            const std::vector<const Node*> one_enum = {et};
            std::vector<int> er = rank_family(one_enum, false);
            if (!er.empty()) fams.push_back(std::move(er));
        }
        return fams;
    };

    // [over.match.oper]/8 — the rewritten `r @ 0` (reversed: `0 @ r`)
    // is itself an operator expression over the spaceship's result `r`.
    // For a class result it is the function that overload resolution selects
    // for the operands `r` and a literal 0: the category's own
    // `operator@(C, unspecified)` ([cmp.categories]: for
    // `partial_ordering::unordered` every one of them is false), or a better
    // one of the program (#3450). Found HERE, at the producer — ordinary
    // lookup at the operator plus ADL on the category class — and recorded
    // on the node for the lowerer. Null for a scalar result (the built-in
    // `@`) and for a shape this does not model (a member `operator@` on the
    // category). `named_here`: only one that unqualified lookup finds.
    auto find_zero_compare = [&](const Declaration& spaceship, bool rev,
                                 bool named_here = false) -> const Declaration* {
        const Node* const declared_return = spaceship.ast_node
            && (spaceship.ast_node->kind == NodeKind::FuncDef
                || spaceship.ast_node->kind == NodeKind::FuncDecl)
            && !spaceship.ast_node->children.empty()
                ? spaceship.ast_node->children[0].get() : nullptr;
        if (!declared_return) return nullptr;
        const Scope* ret_scope = spaceship.owning_scope
            ? spaceship.owning_scope : scope;
        const auto named_type = [](Node* t) {
            while (t && (t->kind == NodeKind::ReferenceType
                         || t->kind == NodeKind::QualifiedType)) {
                t = t->children.empty() ? nullptr : t->children[0].get();
            }
            return t;
        };
        NodePtr result_type = deep_copy(*declared_return);
        const Node* ret = named_type(result_type.get());
        if (!ret) return nullptr;
        const Declaration* cat =
            class_decl_for_type(*ret, st, ret_scope, &registry);
        // #2997 — a return type spelled through `decltype` or an alias
        // (template) (`auto operator<=>(…) -> decltype(a.v <=> b.v)`,
        // `compare_three_way_result_t<double>`,
        // `common_comparison_category_t<…>`) names its category only
        // once reduced, as every inferred type is: a `decltype` answered
        // from the callee's own pins, scope-less, as `infer_type`
        // answers a call's `decltype` return, and an alias spelling by
        // the one inferred-type walker `reduce_inferred_alias_ids`.
        // Without it no zero comparison was recorded, and the lowerer
        // read a `partial_ordering`'s `value` alone: an unordered
        // result compared `<=` / `>=` TRUE.
        if (!cat && (ret->kind == NodeKind::DecltypeExpr
                     || ret->kind == NodeKind::TemplateId
                     || ret->kind == NodeKind::QualifiedName
                     || ret->kind == NodeKind::NameRef)) {
            NodePtr denoted = deep_copy(*ret);
            for (int i = 0; denoted && !cat && i < 4; ++i) {
                if (denoted->kind == NodeKind::DecltypeExpr) {
                    if (spaceship.is_template) break;
                    denoted = infer_decltype_type(*denoted, st, nullptr,
                                                  &registry);
                } else {
                    reduce_inferred_alias_ids(denoted, st);
                }
                if (denoted) {
                    cat = class_decl_for_type(*denoted, st, ret_scope,
                                              &registry);
                }
            }
            if (cat) result_type = std::move(denoted);
        }
        if (!cat || !cat->owning_scope) return nullptr;
        const std::string_view zname = op_name_for_punct(op_node.punct_id);
        if (zname.empty()) return nullptr;
        LookupRequest z_req;
        z_req.path = {zname};
        z_req.from_scope = scope;
        z_req.kind = LookupKind::Ordinary;
        const std::vector<const Declaration*> unqualified = filter_functions(lookup(st, z_req));
        if (named_here && unqualified.empty()) return nullptr;
        std::vector<Scope*> ns;
        for (Scope* sc = cat->owning_scope; sc; sc = sc->parent) {
            if (sc->kind == ScopeKind::Namespace
                || sc->kind == ScopeKind::Global) {
                ns.push_back(sc);
                break;
            }
        }
        auto adl = adl_lookup_functions(zname, ns, {cat}, scope);
        auto z_fns = dedupe_by_ast_node(unqualified, adl);
        drop_forward_redeclarations(z_fns);
        z_fns.erase(std::remove_if(z_fns.begin(), z_fns.end(),
                                   [](const Declaration* f) { return !f || param_count(*f) != 2; }),
                    z_fns.end());
        // The synthesized result has the category/cv of the declared
        // return type. Run the common picker; a shape match cannot
        // prove that a prvalue binds R& or an lvalue binds R&&.
        Node result;
        result.kind = NodeKind::CastExpr;
        const Node* type = peel_type_alias_chain(result_type.get(), st, ret_scope, &registry);
        if (!type) return nullptr;
        result.children.push_back(deep_copy(*type));
        if (Node* core = named_type(result.children[0].get());
            core && core->kind == NodeKind::NameRef && !core->resolved_decl)
            core->resolved_decl = cat;
        auto dummy = std::make_unique<Node>();
        dummy->kind = NodeKind::IntegerLit;
        result.children.push_back(std::move(dummy));
        Node zero;
        zero.kind = NodeKind::IntegerLit;
        zero.text = "0";
        const std::vector<const Node*> operands = rev
            ? std::vector<const Node*>{&zero, &result}
            : std::vector<const Node*>{&result, &zero};
        PickResult pick = pick_best(z_fns, operands, st, scope, nullptr, &registry);
        if (const Declaration* const p = pick.concrete ? pick.concrete : pick.template_decl;
            named_here && std::none_of(unqualified.begin(), unqualified.end(), [&](const Declaration* d) {
                return p && d->ast_node == p->ast_node; })) return nullptr;
        const Declaration* const best = materialise_pick(pick, st, registry, diagnostics, scope);
        return best && !best->is_deleted ? best : nullptr;
    };

    const auto template_of = [](const RewriteCand& c) { return c.member ? c.member_template : c.pick.template_decl; };
    // Is the rewritten candidate `c` better than `in_order` by the conversions? Where they are equal, a
    // function that is no template, or the more specialized one, comes first (/2.5, /2.6), before /2.8.
    const auto is_better_than = [&](const RewriteCand& c, const std::vector<int>& ranks,
                                    const Declaration& in_order, const std::vector<int>& in_ranks) {
        if (ranks.size() != 2 || in_ranks.size() != 2) return false;
        if (ranks != in_ranks) return compare_ranks(ranks, in_ranks) > 0;
        if (!in_order.is_template || !in_order.template_decl_node) return false;
        const Declaration* const other = template_of(c);
        const bool member = in_order.owning_scope && in_order.owning_scope->kind == ScopeKind::Class;
        if (!other) return c.member || c.pick.concrete;
        if (!other->template_decl_node || member != (c.member != nullptr)) return false;
        const Node& a = *other->template_decl_node;
        const Node& b = *in_order.template_decl_node;
        return is_more_specialized(a, b, st.target_info(), 2)
            || (!is_more_specialized(b, a, st.target_info(), 2) && constraints_may_order(a, b)
                && is_more_constrained(other->associated_constraints(), {}, {}, in_order.associated_constraints(), {}, {},
                                       st, scope, a.children[0].get(), b.children[0].get()));
    };
    auto try_rewritten = [&]() -> bool {
        const PunctuatorId p = op_node.punct_id;
        const bool relational = p == PunctuatorId::Less
            || p == PunctuatorId::Greater || p == PunctuatorId::LessEqual
            || p == PunctuatorId::GreaterEqual;
        const bool eq = p == PunctuatorId::Equal;
        const bool ne = p == PunctuatorId::NotEqual;
        const bool spaceship = p == PunctuatorId::Spaceship;
        if (!relational && !eq && !ne && !spaceship) return false;
        if (args.size() != 2) return false;
        const bool l_cls = operand_is_class_typed(*args[0], st, scope, &registry);
        const bool r_cls = operand_is_class_typed(*args[1], st, scope, &registry);
        if (!l_cls && !r_cls) return false;
        const std::string_view target =
            (relational || spaceship) ? std::string_view("operator<=>")
                       : std::string_view("operator==");
        // The in-order rewritten candidate (`==` has none: its in-order
        // candidates are the non-rewritten set). A member form needs a
        // class receiver; `try_member_operator` declines otherwise.
        RewriteCand in_order;
        if (relational || ne) {
            in_order = find_rewrite_candidate(target, args);
        }
        const std::vector<const Node*> rev_args = {args[1], args[0]};
        RewriteCand reversed = find_rewrite_candidate(target, rev_args);
        // Ranks of the reversed candidate in the WRITTEN operand order.
        std::vector<int> rev_ranks;
        if (reversed.ranks.size() == 2) {
            rev_ranks = {reversed.ranks[1], reversed.ranks[0]};
        }
        // The reversed one wins only when it is better before /2.9, or alone.
        const Declaration* const in_order_template = in_order.found ? template_of(in_order) : nullptr;
        const bool take_reversed = reversed.found
            && (!in_order.found || compare_ranks(rev_ranks, in_order.ranks) > 0
                || (in_order_template && is_better_than(reversed, rev_ranks, *in_order_template, in_order.ranks)));
        RewriteCand* win = take_reversed ? &reversed
                         : (in_order.found ? &in_order : nullptr);
        RewriteCand* other = take_reversed
            ? (in_order.found ? &in_order : nullptr)
            : (reversed.found ? &reversed : nullptr);
        if (!win) return false;
        // /2.1 then /2.8 against the built-in candidate: the rewritten
        // winner is taken only when it is STRICTLY better.
        // The rewritten winner must be better than EVERY viable built-in
        // candidate family to be the best viable function.
        const std::vector<int>& win_ranks =
            take_reversed ? rev_ranks : win->ranks;
        bool builtin_wins = false;
        if (!win_ranks.empty()) {
            std::vector<const RewriteCand*> user_cands;
            user_cands.push_back(&in_order);
            user_cands.push_back(&reversed);
            const std::vector<std::vector<int>> fams =
                builtin_operand_ranks(user_cands, /*with_enum_family=*/true);
            for (const std::vector<int>& bi : fams) {
                if (compare_ranks(win_ranks, bi) <= 0) builtin_wins = true;
            }
        }
        if (builtin_wins) {
            // The built-in operator: no user candidate on the node.
            op_node.resolved_decl = nullptr;
            op_node.is_rewritten_eq = false;
            op_node.is_rewritten_spaceship = false;
            op_node.is_reversed_operands = false;
            op_node.rewritten_zero_cmp = nullptr;
            return true;
        }
        const Declaration* picked = materialise_rewrite(*win);
        bool reversed_pick = take_reversed;
        if (!picked && other) {
            // The winner could not be materialised: the other order.
            picked = materialise_rewrite(*other);
            reversed_pick = !take_reversed;
        }
        if (!picked) return false;
        const Declaration* zero_compare = (relational || spaceship)
            ? find_zero_compare(*picked, reversed_pick) : nullptr;
        // An actual reversed <=> is 0 <=> (rhs <=> lhs). A class
        // result is handled by its selected zero comparison, whose
        // return type is retained by lowering.
        if (spaceship && !reversed_pick) return false;
        if (spaceship && !zero_compare) {
            NodePtr probe = deep_copy(op_node);
            probe->resolved_decl = picked;
            probe->is_reversed_operands = true;
            probe->is_rewritten_spaceship = true;
            probe->rewritten_zero_cmp = nullptr;
            if (!rewrite_reversed_builtin_spaceship(*probe, st, scope, &registry)) return false;
        }
        op_node.resolved_decl = picked;
        op_node.is_reversed_operands = reversed_pick;
        if (relational || spaceship) {
            op_node.is_rewritten_spaceship = true;
            op_node.rewritten_zero_cmp = zero_compare;
        }
        // `x != y` (either order) is `!(x == y)` — both marks apply.
        if (ne) op_node.is_rewritten_eq = true;
        return true;
    };

    // #2116 — [over.match.oper]/3 + [over.match.best]/2.1: the IN-ORDER
    // user candidate (the non-rewritten set above) competes with the
    // built-in candidates of [over.built] exactly as a rewritten one
    // does below, and the built-in operator is the best viable function
    // when its conversion sequences are STRICTLY better. Before, only
    // `try_rewritten` asked: an in-order user candidate won whatever it
    // cost — `a.kind == b` over two enumerators of `MP::Kind` picked
    // `operator==(MP, MP::Kind)` through MP's converting constructor (a
    // user-defined conversion against the built-in `Kind == Kind`'s
    // exact match), so that operator's own body `return a.kind == b;`
    // called itself without end (src/semantics/value_category.h's
    // `MemberProof` under self-interpretation: the #2116 runaway). A tie
    // or a mixed comparison keeps the user candidate (as before); an
    // exact match on every operand cannot be beaten and skips the probe.
    bool builtin_operator_ambiguous = false;
    auto builtin_beats_in_order = [&](const PickResult& p) -> bool {
        if (args.size() != 2 || !args[0] || !args[1]) return false;
        const PunctuatorId pid = op_node.punct_id;
        const bool cmp = pid == PunctuatorId::Equal
            || pid == PunctuatorId::NotEqual || pid == PunctuatorId::Less
            || pid == PunctuatorId::Greater || pid == PunctuatorId::LessEqual
            || pid == PunctuatorId::GreaterEqual
            // #2117 — [over.built]/19–21: `<=>` has the same built-in
            // families (promoted arithmetic, and `T <=> T` of an
            // enumeration T).
            || pid == PunctuatorId::Spaceship;
        const bool arith = pid == PunctuatorId::Plus
            || pid == PunctuatorId::Minus || pid == PunctuatorId::Star
            || pid == PunctuatorId::Slash || pid == PunctuatorId::Percent
            || pid == PunctuatorId::Amp || pid == PunctuatorId::Pipe
            || pid == PunctuatorId::Caret || pid == PunctuatorId::LeftShift
            || pid == PunctuatorId::RightShift;
        bool compound = false;
        bool integral_only = false;
        switch (pid) {
        case PunctuatorId::PercentAssign: case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign: case PunctuatorId::RightShiftAssign:
            integral_only = true; [[fallthrough]];
        case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign:
            compound = true; break;
        default: break;
        }
        if (!cmp && !arith && !compound) return false;
        RewriteCand rc;   // the in-order pick, in the shape the probe reads
        rc.pick.concrete = p.concrete;   // all the probe reads of a pick
        if (p.concrete) {
            rc.found = true;
            if (rank_args_vec(*p.concrete, args, st, scope, &rc.ranks)
                    == kRankIncompat) {
                rc.ranks.clear();
            }
        } else if (p.template_decl) {
            rc.found = true;
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            if (rank_template_candidate(*p.template_decl, args, st, scope,
                                        nullptr, mapping, pack_mapping,
                                        storage, &rc.ranks)
                    == kRankIncompat) {
                rc.ranks.clear();
            }
        }
        operand_type_memo_invalidate();
        if (rc.ranks.size() != 2) return false;
        if (rc.ranks[0] == kRankExact && rc.ranks[1] == kRankExact) {
            // [over.match.best]/2.5: `operator@(T, T)` of an enumeration, no template,
            // beats a specialisation that is as good.
            if (!cmp || p.concrete) return false;
            const std::vector<std::vector<int>> fams =
                builtin_operand_ranks({&rc}, /*with_enum_family=*/true);
            return std::find(fams.begin(), fams.end(), rc.ranks) != fams.end();
        }
        if (compound) {
            // [over.built]/22-25: the left parameter is the exact
            // arithmetic lvalue type, not its promoted value type.
            NodePtr lhs = infer_type(*args[0], st, scope, &registry);
            NodePtr rhs = infer_type(*args[1], st, scope, &registry);
            const Node* l = lhs ? list_type_core(lhs.get(), st, scope, &registry) : nullptr;
            const Node* r = rhs ? list_type_core(rhs.get(), st, scope, &registry) : nullptr;
            if (!l || !r || l->kind != NodeKind::BuiltinType
                || arg_category(*args[0], lhs.get(), st, scope) != refbind::Category::LValue
                || value_category::is_const_qualified_type(lhs.get(), {})) return false;
            const auto li = semantics::int_kind_of(*l);
            const bool lf = semantics::is_floating_type_keyword(l->keyword_id);
            if (!li && (!lf || integral_only)) return false;
            int right_rank = kRankIncompat;
            if (const Declaration* ed = enum_decl_of_type_node(r, true, st, scope)) {
                if (!ed->ast_node || ed->ast_node->keyword_id == KeywordId::Class
                    || ed->ast_node->keyword_id == KeywordId::Struct) return false;
                right_rank = kRankPromotion;
            } else if (const auto ri = semantics::int_kind_of(*r)) {
                right_rank = semantics::promoted_int_kind(*ri, st.target_info()) == *ri
                    ? kRankExact : kRankPromotion;
            } else if (!integral_only && r->kind == NodeKind::BuiltinType
                && (r->keyword_id == KeywordId::Float || r->keyword_id == KeywordId::Double)) {
                right_rank = kRankExact;
            }
            if (right_rank == kRankIncompat) return false;
            const std::vector<int> bi{kRankExact, right_rank};
            bool user_better = false, builtin_better = false;
            for (std::size_t i = 0; i < 2; ++i) {
                user_better |= rc.ranks[i] < bi[i];
                builtin_better |= bi[i] < rc.ranks[i];
            }
            builtin_operator_ambiguous = user_better && builtin_better;
            return builtin_better && !user_better;
        }
        const std::vector<const RewriteCand*> user_cands = {&rc};
        const std::vector<std::vector<int>> fams =
            builtin_operand_ranks(user_cands, cmp);
        for (const std::vector<int>& bi : fams) {
            if (compare_ranks(rc.ranks, bi) < 0) return true;
        }
        return false;
    };

    // refbind S2 — the in-order `==` winner's per-operand ranks (written
    // order) against the reversed rewritten candidate's: the reversed
    // one is taken when it is STRICTLY better (/2.1); equal ranks keep
    // the in-order, non-rewritten candidate (/2.8). A mixed comparison
    // is ambiguous by the standard and keeps the in-order pick, as
    // before (one-sided: never a new rejection). `try_rewritten` then
    // runs its own built-in competition and materialisation.
    auto reversed_beats_in_order = [&](const Declaration& in_order, std::vector<int> in_ranks) -> bool {
        if (!eq_reversible || in_ranks.size() != 2) return false;
        if (in_ranks[0] == kRankExact && in_ranks[1] == kRankExact && !in_order.is_template) {
            return false;   // nothing is strictly better
        }
        const std::vector<const Node*> rev_args = {args[1], args[0]};
        RewriteCand reversed = find_rewrite_candidate(
            op_node.punct_id == PunctuatorId::Spaceship ? "operator<=>" : "operator==", rev_args);
        if (!reversed.found || reversed.ranks.size() != 2) return false;
        const std::vector<int> rev_ranks = {reversed.ranks[1],
                                            reversed.ranks[0]};
        return is_better_than(reversed, rev_ranks, in_order, in_ranks);
    };
    auto pick_ranks = [&](const PickResult& p) -> std::vector<int> {
        std::vector<int> r;
        if (p.concrete) {
            if (rank_args_vec(*p.concrete, args, st, scope, &r)
                    == kRankIncompat) {
                r.clear();
            }
        } else if (p.template_decl) {
            SubstitutionMap mapping;
            SubstitutionPackMap pack_mapping;
            std::vector<NodePtr> storage;
            if (rank_template_candidate(*p.template_decl, args, st, scope,
                                        nullptr, mapping, pack_mapping,
                                        storage, &r)
                    == kRankIncompat) {
                r.clear();
            }
        }
        operand_type_memo_invalidate();
        return r;
    };
    // `in_order` is the best function of the written name. Does another one win, so that the node
    // is pinned here? Where every conversion is known `choose_operator` tells; else a rewritten
    // candidate wins that is better by its conversions.
    auto rewritten_beats = [&](const Declaration& in_order, const std::vector<int>& in_ranks) -> bool {
        const OperatorChoice choice = choose_operator(op_node, st, scope);
        operand_type_memo_invalidate();
        if (choice.function && !choice.rewritten) {
            if (choice.function == &in_order || choice.function->is_template) return false;
            op_node.resolved_decl = choice.function;
            op_node.is_reversed_operands = false;
            return true;
        }
        // What is made beside a `<=>` compares its result with 0 where the class is; here another
        // `operator@` may be the best for that ([over.match.oper]/8).
        if (choice.function)
            return (!is_derived_from(in_order, *choice.function)
                    || (punct != PunctuatorId::NotEqual
                        && find_zero_compare(*choice.function, choice.reversed, /*named_here=*/true)))
                && try_rewritten();
        if (choice.ill_formed || choice.built_in || in_ranks.size() != 2
            || (takes_operands_as_they_are(in_ranks) && !in_order.is_template)) return false;
        const std::string_view target = punct == PunctuatorId::NotEqual ? "operator==" : "operator<=>";
        const RewriteCand same = find_rewrite_candidate(target, args);
        const RewriteCand reversed = find_rewrite_candidate(target, {args[1], args[0]});
        std::vector<int> reversed_ranks = reversed.ranks;
        std::reverse(reversed_ranks.begin(), reversed_ranks.end());
        return (is_better_than(same, same.ranks, in_order, in_ranks)
                || is_better_than(reversed, reversed_ranks, in_order, in_ranks)) && try_rewritten();
    };
    if (member_in_order) {
        std::vector<int> in_ranks;
        if (member_in_order_is_free) {
            PickResult p;
            p.concrete = member_in_order;
            in_ranks = pick_ranks(p);
        } else if (!member_in_order->is_template) {
            // The receiver binds the implicit object parameter, ranked
            // as `find_rewrite_candidate` ranks the reversed member.
            const std::vector<const Node*> explicit_args(args.begin() + 1,
                                                         args.end());
            std::vector<int> r;
            const int obj = receiver_object_rank(*member_in_order, *args[0]);
            if (obj != kRankIncompat
                && rank_args_vec(*member_in_order, explicit_args, st, scope, &r)
                    != kRankIncompat
                && r.size() == explicit_args.size()) {
                in_ranks.push_back(obj);
                in_ranks.insert(in_ranks.end(), r.begin(), r.end());
            }
            operand_type_memo_invalidate();
        }
        const Declaration& in_order = !member_in_order_is_free && of_member_template ? *member_chosen : *member_in_order;
        if (reversed_beats_in_order(in_order, in_ranks) && try_rewritten()) return;
        if (rewritable && rewritten_beats(in_order, in_ranks)) return;
        op_node.resolved_decl = member_in_order;
        op_node.is_reversed_operands = false;
        return;
    }
    if (functions.empty()) {
        // A compound assignment has no rewritten candidates. With no free
        // candidates and no scalar conversion of the class receiver, the
        // member set is the complete viable set, so its ambiguity is final.
        bool compound = false;
        switch (op_node.punct_id) {
        case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign: case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign: case PunctuatorId::RightShiftAssign:
            compound = true; break;
        default: break;
        }
        if (compound && member_probe.ambiguous && !member_probe.undecided
            && unviable_verdict_wanted() && !g_template_body_depth
            && !g_requirement_depth && !g_verdict_mute_depth && !args.empty() && args[0]) {
            NodePtr type = infer_type(*args[0], st, scope, &registry);
            const Declaration* cls = type ? class_decl_for_type(*type, st, scope, &registry) : nullptr;
            if (cls && class_has_no_conversion_function(*cls, 0, &st, &registry)) {
                refuse_ambiguous(op_node, scope, "call to '" + std::string(name) + "' is ambiguous");
                return;
            }
        }
        if (!m) note_unviable_operator(op_node, args, name, functions, st,
                                       scope, &registry);
        try_rewritten();
        return;
    }
    PickResult pick = pick_best(functions, args, st, scope, nullptr, &registry);
    operand_type_memo_invalidate();
    if ((pick.concrete || pick.template_decl) && eq_reversible
        && reversed_beats_in_order(pick.concrete ? *pick.concrete : *pick.template_decl, pick_ranks(pick)) && try_rewritten()) {
        return;
    }
    if (rewritable && (pick.concrete || pick.template_decl)) {
        const Declaration& in_order = pick.concrete ? *pick.concrete : *pick.template_decl;
        const std::vector<int> ranks = pick_ranks(pick);
        if ((is_derived_comparison(in_order) || in_order.is_template || !takes_operands_as_they_are(ranks))
            && rewritten_beats(in_order, ranks)) return;
    }
    const bool builtin_wins = (pick.concrete || pick.template_decl) && builtin_beats_in_order(pick);
    if (builtin_operator_ambiguous && unviable_verdict_wanted()
        && !g_template_body_depth && !g_requirement_depth && !g_verdict_mute_depth) {
        refuse_ambiguous(op_node, scope, "operator is ambiguous between a user function and a built-in candidate");
        return;
    }
    if (builtin_wins) {
        // The built-in operator: no user candidate on the node.
        op_node.resolved_decl = nullptr;
        op_node.is_rewritten_eq = false;
        op_node.is_rewritten_spaceship = false;
        op_node.is_reversed_operands = false;
        op_node.rewritten_zero_cmp = nullptr;
        return;
    }
    const Declaration* main_picked =
        materialise_pick(pick, st, registry, diagnostics, scope);
    operand_type_memo_invalidate();
    if (const Declaration* picked = main_picked) {
        op_node.resolved_decl = picked;
        op_node.is_reversed_operands = false;  // in-order wins (#404)
        return;
    }
    // No viable user-defined operator from the picked set. Try the
    // `!=` → `==`, reversed-`==` and relational → `<=>` rewrites as a
    // fallback so an unrelated template that ranked incompat doesn't
    // suppress the synthesised path.
    if (!m && !pick.concrete && !pick.template_decl) {
        note_unviable_operator(op_node, args, name, functions, st, scope,
                               &registry);
    }
    try_rewritten();
}

// The function that was picked converts an operand, or none was, because two members are equally good: is there a built-in
// candidate that is better, or none that is the best ([over.match.oper]/3.3, [over.match.best.general]/1)? The pick has
// weighed the functions alone, by ranks.
static void weigh_against_built_in(SymbolTable& st, Node& op_node, const Scope* scope, const std::vector<const Node*>& args,
                                   std::string_view name, const PickProbe& member_probe) {
    const Declaration* const picked = op_node.resolved_decl;
    if ((picked && picked->kind != DeclKind::Function) || name == "operator="
        || op_node.is_rewritten_eq || op_node.is_rewritten_spaceship || op_node.is_reversed_operands
        || op_node.operator_proven_ambiguous || g_template_body_depth || args.empty() || !args[0]
        || std::any_of(args.begin(), args.end(), [](const Node* a) { return !a; })) return;
    // `a == b` of one enumeration with an `operator==(const E&, const E&)`, or `(E&, E&)`: it is as good as the built-in
    // `operator==(E, E)`, which is no function of the program. `enum_operator_reading` takes either the one or the other.
    std::vector<const Declaration*> enumerations;
    const bool of_one_enumeration = args.size() == 2 && is_comparison(op_node.punct_id)
        && tu_may_declare_nonmember_operator(st, name, 2)
        && operands_are_enum_only(args, st, scope, st.instance_registry(), enumerations)
        && enumerations[0] && enumerations[0] == enumerations[1];
    if (!picked && !member_probe.ambiguous && !of_one_enumeration) return;
    if (picked && !member_probe.ambiguous && !of_one_enumeration) {
        const Scope* const home = picked->owning_scope;
        std::vector<int> ranks;
        const std::vector<const Node*> given(args.begin() + (home && scope_pred::is_class(home) ? 1 : 0), args.end());
        if (given.empty() || rank_args_vec(*picked, given, st, scope, &ranks) == kRankIncompat
            || std::all_of(ranks.begin(), ranks.end(), [](int r) { return r <= kRankCvAdjust; })) return;
        for (const Node* const a : args) {
            const NodePtr type = infer_operand_type(*a, st, scope, st.instance_registry());
            if (!type || type_reaches_no_builtin_operator(st, *type, scope, /*takes_null=*/false, /*implicitly=*/true)) return;
        }
    }
    const OperatorChoice choice = choose_operator(op_node, st, scope);
    if (choice.built_in) {
        if (!choice.none_viable) op_node.resolved_decl = nullptr;   // else the pick knows better
    } else if (choice.ambiguous && unviable_verdict_wanted() && !g_requirement_depth && !g_verdict_mute_depth) {
        refuse_ambiguous(op_node, scope, "use of the overloaded operator '" + std::string(name.substr(8))
                                     + "' is ambiguous (the operands rank none of the functions and built-in candidates best)");
    }
}

void resolve_operator(SymbolTable& st,
                       InstanceRegistry& registry,
                       Diagnostics& diagnostics,
                       Node& op_node, Scope* scope,
                       const std::vector<const Node*>& args,
                       std::string_view name) {
    PickProbe member_probe;
    pick_operator(st, registry, diagnostics, op_node, scope, args, name, member_probe);
    weigh_against_built_in(st, op_node, scope, args, name, member_probe);
}

namespace {

// The protocol is a signature contract, not a conversion rank. Normalize
// aliases through the same scoped authorities used for ordinary operands.
const Node* numeric_literal_parameter_type(const Node* type,
        const Declaration& d, SymbolTable& st, const Scope* scope,
        NodePtr& decltype_type) {
    const Scope* declared_scope = d.owning_scope ? d.owning_scope : scope;
    for (int hops = 0; type && hops < 16; ++hops) {
        const Node* next = peel_type_alias_chain(type, st, declared_scope,
                                                 st.instance_registry());
        if (next != type) { type = next; continue; }
        if (type->kind == NodeKind::QualifiedType && !type->children.empty()) {
            type = type->children[0].get();
            continue;
        }
        if (type->kind == NodeKind::DecltypeExpr
            && !tree_has_dependent_name_ref(*type)) {
            NodePtr denoted = infer_decltype_type(*type, st, declared_scope,
                                                   st.instance_registry());
            if (denoted) {
                decltype_type = std::move(denoted);
                type = decltype_type.get();
                continue;
            }
        }
        break;
    }
    return type;
}

NumericLiteralProtocol numeric_literal_protocol_impl(const Declaration& d,
        const Node& lit, SymbolTable& st, const Scope* scope) {
    if (!d.ast_node) return NumericLiteralProtocol::Unknown;
    if (d.is_template) {
        const Node* td = d.template_decl_node;
        if (!td || td->children.empty() || !td->children[0]
            || td->children[0]->kind != NodeKind::TemplateParamList
            || td->children[0]->children.size() != 1)
            return NumericLiteralProtocol::Unknown;
        const Node* param = td->children[0]->children[0].get();
        if (!param || param->kind != NodeKind::TemplateNonTypeParam
            || !param->is_pack || param->children.empty())
            return NumericLiteralProtocol::Unknown;
        NodePtr storage;
        const Node* type = numeric_literal_parameter_type(
            param->children[0].get(), d, st, scope, storage);
        if (!type || type->kind != NodeKind::BuiltinType
            || type->keyword_id != KeywordId::Char || type->type_modifiers)
            return NumericLiteralProtocol::Unknown;
        const Node* fn = template_wrapped_decl(*td);
        if (!fn || fn->children.size() < 3 || !fn->children[2]
            || fn->children[2]->kind != NodeKind::ParamList
            || !fn->children[2]->children.empty()) return NumericLiteralProtocol::Unknown;
        return NumericLiteralProtocol::CharacterPack;
    }
    const Node& fn = *d.ast_node;
    if (d.is_dependent
        || (fn.kind != NodeKind::FuncDef && fn.kind != NodeKind::FuncDecl)
        || fn.children.size() < 3 || !fn.children[2]
        || fn.children[2]->kind != NodeKind::ParamList)
        return NumericLiteralProtocol::Unknown;
    const Node& params = *fn.children[2];
    // Only a selected specialization can be the zero-argument numeric
    // protocol. Cached instances never enter a later suffix's candidate set.
    if (params.children.empty() && d.is_specialization)
        return NumericLiteralProtocol::CharacterPack;
    if (params.children.size() != 1) return NumericLiteralProtocol::Other;
    const Node* param = params.children[0].get();
    if (!param || param->kind != NodeKind::ParamDecl || param->is_pack
        || param->children.empty()) return NumericLiteralProtocol::Unknown;
    NodePtr storage;
    const Node* type = numeric_literal_parameter_type(
        param->children[0].get(), d, st, scope, storage);
    if (!type || tree_has_dependent_name_ref(*type)) return NumericLiteralProtocol::Unknown;
    // [dcl.fct]/5: an array-spelled parameter has pointer type, as in
    // lower_param_type. Compare the element, preserving its qualification.
    if ((type->kind == NodeKind::PointerType || type->kind == NodeKind::ArrayType)
        && !type->children.empty() && type->children[0]) {
        Node raw_element;
        raw_element.kind = NodeKind::QualifiedType;
        raw_element.keyword_id = KeywordId::Const;
        auto ch = std::make_unique<Node>();
        ch->kind = NodeKind::BuiltinType;
        ch->keyword_id = KeywordId::Char;
        raw_element.children.push_back(std::move(ch));
        return same_canonical_type(*type->children[0], raw_element, st.target_info())
            ? NumericLiteralProtocol::Raw : NumericLiteralProtocol::Unknown;
    }
    if (type->kind != NodeKind::BuiltinType || type->keyword_id == KeywordId::Auto)
        return NumericLiteralProtocol::Unknown;
    const auto mods = builtin_identity_modifiers(type->keyword_id, type->type_modifiers);
    const bool integer = type->keyword_id == KeywordId::Int
        && mods == (kTypeModUnsigned | kTypeModLongLong);
    const bool floating = type->keyword_id == KeywordId::Double && mods == kTypeModLong;
    return ((lit.kind == NodeKind::IntegerLit && integer)
            || (lit.kind == NodeKind::FloatLit && floating))
        ? NumericLiteralProtocol::Cooked : NumericLiteralProtocol::Other;
}

// Signature comparison is separate: a redeclaration also owes the same
// actual owner, return type, and exception/deletion contract.
bool same_literal_function_identity(const Declaration& a, const Declaration& b, const target::TargetInfo& ti) {
    return a.owning_scope && a.owning_scope == b.owning_scope
        && a.name == b.name && a.is_noexcept == b.is_noexcept && a.is_deleted == b.is_deleted
        && !a.associated_constraints() && !b.associated_constraints()
        && a.ast_node && !a.ast_node->children.empty() && a.ast_node->children[0]
        && b.ast_node && !b.ast_node->children.empty() && b.ast_node->children[0]
        && same_canonical_type(*a.ast_node->children[0], *b.ast_node->children[0], ti);
}

std::vector<const Declaration*> numeric_literal_functions(const LookupResult& found,
        const Node& lit, SymbolTable& st, const Scope* scope) {
    auto functions = function_decls_of(found);
    // A using-declaration introduces the declarations known at that point,
    // not later overloads. A later definition of that SAME function still
    // supplies its body; recover only those declaration-family siblings.
    const std::size_t introduced = functions.size();
    for (std::size_t i = 0; i < introduced; ++i) {
        const Declaration* forward = functions[i];
        if (function_has_body(forward) || !forward->owning_scope
            || !forward->ast_node
            || (lit.tu_order && forward->ast_node->tu_order >= lit.tu_order)) continue;
        const auto* siblings = forward->owning_scope->find_direct(forward->name);
        if (!siblings) continue;
        const auto protocol = numeric_literal_protocol_impl(*forward, lit, st, scope);
        for (const Declaration* body : *siblings) {
            if (body->owning_scope != forward->owning_scope
                || body->kind != DeclKind::Function || !function_has_body(body)
                || body->is_template != forward->is_template
                || !same_literal_function_identity(*forward, *body, st.target_info())) continue;
            bool same = protocol == NumericLiteralProtocol::Raw
                ? numeric_literal_protocol_impl(*body, lit, st, scope) == protocol
                : function_param_lists_equal(forward, body);
            if (same && std::find(functions.begin(), functions.end(), body) == functions.end())
                functions.push_back(body);
        }
    }
    // Keep a later raw definition reachable through an earlier declaration
    // even if one spells the parameter as an array and the other as a pointer.
    // The generic cutoff already preserves families with identical spellings.
    std::unordered_set<const Node*> raw_definitions;
    std::vector<const Declaration*> raw;
    for (const Declaration* d : functions)
        if (numeric_literal_protocol_impl(*d, lit, st, scope) == NumericLiteralProtocol::Raw)
            raw.push_back(d);
    for (const Declaration* d : raw) {
        if (!function_has_body(d)) continue;
        for (const Declaration* earlier : raw) {
            if (earlier->ast_node->tu_order && earlier->ast_node->tu_order < lit.tu_order
                && same_literal_function_identity(*d, *earlier, st.target_info())) {
                raw_definitions.insert(d->ast_node);
                break;
            }
        }
    }
    drop_declarations_after(functions, lit, NoneVisible::DropLate, &raw_definitions);
    return functions;
}

struct NumericLiteralCandidates {
    std::vector<const Declaration*> cooked;
    std::vector<const Declaration*> raw;
    std::vector<const Declaration*> character_packs;
    bool unknown = false;
};

NumericLiteralCandidates numeric_literal_candidates(
        const std::vector<const Declaration*>& functions, const Node& lit,
        SymbolTable& st, const Scope* scope) {
    NumericLiteralCandidates result;
    for (const Declaration* d : functions) {
        if (!d) { result.unknown = true; continue; }
        switch (numeric_literal_protocol_impl(*d, lit, st, scope)) {
            case NumericLiteralProtocol::Cooked: result.cooked.push_back(d); break;
            case NumericLiteralProtocol::Raw: {
                // Every member has the same adjusted const-char-pointer
                // signature. Preserve namespace identity while collapsing
                // a forward declaration and its array/pointer-spelled body.
                const Declaration** prior = nullptr;
                for (auto& r : result.raw) {
                    if (same_literal_function_identity(*d, *r, st.target_info())) {
                        prior = &r;
                        break;
                    }
                }
                if (!prior) result.raw.push_back(d);
                else if (!function_has_body(*prior) && function_has_body(d)) *prior = d;
                break;
            }
            case NumericLiteralProtocol::CharacterPack:
                if (d->is_template) result.character_packs.push_back(d);
                break;
            case NumericLiteralProtocol::Unknown: result.unknown = true; break;
            case NumericLiteralProtocol::Other: break;
        }
    }
    return result;
}

// Shared by selection and the read-only lowering diagnostic query.
const char* numeric_literal_selection_error(const NumericLiteralCandidates& eligible,
                                             const Node& lit) {
    if (!eligible.cooked.empty())
        return lit.literal_magnitude_overflow
            ? "integer user-defined literal exceeds unsigned long long range" : nullptr;
    if (eligible.unknown) return nullptr;
    if (!eligible.raw.empty() && !eligible.character_packs.empty())
        return "ambiguous raw and template numeric literal operators";
    if (eligible.raw.size() > 1) return "ambiguous raw numeric literal operators";
    return nullptr;
}

const char* numeric_literal_category_error(const Node& lit) {
    return lit.kind == NodeKind::IntegerLit
        ? "no matching literal operator for integer user-defined literal"
        : "no matching literal operator for floating user-defined literal";
}

}  // namespace

// `42_kg` / `"hi"_str` / `3.14_pi` resolution: the literal carries a
// `ud_suffix`; the corresponding `operator""_<suffix>` function is
// looked up and annotated on the literal node.
void resolve_udl(SymbolTable& st, InstanceRegistry& registry, Diagnostics& diagnostics,
                 Node& lit, Scope* scope) {
    if (lit.ud_suffix.empty()) return;
    std::string name = "operator\"\"";
    name.append(lit.ud_suffix.data(), lit.ud_suffix.size());
    LookupRequest req;
    req.path = {st.intern(name)};
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    const bool numeric = lit.kind == NodeKind::IntegerLit || lit.kind == NodeKind::FloatLit;
    if (numeric) {
        req.declared_before_order = lit.tu_order;
        req.tu = lit.tu_index;
        lit.resolved_decl = nullptr;
    }
    LookupResult res = numeric ? lookup_visible_at(st, req, lit.tu_order) : lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return;
    auto functions = numeric ? numeric_literal_functions(res, lit, st, scope)
                             : function_decls_of(res);
    if (functions.empty()) return;
    if (lit.kind == NodeKind::IntegerLit || lit.kind == NodeKind::FloatLit) {
        NumericLiteralCandidates eligible = numeric_literal_candidates(functions, lit, st, scope);
        drop_forward_redeclarations(eligible.cooked);
        drop_forward_redeclarations(eligible.character_packs);
        lit.resolved_decl = nullptr;
        NumericLiteralProtocol protocol = NumericLiteralProtocol::Cooked;
        const auto* candidates = &eligible.cooked;
        const char* error = numeric_literal_selection_error(eligible, lit);
        if (!error && candidates->empty() && !eligible.unknown) {
            if (!eligible.raw.empty()) {
                protocol = NumericLiteralProtocol::Raw;
                candidates = &eligible.raw;
            } else if (!eligible.character_packs.empty()) {
                protocol = NumericLiteralProtocol::CharacterPack;
                candidates = &eligible.character_packs;
            }
        }
        if (!error && !candidates->empty()) {
            NodePtr built = numeric_literal_arguments(lit, protocol);
            if (built) {
                std::vector<const Node*> args;
                const Node* explicit_args = nullptr;
                if (protocol == NumericLiteralProtocol::CharacterPack)
                    explicit_args = built.get();
                else for (const auto& c : built->children) args.push_back(c.get());
                PickResult pick = pick_best(*candidates, args, st, scope,
                                             explicit_args, &registry);
                // The sole raw candidate has an already-proven adjusted
                // signature. Ordinary ranking does not yet adjust an array
                // parameter spelling; that cannot invalidate this protocol.
                if (protocol == NumericLiteralProtocol::Raw && candidates->size() == 1
                    && !pick.concrete) pick.concrete = candidates->front();
                lit.resolved_decl = materialise_pick(pick, st, registry, diagnostics, scope);
                operand_type_memo_invalidate();
            }
        }
        if (!lit.resolved_decl && !eligible.unknown && !lit.literal_magnitude_overflow
            && g_record_unviable && !g_template_body_depth && !g_requirement_depth) {
            UnviableCall record;
            record.loc.line = static_cast<std::uint32_t>(lit.start_loc.line);
            record.loc.column = static_cast<std::uint32_t>(lit.start_loc.column);
            record.message = error ? error : numeric_literal_category_error(lit);
            g_unviable_calls.push_back(std::move(record));
        }
        return;
    }
    // Character/string UDL templates are separate; concrete-only here.
    drop_forward_redeclarations(functions);
    functions = drop_templates(functions);
    if (functions.empty()) return;
    // Synthetic argument: the cooked argument specified by [lex.ext],
    // not the unsuffixed literal's ordinary int/double type.
    // A previous resolution pass may already have pinned an operator;
    // infer_type then reports its return type. Rank the raw literal on
    // every pass so an operator returning a different type cannot change
    // the next overload selection (#2203).
    NodePtr raw_literal = deep_copy(lit);
    raw_literal->ud_suffix = {};
    raw_literal->resolved_decl = nullptr;
    std::vector<const Node*> args = {raw_literal.get()};
    // A STRING literal's operator takes TWO parameters — the
    // `(const charT*, size_t)` form of [lex.ext]/5 — so ranking it
    // against the literal alone always came back arity-incompatible
    // and the suffix was silently dropped (#678). Add a stack-local
    // integer literal as the length argument; only its TYPE matters
    // to the picker (same trick as the postfix `operator++` dummy),
    // the real length is computed by the lowerer.
    // [lex.ext]/5: the length is a `std::size_t` — the target's
    // `size_type` (T2 review N3; it was `unsigned long long`).
    Node length_arg;
    if (lit.kind == NodeKind::StringLit) {
        length_arg.kind = NodeKind::IntegerLit;
        semantics::stamp_int_literal_kind(length_arg, st.target_info().size_type);
        args.push_back(&length_arg);
    }
    PickResult pick = pick_best(functions, args, st, scope);
    if (pick.concrete) {
        lit.resolved_decl = pick.concrete;
    }
}

}  // namespace overload_internal

NumericLiteralProtocol numeric_literal_protocol(const Declaration& function,
        const Node& literal, SymbolTable& st, const Scope* scope) {
    return numeric_literal_protocol_impl(function, literal, st, scope);
}

NodePtr numeric_literal_arguments(const Node& literal, NumericLiteralProtocol protocol) {
    if (protocol == NumericLiteralProtocol::Unknown || protocol == NumericLiteralProtocol::Other)
        return nullptr;
    if (protocol != NumericLiteralProtocol::Cooked && literal.text.empty()) return nullptr;
    if (protocol == NumericLiteralProtocol::Cooked && literal.literal_magnitude_overflow)
        return nullptr;
    auto args = std::make_unique<Node>();
    args->kind = protocol == NumericLiteralProtocol::CharacterPack
        ? NodeKind::TemplateArgList : NodeKind::ArgList;
    args->start_loc = literal.start_loc;
    args->end_loc = literal.end_loc;
    args->tu_index = literal.tu_index;
    args->tu_order = literal.tu_order;
    if (protocol == NumericLiteralProtocol::CharacterPack) {
        for (std::size_t i = 0; i < literal.text.size(); ++i) {
            auto ch = std::make_unique<Node>();
            ch->kind = NodeKind::CharLit;
            ch->keyword_id = KeywordId::Char;
            ch->text = literal.text.substr(i, 1);
            ch->start_loc = literal.start_loc;
            ch->end_loc = literal.end_loc;
            ch->tu_index = literal.tu_index;
            ch->tu_order = literal.tu_order;
            args->children.push_back(std::move(ch));
        }
    } else if (protocol == NumericLiteralProtocol::Raw) {
        auto text = std::make_unique<Node>();
        text->kind = NodeKind::StringLit;
        text->keyword_id = KeywordId::Char;
        text->text = literal.text;
        text->start_loc = literal.start_loc;
        text->end_loc = literal.end_loc;
        text->tu_index = literal.tu_index;
        text->tu_order = literal.tu_order;
        args->children.push_back(std::move(text));
    } else {
        NodePtr cooked = deep_copy(literal);
        cooked->ud_suffix = {};
        cooked->resolved_decl = nullptr;
        cooked->text = {};
        if (literal.kind == NodeKind::IntegerLit)
            cooked->type_modifiers = kTypeModUnsigned | kTypeModLongLong;
        else {
            cooked->keyword_id = KeywordId::Double;
            cooked->type_modifiers = kTypeModLong;
        }
        args->children.push_back(std::move(cooked));
    }
    return args;
}

const char* numeric_literal_operator_error(const Node& lit, SymbolTable& st,
                                            const Scope* scope) {
    if (lit.ud_suffix.empty()
        || (lit.kind != NodeKind::IntegerLit && lit.kind != NodeKind::FloatLit))
        return nullptr;
    if (lit.resolved_decl && (lit.resolved_decl->is_deleted
        || (lit.resolved_decl->ast_node && lit.resolved_decl->ast_node->is_deleted)))
        return "call to deleted numeric literal operator";
    const char* unresolved_range_error = lit.literal_magnitude_overflow && !lit.resolved_decl
        ? "integer user-defined literal requires a raw or template literal operator" : nullptr;
    std::string name = "operator\"\"";
    name.append(lit.ud_suffix.data(), lit.ud_suffix.size());
    LookupRequest req;
    req.path = {st.intern(name)};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    req.declared_before_order = lit.tu_order;
    req.tu = lit.tu_index;
    LookupResult found = lookup_visible_at(st, req, lit.tu_order);
    if (!found.found_any() || found.is_ambiguous)
        return unresolved_range_error ? unresolved_range_error : numeric_literal_category_error(lit);
    auto functions = numeric_literal_functions(found, lit, st, scope);
    if (functions.empty())
        return unresolved_range_error ? unresolved_range_error : numeric_literal_category_error(lit);
    NumericLiteralCandidates eligible = numeric_literal_candidates(functions, lit, st, scope);
    if (const char* error = numeric_literal_selection_error(eligible, lit)) return error;
    return !lit.resolved_decl && !eligible.unknown
        ? numeric_literal_category_error(lit) : unresolved_range_error;
}
