#include "semantics/value_category.h"
#include "semantics/requirement_parameters.h"
#include "semantics/resolver.h"
#include "diagnostics/diagnostics.h"

#include "parser/ast.h"
#include "parser/rule_helpers.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/declaration_identity.h"
#include "semantics/deduce.h"
#include "semantics/lower_lambdas.h"
#include "semantics/fold_variable_templates.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/object_class.h"
#include "semantics/constraint.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"
#include "semantics/using_declarations.h"

#include <algorithm>
#include <string>
#include <unordered_map>

namespace {

// Canonical name spelling for looking up a post-substitution
// `TemplateId` (e.g. `allocator_traits<allocator<int>>`) under the
// same name the instantiator registered the Declaration under.
// Delegates to the shared `canonical::spell` engine so the
// resolver's key agrees byte-for-byte with the registration path —
// issue #405 retired the hand-rolled mini-copy that used to live
// here (it had no alias-peel, so `numeric_limits<int64_t>` keyed as
// `int64_t` while the registry keyed `long long`).
bool spell_canonical(const Node& n, std::string& out, const target::TargetInfo& ti) {
    return canonical::spell(n, out, ti);
}

// Extract the path (single name or qualified parts) from a leaf that may
// be either a NameRef or a QualifiedName. Returns empty if neither.
std::vector<std::string_view> path_of(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        return {n.text};
    }
    if (n.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> parts;
        parts.reserve(n.children.size());
        for (const auto& c : n.children) {
            if (c->kind != NodeKind::NameRef) return {};
            parts.push_back(c->text);
        }
        return parts;
    }
    // CB-202: a TemplateId in a cast position (`(myalias<int>)x`)
    // means the name to look up is the template's head. Recurse
    // through TemplateId(NameRef/QualifiedName, TemplateArgList).
    if (n.kind == NodeKind::TemplateId
        && !n.children.empty()
        && n.children[0]) {
        return path_of(*n.children[0]);
    }
    return {};
}

// Replace `amb`'s payload with the chosen alternative's payload,
// preserving the parent's child slot identity.
void collapse_to(Node& amb, NodePtr chosen) {
    Node& src = *chosen;
    amb.kind = src.kind;
    amb.keyword_id = src.keyword_id;
    amb.punct_id = src.punct_id;
    amb.text = src.text;
    amb.int_value = src.int_value;
    amb.start_loc = src.start_loc;
    amb.end_loc = src.end_loc;
    amb.children = std::move(src.children);
}

// Match the cast-vs-binop Ambiguous shape and pull out the shared
// inner name. Returns empty path if the shape doesn't match.
//
//   Ambiguous {
//     CastExpr(NAME, UnaryOp(op, ...)),       <- children[0]
//     BinaryOp(op, ParenExpr(NAME), ...)      <- children[1]
//   }
// `name_out` receives the NAME NODE the path was spelled from, so the
// request can go through `apply_global_qualifier` (#1253) — otherwise
// `::T(x)` inside a class with a member `T` is disambiguated against
// the member.
//
// #1472: the CastExpr is not always the alternative's ROOT. A cast
// operand is a cast-expression ([expr.cast]/4), so when the sign was
// followed by a multiplicative / pointer-to-member tail the chain
// closes OVER the cast — `(T)-x*y` is `((T)(-x))*y` — while the value
// alternative keeps the whole chain below its own operator. The rule
// (`cast-unary-ambig`, build_cast_alt) therefore parks the CastExpr at
// the bottom of the alternative's LEFT SPINE; follow it. The template
// ambiguity's `CallExpr` root stops the walk at once and falls through
// to `template_ambig_name` as before.
std::vector<std::string_view> cast_ambig_inner_name(const Node& amb,
                                                    const Node*& name_out) {
    if (amb.children.size() != 2) return {};
    const Node* alt = amb.children[0].get();
    while (alt && alt->kind == NodeKind::BinaryOp && !alt->children.empty()) {
        alt = alt->children[0].get();
    }
    if (!alt || alt->kind != NodeKind::CastExpr) return {};
    const Node& cast_alt = *alt;
    if (cast_alt.children.empty()) return {};
    name_out = cast_alt.children[0].get();
    return path_of(*cast_alt.children[0]);
}

// Match the template-id-vs-comparison Ambiguous shape and pull out the
// template-name path.
//
//   Ambiguous {
//     CallExpr(TemplateId(NAME, …), ArgList(…)),    <- children[0]
//     BinaryOp(>, BinaryOp(<, NAME, …), …)           <- children[1]
//   }
std::vector<std::string_view> template_ambig_name(const Node& amb,
                                                   const Node*& name_out) {
    if (amb.children.size() != 2) return {};
    const Node& call_alt = *amb.children[0];
    if (call_alt.kind != NodeKind::CallExpr) return {};
    if (call_alt.children.empty()) return {};
    const Node& tid = *call_alt.children[0];
    if (tid.kind != NodeKind::TemplateId) return {};
    if (tid.children.empty()) return {};
    // The `::` stamp sits on the TemplateId's head (the name the rule
    // rewrote), which `is_global_qualified_name` also reads off the
    // TemplateId itself — hand it the head, the node the path is from.
    name_out = tid.children[0].get();
    return path_of(*tid.children[0]);
}

bool is_type_node(const Node& n);

bool try_resolve_cast_ambig(Node& amb, Scope* current,
                             const SymbolTable& st) {
    const Node* name_node = nullptr;
    auto path = cast_ambig_inner_name(amb, name_node);
    if (!name_node) return false;
    if (is_type_node(*name_node)) {
        // Alias expansion can replace the formerly ambiguous name with
        // its concrete type before a later resolution round.
        auto chosen = std::move(amb.children[0]);
        amb.ambig_rel_chain = chosen->ambig_rel_chain;
        collapse_to(amb, std::move(chosen));
        return true;
    }
    // A template-id qualifier has no simple path_of spelling. The
    // instance-aware qualified-name walk pins it before the next round.
    if (path.empty()) {
        if (name_node->kind == NodeKind::IntegerLit
            || name_node->kind == NodeKind::BoolLit
            || name_node->kind == NodeKind::FloatLit
            || name_node->kind == NodeKind::CharLit
            || name_node->kind == NodeKind::NullPtrLit) {
            // Constant folding may erase a static member's declaration
            // pin. A literal still proves the value interpretation.
            auto chosen = std::move(amb.children[1]);
            amb.ambig_rel_chain = chosen->ambig_rel_chain;
            collapse_to(amb, std::move(chosen));
            return true;
        }
        if (!name_node->resolved_decl) return true;
        LookupResult pinned;
        pinned.candidates.push_back(name_node->resolved_decl);
        if (pinned.is_type_only() || pinned.is_value_only()) {
            auto chosen = std::move(amb.children[pinned.is_type_only() ? 0 : 1]);
            amb.ambig_rel_chain = chosen->ambig_rel_chain;
            collapse_to(amb, std::move(chosen));
        }
        return true;
    }

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = amb.tu_index;   // #798: the ambiguity is this TU's text
    if (name_node) apply_global_qualifier(st, *name_node, req);   // #1253
    LookupResult res = lookup(st, req);
    discard_hidden_tags(res);

    if (!res.found_any() || res.is_ambiguous) return true;  // shape matched

    NodePtr chosen;
    if (res.is_type_only()) {
        chosen = std::move(amb.children[0]);
    } else if (res.is_value_only()) {
        chosen = std::move(amb.children[1]);
    } else {
        return true;
    }
    amb.ambig_rel_chain = chosen->ambig_rel_chain;
    collapse_to(amb, std::move(chosen));
    return true;
}

bool try_resolve_template_ambig(Node& amb, Scope* current,
                                 const SymbolTable& st) {
    const Node* name_node = nullptr;
    auto path = template_ambig_name(amb, name_node);
    if (path.empty()) return false;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = amb.tu_index;   // #798, as above
    if (name_node) apply_global_qualifier(st, *name_node, req);   // #1253
    LookupResult res = lookup(st, req);

    if (res.is_ambiguous) return true;
    // #1360 — [temp.names]/3: a name is also a template-name when it is
    // an UNQUALIFIED-id followed by `<` and ordinary lookup finds nothing
    // or finds functions only; the call `get<0>(p)` is then resolved by
    // argument-dependent lookup ([basic.lookup.argdep]), which the
    // template-id call carries and the comparison chain `get < 0 > (p)`
    // never could. A qualified name that finds nothing stays ambiguous.
    const bool unqualified = req.path.size() == 1
        && !(name_node && is_global_qualified_name(*name_node));
    if (!res.found_any() && !unqualified) return true;

    bool any_template = !res.found_any()
        || (unqualified && res.is_function_only());
    for (const Declaration* d : res.candidates) {
        if (d->is_template) { any_template = true; break; }
    }

    NodePtr chosen;
    if (any_template) {
        chosen = std::move(amb.children[0]);   // template-call
    } else {
        chosen = std::move(amb.children[1]);   // binary-op chain
    }
    collapse_to(amb, std::move(chosen));
    // #2055 — only the RELATIONAL reading needs re-association; a call
    // is a postfix-expression and already sits where it belongs.
    if (any_template) amb.ambig_rel_chain = false;
    return true;
}

void resolve_one(Node& amb, Scope* current, const SymbolTable& st) {
    if (try_resolve_cast_ambig(amb, current, st)) return;
    if (try_resolve_template_ambig(amb, current, st)) return;
    // Unknown Ambiguous shape — leave alone.
}

// Does `n` — a bare / qualified name or a template-id — name a TYPE
// from `current`? The one datum both readings of the slot hinge on.
bool names_type_only(const Node& n, Scope* current, const SymbolTable& st) {
    if (n.kind != NodeKind::NameRef
        && n.kind != NodeKind::QualifiedName
        && n.kind != NodeKind::TemplateId) return false;
    auto path = path_of(n);
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = n.tu_index;   // #798: the argument is this TU's text
    apply_global_qualifier(st, n, req);   // #1253
    LookupResult res = lookup(st, req);
    return res.found_any() && !res.is_ambiguous && res.is_type_only();
}

// #2442 — does `n`, a bare / qualified name or a template-id, name
// FUNCTIONS only (one function, an overload set, function templates)
// from `current`? With `address_taken` (the operand of a unary `&`)
// a non-static member function does not count: `&B::f` is a pointer
// to member, which no call expression can call.
bool names_functions_only(const Node& n, Scope* current,
                          const SymbolTable& st, bool address_taken) {
    if (n.kind != NodeKind::NameRef
        && n.kind != NodeKind::QualifiedName
        && n.kind != NodeKind::TemplateId) return false;
    auto path = path_of(n);
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = n.tu_index;
    apply_global_qualifier(st, n, req);
    LookupResult res = lookup(st, req);
    if (res.is_ambiguous || !res.is_function_only()) return false;
    if (!address_taken) return true;
    for (const Declaration* d : res.candidates) {
        if (!d->is_static_member && d->owning_scope
            && d->owning_scope->kind == ScopeKind::Class) {
            return false;
        }
    }
    return true;
}

// #1487 r2 — a TYPE NODE the parser already built (`Sz*`, `const Sz&`,
// `int`, `Sz[3]`, `R(*)(A)`, `decltype(e)`) cannot be an expression at
// all, so as an operand of `R(…)` it is type evidence with no lookup
// needed: `std::function<void(Sz, const std::string&)>` mixes an alias
// NAME with a declarator-built type, and a list the parser left as an
// `ArgList` holding a `ReferenceType` has no call reading to protect.
bool is_type_node(const Node& n) {
    switch (n.kind) {
        case NodeKind::BuiltinType:   case NodeKind::PointerType:
        case NodeKind::MemberPointerType: case NodeKind::ReferenceType:
        case NodeKind::ArrayType:     case NodeKind::QualifiedType:
        case NodeKind::FunctionType:  case NodeKind::DecltypeExpr:
            return true;
        default:
            return false;
    }
}

// #1311 — [temp.arg]/3: "In a template-argument, an ambiguity between
// a type-id and an expression is resolved to a type-id, regardless of
// the form of the corresponding template-parameter."
//
// `Tmpl<Name()>` — a NILADIC parameter list — is the one such shape the
// PARSER cannot decide. `func-type-template-arg`'s strict composer leg
// declines an empty paren on purpose (guard (d), func_pointer.cpp: an
// empty paren carries no type evidence), so the slot falls through to
// the main fixpoint, where `func-call` sits AHEAD of the non-strict
// instance and claims `Name()` as a call. A NON-empty list already
// carries its own evidence and folds in the parser, which is why
// `std::function<std::string(int)>` is a FunctionType while
// `std::function<std::string()>` arrived as
// `CallExpr(QualifiedName(std,string), ArgList())` — an expression in a
// TYPE slot. `lower_type` then answered null for the whole TemplateId,
// no `function<string()>` instance was ever filed, and
// `collect_globals_inner`'s `if (!type) return;` dropped the variable
// SILENTLY: every use of a `std::function<std::string()>` global lowered
// `Placeholder "ambiguous or unresolved name: <g> (1 candidate)"` — one
// candidate found, in neither `var_map_` nor `global_var_map_`.
//
// Here the scopes exist, so the question the parser could not answer —
// does the head name a TYPE? — has an answer, and it is the only datum
// the rule needs. Head names a type (`std::string`, an alias, a
// template parameter) → the type-id reading wins, whatever the
// parameter's own form is. Head names a function (`Buf<compute()>`, the
// NTTP shape guard (d) exists to protect) → `is_type_only()` is false
// and the call reading stands untouched.
//
// #1487 — the same slot with a NON-empty list whose every element is a
// bare NAME: `std::function<IrNodePtr(std::size_t)>`, `W<Nd(Sz)>`. The
// strict composer declines a sole NameRef / QualifiedName on purpose
// (guard (e), func_pointer.cpp: `f(m < a, fn(x) > b)` is the same three
// slots), and `func-call` then claims `R(Name)` in the main fixpoint —
// so only a parameter spelled by a keyword (`(unsigned long)`) or a
// declarator (`(T*)`) ever folded, and an ALIAS parameter (`size_t`, a
// user `using Sz = …`) left an expression in a TYPE slot: no key, no
// instance, an untyped local. The rule is the niladic one's: with a
// TYPE head, `R(A…)` can be an expression only as a functional cast,
// whose operands are values; when every operand names a TYPE too, the
// type-id is the only reading (and the one [temp.arg]/3 picks). One
// VALUE operand (`Buf<T(n)>`, a functional-cast NTTP) keeps the call.
//
bool operand_names_type(const Node& n, Scope* current, const SymbolTable& st);   // below
NodePtr parameter_of_operand(NodePtr e, Scope* current, const SymbolTable& st);

bool is_ptr_operator(PunctuatorId id) {
    return id == PunctuatorId::Star || id == PunctuatorId::Amp || id == PunctuatorId::LogicalAnd;
}

NodePtr node_at(NodeKind kind, const Node& from) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = from.start_loc;
    n->end_loc = from.end_loc;
    n->tu_index = from.tu_index;
    return n;
}

NodePtr type_around(NodePtr type, PunctuatorId by, const Node& from) {
    auto outer = node_at(by == PunctuatorId::Star ? NodeKind::PointerType : NodeKind::ReferenceType, from);
    if (by != PunctuatorId::Star) outer->punct_id = by;
    outer->children.push_back(std::move(type));
    return outer;
}

// A declarator that was folded as an expression: `p`, `*p`, `(&p)[3]`, `(*p)(int)`. `type` becomes the type of its
// name with it. In `T (&p)[3]`, which reads as a call of `T`, the declarator is all but `base`.
bool read_declarator(const Node& d, const Node* base, NodePtr& type, NodePtr& name, Scope* current, const SymbolTable& st) {
    const auto inner = [&](const Node& n) { return read_declarator(n, base, type, name, current, st); };
    if (&d == base) return read_declarator(*d.children[1]->children[0], nullptr, type, name, current, st);
    switch (d.kind) {
        case NodeKind::NameRef:
            name = deep_copy(d);
            return !base;
        case NodeKind::ParenExpr: return d.children.size() == 1 && d.children[0] && inner(*d.children[0]);
        case NodeKind::UnaryOp:
            if (base || !is_ptr_operator(d.punct_id) || d.children.size() != 1 || !d.children[0]) return false;
            type = type_around(std::move(type), d.punct_id, d);
            return inner(*d.children[0]);
        case NodeKind::SubscriptExpr: {
            if (d.children.empty() || d.children.size() > 2 || !d.children[0]) return false;
            auto array = node_at(NodeKind::ArrayType, d);
            array->children.push_back(std::move(type));
            if (d.children.size() == 2 && d.children[1]) array->children.push_back(deep_copy(*d.children[1]));
            type = std::move(array);
            return inner(*d.children[0]);
        }
        case NodeKind::CallExpr: {
            if (d.children.size() != 2 || !d.children[0] || !d.children[1] || d.children[1]->kind != NodeKind::ArgList) return false;
            auto list = node_at(NodeKind::ParamList, *d.children[1]);
            for (const auto& a : d.children[1]->children) {
                NodePtr parameter = a && operand_names_type(*a, current, st) ? parameter_of_operand(deep_copy(*a), current, st) : nullptr;
                if (!parameter) return false;
                list->children.push_back(std::move(parameter));
            }
            auto function = node_at(NodeKind::FunctionType, d);
            function->children.push_back(std::move(type));
            function->children.push_back(std::move(list));
            type = std::move(function);
            return inner(*d.children[0]);
        }
        default: return false;
    }
}

// Is `e` a parameter with a name, `T* p`, `T*& p`, `T* p[3]`, `T&& (p)`, `T (&p)[3]` or `T* (*p)(int)`, folded as a
// product, a bit-and or a call? Its first name is a type. Null for anything else.
NodePtr named_parameter(const Node& e, Scope* current, const SymbolTable& st) {
    const Node* base = &e;
    const bool product = e.kind == NodeKind::BinaryOp && is_ptr_operator(e.punct_id) && e.children.size() == 2 && e.children[0] && e.children[1];
    const auto names_type = [&](const Node& n) {
        return (n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName || n.kind == NodeKind::TemplateId) && names_type_only(n, current, st);
    };
    if (!product) {
        while ((base->kind == NodeKind::SubscriptExpr || base->kind == NodeKind::CallExpr) && !base->children.empty() && base->children[0]
               && base->children[0]->kind != NodeKind::NameRef && base->children[0]->kind != NodeKind::QualifiedName && base->children[0]->kind != NodeKind::TemplateId)
            base = base->children[0].get();
        if (base->kind != NodeKind::CallExpr || base->children.size() != 2 || !base->children[0] || !base->children[1]
            || base->children[1]->kind != NodeKind::ArgList || base->children[1]->children.size() != 1 || !base->children[1]->children[0]) return nullptr;
    }
    const Node& first = product ? *e.children[0] : *base->children[0];
    if (!names_type(first)) return nullptr;
    NodePtr type = deep_copy(first);
    if (product) type = type_around(std::move(type), e.punct_id, e);
    NodePtr name;
    if (!read_declarator(product ? *e.children[1] : e, product ? nullptr : base, type, name, current, st)) return nullptr;
    auto parameter = node_at(NodeKind::ParamDecl, e);
    parameter->children.push_back(std::move(type));
    parameter->children.push_back(std::move(name));
    return parameter;
}

// The parameter that the operand `e` of such a call is.
NodePtr parameter_of_operand(NodePtr e, Scope* current, const SymbolTable& st) {
    if (!operand_names_type(*e, current, st))
        if (NodePtr named = named_parameter(*e, current, st)) return named;
    auto parameter = node_at(NodeKind::ParamDecl, *e);
    parameter->children.push_back(rules::take_type_id(std::move(e)));
    return parameter;
}

// #2555 — `F<E&(E)>`, `F<E*(E)>`, `F<E*&(E)>`: the return type carries ptr-operators,
// so the slot folded as the bit-and / product of `E` and `(E)` or `&(E)`.
bool try_ptr_functype_template_arg(Node& op, Scope* current,
                                   const SymbolTable& st) {
    if (op.kind != NodeKind::BinaryOp || op.children.size() != 2
        || !op.children[0] || !op.children[1]) return false;
    const PunctuatorId by = op.punct_id;
    if (!is_ptr_operator(by)) return false;
    NodePtr* list_slot = &op.children[1];
    std::vector<PunctuatorId> more;   // behind the first
    while ((*list_slot)->kind == NodeKind::UnaryOp && is_ptr_operator((*list_slot)->punct_id)
           && (*list_slot)->children.size() == 1 && (*list_slot)->children[0]) {
        more.push_back((*list_slot)->punct_id);
        list_slot = &(*list_slot)->children[0];
    }
    Node& group = **list_slot;
    if (group.kind != NodeKind::ParenExpr || group.children.size() != 1
        || !group.children[0]) return false;
    // `(A, B)` arrives as one comma expression, the first name innermost.
    std::vector<NodePtr*> params;
    for (NodePtr* e = &group.children[0];;) {
        if ((*e)->kind != NodeKind::CommaExpr || (*e)->children.size() != 2
            || !(*e)->children[0] || !(*e)->children[1]) {
            params.insert(params.begin(), e);
            break;
        }
        params.insert(params.begin(), &(*e)->children[1]);
        e = &(*e)->children[0];
    }
    if (!names_type_only(*op.children[0], current, st)) return false;
    for (const NodePtr* e : params) {
        if (!is_type_node(**e) && !names_type_only(**e, current, st) && !named_parameter(**e, current, st)) return false;
    }
    auto list = node_at(NodeKind::ParamList, group);
    for (NodePtr* e : params) list->children.push_back(parameter_of_operand(std::move(*e), current, st));
    NodePtr ret = type_around(std::move(op.children[0]), by, op);
    for (const PunctuatorId outer : more) ret = type_around(std::move(ret), outer, op);
    op.kind = NodeKind::FunctionType;
    op.punct_id = PunctuatorId::Invalid;
    op.children[0] = std::move(ret);
    op.children[1] = std::move(list);
    return true;
}

// An operand of the call that names a type by itself, or is the function or array
// type such names make: `R(A())`, `R(A[2])`.
bool operand_names_type(const Node& n, Scope* current, const SymbolTable& st) {
    if (is_type_node(n) || names_type_only(n, current, st)) return true;
    if (n.kind == NodeKind::SubscriptExpr)
        return !n.children.empty() && n.children[0] && operand_names_type(*n.children[0], current, st);
    if (n.kind != NodeKind::CallExpr || n.children.size() != 2 || !n.children[0] || !n.children[1]
        || n.children[1]->kind != NodeKind::ArgList || !operand_names_type(*n.children[0], current, st))
        return false;
    for (const auto& c : n.children[1]->children)
        if (c && !operand_names_type(*c, current, st)) return false;
    return true;
}

bool try_functype_template_arg(Node& call, Scope* current,
                               const SymbolTable& st) {
    if (try_ptr_functype_template_arg(call, current, st)) return true;
    if (call.kind != NodeKind::CallExpr) return false;
    if (call.children.size() != 2) return false;
    Node* head = call.children[0].get();
    Node* args = call.children[1].get();
    if (!head || !args) return false;
    if (args->kind != NodeKind::ArgList) return false;
    if (!is_type_node(*head) && !names_type_only(*head, current, st)) return false;
    // Every operand must provably be a type too (#1487): a type NODE
    // by its kind, a name by one lookup; a null slot is a dead child
    // and carries nothing.
    // Of `R(H, I...)` the pattern of the expansion; `R(I*...)` was read as a fold.
    const auto is_expansion = [](const Node& n) {
        return n.kind == NodeKind::PackExpansion && n.children.size() == 1 && n.children[0];
    };
    if (args->children.size() == 1 && args->children[0]) {
        NodePtr& only = args->children[0];
        const bool pointer = only->punct_id == PunctuatorId::Star;
        if (only->kind == NodeKind::FoldExpr && only->int_value == 0 && only->children.size() == 1 && only->children[0]
            && (pointer || only->punct_id == PunctuatorId::Amp || only->punct_id == PunctuatorId::LogicalAnd)
            && operand_names_type(*only->children[0], current, st)) {
            const auto wrap = [](NodeKind kind, NodePtr inner) {
                auto n = std::make_unique<Node>();
                n->kind = kind;
                n->start_loc = inner->start_loc;
                n->end_loc = inner->end_loc;
                n->tu_index = inner->tu_index;
                n->children.push_back(std::move(inner));
                return n;
            };
            const PunctuatorId op = only->punct_id;
            NodePtr type = wrap(pointer ? NodeKind::PointerType : NodeKind::ReferenceType, std::move(only->children[0]));
            if (!pointer) type->punct_id = op;
            only = wrap(NodeKind::PackExpansion, std::move(type));
        }
    }
    for (const auto& c : args->children) {
        if (c && !operand_names_type(is_expansion(*c) ? *c->children[0] : *c, current, st)
            && !named_parameter(*c, current, st)) return false;
    }

    // `CallExpr(Type, ArgList(A…))` -> `FunctionType(Type,
    // ParamList(ParamDecl(A)…))` — the shape `build_function_type`
    // gives an unnamed parameter. The head, the list and every operand
    // keep their node identity (each operand moves, unchanged, into its
    // own fresh ParamDecl), so nothing that already points into the
    // subtree is invalidated.
    call.kind = NodeKind::FunctionType;
    args->kind = NodeKind::ParamList;
    for (auto& c : args->children) {
        if (!c) continue;
        const bool is_pack = is_expansion(*c);
        NodePtr pd = parameter_of_operand(std::move(is_pack ? c->children[0] : c), current, st);
        pd->is_pack = is_pack;
        c = std::move(pd);
    }
    semantics::adjust_function_type_parameters(call);
    return true;
}

// The parameters of a function type have names that are no part of it, `int(int& a)` is `int(int&)`,
// unless its own `noexcept`, trailing return type or another parameter reads one.
void drop_parameter_names(Node& type) {
    if (type.kind == NodeKind::DecltypeExpr) return;
    for (auto& c : type.children)
        if (c) drop_parameter_names(*c);
    if (type.kind != NodeKind::FunctionType || type.children.size() < 2 || !type.children[1]
        || type.children[1]->kind != NodeKind::ParamList) return;
    std::unordered_map<std::string_view, int> uses;
    const auto count = [&](const auto& self, const Node& n) -> void {
        if (n.kind == NodeKind::NameRef) ++uses[n.text];
        for (const auto& c : n.children)
            if (c) self(self, *c);
    };
    count(count, type);
    for (auto& p : type.children[1]->children)
        if (p && p->kind == NodeKind::ParamDecl && p->children.size() == 2 && p->children[1]
            && p->children[1]->kind == NodeKind::NameRef && uses[p->children[1]->text] == 1) p->children.pop_back();
}

// `Val<42>::v` → {Val, v}: a member of a class template-id, looked up in the
// primary template (#3256). Empty for any other shape.
std::vector<std::string_view> path_through_template_ids(const Node& n) {
    if (n.kind != NodeKind::QualifiedName) return {};
    std::vector<std::string_view> parts;
    for (const auto& c : n.children) {
        const Node* name = c.get();
        if (name && name->kind == NodeKind::TemplateId && !name->children.empty()
            && c != n.children.back()) name = name->children[0].get();
        if (!name) return {};
        auto sub = path_of(*name);
        if (sub.empty()) sub = path_through_template_ids(*name);   // `Q<1>::I<2>`
        if (sub.empty()) return {};
        parts.insert(parts.end(), sub.begin(), sub.end());
    }
    return parts;
}

// May a specialisation of the class template `member` belongs to (or of an
// enclosing one) make that name a type — `template <> struct X<5> { using v
// = char; };`? The primary's member proves nothing about `X<5>::v` then.
bool specialization_may_declare_type(const SymbolTable& st,
                                     const Declaration& member) {
    bool own_class = true;
    for (const Scope* s = member.owning_scope; s; s = s->parent) {
        if (s->kind != ScopeKind::Class) continue;
        const Declaration* cls = s->owning_decl;
        if (!cls) return true;
        for (const Declaration* sp : st.specializations_of(cls)) {
            if (!own_class || !sp || !sp->introduced_scope) return true;
            // A specialisation introduces its template-head scope; the
            // class scope hangs below.
            const Scope* body = sp->introduced_scope;
            if (body->kind != ScopeKind::Class) {
                const Scope* below = nullptr;
                for (const Scope* c : body->children)
                    if (c && c->kind == ScopeKind::Class && c->owning_decl == sp)
                        below = c;
                if (!below) return true;
                body = below;
            }
            const auto it = body->by_name.find(member.name);
            if (it == body->by_name.end()) continue;
            for (const Declaration* d : it->second)
                if (!d || d->kind != member.kind) return true;
        }
        own_class = false;
    }
    return false;
}

// #1564 — the converse of #1487: `Val<int(N)>`, `I<int(S)>`,
// `Vals<int(N)...>`. A keyword head over ONE parenthesised bare name is
// folded by the parser as the function type `int(N)` — the type-id
// reading [temp.arg]/2 prefers whenever the slot CAN be one, and with no
// lookup the parser cannot tell. Here it can: when the operand names a
// VALUE (a variable, an enumerator, a non-type template parameter) and
// no type, `N` is no parameter-declaration, the slot has no type-id
// reading, and it is the functional cast `int(N)` ([expr.type.conv]/1).
// Left as a FunctionType the argument formed the instance `Val<int(42)>`
// of a non-type parameter, whose value read 0 without a word. The node
// becomes the parser's functional-cast shape, `CallExpr(T,
// ArgList(N))`; the head and the operand keep their node identity. A
// pack-expansion pattern (`int(N)...`) is the same slot one level down.
bool try_call_template_arg(Node& arg, Scope* current, const SymbolTable& st);   // below

bool names_type_parameter(const Node& name, Scope* current, const SymbolTable& st) {
    LookupRequest req;
    req.path = {name.text};
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = name.tu_index;
    const LookupResult res = lookup(st, req);
    const Declaration* const d = res.candidates.size() == 1 ? res.candidates.front() : nullptr;
    return d && d->kind == DeclKind::TemplateParam && d->ast_node && d->ast_node->kind == NodeKind::TemplateTypeParam;
}

// May the parameter `a* b` or `a& b` of a function type be the product or the bit-and of two values?
bool may_be_product(const Node& parameter) {
    if (parameter.kind != NodeKind::ParamDecl || parameter.is_pack || parameter.children.size() != 2
        || !parameter.children[0] || !parameter.children[1]
        || parameter.children[1]->kind != NodeKind::NameRef) return false;
    const Node& type = *parameter.children[0];
    return (type.kind == NodeKind::PointerType || type.kind == NodeKind::ReferenceType) && type.children.size() == 1
        && type.children[0]
        && (type.children[0]->kind == NodeKind::NameRef || type.children[0]->kind == NodeKind::QualifiedName);
}

// Is it one? What stands in front of the `*` names a value.
bool is_product(const Node& parameter, Scope* current, const SymbolTable& st) {
    if (!may_be_product(parameter)) return false;
    const Node& name = *parameter.children[0]->children[0];
    LookupRequest req;
    req.path = path_of(name);
    if (req.path.empty()) return false;
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = name.tu_index;
    apply_global_qualifier(st, name, req);
    const LookupResult res = lookup(st, req);
    return res.found_any() && !res.is_ambiguous && res.is_value_only();
}

// The operand that the parameter `p` of what is a call stands for.
NodePtr operand_of_parameter(NodePtr p) {
    if (!may_be_product(*p)) return std::move(p->children[0]);
    Node& type = *p->children[0];
    auto product = std::make_unique<Node>();
    product->kind = NodeKind::BinaryOp;
    product->start_loc = p->start_loc;
    product->end_loc = p->end_loc;
    product->tu_index = p->tu_index;
    product->tu_order = p->tu_order;
    product->punct_id = type.kind == NodeKind::PointerType ? PunctuatorId::Star : type.punct_id;
    product->children.push_back(std::move(type.children[0]));
    product->children.push_back(std::move(p->children[1]));
    return product;
}

// `value_slot`: the parameter takes a value, so an operand that is not found,
// `int(D<char>::v)` with `v` in a base of `D`, is one.
bool try_functional_cast_template_arg(Node& arg, Scope* current,
                                      const SymbolTable& st, bool value_slot = false) {
    Node* ft = &arg;
    if (ft->kind == NodeKind::PackExpansion && ft->children.size() == 1
        && ft->children[0]) {
        ft = ft->children[0].get();
    }
    if (ft->kind != NodeKind::FunctionType || ft->children.size() != 2
        || ft->is_noexcept || !ft->children[0] || !ft->children[1]) {
        return false;
    }
    Node& head = *ft->children[0];
    Node& params = *ft->children[1];
    if (!is_type_node(head) && !names_type_only(head, current, st)) return false;
    if (params.kind != NodeKind::ParamList || params.children.size() != 1
        || !params.children[0]) return false;
    Node& pd = *params.children[0];
    if (is_product(pd, current, st)) {   // `int(a * b)`
        ft->kind = NodeKind::CallExpr;
        params.kind = NodeKind::ArgList;
        params.children[0] = operand_of_parameter(std::move(params.children[0]));
        return true;
    }
    if (pd.kind != NodeKind::ParamDecl || pd.is_pack
        || pd.children.size() != 1 || !pd.children[0]) return false;
    // `P(int(N))`, `P(f())`: what the parentheses hold is a value. Read as a
    // parameter's type it became a pointer to the function type.
    const Node* in = pd.children[0].get();
    if (in->kind == NodeKind::PointerType && in->children.size() == 1 && in->children[0]) in = in->children[0].get();
    if (in->kind == NodeKind::FunctionType) {
        NodePtr inner = deep_copy(*in);
        if (!try_functional_cast_template_arg(*inner, current, st, value_slot)
            && !try_call_template_arg(*inner, current, st)) return false;
        ft->kind = NodeKind::CallExpr;
        params.kind = NodeKind::ArgList;
        params.children[0] = std::move(inner);
        return true;
    }
    // `P(Same<int, int>)`: a variable template is the value it names.
    const bool of_template = pd.children[0]->kind == NodeKind::TemplateId;
    if (of_template && (pd.children[0]->children.empty() || !pd.children[0]->children[0])) return false;
    const Node& operand = of_template ? *pd.children[0]->children[0] : *pd.children[0];
    if (operand.kind != NodeKind::NameRef
        && operand.kind != NodeKind::QualifiedName) return false;
    auto path = path_of(operand);
    const bool through_template = path.empty();
    if (through_template) path = path_through_template_ids(operand);
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = operand.tu_index;
    apply_global_qualifier(st, operand, req);
    LookupResult res = lookup(st, req);
    const bool in_base = value_slot && through_template && !of_template && !res.found_any();
    // `bool(B::value)` with a parameter `B`: a type would have a `typename` before it
    // ([temp.res.general]/4).
    const bool of_parameter = !of_template && operand.kind == NodeKind::QualifiedName && !res.found_any()
        && operand.children[0]->kind == NodeKind::NameRef && !operand.children[0]->after_typename
        && names_type_parameter(*operand.children[0], current, st);
    // `kind(large<T>)`: a concept-id is a value, too.
    const bool concept_id = of_template && res.candidates.size() == 1 && res.candidates.front()
        && res.candidates.front()->kind == DeclKind::Concept;
    if (!in_base && !of_parameter && !concept_id
        && (!res.found_any() || res.is_ambiguous || !res.is_value_only())) return false;
    for (const Declaration* d : res.candidates) {
        if (!d || d->kind == DeclKind::Function || (of_template && !concept_id && !d->is_template)) return false;
        if (through_template && specialization_may_declare_type(st, *d))
            return false;
    }
    NodePtr value = std::move(pd.children[0]);
    ft->kind = NodeKind::CallExpr;
    params.kind = NodeKind::ArgList;
    params.children[0] = std::move(value);
    return true;
}

// `template<> struct S<sz<char>()>`: the parser folds `f()` and `f<A>(n)` in an
// argument as a function type. A name that denotes functions only starts no
// type-id, so there is one reading, the call ([temp.arg]/2).
bool try_call_template_arg(Node& arg, Scope* current, const SymbolTable& st) {
    Node* ft = &arg;
    if (ft->kind == NodeKind::PackExpansion && ft->children.size() == 1 && ft->children[0])
        ft = ft->children[0].get();
    if (ft->kind != NodeKind::FunctionType || ft->children.size() != 2 || ft->is_noexcept
        || !ft->children[0] || !ft->children[1]
        || ft->children[1]->kind != NodeKind::ParamList) return false;
    Node& params = *ft->children[1];
    bool has_product = false;
    for (const auto& p : params.children) {
        if (p && may_be_product(*p)) {      // `f(a * b, c * d)`
            has_product = has_product || is_product(*p, current, st);
            continue;
        }
        if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.size() != 1
            || !p->children[0]
            // `f(vt<int>)`: a specialization of a variable template.
            || (p->children[0]->kind != NodeKind::NameRef
                && p->children[0]->kind != NodeKind::QualifiedName
                && p->children[0]->kind != NodeKind::TemplateId)) return false;
    }
    const Node& head = *ft->children[0];
    std::vector<std::string_view> path;
    bool through_template = false;
    auto add = [&](const Node& n, bool last) {
        const Node* name = &n;
        if (name->kind == NodeKind::TemplateId && !name->children.empty() && name->children[0]) {
            through_template = through_template || !last;
            name = name->children[0].get();
        }
        const auto part = path_of(*name);
        path.insert(path.end(), part.begin(), part.end());
        return !part.empty();
    };
    if (head.kind == NodeKind::QualifiedName) {
        for (std::size_t i = 0; i < head.children.size(); ++i)
            if (!head.children[i] || !add(*head.children[i], i + 1 == head.children.size()))
                return false;
    } else if ((head.kind != NodeKind::NameRef && head.kind != NodeKind::TemplateId)
               || !add(head, true)) {
        return false;
    }
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = head.tu_index;
    apply_global_qualifier(st, head, req);
    const LookupResult res = lookup(st, req);
    // A value among the operands makes `V(a * b, c * d)` with a class `V` an object.
    if (!res.found_any() || res.is_ambiguous || !(has_product || res.is_function_only())) return false;
    // `Id<char>::f()`: a specialisation can declare a type of this name.
    for (const Declaration* d : res.candidates)
        if (through_template && specialization_may_declare_type(st, *d)) return false;
    ft->kind = NodeKind::CallExpr;
    params.kind = NodeKind::ArgList;
    for (auto& p : params.children) p = operand_of_parameter(std::move(p));
    return true;
}

// Is argument `at` of the template `head` names one for a non-type parameter?
bool takes_a_value(const Node& head, std::size_t at, Scope* current, const SymbolTable& st) {
    LookupRequest req;
    req.path = path_of(head);
    if (req.path.empty()) return false;
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = head.tu_index;
    apply_global_qualifier(st, head, req);
    const LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() != 1 || !res.candidates.front()) return false;
    const Node* const t = res.candidates.front()->template_decl_node;
    return t && !t->children.empty() && t->children[0] && at < t->children[0]->children.size()
        && t->children[0]->children[at]
        && t->children[0]->children[at]->kind == NodeKind::TemplateNonTypeParam;
}

// Evaluating `e` does nothing: a name, or a member of one.
bool names_only(const Node& e) {
    switch (e.kind) {
    case NodeKind::NameRef:
    case NodeKind::QualifiedName:
        return true;
    case NodeKind::ThisExpr:
        return e.children.empty();
    case NodeKind::ParenExpr:
    case NodeKind::MemberAccess:
        return !e.children.empty() && e.children[0] && names_only(*e.children[0]);
    default:
        return false;
    }
}

// The name `v`, a static member of a class that is no template, has from the
// global namespace; null when a scope on the way has no name there.
NodePtr spell_from_global(const Declaration& v, const Node& at) {
    std::vector<std::string_view> names{v.name};
    for (const Scope* s = v.owning_scope; s && s->kind != ScopeKind::Global;
         s = s->parent) {
        if (s->kind == ScopeKind::Namespace) {
            const Node* named = s->ast_node && !s->ast_node->children.empty()
                ? s->ast_node->children[0].get() : nullptr;
            if (!named || named->kind != NodeKind::NameRef || named->text.empty())
                return nullptr;
            names.push_back(named->text);
            continue;
        }
        if (s->kind != ScopeKind::Class || !s->owning_decl || s->owning_decl->name.empty()
            || s->owning_decl->is_template || s->owning_decl->is_specialization) {
            return nullptr;
        }
        names.push_back(s->owning_decl->name);
    }
    if (names.size() < 2) return nullptr;
    auto qn = std::make_unique<Node>();
    qn->kind = NodeKind::QualifiedName;
    qn->start_loc = at.start_loc;
    qn->end_loc = at.end_loc;
    qn->tu_index = at.tu_index;
    qn->is_global_qualified = true;
    for (auto it = names.rbegin(); it != names.rend(); ++it) {
        auto n = std::make_unique<Node>();
        n->kind = NodeKind::NameRef;
        n->text = *it;
        n->start_loc = at.start_loc;
        n->end_loc = at.end_loc;
        n->tu_index = at.tu_index;
        qn->children.push_back(std::move(n));
    }
    qn->children.back()->resolved_decl = &v;
    return qn;
}

// The class (template) the type name `n` is pinned to.
const Declaration* pinned_class(const Node& n) {
    const Node* h = &n;
    if (h->kind == NodeKind::TemplateId && !h->children.empty()) h = h->children[0].get();
    if (!h) return nullptr;
    const Declaration* d = h->resolved_decl;
    if (!d && h->kind == NodeKind::QualifiedName && !h->children.empty() && h->children.back())
        d = h->children.back()->resolved_decl;
    return d && d->kind == DeclKind::Type && d->introduced_scope && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl
        ? d : nullptr;
}

// [temp.local]/1, [class.qual]: `D<int>::B` where the class `D<int>` declares no
// `B` and `B<int>` is a base of it names that base: the injected-class-name is a
// member of its class. Null when that is not proven: `cls_type` is no pinned
// class, a base is not one, two bases answer, or a specialisation may be meant.
NodePtr class_injected_name(const Node& cls_type, std::string_view name,
                            const SymbolTable& st, int depth) {
    const Declaration* cls = pinned_class(cls_type);
    if (!cls || depth > 16) return nullptr;
    const Scope* members = cls->introduced_scope;
    if (members->kind == ScopeKind::TemplateParams) {
        const auto body = std::find_if(members->children.begin(), members->children.end(),
            [](const Scope* s) { return s && s->kind == ScopeKind::Class; });
        if (body == members->children.end()) return nullptr;
        members = *body;
    }
    if (const auto* hit = members->find_direct(name); hit && !hit->empty()) {
        // `using X = B;` in `B`.
        const Declaration* d = depth > 0 && hit->size() == 1 ? hit->front() : nullptr;
        const Node* target = d && d->ast_node && !d->is_template
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        return target && target->kind == NodeKind::NameRef && target->text == cls->name
                && (!target->resolved_decl || target->resolved_decl == cls)
            ? deep_copy(cls_type) : nullptr;
    }
    if (cls->name == name) return deep_copy(cls_type);
    SubstitutionMap args;
    if (cls_type.kind == NodeKind::TemplateId) {
        const Node* tdecl = cls->template_decl_node;
        if (!tdecl || tdecl->children.empty() || !tdecl->children[0]
            || cls_type.children.size() < 2 || !cls_type.children[1]
            || !st.specializations_of(cls).empty()) return nullptr;
        const auto& params = tdecl->children[0]->children;
        const auto& given = cls_type.children[1]->children;
        if (params.size() != given.size()) return nullptr;
        for (std::size_t i = 0; i < params.size(); ++i) {
            if (!params[i] || !given[i] || params[i]->is_pack
                || given[i]->kind == NodeKind::PackExpansion) return nullptr;
            const std::string_view p = ast_helpers::template_param_name(*params[i]);
            if (!p.empty()) args[p] = given[i].get();
        }
    }
    NodePtr found;
    for (const auto& c : cls->ast_node->children) {
        if (!c || c->kind != NodeKind::BaseSpec) continue;
        const Node* base = nullptr;
        for (const auto& b : c->children) {
            if (b && (b->kind == NodeKind::NameRef || b->kind == NodeKind::QualifiedName
                      || b->kind == NodeKind::TemplateId)) base = b.get();
        }
        const Declaration* bd = base ? pinned_class(*base) : nullptr;
        if (!bd || c->is_pack) return nullptr;
        // Named as the base clause means it, wherever this is read.
        NodePtr type = deep_copy(*base);
        NodePtr& head = type->kind == NodeKind::TemplateId ? type->children[0] : type;
        if (NodePtr named = spell_from_global(*bd, *head)) head = std::move(named);
        head->resolved_decl = bd;
        if (!args.empty()) {
            SubstitutionResult sub = substitute(*type, args, {}, st.target_info());
            if (!sub.ok || !sub.tree) return nullptr;
            type = std::move(sub.tree);
            NodePtr& h = type->kind == NodeKind::TemplateId ? type->children[0] : type;
            h->resolved_decl = bd;
        }
        if (NodePtr hit = class_injected_name(*type, name, st, depth + 1)) {
            if (found && !types_equal(*found, *hit)) return nullptr;
            found = std::move(hit);
        }
    }
    return found;
}

// A type name (under any `*`, `&`, `const`, `[]`) of that form is the class.
void name_injected_class(NodePtr& type, const SymbolTable& st) {
    if (!type) return;
    switch (type->kind) {
    case NodeKind::PointerType:
    case NodeKind::ReferenceType:
    case NodeKind::QualifiedType:
    case NodeKind::ArrayType:
        if (!type->children.empty()) name_injected_class(type->children[0], st);
        return;
    case NodeKind::QualifiedName:
        break;
    default:
        return;
    }
    if (type->children.size() != 2 || !type->children[0] || !type->children[1]
        || type->children[1]->kind != NodeKind::NameRef || type->is_global_qualified) return;
    NodePtr named =
        class_injected_name(*type->children[0], type->children[1]->text, st, 0);
    if (!named) return;
    named->start_loc = type->start_loc;
    named->end_loc = type->end_loc;
    named->tu_index = type->tu_index;
    type = std::move(named);
}

// #3090, #3128 — `o.vt<21>`: a static member VARIABLE template named through
// an object. [expr.ref]/7.1: `E1.E2` where E2 is a static data member
// designates that member. The parser has no lookup, so it folds
// `MemberAccess(o, TemplateId(vt, args))`, which nothing downstream reads
// as a variable ("member-access name not NameRef"). Where the type of the
// object is known and its class declares `vt` as a variable template, the node
// becomes the spelling `fold_variable_templates` folds, `::O::vt<args>`: the
// member of the class the object has, whatever `O` means here. An object
// whose evaluation does something is evaluated first.
// `o.e` where `e` is an enumerator of an enumeration of the class is that
// enumerator, a prvalue ([expr.ref]/6.5): likewise it becomes `::O::e`, so that
// every reader of an enumerator's name (its type, its value, which `f(E&&)` /
// `f(const E&)` it is given to) reads this one.
bool try_static_member_through_object(Node& ma, Scope* current, SymbolTable& st) {
    if (ma.kind != NodeKind::MemberAccess || ma.children.size() != 2
        || (ma.punct_id != PunctuatorId::Dot && ma.punct_id != PunctuatorId::Arrow)
        || !ma.children[0] || !ma.children[1])
        return false;
    const Node& obj = *ma.children[0];
    Node& tid = *ma.children[1];
    const bool enumerator = tid.kind == NodeKind::NameRef;
    if (!enumerator && (tid.kind != NodeKind::TemplateId
        || tid.children.size() != 2 || !tid.children[0] || !tid.children[1]
        || tid.children[0]->kind != NodeKind::NameRef
        || tid.children[1]->kind != NodeKind::TemplateArgList)) return false;
    // Where the member is named: what the new spelling replaces.
    NodePtr& named_here = enumerator ? ma.children[1] : tid.children[0];
    const std::string_view name = named_here->text;
    const bool own = obj.kind == NodeKind::ThisExpr;
    // The object's type is asked only where some class has such a member.
    if (!(enumerator ? st.member_enumerator_names
                     : st.member_variable_template_names).count(name)) return false;
    NodePtr type;
    const Node* t = nullptr;
    const Declaration* cls = nullptr;
    if (own) {
        const Scope* s = current;
        while (s && s->kind != ScopeKind::Class) s = s->parent;
        cls = s ? s->owning_decl : nullptr;
    } else {
        type = infer_type(obj, st, current, st.instance_registry());
        t = type.get();
        for (int hop = 0; t && hop < 16; ++hop) {
            if ((t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ReferenceType)
                && !t->children.empty()) {
                t = t->children[0].get();
                continue;
            }
            const Node* target =
                peel_type_alias_chain(t, st, current, st.instance_registry());
            if (!target || target == t) break;
            t = target;
        }
        if (t && ma.punct_id == PunctuatorId::Arrow) {
            t = t->kind == NodeKind::PointerType && !t->children.empty()
                ? ast_helpers::peel_cv(t->children[0].get()) : nullptr;
        }
        if (!t) return false;
        // A name nothing has bound is not looked up from here.
        if ((t->kind == NodeKind::NameRef || t->kind == NodeKind::QualifiedName)
            && !t->resolved_decl
            && (t->children.empty() || !t->children.back()->resolved_decl))
            return false;
        cls = class_decl_for_type(*t, st, current, st.instance_registry());
    }
    if (!cls || !cls->introduced_scope) return false;
    const auto look = [&](Scope* from) -> const Declaration* {
        LookupRequest req;
        req.path = {name};
        req.from_scope = from;
        req.kind = LookupKind::Ordinary;
        req.tu = tid.tu_index;
        const LookupResult r = lookup(st, req);
        if (r.candidates.size() != 1 || r.is_ambiguous) return nullptr;
        const Declaration* d = r.candidates[0];
        if (enumerator) return d && d->kind == DeclKind::Enumerator ? d : nullptr;
        return d && d->kind == DeclKind::Variable && d->is_template && d->owning_scope
                && d->owning_scope->kind == ScopeKind::Class
            ? d : nullptr;
    };
    const Declaration* v = look(cls->introduced_scope);
    if (!v) return false;
    const auto declares = [&](const Scope* s) {
        const auto* hit = s->find_direct(name);
        return hit && std::find(hit->begin(), hit->end(), v) != hit->end();
    };
    if (enumerator) {
        // The lookup goes on in the scopes around the class; `o.e` names a member.
        for (const Scope* s = cls->introduced_scope->parent; s; s = s->parent)
            if (declares(s)) return false;
    }
    NodePtr head;
    // `N::vt`, with both names bound: the name of `N` alone does not lead to it from here.
    const auto bound_through_class = [&] {
        head = std::make_unique<Node>();
        head->kind = NodeKind::QualifiedName;
        head->start_loc = named_here->start_loc;
        head->end_loc = named_here->end_loc;
        head->tu_index = named_here->tu_index;
        auto of = std::make_unique<Node>();
        of->kind = NodeKind::NameRef;
        of->text = cls->name;
        of->start_loc = named_here->start_loc;
        of->end_loc = named_here->end_loc;
        of->tu_index = named_here->tu_index;
        of->resolved_decl = cls;
        named_here->resolved_decl = v;
        head->children.push_back(std::move(of));
        head->children.push_back(std::move(named_here));
    };
    // An enumerator of a base is not found by its bare name where the base is dependent.
    if (own && enumerator && !declares(cls->introduced_scope)) {
        bound_through_class();
    } else if (own && look(current) == v) {
        head = std::move(named_here);
        head->resolved_decl = v;
    } else if (NodePtr named = spell_from_global(*v, *named_here)) {
        head = std::move(named);
    } else if (t && t->kind == NodeKind::TemplateId) {
        head = std::make_unique<Node>();
        head->kind = NodeKind::QualifiedName;
        head->start_loc = named_here->start_loc;
        head->end_loc = named_here->end_loc;
        head->tu_index = named_here->tu_index;
        head->children.push_back(deep_copy(*t));
        head->children.push_back(std::move(named_here));
    } else if (!enumerator) {
        bound_through_class();   // `s.n.vt<int>`, a class in an instance of `S`
    } else {
        // A class with no name outside its block, named as it is from here.
        if (!t || t->kind != NodeKind::NameRef || !current) return false;
        LookupRequest req;
        req.path = {t->text};
        req.from_scope = current;
        req.kind = LookupKind::Ordinary;
        const LookupResult r = lookup(st, req);
        if (r.candidates.size() != 1 || r.is_ambiguous || r.candidates[0] != cls)
            return false;
        head = std::make_unique<Node>();
        head->kind = NodeKind::QualifiedName;
        head->start_loc = named_here->start_loc;
        head->end_loc = named_here->end_loc;
        head->tu_index = named_here->tu_index;
        head->children.push_back(deep_copy(*t));
        head->children.push_back(std::move(named_here));
    }
    named_here = std::move(head);
    if (!enumerator) ++st.member_variable_template_reads;
    if (names_only(obj)) {
        collapse_to(ma, std::move(ma.children[1]));
        return true;
    }
    auto none = std::make_unique<Node>();
    none->kind = NodeKind::BuiltinType;
    none->keyword_id = KeywordId::Void;
    none->start_loc = obj.start_loc;
    none->end_loc = obj.end_loc;
    auto discarded = std::make_unique<Node>();
    discarded->kind = NodeKind::CastExpr;
    discarded->start_loc = obj.start_loc;
    discarded->end_loc = obj.end_loc;
    discarded->children.push_back(std::move(none));
    discarded->children.push_back(std::move(ma.children[0]));
    // In its own parentheses: a bare comma expression among arguments is a list.
    auto both = std::make_unique<Node>();
    both->kind = NodeKind::CommaExpr;
    both->punct_id = PunctuatorId::Comma;
    both->start_loc = ma.start_loc;
    both->end_loc = ma.end_loc;
    both->tu_index = ma.tu_index;
    both->children.push_back(std::move(discarded));
    both->children.push_back(std::move(ma.children[1]));
    ma.kind = NodeKind::ParenExpr;
    ma.punct_id = PunctuatorId::Invalid;
    ma.children.clear();
    ma.children.push_back(std::move(both));
    return true;
}

// May the declaration of what `e` names give it an array type? A question
// asked of names only, before the type of anything is.
bool may_name_an_array(const Node& e, Scope* current, SymbolTable& st) {
    switch (e.kind) {
    case NodeKind::ParenExpr:
    case NodeKind::SubscriptExpr:
        return !e.children.empty() && e.children[0]
            && may_name_an_array(*e.children[0], current, st);
    case NodeKind::UnaryOp:
        return e.punct_id == PunctuatorId::Star && !e.children.empty() && e.children[0]
            && may_name_an_array(*e.children[0], current, st);
    case NodeKind::MemberAccess: {
        const Node* leaf = e.children.size() == 2 ? e.children[1].get() : nullptr;
        if (leaf && leaf->kind == NodeKind::QualifiedName && !leaf->children.empty())
            leaf = leaf->children.back().get();
        return leaf && leaf->kind == NodeKind::NameRef
            && st.member_array_names.count(leaf->text) != 0;
    }
    case NodeKind::NameRef:
    case NodeKind::QualifiedName: {
        const Declaration* d = e.resolved_decl;
        if (!d && e.kind == NodeKind::QualifiedName && !e.children.empty() && e.children.back())
            d = e.children.back()->resolved_decl;
        if (!d || d->kind != DeclKind::Variable || !d->ast_node || d->ast_node->children.empty())
            return false;
        const Node* t = d->ast_node->children[0].get();
        while (t && (t->kind == NodeKind::ReferenceType || t->kind == NodeKind::QualifiedType)
               && !t->children.empty()) t = t->children[0].get();
        while (t && t->kind == NodeKind::PointerType && !t->children.empty())
            t = t->children[0].get();   // `S (*p)[2]`: `(*p)->a`
        if (!t || t->kind == NodeKind::ArrayType) return t != nullptr;
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName) return false;
        const Node* target = peel_type_alias_chain(t, st, current, st.instance_registry());
        return target && target->kind == NodeKind::ArrayType;
    }
    default:
        return false;
    }
}

// #2565 — `a->m` of an array is `(*a).m` ([expr.ref]/2), and is written so:
// `*a` is read as the first element, with the cv of the elements, everywhere.
void arrow_of_array_names_its_element(Node& ma, Scope* current, SymbolTable& st) {
    if (ma.punct_id != PunctuatorId::Arrow || ma.children.size() != 2 || !ma.children[0]
        || !may_name_an_array(*ma.children[0], current, st)) return;
    const NodePtr type = infer_type(*ma.children[0], st, current, st.instance_registry());
    const Node* t = type.get();
    for (int hop = 0; t && hop < 16; ++hop) {
        if ((t->kind == NodeKind::QualifiedType || t->kind == NodeKind::ReferenceType)
            && !t->children.empty()) {
            t = t->children[0].get();
            continue;
        }
        const Node* target = peel_type_alias_chain(t, st, current, st.instance_registry());
        if (!target || target == t) break;
        t = target;
    }
    if (!t || t->kind != NodeKind::ArrayType) return;
    const auto around = [](NodeKind kind, NodePtr inner) {
        auto n = std::make_unique<Node>();
        n->kind = kind;
        n->start_loc = inner->start_loc;
        n->end_loc = inner->end_loc;
        n->tu_index = inner->tu_index;
        n->children.push_back(std::move(inner));
        return n;
    };
    NodePtr element = around(NodeKind::UnaryOp, std::move(ma.children[0]));
    element->punct_id = PunctuatorId::Star;
    ma.children[0] = around(NodeKind::ParenExpr, std::move(element));
    ma.punct_id = PunctuatorId::Dot;
}

// #1578 — the same [temp.arg]/3 rule for an ARRAY type-id whose element
// is a class NAME: `Id<P[5]>` / `f2<P[2], int>(1)`. The parser has no
// symbol table, so `P[5]` after a template name's `<` is a subscript as
// far as it can tell; array-type only takes the type reading where the
// slot proves it (a decl-scope parent, an alias right-hand side, an
// empty bound), and inside an expression paren — `if (Id<P[5]>::value
// != 5)` — `<` is as often a comparison, so subscript-expr folds
// `SubscriptExpr(P, 5)`. As a template argument that is the value of
// subscripting a TYPE, which no expression can be: the instance silently
// became the primary's (or the call target went unresolved).
//
// Here the scopes exist. A subscript chain whose base names a TYPE (a
// class, an alias, a type template parameter, a class template-id) can
// only be the array type-id, so it is rewritten IN PLACE to the
// `ArrayType` chain array-type builds. The subscript chain nests its
// FIRST bracket innermost (`P[2][3]` = `SubscriptExpr(SubscriptExpr(P,
// 2), 3)`), the array type nests it OUTERMOST (`ArrayType(ArrayType(P,
// 3), 2)`: an array of 2 arrays of 3), so the bounds swap end-for-end
// along the chain; every node keeps its identity. A base naming a
// variable / function, or one lookup cannot pin, keeps the subscript.
bool try_array_type_template_arg(Node& arg, Scope* current,
                                 const SymbolTable& st) {
    if (arg.kind != NodeKind::SubscriptExpr) return false;
    std::vector<Node*> layers;   // outermost (last bracket) first
    Node* base = &arg;
    while (base && base->kind == NodeKind::SubscriptExpr) {
        if (base->children.size() != 2 || !base->children[0]
            || !base->children[1]) return false;
        // A braced subscript (`a[{1, 2}]`, [expr.sub]/1) is no bound.
        if (base->children[1]->kind == NodeKind::InitList) return false;
        layers.push_back(base);
        base = base->children[0].get();
    }
    if (!base || !names_type_only(*base, current, st)) return false;
    for (std::size_t lo = 0, hi = layers.size() - 1; lo < hi; ++lo, --hi) {
        std::swap(layers[lo]->children[1], layers[hi]->children[1]);
    }
    for (Node* layer : layers) layer->kind = NodeKind::ArrayType;
    return true;
}

// #3106 — the converse of #1578: a template argument the parser folded
// as an ARRAY type-id whose element NAMES AN OBJECT is the subscript
// expression. Outside a paren array-type takes the type reading after a
// template name's `<` (`prev_is_template_lt`, the partial-spec head
// `Foo<T[N]>`), so `I<carr[1]>::v` in a class body, a default member
// initializer or a block became `I<ArrayType(carr, 1)>`: the instance
// was keyed on a non-type (`C::k` read the primary's value silently, a
// block-scope `int x = I<carr[2]>::v;` trapped). A name every candidate
// of whose ordinary lookup at the argument's point is a VARIABLE cannot
// be a type-specifier (the point is the phase-1 binding's predicate,
// `lookup_visible_at`, [basic.scope.pdecl]: a variable `S` declared
// later in the block or namespace leaves an earlier `f<S[2]>` naming
// the type `::S`), so
// there is no [temp.arg]/3 ambiguity to resolve toward the type: the
// chain is rewritten IN PLACE to the `SubscriptExpr` chain, bounds
// reversed end-for-end as in #1578. An empty bound (`a[]`, no
// subscript), a type, a template parameter or a name lookup cannot pin
// keeps the array type.
bool try_subscript_template_arg(Node& arg, Scope* current,
                                const SymbolTable& st) {
    if (arg.kind != NodeKind::ArrayType) return false;
    std::vector<Node*> layers;   // outermost (first bracket) first
    Node* base = &arg;
    while (base && base->kind == NodeKind::ArrayType) {
        if (base->children.size() != 2 || !base->children[0]
            || !base->children[1]) return false;
        layers.push_back(base);
        base = base->children[0].get();
    }
    if (!base || (base->kind != NodeKind::NameRef
                  && base->kind != NodeKind::QualifiedName)) return false;
    auto path = path_of(*base);
    // `K<C<char>::a[2]>`: a member of a specialization is what the template declares.
    const std::function<bool(const Node&)> add_templates = [&](const Node& n) {
        if (n.kind == NodeKind::NameRef) path.push_back(n.text);
        else if (n.kind == NodeKind::TemplateId) return !n.children.empty() && add_templates(*n.children[0]);
        else return n.kind == NodeKind::QualifiedName
            && std::all_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return add_templates(*c); });
        return true;
    };
    if (path.empty() && !add_templates(*base)) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = base->tu_index;
    apply_global_qualifier(st, *base, req);
    LookupResult res = lookup_visible_at(st, req, base->tu_order);
    if (!res.found_any() || res.is_ambiguous) return false;
    for (const Declaration* d : res.candidates) {
        if (!d || d->kind != DeclKind::Variable) return false;
    }
    for (std::size_t lo = 0, hi = layers.size() - 1; lo < hi; ++lo, --hi) {
        std::swap(layers[lo]->children[1], layers[hi]->children[1]);
    }
    for (Node* layer : layers) layer->kind = NodeKind::SubscriptExpr;
    return true;
}

// ---- #2055 — re-associating a relational `template-id-ambig` collapse.
//
// `template-id-ambig` folds `nm < arg > ( tail )` into ONE node in the
// slot of its CALL reading, a postfix-expression. Every operator around
// it therefore took the whole node as its operand: `q < &g > (c) - 1`
// arrived as `(Amb) - 1`, `x + y < &g > (0)` as `x + (Amb)`,
// `a > q < &g > (c)` as `a > (Amb)`, `-q < b > (c)` as `-(Amb)`,
// `q < b > (s).x` as `(Amb).x`. That is right for the call and wrong
// for the comparison: [expr.rel] makes `<` / `>` LEFT-associative
// operators over shift-expressions, so once the relational reading wins
// its two operators belong in the same precedence run as every
// relational-or-tighter binary operator around them. The parser cannot
// build that alternative itself (the neighbours are outside its match
// window, and not yet folded when it fires), so it stamps the node
// `ambig_rel_chain` and the run is rebuilt here, right after the lookup
// that picks the reading — the #1494 model, generalised.
//
// The rebuild FLATTENS the maximal run of binary operators of relational
// precedence or tighter (pm, multiplicative, additive, shift, `<=>`,
// relational) into its infix sequence — operand, op, operand, … — and
// RE-FOLDS it by precedence, left-associatively. A relational chain the
// collapse produced contributes its own `L < arg > T`. A prefix
// operator or C-style cast over such a chain applies to the first
// operand of its expansion (`(-q) < b`); a postfix operator, call,
// member access or subscript over one applies to the last
// (`(c)++`, `(s).x`). The parser built every other node of the run with
// the right precedence, so re-folding them reproduces them exactly; the
// rebuild only runs when the run holds a stamped chain.

// Does this selected expression alternative still need precedence repair?
// Shared by template/comparison and named-cast/binary ambiguities.
bool is_ambig_rel_chain(const Node* n) {
    return n && n->ambig_rel_chain && (n->kind == NodeKind::BinaryOp
            || n->kind == NodeKind::CommaExpr)
        && n->children.size() >= 2 && n->children[0] && n->children[1];
}

// Precedence of a binary operator that can share a run with `<` / `>`
// (higher binds tighter); 0 for anything else.
int rel_run_prec(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::DotStar: case PunctuatorId::ArrowStar: return 12;
        case PunctuatorId::Star: case PunctuatorId::Slash:
        case PunctuatorId::Percent: return 11;
        case PunctuatorId::Plus: case PunctuatorId::Minus: return 10;
        case PunctuatorId::LeftShift: case PunctuatorId::RightShift: return 9;
        case PunctuatorId::Spaceship: return 8;
        case PunctuatorId::Less: case PunctuatorId::Greater:
        case PunctuatorId::LessEqual: case PunctuatorId::GreaterEqual: return 7;
        case PunctuatorId::Equal: case PunctuatorId::NotEqual: return 6;
        case PunctuatorId::Amp: return 5;
        case PunctuatorId::Caret: return 4;
        case PunctuatorId::Pipe: return 3;
        case PunctuatorId::LogicalAnd: return 2;
        case PunctuatorId::LogicalOr: return 1;
        default: return 0;
    }
}

bool all_children(const Node& n) {
    for (const auto& c : n.children) {
        if (!c) return false;
    }
    return true;
}

bool is_run_binary(const Node& n) {
    return n.kind == NodeKind::BinaryOp && n.children.size() == 2
        && all_children(n) && rel_run_prec(n.punct_id) > 0;
}

// The operand slot of a PREFIX wrapper (it applies to the first operand
// of an expansion), or -1.
//
// The kind/arity test runs BEFORE `all_children`: the null scan is
// O(children), and `walk` asks this of every child slot of every node,
// so testing it first made a 100K-entry initializer list quadratic
// (src/lexer/named_character_table_data.cpp). Same answer either way.
int prefix_operand_slot(const Node& n) {
    int slot = -1;
    if (n.kind == NodeKind::UnaryOp && n.children.size() == 1) slot = 0;
    else if (n.kind == NodeKind::CastExpr && n.children.size() == 2) slot = 1;
    if (slot < 0 || !all_children(n)) return -1;
    return slot;
}

// The operand slot of a POSTFIX wrapper (it applies to the last operand
// of an expansion), or -1.
// Kind first, then the O(children) null scan — see above.
int postfix_operand_slot(const Node& n) {
    int slot = -1;
    switch (n.kind) {
        case NodeKind::PostfixUnaryOp:
            slot = n.children.size() == 1 ? 0 : -1;
            break;
        case NodeKind::CallExpr:
        case NodeKind::MemberAccess:
        case NodeKind::SubscriptExpr:
            slot = 0;
            break;
        default:
            return -1;
    }
    if (slot < 0 || n.children.empty() || !all_children(n)) return -1;
    return slot;
}

struct RelItem {
    NodePtr node;     // an operand, or an operator node with no children
    int prec = 0;     // > 0: an operator
};

// #2642 — a variable-template-id the parser read as a comparison chain.
//
// Without lookup the parser cannot tell `a + vt<5> - 42` from the legal
// relational chain `a + x < 5 > -42`: the `-` after the `>` is equally
// a binary minus and the unary minus of a comparison's right operand,
// so no committing signal fires and binary-op builds
// `((a + vt) < 5) > ((-42) + 7)`. [temp.names]/3 settles it once the
// name is looked up: a name that denotes a template, followed by `<`,
// ALWAYS opens a template-argument-list. So the template reading is
// re-built here, by the same flatten / re-fold as the stamped chains
// above, and only when lookup finds a template — a `<` after any other
// name stays a comparison.
//
// The shape, in the flattened run: an operand ending in the name
// (through prefix operators: `-vt<5>`), `<`, the argument (operators
// tighter than relational only), `>`, and an operand that is a prefix
// `+` / `-` / `*` / `&` — the four operators that are binary too. It
// becomes TemplateId(name, <arg>), the binary operator, its operand.

// The name an operand ends in, through prefix operators; null if none.
Node* trailing_prefix_name(Node& n) {
    Node* cur = &n;
    for (int s = prefix_operand_slot(*cur); s >= 0;
         s = prefix_operand_slot(*cur)) {
        cur = cur->children[static_cast<std::size_t>(s)].get();
    }
    if (cur->kind == NodeKind::NameRef || cur->kind == NodeKind::QualifiedName)
        return cur;
    return nullptr;
}

// The name the source text puts right before a `<` whose left operand
// is `n`: through the right operands of run operators and prefix
// operators. Null when a postfix-expression (call, member access, …)
// ends it — `obj.vt <` is the member case the parser already decides.
const Node* name_before_less(const Node& n) {
    const Node* cur = &n;
    for (;;) {
        if (is_run_binary(*cur)) { cur = cur->children[1].get(); continue; }
        const int s = prefix_operand_slot(*cur);
        if (s >= 0) { cur = cur->children[static_cast<std::size_t>(s)].get(); continue; }
        break;
    }
    if (cur->kind == NodeKind::NameRef || cur->kind == NodeKind::QualifiedName)
        return cur;
    return nullptr;
}

bool is_binary_capable_prefix(const Node& n) {
    return n.kind == NodeKind::UnaryOp && n.children.size() == 1
        && n.children[0]
        && (n.punct_id == PunctuatorId::Plus || n.punct_id == PunctuatorId::Minus
            || n.punct_id == PunctuatorId::Star || n.punct_id == PunctuatorId::Amp);
}

// Does lookup of `name` from `here` find a template?
bool names_a_template(const Node& name, Scope* here, const SymbolTable& st) {
    if (name.kind != NodeKind::NameRef && name.kind != NodeKind::QualifiedName)
        return false;
    auto path = path_of(name);
    if (path.empty()) return false;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = here;
    req.kind = LookupKind::Ordinary;
    req.tu = name.tu_index;
    apply_global_qualifier(st, name, req);
    // [temp.names]/3 asks what the name denotes AT the `<`: a block
    // declaration written later does not hide the template here (#2612).
    LookupResult res = lookup_declared_before(st, req, name.tu_order);
    if (!res.found_any() || res.is_ambiguous) return false;
    for (const Declaration* d : res.candidates) {
        if (d && d->is_template) return true;
    }
    return false;
}

// At a run `>`: is this the tail of a template-id read as a comparison?
// Stamps the `<` (so the flatten descends to it through a prefix
// operator the parser wrapped around it, `-vt<5>`) and says so.
bool stamp_template_rel_chain(Node& gt, Scope* here, const SymbolTable& st) {
    if (gt.punct_id != PunctuatorId::Greater) return false;
    // The right operand's first operand is a binary-capable prefix.
    const Node* r = gt.children[1].get();
    while (is_run_binary(*r)) r = r->children[0].get();
    if (!is_binary_capable_prefix(*r)) return false;
    // The left operand is (through prefix operators) a run `<`.
    Node* lt = gt.children[0].get();
    for (int s = prefix_operand_slot(*lt); s >= 0; s = prefix_operand_slot(*lt))
        lt = lt->children[static_cast<std::size_t>(s)].get();
    if (!is_run_binary(*lt) || lt->punct_id != PunctuatorId::Less) return false;
    const Node* name = name_before_less(*lt->children[0]);
    if (!name || !names_a_template(*name, here, st)) return false;
    lt->ambig_rel_chain = true;
    return true;
}

NodePtr fold_rel_run(std::vector<RelItem>& items, std::size_t& pos,
                     int min_prec);
void flatten_rel_run(NodePtr n, std::vector<RelItem>& out);

// Rewrite every template-id shape (see above) in a flattened run.
void reread_template_ids(std::vector<RelItem>& items, Scope* here,
                         const SymbolTable& st) {
    const int rel = rel_run_prec(PunctuatorId::Less) + 1;
    for (std::size_t k = 1; k + 1 < items.size(); ++k) {
        Node& lt = *items[k].node;
        if (items[k].prec != rel || lt.kind != NodeKind::BinaryOp
            || lt.punct_id != PunctuatorId::Less) continue;
        if (items[k - 1].prec != 0) continue;
        Node* name = trailing_prefix_name(*items[k - 1].node);
        if (!name) continue;
        // The argument: operands and operators tighter than relational.
        std::size_t g = k + 1;
        while (g < items.size() && (items[g].prec == 0 || items[g].prec > rel)) ++g;
        if (g == k + 1 || g + 1 >= items.size()) continue;
        Node& gt = *items[g].node;
        if (gt.kind != NodeKind::BinaryOp || gt.punct_id != PunctuatorId::Greater)
            continue;
        Node& rhs = *items[g + 1].node;
        if (items[g + 1].prec != 0 || !is_binary_capable_prefix(rhs)) continue;
        if (!names_a_template(*name, here, st)) continue;

        std::vector<RelItem> arg_items;
        for (std::size_t m = k + 1; m < g; ++m) arg_items.push_back(std::move(items[m]));
        std::size_t pos = 0;
        NodePtr arg = fold_rel_run(arg_items, pos, 1);

        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        args->start_loc = arg->start_loc;
        args->end_loc = arg->end_loc;
        args->tu_order = name->tu_order;
        args->tu_index = name->tu_index;
        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->start_loc = name->start_loc;
        tid->end_loc = arg->end_loc;
        tid->tu_order = name->tu_order;
        tid->tu_index = name->tu_index;
        args->children.push_back(std::move(arg));
        // `name` is a child slot of items[k-1] (or the item itself).
        NodePtr* slot = &items[k - 1].node;
        while (slot->get() != name) {
            const int s = prefix_operand_slot(**slot);
            slot = &(*slot)->children[static_cast<std::size_t>(s)];
        }
        tid->children.push_back(std::move(*slot));
        tid->children.push_back(std::move(args));
        *slot = std::move(tid);

        // The `>` becomes the binary form of the prefix operator; the
        // prefix operator's operand is the next operand of the run.
        NodePtr op = std::move(items[g].node);
        op->punct_id = rhs.punct_id;
        op->resolved_decl = nullptr;
        std::vector<RelItem> tail;
        flatten_rel_run(std::move(rhs.children[0]), tail);
        std::vector<RelItem> rebuilt;
        for (std::size_t m = 0; m < k; ++m) rebuilt.push_back(std::move(items[m]));
        rebuilt.push_back({std::move(op), rel_run_prec(rhs.punct_id) + 1});
        for (auto& it : tail) rebuilt.push_back(std::move(it));
        for (std::size_t m = g + 2; m < items.size(); ++m)
            rebuilt.push_back(std::move(items[m]));
        items = std::move(rebuilt);
    }
}

// Resolve every stamped Ambiguous inside the run rooted at `n` (through
// run operators and wrappers only) and say whether the run now holds a
// relational chain — i.e. whether it needs the rebuild.
bool settle_rel_run(Node& n, Scope* here, const SymbolTable& st) {
    if (n.kind == NodeKind::Ambiguous) {
        resolve_one(n, here, st);
        if (n.kind == NodeKind::Ambiguous) return false;
        return settle_rel_run(n, here, st);
    }
    if (is_ambig_rel_chain(&n) && n.kind == NodeKind::CommaExpr) {
        for (auto& c : n.children) settle_rel_run(*c, here, st);
        return true;
    }
    if (is_ambig_rel_chain(&n)) {
        // The chain's own operands may be wrapped / run nodes too.
        settle_rel_run(*n.children[0], here, st);
        settle_rel_run(*n.children[1], here, st);
        return true;
    }
    if (is_run_binary(n)) {
        const bool t = stamp_template_rel_chain(n, here, st);   // #2642
        const bool l = settle_rel_run(*n.children[0], here, st);
        const bool r = settle_rel_run(*n.children[1], here, st);
        return t || l || r;
    }
    int slot = prefix_operand_slot(n);
    if (slot < 0) slot = postfix_operand_slot(n);
    if (slot >= 0) return settle_rel_run(*n.children[slot], here, st);
    return false;
}

// Does the subtree (through run operators and wrappers) hold a chain?
bool holds_rel_chain(const Node& n) {
    if (is_ambig_rel_chain(&n)) return true;
    if (is_run_binary(n)) {
        return holds_rel_chain(*n.children[0])
            || holds_rel_chain(*n.children[1]);
    }
    int slot = prefix_operand_slot(n);
    if (slot < 0) slot = postfix_operand_slot(n);
    return slot >= 0 && holds_rel_chain(*n.children[slot]);
}

void flatten_rel_run(NodePtr n, std::vector<RelItem>& out) {
    if (n->kind == NodeKind::CommaExpr && n->ambig_rel_chain) {
        n->ambig_rel_chain = false;
        for (std::size_t k = 0; k < n->children.size(); ++k) {
            if (k) {
                auto comma = std::make_unique<Node>();
                copy_node_payload(*comma, *n, CopyResolvedDecl::Yes);
                out.push_back({std::move(comma), 1});
            }
            flatten_rel_run(std::move(n->children[k]), out);
        }
        return;
    }
    if (is_run_binary(*n)) {
        NodePtr l = std::move(n->children[0]);
        NodePtr r = std::move(n->children[1]);
        n->children.clear();
        n->ambig_rel_chain = false;
        flatten_rel_run(std::move(l), out);
        const int prec = rel_run_prec(n->punct_id) + 1;
        out.push_back({std::move(n), prec});
        flatten_rel_run(std::move(r), out);
        return;
    }
    const int pre = prefix_operand_slot(*n);
    const int post = pre < 0 ? postfix_operand_slot(*n) : -1;
    const int slot = pre >= 0 ? pre : post;
    if (slot >= 0 && holds_rel_chain(*n->children[slot])) {
        std::vector<RelItem> sub;
        flatten_rel_run(std::move(n->children[slot]), sub);
        RelItem& target = pre >= 0 ? sub.front() : sub.back();
        n->children[slot] = std::move(target.node);
        target.node = std::move(n);
        for (auto& it : sub) out.push_back(std::move(it));
        return;
    }
    out.push_back({std::move(n), 0});
}

// Precedence climbing over `items[pos…]`, all operators left-associative.
NodePtr fold_rel_run(std::vector<RelItem>& items, std::size_t& pos,
                     int min_prec) {
    NodePtr lhs = std::move(items[pos++].node);
    while (pos < items.size() && items[pos].prec >= min_prec) {
        const int prec = items[pos].prec;
        NodePtr op = std::move(items[pos++].node);
        NodePtr rhs = fold_rel_run(items, pos, prec + 1);
        op->start_loc = lhs->start_loc;
        op->end_loc = rhs->end_loc;
        op->children.push_back(std::move(lhs));
        op->children.push_back(std::move(rhs));
        lhs = std::move(op);
    }
    return lhs;
}

// Did `settle_rel_chain` at (or above) `n` already settle child `i`?
// True for the slots its run walk descends through: both operands of a
// run operator, the operand slot of a wrapper.
bool rel_run_covers_child(const Node& n, std::size_t i) {
    if (is_run_binary(n)) return true;
    const int pre = prefix_operand_slot(n);
    if (pre >= 0) return static_cast<std::size_t>(pre) == i;
    const int post = postfix_operand_slot(n);
    return post >= 0 && static_cast<std::size_t>(post) == i;
}

// Set by `walk` right before it descends into a child its parent's run
// already settled; read (and cleared) on entry.
thread_local bool t_rel_run_covered = false;

// The names of the tree are bound (`mark_walk` has been over it), so the type
// a declaration was written with is the entity it means there.
thread_local bool t_names_bound = false;
struct NamesBound {
    bool saved = t_names_bound;
    NamesBound() { t_names_bound = true; }
    ~NamesBound() { t_names_bound = saved; }
};

// Rebuild the run rooted at `n` in place when it holds a relational
// chain. `n` keeps its address (scope maps and parents point at it).
void settle_rel_chain(Node& n, Scope* here, const SymbolTable& st) {
    if (n.kind != NodeKind::Ambiguous && !is_run_binary(n) && prefix_operand_slot(n) < 0
        && postfix_operand_slot(n) < 0 && !is_ambig_rel_chain(&n)) return;
    if (!settle_rel_run(n, here, st)) return;
    auto root = std::make_unique<Node>();
    copy_node_payload(*root, n, CopyResolvedDecl::Yes);
    root->children = std::move(n.children);
    std::vector<RelItem> items;
    flatten_rel_run(std::move(root), items);
    reread_template_ids(items, here, st);   // #2642
    std::size_t pos = 0;
    NodePtr folded = fold_rel_run(items, pos, 1);
    copy_node_payload(n, *folded, CopyResolvedDecl::Yes);
    n.children = std::move(folded->children);
    // Every operator of the run is in its final place now; nested runs
    // (inside a ParenExpr, an argument list, …) are their own roots.
    n.ambig_rel_chain = false;
}

// A selected multi-argument comparison contributes argument separators
// when it is directly inside a call's ArgList. Parentheses remain fences.
void append_call_arguments(NodePtr n, std::vector<NodePtr>& out) {
    if (n->kind == NodeKind::CommaExpr) {
        for (auto& c : n->children) append_call_arguments(std::move(c), out);
    } else {
        out.push_back(std::move(n));
    }
}

// `(A)(B)(x)`, `(A)(f)(x)[1]`, `(A)(f)(x).m`: the parser reads a group behind a group as the arguments
// of a call. Where the first one names a type it is a cast, and all that follows is its operand
// ([expr.cast]/2).
void cast_of_a_call_chain(Node& node, Scope* here, const SymbolTable& st) {
    const auto after_typename = [](const Node& name) {
        const Node* first = &name;
        while (!first->after_typename
               && (first->kind == NodeKind::QualifiedName || first->kind == NodeKind::TemplateId)
               && !first->children.empty() && first->children[0]) first = first->children[0].get();
        return first->after_typename;
    };
    const auto names_a_type = [&](const Node& name) {
        if (is_type_node(name) || after_typename(name) || names_type_only(name, here, st)) return true;
        if (!name.resolved_decl) return false;
        LookupResult pinned;
        pinned.candidates.push_back(name.resolved_decl);
        return pinned.is_type_only();
    };
    const auto casts_or_calls = [](const Node& n) {
        return n.kind == NodeKind::CallExpr && n.children.size() == 2 && n.children[0] && n.children[1]
            && n.children[0]->kind == NodeKind::ParenExpr && n.children[0]->children.size() == 1
            && n.children[0]->children[0] && n.children[1]->kind == NodeKind::ArgList
            && n.children[1]->children.size() == 1;
    };
    // `(typename T::type)(1)` is the cast `typename T::type(1)`.
    if (casts_or_calls(node) && after_typename(*node.children[0]->children[0])) {
        NodePtr type = std::move(node.children[0]->children[0]);
        node.children[0] = std::move(type);
        return;
    }
    NodePtr* call = nullptr;
    for (Node* at = &node; !call
         && (at->kind == NodeKind::CallExpr || at->kind == NodeKind::SubscriptExpr
             || at->kind == NodeKind::MemberAccess || at->kind == NodeKind::PostfixUnaryOp)
         && !at->children.empty() && at->children[0]; at = at->children[0].get()) {
        if (casts_or_calls(*at->children[0])) call = &at->children[0];
    }
    if (!call || !names_a_type(*(*call)->children[0]->children[0])) return;
    NodePtr type = std::move((*call)->children[0]->children[0]);
    NodePtr group = std::move((*call)->children[0]);
    group->children[0] = std::move((*call)->children[1]->children[0]);
    *call = std::move(group);
    auto operand = std::make_unique<Node>();
    copy_node_payload(*operand, node);
    operand->children = std::move(node.children);
    node.kind = NodeKind::CastExpr;
    node.resolved_decl = nullptr;
    node.children.clear();
    node.children.push_back(std::move(type));
    node.children.push_back(std::move(operand));
}

void walk(SymbolTable& st, Node& node, Scope* current) {
    // Update the scope cursor when entering a scope-introducing node.
    Scope* here = current;
    Scope* maybe = st.scope_for(&node);
    if (maybe) here = maybe;

    // #2055 — see `settle_rel_chain` above. Only at the ROOT of a run:
    // a node its parent's settle already covered is final (and scanning
    // every `+` of `x + x + … + x` again would be quadratic).
    const bool covered_by_parent = t_rel_run_covered;
    t_rel_run_covered = false;
    if (!covered_by_parent) settle_rel_chain(node, here, st);
    cast_of_a_call_chain(node, here, st);

    if (node.kind == NodeKind::Ambiguous) {
        resolve_one(node, here, st);
        // After resolution, `node` may now be e.g. a BinaryOp containing
        // children that themselves want walking. Re-dispatch.
        if (node.kind != NodeKind::Ambiguous) {
            walk(st, node, here);
            return;
        }
    }

    // #1311 — the [temp.arg]/3 type-id-wins rule, applied to the one
    // slot where the parser had to guess. Scoped to a TemplateArgList's
    // own children: that IS the "template-argument" position the rule
    // names, and nothing outside it may be re-read as a type.
    // #3090 — `o.vt<21>` names the static member variable template, `o.e` the enumerator.
    if (t_names_bound && node.kind == NodeKind::MemberAccess) {
        arrow_of_array_names_its_element(node, here, st);
        try_static_member_through_object(node, here, st);
    }
    if (t_names_bound) {
        if (node.kind == NodeKind::TemplateArgList) {
            for (auto& c : node.children) name_injected_class(c, st);
        } else if ((node.kind == NodeKind::VarDecl || node.kind == NodeKind::ParamDecl)
                   && !node.children.empty()) {
            name_injected_class(node.children[0], st);
        } else if (node.kind == NodeKind::UsingAliasDecl && node.children.size() >= 2) {
            name_injected_class(node.children[1], st);
        } else if (node.kind == NodeKind::CallExpr && node.children.size() == 2
                   && node.children[0] && node.children[1]
                   && node.children[0]->kind == NodeKind::NameRef
                   && node.children[0]->text.substr(0, 5) == "__is_") {
            for (auto& c : node.children[1]->children) name_injected_class(c, st);
        }
    }
    if (node.kind == NodeKind::TemplateId && node.children.size() > 1 && node.children[1]
        && std::any_of(node.children[1]->children.begin(), node.children[1]->children.end(),
                       [](const NodePtr& c) { return c && c->kind == NodeKind::FunctionType; })) {
        for (std::size_t i = 0; i < node.children[1]->children.size(); ++i)
            if (node.children[1]->children[i] && takes_a_value(*node.children[0], i, here, st))
                try_functional_cast_template_arg(*node.children[1]->children[i], here, st, true);
    }
    if (node.kind == NodeKind::TemplateArgList) {
        for (auto& c : node.children) {
            if (c) try_functional_cast_template_arg(*c, here, st);
            if (c) try_call_template_arg(*c, here, st);
            // (The default argument of `template <int N = int()>` is a value.)
            if (c && !c->is_default_filled_arg) try_functype_template_arg(*c, here, st);
            if (c) try_array_type_template_arg(*c, here, st);
            if (c) try_subscript_template_arg(*c, here, st);
            if (c) drop_parameter_names(*c);
        }
    } else if (node.kind == NodeKind::TemplateTypeParam && node.children.size() > 1 && node.children.back()) {
        try_functype_template_arg(*node.children.back(), here, st);
        drop_parameter_names(*node.children.back());
    } else if (node.kind == NodeKind::UsingAliasDecl && node.children.size() > 1 && node.children[1]) {
        drop_parameter_names(*node.children[1]);
    } else if (node.kind == NodeKind::TypedefDecl && !node.children.empty() && node.children[0]) {
        drop_parameter_names(*node.children[0]);
    }

    for (std::size_t i = 0; i < node.children.size(); ++i) {
        t_rel_run_covered = rel_run_covers_child(node, i);
        walk(st, *node.children[i], here);
    }
    t_rel_run_covered = false;
    if (node.kind == NodeKind::ArgList) {
        bool has_comma = false;
        for (const auto& c : node.children)
            if (c && c->kind == NodeKind::CommaExpr) has_comma = true;
        if (has_comma) {
            std::vector<NodePtr> args;
            for (auto& c : node.children) append_call_arguments(std::move(c), args);
            node.children.clear();
            for (auto& arg : args) node.children.push_back(std::move(arg));
        }
    }
}

// Returns true when `(parent, idx)` is the slot that *introduces* the
// declaration's name (and isn't a use of an already-declared name).
// We skip phase-1 binding on those NameRefs because the binding would
// just point the name back at its own Declaration, which adds no
// information and only pollutes diagnostic dumps with `-> self`
// annotations.
bool is_defining_name_slot(NodeKind parent_kind, std::size_t idx) {
    switch (parent_kind) {
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            return idx == 1;
        case NodeKind::ClassDecl:
        case NodeKind::CtorDef:
        case NodeKind::CtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::ConceptDecl:
        case NodeKind::EnumDecl:
        case NodeKind::Enumerator:
        case NodeKind::NamespaceDecl:
        case NodeKind::TemplateTypeParam:
            return idx == 0;
        case NodeKind::VarDecl:
        case NodeKind::ParamDecl:
        case NodeKind::TemplateNonTypeParam:
            return idx == 1;
        // MemberAccess's second child names a class member; the
        // correct lookup runs against the object's class scope, not
        // the enclosing ordinary scope. Treating it as "defining"
        // here is a bit of a category error (the name *is* a use,
        // not a declaration) but it's the right behavioural knob:
        // the ordinary-lookup pinning that would otherwise pick up
        // a same-named function visible at the call site (e.g.
        // `a.allocate(...)` inside `allocator_traits<allocator<int>>
        // ::allocate`, where the enclosing class also has an
        // `allocate` — that's the recursive-call bug) gets skipped.
        // The IR's `lower_member_access` does the proper
        // object-class member resolution at lower time.
        case NodeKind::MemberAccess:
            return idx == 1;
        // QualifiedName's non-head components name members in the
        // chain's preceding scope; ordinary lookup against the
        // surrounding block would pick up local-var shadows. The
        // QN-level walk above pins the leaf when the chain
        // resolves; when it's left dependent (any head component
        // is a template param), the leaf must stay unbound until
        // post-substitute mark_walk re-fires on the concrete
        // chain. Without this skip, the leaf gets ordinary-
        // resolved to a local — e.g. `Period::num` inside
        // `long long num = Period::num * …` binds `num` to the
        // local var instead of the qualified-name member. CB-48
        // follow-on.
        case NodeKind::QualifiedName:
            return idx > 0;
        // LabelStmt's first child is a label-name, never a use.
        case NodeKind::LabelStmt:
        case NodeKind::GotoStmt:
            // GotoStmt's target is also a label, looked up via a label
            // table — not the ordinary name lookup.
            return idx == 0;
        default:
            return false;
    }
}

// Walk the AST setting `is_dependent` on NameRefs whose lookup
// finds a TemplateParam Declaration. Also captures **phase-1
// bindings** on the NameRef itself: when ordinary lookup at the
// definition's scope yields a single non-dependent Declaration,
// store it on `Node::resolved_decl`. That binding is the C++
// standard's "name was looked up at template definition" and stays
// stable across substitution (deep_copy preserves it).
//
// `parent_kind` / `index_in_parent` carry the AST context so the
// walker can skip NameRefs that introduce a declaration (FuncDef's
// name slot, etc.) — those are not name uses and binding them
// just produces self-references.
//
// #1660 — [basic.scope.pdecl]/3: an enumerator's point of declaration
// is immediately AFTER its enumerator-definition. While `mark_walk` is
// inside the `index`-th child of `list` (an EnumDecl), the enumerators
// of that list at `index` and later are not declared yet — in
// `constexpr int B = 100; namespace N { enum E { A = B, B = 1 }; }` the
// `B` in A's initialiser names `::B`. The scope builder registers the
// whole list up front (scopes carry no positions), so the ordinary walk
// finds the later sibling; the correction is here, at the one site that
// pins a name in an enumerator initialiser. Restored on exit, so a
// nested walk (a lambda in an initialiser, another enum) sees its own.
struct EnumeratorInProgress {
    const Node* list = nullptr;
    std::size_t index = 0;
};
thread_local EnumeratorInProgress g_enumerator_in_progress;

// True when `name` is spelled by an enumerator of the list being
// defined at or after the one being defined — i.e. not declared yet.
bool names_undeclared_sibling(std::string_view name) {
    const EnumeratorInProgress& e = g_enumerator_in_progress;
    if (!e.list) return false;
    for (std::size_t k = e.index; k < e.list->children.size(); ++k) {
        const Node* c = e.list->children[k].get();
        if (!c || c->kind != NodeKind::Enumerator || c->children.empty()
            || !c->children[0]) {
            continue;
        }
        if (c->children[0]->text == name) return true;
    }
    return false;
}

// `d` is an enumerator OF the list being defined (the name test above
// has already placed it at or after the current one): its enumerator
// node is one of the list's children, or its EnumDecl is the list.
bool is_enumerator_of_list_in_progress(const Declaration* d) {
    const EnumeratorInProgress& e = g_enumerator_in_progress;
    if (!d || d->kind != DeclKind::Enumerator || !e.list) return false;
    if (d->enum_decl_node == e.list) return true;
    for (const auto& c : e.list->children) {
        if (c.get() == d->ast_node) return true;
    }
    return false;
}

// The lookup of an unqualified name inside an enumerator initialiser:
// when every candidate is an enumerator the list has not declared yet
// (the one being defined or a later one — all in one scope), the walk
// goes on from that scope's parent, exactly as if the list stopped at
// the current enumerator. An enumerator cannot share its scope with
// any other declaration of its name, so nothing between is skipped. A
// miss further out keeps the ordinary answer (the fold refuses the
// forward pin loudly — enum_forward_sibling_refused).
LookupResult lookup_before_enumerator(const SymbolTable& st,
                                      const LookupRequest& req,
                                      LookupResult res) {
    if (req.path.size() != 1 || !names_undeclared_sibling(req.path[0])) {
        return res;
    }
    LookupRequest up = req;
    if (up.tu == 0 && up.from_scope) up.tu = up.from_scope->tu_index;
    LookupResult cur = res;
    // Each hop strictly climbs one scope; 64 is a nesting backstop.
    for (int hop = 0; hop < 64; ++hop) {
        if (cur.is_ambiguous || cur.candidates.empty()) return res;
        const Scope* home = nullptr;
        for (const Declaration* d : cur.candidates) {
            if (!is_enumerator_of_list_in_progress(d)) return cur;
            if (!d->owning_scope || (home && home != d->owning_scope)) {
                return res;
            }
            home = d->owning_scope;
        }
        if (!home || !home->parent) return res;
        up.from_scope = home->parent;
        cur = lookup(st, up);
    }
    return res;
}

// Tracks the scope cursor the same way `walk` does. Operates after
// `resolve_ambiguous` so the tree shape is stable.
// The parser may already have folded a parenthesized declarator into
// expression-shaped nodes. At a statement head these shapes still take
// the declaration reading ([stmt.ambig]); a member access or a call with
// value arguments cannot be a declarator and stays an expression.
bool parenthesized_declarator_shape(const Node& n, Scope* scope,
                                    const SymbolTable& st) {
    switch (n.kind) {
        case NodeKind::NameRef:
        case NodeKind::QualifiedName:
            return true;
        case NodeKind::ParenExpr:
            return n.children.size() == 1 && n.children[0]
                && parenthesized_declarator_shape(*n.children[0], scope, st);
        case NodeKind::UnaryOp:
            return (n.punct_id == PunctuatorId::Star
                    || n.punct_id == PunctuatorId::Amp
                    || n.punct_id == PunctuatorId::LogicalAnd)
                && n.children.size() == 1 && n.children[0]
                && parenthesized_declarator_shape(*n.children[0], scope, st);
        case NodeKind::SubscriptExpr:
            return !n.children.empty() && n.children[0]
                && parenthesized_declarator_shape(*n.children[0], scope, st);
        case NodeKind::CallExpr:
            if (n.children.size() != 2 || !n.children[0] || !n.children[1]
                || n.children[1]->kind != NodeKind::ArgList
                || !parenthesized_declarator_shape(*n.children[0], scope, st)) {
                return false;
            }
            for (const auto& arg : n.children[1]->children) {
                if (!arg) return false;
                if (arg->kind == NodeKind::ParamDecl || is_type_node(*arg)) continue;
                if (!names_type_only(*arg, scope, st)) return false;
            }
            return true;
        default:
            return false;
    }
}

// #3073 — depth of UNEVALUATED operands (`sizeof e`, `decltype(e)`,
// `noexcept(e)`) around the node `mark_walk` is visiting; reset inside a
// lambda's body, whose names are evaluated for the lambda.
thread_local int g_unevaluated_operand_depth = 0;

// Depth of template argument lists around the node `mark_walk` is visiting;
// reset like the above.
thread_local int g_template_argument_depth = 0;

// Depth of `ast_helpers::requires_constant` around it; reset like the above.
thread_local int g_constant_expression_depth = 0;

// Is the name in a requires-clause? Reset like the above.
thread_local bool g_in_requires_clause = false;

// `C<t>`, `int[t]` in `template <class T> int f(T t)`: `t` depends on `T` ([temp.dep.expr]/3).
// Decided anew when this walk is made on an instance, as for `decltype(t)`.
void mark_variables_of_dependent_type(Node& e) {
    if (e.kind == NodeKind::LambdaExpr || e.kind == NodeKind::DecltypeExpr) return;
    if (e.kind == NodeKind::NameRef && e.resolved_decl && e.resolved_decl->kind == DeclKind::Variable
        && !e.resolved_decl->is_template) {
        e.is_dependent = false;
        e.is_dependent = expr_is_dependent_in_pattern(e);
    }
    for (const auto& c : e.children)
        if (c) mark_variables_of_dependent_type(*c);
}

// Is `d` a member of a template that `here` is not in?
bool in_another_template(const Declaration& d, const Scope* here) {
    if (!scope_pred::is_class(d.owning_scope) || !scope_inside_template(d.owning_scope)) return false;
    while (here && here != d.owning_scope)
        here = here->lambda_enclosing ? here->lambda_enclosing : here->parent;
    return !here;
}

// Is `d`, which a name in `here` was found to be, the static data member of a template
// that `here` is not in? `using B = Box<int>; B::n` names that of `Box<int>` when the
// instance is made.
bool waits_for_instance(const Declaration& d, const Scope* here) {
    return d.kind == DeclKind::Variable && in_another_template(d, here);
}

// Is `members` the scope of the class `d`, a template or not, or of one of its bases?
bool class_or_base_has_scope(const Declaration& d, const Scope* members, int depth = 0) {
    if (class_scope_of(d) == members) return true;
    return depth < 16 && std::any_of(d.bases.begin(), d.bases.end(), [&](const Declaration* base) {
        return base && class_or_base_has_scope(*base, members, depth + 1);
    });
}

// Does the class `d`, a template or not, or a base of it declare `name`?
bool class_or_base_declares(const Declaration& d, std::string_view name, int depth = 0) {
    const Scope* const members = class_scope_of(d);
    const auto* const own = members ? members->find_direct(name) : nullptr;
    if (own && !own->empty()) return true;
    return depth < 16 && std::any_of(d.bases.begin(), d.bases.end(), [&](const Declaration* base) {
        return base && class_or_base_declares(*base, name, depth + 1);
    });
}

// `&S::size` with `using S = Str<char>;`, or with `struct S : Str<char> {}`: the lookup finds the
// `size` of the template. The class to write for `S`, `Str<char>`; null if there is none, or if
// two bases declare the name and no using-declaration chooses ([class.member.lookup]/6).
const Node* instance_that_declares(const Declaration& cls, const Declaration& member, NodePtr& keep, int depth = 0) {
    if (depth > 16 || !cls.ast_node) return nullptr;
    const auto template_named = [](const Node& id) {
        return id.kind == NodeKind::TemplateId && !id.is_dependent && !id.children.empty() && id.children[0]
            ? id.children[0]->resolved_decl : nullptr;
    };
    // In the class that `written` names, itself or through its bases.
    const auto in_class = [&](const Node& written, NodePtr& own) -> const Node* {
        const Node* const named = written_class(written, own);
        if (!named || tree_has_dependent_name_ref(*named)) return nullptr;
        if (named->kind == NodeKind::TemplateId) {
            const Declaration* const head = template_named(*named);
            return head && head->is_template && class_or_base_has_scope(*head, member.owning_scope) ? named : nullptr;
        }
        const Declaration* target = named->resolved_decl;
        if (!target && named->kind == NodeKind::QualifiedName && named->children.back())
            target = named->children.back()->resolved_decl;
        return target && target != &cls ? instance_that_declares(*target, member, own, depth + 1) : nullptr;
    };
    if (ast_helpers::alias_target_of(*cls.ast_node)) {
        Node name;
        name.kind = NodeKind::NameRef;
        name.text = cls.name;
        name.resolved_decl = const_cast<Declaration*>(&cls);
        return in_class(name, keep);
    }
    if (cls.is_template || cls.ast_node->kind != NodeKind::ClassDecl) return nullptr;
    if (const Node* const chosen = using_declared_name(cls, member.name))
        return in_class(*chosen->children[chosen->children.size() - 2], keep);
    if (const Scope* const own = class_scope_of(cls); depth > 0 && own && own->find_direct(member.name)
        && !own->find_direct(member.name)->empty()) return nullptr;   // a member of `cls` itself
    const Node* found = nullptr;
    bool others = false;
    const auto add = [&](const Node* one, NodePtr own, bool declares) {
        if (!one || (found && !types_equal(*found, *one))) others |= one || declares;
        if (!one || found) return;
        found = one;
        keep = std::move(own);
    };
    for (const Declaration* const base : cls.bases) {
        if (!base || base->is_template) continue;
        NodePtr own;
        const Node* const one = instance_that_declares(*base, member, own, depth + 1);
        add(one, std::move(own), class_or_base_declares(*base, member.name));
    }
    const auto look_in = [&](const Node& spec) {
        if (spec.kind != NodeKind::BaseSpec || spec.children.empty() || !spec.children[0]) return;
        NodePtr own;
        const Node* const named = written_class(*spec.children[0], own);
        const Declaration* const head = named ? template_named(*named) : nullptr;
        if (!head || !head->is_template) return;
        add(class_or_base_has_scope(*head, member.owning_scope) ? named : nullptr, std::move(own),
            class_or_base_declares(*head, member.name));
    };
    for (const NodePtr& c : cls.ast_node->children) {
        if (!c) continue;
        look_in(*c);
        if (c->kind == NodeKind::BaseSpecList)
            for (const NodePtr& spec : c->children) if (spec) look_in(*spec);
    }
    return others ? nullptr : found;
}

// A template argument's value is asked for before overload resolution runs
// on the program (`V<k(1L)>` with `k(int)` and `k(long)`): pin the overload
// such a call selects, as a lone function is pinned.
void pin_overload_in_template_argument(SymbolTable& st, const Node& call, Scope* here) {
    if (g_template_argument_depth == 0 || g_unevaluated_operand_depth != 0
        || call.children.size() != 2 || !call.children[0] || !call.children[1]
        || call.children[1]->kind != NodeKind::ArgList)
        return;
    Node* name = call.children[0].get();
    if (name->resolved_decl) return;
    if (name->kind == NodeKind::QualifiedName && !name->children.empty())
        name = name->children.back().get();
    if (!name || name->kind != NodeKind::NameRef || name->resolved_decl
        || tree_has_dependent_name_ref(call))
        return;
    const UnevaluatedPick pick =
        pick_unevaluated_call(st, *call.children[0], here, *call.children[1]);
    if (pick.decl && !pick.is_template && pick.decl->kind == DeclKind::Function)
        name->resolved_decl = pick.decl;
}

// `h<f>()` for `template <int (*P)(char)> int h();`: of several functions the argument is
// the one of the parameter's type ([over.over]/1). A lone function is pinned already.
void pin_function_of_parameter_type(SymbolTable& st, Node& id, const Scope* here) {
    if (id.children.size() != 2 || !id.children[0] || !id.children[1]) return;
    const Node& head = *id.children[0];
    const Declaration* of = head.resolved_decl;
    if (!of && head.kind == NodeKind::QualifiedName) of = head.children.back()->resolved_decl;
    if (!of || !of->template_decl_node) return;
    for (std::size_t i = 0; i < id.children[1]->children.size(); ++i) {
        Node* name = id.children[1]->children[i].get();
        while (name && name->children.size() == 1
               && (name->kind == NodeKind::ParenExpr
                   || (name->kind == NodeKind::UnaryOp && name->punct_id == PunctuatorId::Amp)))
            name = name->children[0].get();
        if (!name) continue;
        const Node& operand = *name;
        if (name->kind == NodeKind::QualifiedName) name = name->children.back().get();
        if (!name || name->kind != NodeKind::NameRef || name->resolved_decl
            || tree_has_dependent_name_ref(operand)) continue;
        const Node* const param = ast_helpers::template_param_for_argument(of->template_decl_node, i);
        if (!param || param->kind != NodeKind::TemplateNonTypeParam || param->children.empty()
            || !param->children[0] || param->children[0]->kind == NodeKind::MemberPointerType
            || tree_has_dependent_name_ref(*param->children[0])) continue;
        const Declaration* const f =
            function_of_type(st, operand, *param->children[0], st.scope_for(of->template_decl_node), here);
        if (f) name->resolved_decl = f;
    }
}

// `TT<char>` for `template <template <class, int = 5> class TT>` is `TT<char, 5>`, whatever the
// template behind it says ([temp.arg.template]/4, [temp.param]/14).
void add_defaults_of_template_parameter(SymbolTable& st, Node& id, Scope* here) {
    if (id.children.size() != 2 || !id.children[0] || !id.children[1]
        || id.children[0]->kind != NodeKind::NameRef || !id.children[0]->is_dependent) return;
    LookupRequest req;
    req.path.push_back(id.children[0]->text);
    req.from_scope = here;
    req.kind = LookupKind::Ordinary;
    req.tu = id.tu_index;
    const LookupResult res = lookup(st, req);
    const Node* const p = res.is_ambiguous || res.candidates.size() != 1 ? nullptr : res.candidates.front()->ast_node.get();
    if (!p || p->kind != NodeKind::TemplateTemplateParam || p->children.empty() || !p->children[0]) return;
    auto& args = id.children[1]->children;
    const auto& params = p->children[0]->children;
    SubstitutionMap mapping;
    for (std::size_t i = 0; i < params.size(); ++i) {
        if (!params[i] || params[i]->is_pack) return;
        if (i >= args.size()) {
            const Node* const def = ast_helpers::template_param_default(*params[i]);
            if (!def) return;
            SubstitutionResult r = substitute(*def, mapping, st.target_info());
            if (!r.ok || !r.tree) return;
            args.push_back(std::move(r.tree));
        }
        if (!args[i] || args[i]->kind == NodeKind::PackExpansion) return;
        const std::string_view name = ast_helpers::template_param_name(*params[i]);
        if (!name.empty()) mapping[name] = args[i].get();
    }
}

// `S x; [&] { return sizeof(x); }` in a template: the closure is one class for
// all instances, where a name of the template means nothing. The operand names
// the local variable all the same, and not a global behind it; a type that
// depends on the instance stays unknown there. So does `k` in `B<k>` where it is
// one constant in all instances.
const Declaration* local_around_closure_in_template(SymbolTable& st, LookupRequest req, const Node& name) {
    req.lambda_template_stop = false;
    // Naming a constant captures nothing. The walk knows one by its type, which
    // `const auto k = 2;` does not have yet.
    const bool unevaluated = std::exchange(req.unevaluated_operand, true);
    const LookupResult res = lookup_visible_at(st, req, name.tu_order);
    if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
    const Declaration* d = res.candidates.front();
    if (d->kind != DeclKind::Variable || !d->owning_scope
        || (d->owning_scope->kind != ScopeKind::Block && d->owning_scope->kind != ScopeKind::Function)) return nullptr;
    if (!unevaluated && !d->is_constexpr && !d->is_static_local && !const_with_initializer(*d)) return nullptr;
    // A function that nothing calls is not lowered, nor is its static variable.
    if (d->is_static_local && !unevaluated) {
        const Node* init = d->ast_node && d->ast_node->children.size() > 2 ? d->ast_node->children[2].get() : nullptr;
        if (!init || !semantics::is_template_arg_literal(*init)) return nullptr;
    }
    return unevaluated || across_instances(st, *d, /*depth=*/1) == AcrossInstances::Same ? d : nullptr;
}

// `template <class T> int f() { auto l = []<class U>(U) requires same<T, int> { … }; … }`: in the closure of the
// template itself the `T` of the clause is a parameter without an argument, not a name that nothing declares.
bool parameter_around_closure_in_template(SymbolTable& st, LookupRequest req, const Node& name) {
    req.lambda_template_stop = false;
    const LookupResult res = lookup_visible_at(st, req, name.tu_order);
    return !res.candidates.empty() && std::all_of(res.candidates.begin(), res.candidates.end(), [](const Declaration* d) {
        return d->kind == DeclKind::TemplateParam && d->is_dependent; });
}

// `const int n = k * 2;` in a lambda, over a constant `k` around it: `n` is a constant too
// ([expr.const]), and its initializer reads `k` itself, as that of a `constexpr` variable
// does. The copy of `k` in the closure has no value that a fold could read.
void name_constants_in_initializer(SymbolTable& st, Node& var, const Scope* here) {
    if (!const_with_initializer(var)) return;
    const Node* const type = ast_helpers::peel_cv(
        peel_type_alias_chain(ast_helpers::peel_cv(var.children[0].get()), st, here, st.instance_registry()));
    if (!type || type->kind != NodeKind::BuiltinType) return;
    std::vector<std::pair<Node*, const Declaration*>> names;
    const std::function<bool(Node&)> reads_values = [&](Node& n) {
        if (n.kind == NodeKind::CallExpr || n.kind == NodeKind::LambdaExpr
            || (n.kind == NodeKind::UnaryOp && n.punct_id == PunctuatorId::Amp)) return false;
        if (n.kind == NodeKind::NameRef && n.resolved_decl)
            if (const Declaration* const k = constant_behind_capture(st, *n.resolved_decl, n.tu_order))
                names.emplace_back(&n, k);
        return std::all_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return !c || reads_values(*c); });
    };
    if (!reads_values(*var.children[2]) || names.empty()) return;
    for (auto& [name, k] : names) std::swap(name->resolved_decl, k);
    if (semantics::nttp_value(*var.children[2], st.target_info())) return;
    for (auto& [name, k] : names) std::swap(name->resolved_decl, k);
}

// `cls::name`, a path `cls` written out.
NodePtr member_of_class(NodePtr cls, const Node& name) {
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::QualifiedName;
    out->start_loc = name.start_loc;
    out->end_loc = name.end_loc;
    if (cls->kind == NodeKind::QualifiedName) {
        for (auto& c : cls->children) out->children.push_back(std::move(c));
    } else {
        out->children.push_back(std::move(cls));
    }
    out->children.push_back(deep_copy(name));
    return out;
}

// #3257 — the head of the path `qname`, resolved by now: `Al::s` whose `Al` is
// `TT<char>::Al` becomes one path, and `D::It` the `TT<char>::It` it names for
// `struct D : TT<char>`, a base that has no instance yet.
void name_through_uninstantiated_base(SymbolTable& st, Node& qname) {
    NodePtr& head = qname.children[0];
    NodePtr path;
    if (head->kind == NodeKind::QualifiedName) {
        path = std::move(head);
    } else {
        if (qname.children.size() < 2 || !qname.children[1]) return;
        const Node* next = qname.children[1].get();
        if (next->kind == NodeKind::TemplateId) next = next->children[0].get();
        const Node* instance = head->kind == NodeKind::TemplateId ? head.get() : nullptr;
        const Declaration* cls = (instance ? *instance->children[0] : *head).resolved_decl;
        if (next->kind != NodeKind::NameRef || !cls || cls->kind != DeclKind::Type
            || (cls->template_decl_node != nullptr) != (instance != nullptr)
            || !cls->introduced_scope
            || (instance && tree_has_dependent_name_ref(*instance))) return;
        Scope* body = cls->introduced_scope;
        if (scope_pred::is_template_params(body))
            body = scope_pred::class_body_of_template_params(body);
        if (!body || body->find_direct(next->text)) return;
        path = uninstantiated_base_with_type(st, cls, next->text, instance);
        if (!path) return;
        if (path->kind != NodeKind::QualifiedName) {
            head = std::move(path);
            return;
        }
    }
    qname.children.erase(qname.children.begin());
    qname.children.insert(qname.children.begin(),
                          std::make_move_iterator(path->children.begin()),
                          std::make_move_iterator(path->children.end()));
}

// `decltype(this)` is `cv C*`, `decltype(*this)` `cv C&` ([expr.prim.this]/2),
// written so while the member function around it is known: as a template
// argument both read alike in a const and a non-const one. Null for any other
// type.
NodePtr decltype_of_this(const Node& n, const Scope* scope) {
    if (n.kind != NodeKind::DecltypeExpr || n.children.size() != 1 || !n.children[0]) return nullptr;
    const auto peel = [](const Node* e) {
        while (e && e->kind == NodeKind::ParenExpr && e->children.size() == 1) e = e->children[0].get();
        return e;
    };
    const Node* e = peel(n.children[0].get());
    const bool object = e && e->kind == NodeKind::UnaryOp && e->punct_id == PunctuatorId::Star
        && e->children.size() == 1 && !e->resolved_decl;
    if (object) e = peel(e->children[0].get());
    if (!e || e->kind != NodeKind::ThisExpr || !e->children.empty()) return nullptr;
    NodePtr type = infer_this_type(*e, scope);
    if (!type || type->kind != NodeKind::PointerType || type->children.empty()) return type;
    // `[*this]`: the copy, a const object where the call operator is const. A
    // lambda is seen here as written or as its closure class.
    const Node* op = nullptr;
    bool copied = false;
    for (const Scope* s = scope; s && !copied;) {
        if (s->kind == ScopeKind::Class) {
            const auto* field = s->lambda_enclosing ? s->find_direct("__this") : nullptr;
            const Node* var = field && !field->empty() ? field->front()->ast_node.get() : nullptr;
            copied = var && var->children.size() > 1 && var->children[1]
                && var->children[1]->int_value == 1;
            if (!copied) op = nullptr;
            s = s->lambda_enclosing;
            continue;
        }
        if (s->kind == ScopeKind::Function && s->ast_node) {
            if (!op) op = s->ast_node;
            if (op->kind == NodeKind::LambdaExpr) {
                for (const auto& list : op->children) {
                    if (list && list->kind == NodeKind::CaptureList)
                        copied = std::any_of(list->children.begin(), list->children.end(), [](const NodePtr& c) {
                            return c && c->keyword_id == KeywordId::This && c->is_pack; });
                }
                if (!copied) op = nullptr;
            }
        }
        s = s->parent;
    }
    NodePtr& target = type->children[0];
    bool is_const = false;
    for (const Node* q = target.get(); q->kind == NodeKind::QualifiedType && !q->children.empty();
         q = q->children[0].get()) is_const = is_const || q->keyword_id == KeywordId::Const;
    if (copied && op && !is_const
        && (op->kind == NodeKind::LambdaExpr ? lambda_call_operator_is_const(*op)
                                             : op->keyword_id == KeywordId::Const)) {
        auto q = std::make_unique<Node>();
        q->kind = NodeKind::QualifiedType;
        q->keyword_id = KeywordId::Const;
        q->children.push_back(std::move(target));
        target = std::move(q);
    }
    if (!object) return type;
    type->kind = NodeKind::ReferenceType;
    type->punct_id = PunctuatorId::Amp;
    return type;
}

// `K<(decltype(v))1>`, `A<decltype(w){1} + 1>`: what computes the value of an argument reads the types of its casts as
// they are named, so a `decltype` that is an arithmetic or an enumeration type becomes that type.
void name_types_of_casts(Node* e, SymbolTable& st) {
    if (!e) return;
    const bool cast = (e->kind == NodeKind::CastExpr || e->kind == NodeKind::NamedCast || e->kind == NodeKind::CallExpr) && e->children.size() == 2;
    switch (e->kind) {
        case NodeKind::CastExpr: case NodeKind::NamedCast: case NodeKind::CallExpr: case NodeKind::ArgList: case NodeKind::InitList:
        case NodeKind::ParenExpr: case NodeKind::UnaryOp: case NodeKind::BinaryOp: case NodeKind::TernaryExpr: break;
        default: return;
    }
    for (std::size_t i = 0; i < e->children.size(); ++i) {
        if (!cast || i != 0 || !e->children[0] || e->children[0]->kind != NodeKind::DecltypeExpr) {
            name_types_of_casts(e->children[i].get(), st);
            continue;
        }
        NodePtr type = reduce_decltype_template_arg(*e->children[0], st);
        if (type && type->kind == NodeKind::QualifiedType && !type->children.empty()) type = std::move(type->children[0]);   // a value has no cv
        if (type && (type->kind == NodeKind::BuiltinType || semantics::enumeration_type_decl_named(*type))) e->children[0] = std::move(type);
    }
}

// The parameters of the requires-expressions around the node being walked,
// those already declared, and the parameter list of the innermost one. No
// scope holds them until the expression is evaluated, but they hide every
// outer declaration of the name ([basic.scope.param]/1).
struct RequiresParameters {
    std::vector<std::string_view> names;
    const Node* list = nullptr;
};
thread_local RequiresParameters g_requires_parameters;

// Where a name of two entities is reported, null but in the first walk over the program.
thread_local Diagnostics* g_ambiguous_names = nullptr;

// Do the declarations `a` and `b` of one name in two namespaces certainly declare two entities, and no overload?
bool are_two_entities(const Declaration& a, const Declaration& b, SymbolTable& st) {
    const auto of = [](const Declaration& d, NodeKind x, NodeKind y) { return d.ast_node && (d.ast_node->kind == x || d.ast_node->kind == y); };
    const auto is_class = [&](const Declaration& d) { return d.kind == DeclKind::Type && of(d, NodeKind::ClassDecl, NodeKind::EnumDecl); };
    const auto is_type = [](const Declaration& d) { return d.kind == DeclKind::Type || d.kind == DeclKind::TypeAlias; };
    if (a.kind == DeclKind::Function && b.kind == DeclKind::Function) return false;
    // (`lookup` prefers the name of the program.)
    if (is_of_std(a.owning_scope) != is_of_std(b.owning_scope)) return false;
    if (a.kind == DeclKind::Namespace && b.kind == DeclKind::Namespace)
        return a.introduced_scope && b.introduced_scope && a.introduced_scope != b.introduced_scope;
    if (is_type(a) != is_type(b)) return !is_type(a) && !a.has_c_language_linkage && !b.has_c_language_linkage;
    if (!is_type(a)) return !a.has_c_language_linkage && !b.has_c_language_linkage;
    if (is_class(a) && is_class(b)) return true;
    if (a.is_template || b.is_template) return a.is_template != b.is_template;
    const auto denoted = [&](const Declaration& d) {
        const Node* const target = d.ast_node ? ast_helpers::alias_target_of(*d.ast_node) : nullptr;
        if (target) return deep_copy(*target);
        NodePtr name = is_class(d) ? std::make_unique<Node>() : nullptr;
        if (name) {
            name->kind = NodeKind::NameRef;
            name->text = d.name;
            name->resolved_decl = &d;
        }
        return name;
    };
    const NodePtr x = denoted(a), y = denoted(b);
    return x && y && types_certainly_differ(*x, {a.ast_node, nullptr, a.owning_scope}, *y, {b.ast_node, nullptr, b.owning_scope}, st);
}

void report_ambiguous_name(const Node& name, std::string why) {
    DiagnosticLocation at;
    at.line = static_cast<std::uint32_t>(name.start_loc.line);
    at.column = static_cast<std::uint32_t>(name.start_loc.column);
    if (!g_ambiguous_names->has_error_at(at)) g_ambiguous_names->error(at, std::move(why));
}

// Is child `at` of `decl` a type and nothing else: `W` in `W w;`, `W f();`, `f(W w)` and `new W`?
bool names_type_of_a_declaration(const Node& decl, std::size_t at) {
    if (at != 0) return false;
    if (decl.kind == NodeKind::NewExpr) return !decl.is_pack;   // (a placement has its arguments in front)
    const bool of_name = decl.kind == NodeKind::VarDecl || decl.kind == NodeKind::ParamDecl || decl.kind == NodeKind::FuncDef
        || decl.kind == NodeKind::FuncDecl;
    return of_name && decl.children.size() > 1 && decl.children[1] && decl.children[1]->kind == NodeKind::NameRef;
}

// `int W = 2; W w;`: the variable hides the class `W` ([basic.scope.hiding]/2).
void report_object_as_a_type(const Node& name, const std::vector<const Declaration*>& found) {
    if (name.is_elaborated_type || name.keyword_id != KeywordId::Invalid || found.empty()) return;
    const auto is_object = [](const Declaration* d) {
        return d && (d->kind == DeclKind::Variable || d->kind == DeclKind::Enumerator) && !d->is_dependent && d->ast_node; };
    // (`W W;`. In `W W, other;` the type of `other` is a copy of the one in front of both: the line and the column tell,
    // which say nothing about two files, so the order counts first.)
    const auto is_later = [&](const Declaration* d) {
        const Node& own = d->ast_node->children.size() > 1 && d->ast_node->children[1] ? *d->ast_node->children[1] : *d->ast_node;
        return !own.tu_order || !name.tu_order || own.tu_order > name.tu_order || own.start_loc.line > name.start_loc.line
            || (own.start_loc.line == name.start_loc.line && own.start_loc.column >= name.start_loc.column);
    };
    if (std::any_of(found.begin(), found.end(), [&](const Declaration* d) { return is_object(d) && is_later(d); })) return;
    const auto is_type = [](const Declaration* d) { return d && d->kind == DeclKind::Type && !d->is_template; };
    if (std::none_of(found.begin(), found.end(), is_object)
        || !std::all_of(found.begin(), found.end(), [&](const Declaration* d) { return is_object(d) || is_type(d); })) return;
    report_ambiguous_name(name, "'" + std::string(name.text) + "' is no type here: a variable or an enumerator has that name");
}

// `D::f`, for that `req` finds more than one member: is it one of two bases of `D` ([class.member.lookup]/6)?
void report_member_of_two_bases(const Node& name, const LookupRequest& req, SymbolTable& st) {
    LookupRequest of = req;
    of.path.pop_back();
    if (name.kind != NodeKind::NameRef || of.path.empty()) return;
    const LookupResult named = lookup(st, of);
    const Declaration* const cls = named.candidates.size() == 1 ? named.candidates.front() : nullptr;
    if (!cls || cls->kind != DeclKind::Type || cls->is_template || cls->is_dependent || !cls->introduced_scope
        || scope_inside_template(cls->introduced_scope)) return;
    if (const auto* own = cls->introduced_scope->find_direct(name.text)) if (!own->empty()) return;
    std::vector<Declaration*> found;
    bool ambiguous = false, undecided = false;
    collect_class_base_members(cls, name.text, found, ambiguous, &undecided);
    if (ambiguous && !undecided && found.size() > 1)
        report_ambiguous_name(name, "member '" + std::string(name.text) + "' found in multiple base classes of different types");
}

// [namespace.udir]/6: `found` for the use `name` are declarations of two namespaces, and of two entities.
// Before `::` only namespaces and types are found ([basic.lookup.qual]/1).
void report_two_entities(const Node& name, const std::vector<const Declaration*>& found, bool before_scope_operator, SymbolTable& st) {
    if (found.size() < 2 || name.tu_order == 0) return;
    std::vector<const Declaration*> seen;
    for (const Declaration* d : found) {
        if (!d || !d->owning_scope || !d->ast_node || !scope_pred::is_namespace_like(d->owning_scope) || d->is_dependent
            || d->is_specialization || d->is_compiler_builtin) return;
        if (before_scope_operator && d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias && d->kind != DeclKind::Namespace)
            continue;
        if (d->ast_node->tu_order != 0 && d->ast_node->tu_order < name.tu_order) seen.push_back(d);
    }
    for (std::size_t i = 0; i < seen.size(); ++i)
        for (std::size_t k = 0; k < i; ++k) {
            if (seen[i]->owning_scope == seen[k]->owning_scope || !are_two_entities(*seen[i], *seen[k], st)) continue;
            report_ambiguous_name(name, "reference to '" + std::string(name.text) + "' is ambiguous: two namespaces declare it");
            return;
        }
}

// Does the alias template `name` of the class template `of`, `template <class U> using Q = B<U>;` in `B`, name `of` again?
bool is_alias_of_its_class(const Declaration& of, std::string_view name, int depth = 0) {
    const Scope* const body = scope_pred::class_body_of_template_params(of.introduced_scope);
    const auto* const found = body ? body->find_direct(name) : nullptr;
    const Declaration* const alias = found && !found->empty() && depth < 16 ? found->front() : nullptr;
    const Node* const target = alias && alias->template_decl_node && alias->ast_node ? ast_helpers::alias_target_of(*alias->ast_node) : nullptr;
    const std::function<bool(const Node&)> names_it = [&](const Node& n) {
        return (n.kind == NodeKind::NameRef && (n.text == of.name || (n.text != name && is_alias_of_its_class(of, n.text, depth + 1))))
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_it(*c); }); };
    return target && names_it(*target);
}

// The `get` of `o.get<int>()` and of `C::get<int>` while it is walked: a member of `o` or `C`, not of the class around it.
const Node* g_head_of_member_template = nullptr;

void mark_walk(SymbolTable& st, Node& node, Scope* current,
               NodeKind parent_kind, std::size_t index_in_parent,
               const Node* parent_node = nullptr,
               bool declaration_head = false) {
    const semantics::RequirementParameters requirement(node);
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;
    if (node.kind == NodeKind::DecltypeExpr)
        if (NodePtr type = decltype_of_this(node, here)) node = std::move(*type);
    // (An instance has a copy of what is written in the template: it is written in the instance.)
    if (node.kind == NodeKind::DecltypeExpr
        && (!node.decltype_definition_scope
            || scope_in_instance(node.decltype_definition_scope, here) != node.decltype_definition_scope))
        node.decltype_definition_scope = here;
    // #1660 — entering an enumerator-definition: its initialiser sees
    // only the enumerators before it (restored when this walk returns).
    const EnumeratorInProgress saved_enumerator = g_enumerator_in_progress;
    struct RestoreEnumerator {
        const EnumeratorInProgress& saved;
        ~RestoreEnumerator() { g_enumerator_in_progress = saved; }
    } restore_enumerator{saved_enumerator};
    if (node.kind == NodeKind::Enumerator && parent_node
        && parent_node->kind == NodeKind::EnumDecl) {
        g_enumerator_in_progress = {parent_node, index_in_parent};
    }

    struct RequiresParametersScope {
        const bool entered;
        const std::size_t size = g_requires_parameters.names.size();
        const Node* const list = g_requires_parameters.list;
        ~RequiresParametersScope() {
            if (!entered) return;
            g_requires_parameters.names.resize(size);
            g_requires_parameters.list = list;
        }
    } requires_scope{node.kind == NodeKind::RequiresExpr};
    if (requires_scope.entered && !node.children.empty() && node.children[0]
        && node.children[0]->kind == NodeKind::ParenGroup
        && !node.children[0]->children.empty()) {
        g_requires_parameters.list = node.children[0]->children[0].get();
    }

    bool defining = is_defining_name_slot(parent_kind, index_in_parent);
    // EnumDecl slot 0 is the NAME only when the enum is named: in
    // `enum : u64 {…}` it is the enum-base, a use (ast.h EnumDecl).
    if (defining && parent_kind == NodeKind::EnumDecl && parent_node) {
        defining = ast_helpers::enum_decl_parts(*parent_node).name == &node;
    }
    // Two of the slots `is_defining_name_slot` reports are not declaration
    // names at all: a QualifiedName's non-head component and a
    // MemberAccess's member name are USES, resolved against the scope the
    // chain (or the object) names. Ordinary lookup here runs in the WRONG
    // scope — which is precisely why the pin below is thrown away for
    // them — so its DEPENDENCE verdict has to be thrown away too.
    //
    // `reverse_iterator<Iter>` spells `using reference = typename
    // iterator_traits<Iter>::reference;`. The trailing `reference` is a
    // member of `iterator_traits<Iter>`, but ordinary lookup from
    // `reverse_iterator`'s own class scope finds `reverse_iterator`'s
    // `reference` alias — dependent since C-1a (#1067) — and stamped the
    // leaf. Deduction copies that type node into the deduced argument
    // (`move<iterator_traits<int*>::reference&>`), where nothing
    // re-resolves it, so `args_are_concrete` refused a CONCRETE key and
    // `std::move(*it)` on any reverse iterator stopped resolving —
    // 5 of the 9 concrete ladder sites of round 1, and a runtime trap.
    // Whether such a chain is dependent is decided by its HEAD, which
    // this same walk marks, and by the QN-level walk that pins the leaf
    // once the chain is concrete.
    const bool wrong_scope_for_this_name =
        (parent_kind == NodeKind::QualifiedName && index_in_parent > 0)
        || (parent_kind == NodeKind::MemberAccess && index_in_parent == 1);
    // Type-shape parents — when this NameRef sits in a type position
    // we prefer Type Decls over Function/Variable candidates of the
    // same name. Used to disambiguate the injected-class-name from
    // its own ctor inside the class body (CB-58 follow-on): the
    // ctor registers under the class's name in `by_name`, and
    // walk_chain now also surfaces the class Decl via the
    // injected-class-name rule. ParamDecl is intentionally NOT in
    // this list — the param's TYPE NameRef has parent = type-wrapper
    // (QualifiedType / NameRef-as-type), not ParamDecl itself; and
    // the ParamDecl's NAME slot (idx 1) is a defining position.
    auto is_type_context = [](NodeKind k, std::size_t idx) {
        switch (k) {
            case NodeKind::ArrayType:
                return idx == 0;   // the other one is the bound, a value
            case NodeKind::QualifiedType:
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
            case NodeKind::FunctionType:
            case NodeKind::MemberPointerType:
            case NodeKind::BaseSpec:
                return true;
            default:
                return false;
        }
    };
    // The type slot of a declarator is frequently BARE — no
    // QualifiedType / PointerType wrapper is synthesised for a plain
    // `S s;` / `S make();` / `void f(S s)`, so the type NameRef's
    // parent is the declaration node itself and `is_type_context`
    // above never sees it. Slot 0 of these four is a type position
    // by construction (slot 1 is the declared name, already handled
    // by `is_defining_name_slot`). Without this, a class that
    // declares ANY constructor leaves every bare `S` type slot in
    // its own body unpinned — the ctor Function candidate and the
    // injected-class-name Type candidate tie — and a namespaced
    // `N::S::make()` deduced through `auto` then lowers to `?`
    // because the copied return-type NameRef has to be re-looked-up
    // unqualified at the use site, where `S` is not visible (#457).
    auto is_bare_type_slot = [](NodeKind k, std::size_t idx) {
        if (idx != 0) return false;
        switch (k) {
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
            case NodeKind::VarDecl:
            case NodeKind::ParamDecl:
                return true;
            default:
                return false;
        }
    };
    const bool names_requires_parameter = !wrong_scope_for_this_name
        && parent_kind != NodeKind::QualifiedName && node.kind == NodeKind::NameRef && !is_global_qualified_name(node)
        && std::find(g_requires_parameters.names.begin(), g_requires_parameters.names.end(),
                     node.text) != g_requires_parameters.names.end();
    if (node.kind == NodeKind::NameRef && !node.resolved_decl && !names_requires_parameter) {
        LookupRequest req;
        req.path = {node.text};
        req.from_scope = node.ordinary_lookup_scope
            ? const_cast<Scope*>(node.ordinary_lookup_scope) : here;
        req.kind = LookupKind::Ordinary;
        req.definition_context = !wrong_scope_for_this_name;
        // #3073 — an enclosing local named only in an unevaluated
        // operand needs no capture (lookup.h).
        req.unevaluated_operand = g_unevaluated_operand_depth > 0;
        // #798: this NameRef's own TU is the asking TU — more precise
        // than the starting scope, which is 0 (shared) whenever the
        // name is spelled directly at namespace scope.
        req.tu = node.tu_index;
        // #1242 — a leading `::` sends this name to the global
        // namespace and nowhere else, so the enclosing class / block
        // never gets a say.
        // The first name of `::Shape::f` is one of the file too, though a template
        // parameter or a class around it be called `Shape`: the path has the mark.
        const bool heads_a_global_path = index_in_parent == 0 && parent_node
            && parent_node->kind == NodeKind::QualifiedName && parent_node->is_global_qualified;
        apply_global_qualifier(st, heads_a_global_path ? *parent_node : node, req);
        // #2638 / #2612 — what is declared only AFTER this name (a
        // using-declaration / using-directive, a block-scope variable)
        // is not visible to it: the phase-1 pin must not bind it (a
        // block's `using a::f;` after `f(x)` used to pin `a::f`, and the
        // picker's #1601 pin rescue then trusted it; `int r = x; long
        // x;` pinned the later `long x`). Nor is a namespace member
        // declared after it ([basic.scope.pdecl]/1): `using str = R;
        // namespace N { str v; using str = P; }` pinned `v`'s `str` to
        // the later `N::str` — `lookup_visible_at` climbs past it.
        LookupResult res = lookup_before_enumerator(
            st, req, lookup_visible_at(st, req, node.tu_order));
        // A requires-clause is no complete-class context ([class.mem.general]/7): a member
        // declared behind it does not hide a name from outside of the class.
        if (g_in_requires_clause && !defining && !node.ordinary_lookup_scope && node.tu_order != 0
            && !res.candidates.empty() && !res.is_ambiguous) {
            const Scope* const cls = res.candidates.front()->owning_scope;
            if (scope_pred::is_class(cls) && cls->parent
                && std::all_of(res.candidates.begin(), res.candidates.end(), [&](const Declaration* d) {
                       return d->owning_scope == cls && d->ast_node && d->ast_node->tu_order > node.tu_order; })) {
                LookupRequest outside = req;
                outside.from_scope = cls->parent;
                LookupResult found = lookup_visible_at(st, outside, node.tu_order);
                if (found.found_any() && !found.is_ambiguous) {
                    res = std::move(found);
                    node.ordinary_lookup_scope = cls->parent;
                }
            }
        }
        if ((req.unevaluated_operand || g_constant_expression_depth > 0) && !defining
            && !is_global_qualified_name(node)
            && (res.candidates.empty() || (res.candidates.front()->owning_scope
                                           && scope_pred::is_namespace_like(res.candidates.front()->owning_scope))))
            if (const Declaration* local = local_around_closure_in_template(st, req, node)) {
                res = LookupResult{};
                res.candidates.push_back(local);
            }
        if (g_in_requires_clause && !defining && !is_global_qualified_name(node)
            && (res.candidates.empty() || (res.candidates.front()->owning_scope
                                           && scope_pred::is_namespace_like(res.candidates.front()->owning_scope)))
            && parameter_around_closure_in_template(st, req, node)) {
            node.is_dependent = true;
            return;
        }
        // `[=] { return B<k>(); }` over `constexpr int k`: `k` is the variable,
        // not the closure's copy of it.
        if (g_constant_expression_depth > 0 && !defining && !res.is_ambiguous
            && res.candidates.size() == 1 && res.candidates.front())
            if (const Declaration* constant =
                    constant_behind_capture(st, *res.candidates.front(), node.tu_order))
                res.candidates.front() = const_cast<Declaration*>(constant);
        // #3071 / #3072 — an elaborated-type-specifier's name ignores
        // every non-type name ([basic.lookup.elab]/1): `int W = 1;
        // struct W* p = &gw;` names the class `W`, not the local
        // variable that hides it from a plain `W`. Non-types beside a
        // type are dropped; a scope whose only `W` is a non-type is
        // stepped over, the walk going on from its parent.
        if (node.is_elaborated_type && !defining
            && !wrong_scope_for_this_name) {
            const Scope* walk_from = req.from_scope;
            for (int hop = 0; hop < 64 && res.found_any()
                              && !res.is_ambiguous; ++hop) {
                auto is_type = [](const Declaration* d) {
                    return d && d->kind == DeclKind::Type;
                };
                if (std::any_of(res.candidates.begin(), res.candidates.end(),
                                is_type)) {
                    res.candidates.erase(
                        std::remove_if(res.candidates.begin(),
                                       res.candidates.end(),
                                       [&](const Declaration* d) {
                                           return !is_type(d);
                                       }),
                        res.candidates.end());
                    break;
                }
                // Resume after the scope the walk FOUND the name in —
                // a using-declaration's, not the declaration's own
                // (`namespace D { using A::W; struct W* gp; }` must still
                // reach `C::W` past `D`).
                const Declaration* hit = res.candidates.front();
                const Scope* where = scope_where_found(
                    walk_from, node.text,
                    hit && hit->owning_scope
                        && hit->owning_scope->kind == ScopeKind::Class);
                const Scope* next = !where ? nullptr
                    : where->lambda_enclosing ? where->lambda_enclosing
                                              : where->parent;
                if (!next) break;
                LookupRequest outer = req;
                outer.from_scope = const_cast<Scope*>(next);
                walk_from = next;
                res = lookup_visible_at(st, outer, node.tu_order);
            }
        }
        if (g_ambiguous_names && !defining && !wrong_scope_for_this_name && !res.is_ambiguous && parent_node
            && names_type_of_a_declaration(*parent_node, index_in_parent)) report_object_as_a_type(node, res.candidates);
        if (g_ambiguous_names && !defining && !wrong_scope_for_this_name && !res.is_ambiguous)
            report_two_entities(node, res.candidates, parent_kind == NodeKind::QualifiedName, st);
        // `two<char>` with the class template `two` of the base `base<int>`, which has no instance yet: it is named by its
        // class now, or `decltype(x)::type` with `two<char> x;` would be asked for a class that nobody knows.
        if (!res.found_any() && !res.is_ambiguous && !defining && !wrong_scope_for_this_name && !node.is_dependent
            && !node.is_global_qualified && &node != g_head_of_member_template)
            if (NodePtr base = uninstantiated_base_hiding(st, here, nullptr, node.text)) {
                node = std::move(*member_of_class(std::move(base), node));
                return;
            }
        if (res.found_any() && !res.is_ambiguous) {
            if (!defining && !wrong_scope_for_this_name)
                node.unqualified_lookup_bound_at_definition = true;
            if (!defining && !wrong_scope_for_this_name
                && !node.ordinary_lookup_scope && res.candidates.size() > 1) {
                bool namespace_functions = true;
                for (const Declaration* d : res.candidates) {
                    if (!d || d->kind != DeclKind::Function || !d->owning_scope
                        || (d->owning_scope->kind != ScopeKind::Namespace
                            && d->owning_scope->kind != ScopeKind::Global)) {
                        namespace_functions = false;
                        break;
                    }
                }
                if (namespace_functions) node.ordinary_lookup_scope = here;
            }
            // Dependent flag: every candidate must be dependent for
            // the NameRef to be classified dependent. A mixed set
            // means the call site picks via other context and the
            // dependent half doesn't dictate. We set this even for
            // declaration-name positions (e.g. the `T` in
            // `template<typename T>`) — `T` IS dependent there.
            bool all_dep = true;
            for (const Declaration* d : res.candidates) {
                if (!d->is_dependent) { all_dep = false; break; }
            }
            // …and NOT dependent any more. Cleared BEFORE the chain
            // below so the chain's shape (and every branch it picks)
            // is byte-for-byte what it was.
            if (!all_dep) {
                // This walk re-fires on a
                // substituted instance tree (instantiate_materialize.cpp,
                // `mark_dependent_names(st, *inst->tree)`), where the
                // same name now finds the instance's OWN grafted
                // declaration — concrete, with a substituted target.
                // `substitute` copies `Node::is_dependent` verbatim
                // (#472 site 2), so without clearing it here the leaf
                // stays flagged for the rest of the pipeline and every
                // consumer that reads the flag answers "dependent"
                // inside a fully concrete instance: the intrinsic fold
                // bails (`contains_dependent`, intrinsics.cpp), the
                // alias peel refuses (canonical_name.cpp), the
                // materialisation gate refuses. Harmless before C-1a
                // because the only dependent leaves were template-
                // parameter names, which `substitute` REPLACES; it
                // matters now that a class-scope alias can be
                // dependent in the primary and concrete in the
                // instance (#1067).
                node.is_dependent = false;
            }
            if (all_dep) {
                // A wrong-scope slot takes NO verdict from this lookup:
                // not the flag, and (as before) not a pin.
                if (!wrong_scope_for_this_name) {
                    node.is_dependent = true;
                    if (res.candidates.size() == 1 && !defining) {
                        const Node* declaration = res.candidates[0]->ast_node;
                        node.is_parameter_pack_ref = declaration && declaration->is_pack;
                    }
                }
            } else if (res.candidates.size() == 1 && !defining) {
                // Phase-1 binding: a single, non-dependent candidate
                // is stable — record it. Overload sets are left
                // unbound so the picker can narrow at the call site
                // (and ADL can extend the candidate list with
                // argument-dependent finds). Defining-name positions
                // (FuncDef's name slot etc.) are skipped — they
                // introduce the Declaration rather than refer to it.
                const Declaration* d = res.candidates.front();
                // `::It` is no member of a class ([basic.lookup.qual]).
                const bool of_namespace = d->owning_scope && !node.is_global_qualified
                    && (d->owning_scope->kind == ScopeKind::Namespace
                        || d->owning_scope->kind == ScopeKind::Global);
                // A member of a class around the one with the base is hidden as well.
                bool of_outer_class = false;
                if (d->owning_scope && d->owning_scope->kind == ScopeKind::Class)
                    for (const Scope* s = here; s && !of_outer_class; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent)
                        of_outer_class = s == d->owning_scope;
                if ((of_namespace || of_outer_class) && !d->is_dependent
                    && !wrong_scope_for_this_name && !node.is_elaborated_type && &node != g_head_of_member_template) {
                    // #3257 — a type of a base that has no instance yet.
                    if (NodePtr base = uninstantiated_base_hiding(st, here, d, node.text)) {
                        node = std::move(*member_of_class(std::move(base), node));
                        return;
                    }
                    // (`B::B<long>` and `using B::B;` name the template and the constructors; `B<int>::Q<long>` with an alias `Q`
                    // of `B<U>` has no type where `B` has a constructor.)
                    const Node* next = parent_kind == NodeKind::QualifiedName && index_in_parent == 0 && parent_node
                            && parent_node->children.size() > 1 ? parent_node->children[1].get() : nullptr;
                    if (next && next->kind == NodeKind::TemplateId && !next->children.empty()) next = next->children[0].get();
                    if (next && !(next->kind == NodeKind::NameRef && next->text == node.text)
                        && d->kind == DeclKind::Type && d->template_decl_node && !is_alias_of_its_class(*d, next->text))
                        if (NodePtr base = base_of_template(st, here, *d)) {
                            node = std::move(*base);
                            return;
                        }
                }
                // `using Base<T>::n;` shows the `n` of the template here, and that of a
                // specialization in the instance.
                const bool of_used_template = (d->kind == DeclKind::Variable || d->kind == DeclKind::Enumerator)
                    && !of_outer_class && scope_pred::is_class(d->owning_scope)
                    && scope_pred::is_template_params(d->owning_scope->parent) && scope_inside_template(here);
                if (of_used_template && !wrong_scope_for_this_name) {
                    node.is_dependent = true;
                } else if (of_namespace && !d->is_dependent && !wrong_scope_for_this_name
                    && (using_declaration_hides(here, *d, node.text)
                        || (!node.is_global_qualified && member_of_instance_may_hide(here, d)))) {
                    // A member of the dependent scope the declaration names, or one that the
                    // instance `C<int>` of `template <> int C<int>::f() {...}` may have.
                    node.is_dependent = true;
                } else if (!d->is_dependent
                    && !(!node.is_global_qualified
                         && (d->kind == DeclKind::Variable || d->kind == DeclKind::Enumerator
                          || (of_namespace && !wrong_scope_for_this_name))
                         && uninstantiated_base_may_hide(st, here, *d, node.text))) {
                    node.resolved_decl = d;
                }
            } else if (!defining
                       && (res.is_type_only()
                           || is_type_context(parent_kind, index_in_parent)
                           || is_bare_type_slot(parent_kind,
                                                index_in_parent)
                           // A QualifiedName's head component (the only
                           // one that reaches ordinary resolution — see
                           // is_defining_name_slot) is a nested-name-
                           // specifier, a type-only position per
                           // [basic.lookup.qual]/1. Without the
                           // preference, a class with any ctor leaves
                           // `W` in `W::at` unpinned (ctor Function vs
                           // injected-class-name Type), and the out-of-
                           // line body never binds (#561).
                           || parent_kind == NodeKind::QualifiedName
                           // #1192 — a TemplateId's HEAD (slot 0) names
                           // a TEMPLATE, so it is a type-only position
                           // by construction ([temp.names]/1); the
                           // argument list that follows lives in slot 1
                           // and is unaffected. Without it a class
                           // template that declares ANY constructor
                           // leaves every `A<…>` head unpinned — the
                           // ctors register under the class's own name
                           // and tie with the injected-class-name, so
                           // the single-candidate rule above never
                           // fires — and a NESTED template argument
                           // (`A<A<int>>`, mem_init_template_base)
                           // carries that unpinned head straight into
                           // the instance KEY, where it reads as an
                           // unresolved name.
                           || (parent_kind == NodeKind::TemplateId
                               && index_in_parent == 0))) {
                // Type-position NameRef with multiple candidates —
                // prefer the unique non-dependent, non-specialization
                // Type Decl, ignoring Function / Variable candidates
                // (the ctor that shares the class's name, or a same-
                // named static-data member). Lets `X` resolve to the
                // injected class type inside X's body even when the
                // class scope's by_name also carries `X(...)` ctor
                // entries. Specialization Decls are skipped — the
                // primary template's Decl is the canonical type entry
                // and the existing instantiator routes specialization
                // dispatch through the primary's specialization list.
                const Declaration* type_pick = nullptr;
                bool multiple_types = false;
                for (const Declaration* d : res.candidates) {
                    if (!d || d->is_dependent) continue;
                    if (d->kind != DeclKind::Type) continue;
                    if (d->is_specialization) continue;
                    if (type_pick && type_pick != d) {
                        // #2301: a using-directive can find another alias
                        // of this same type. Compare denoted types with
                        // the shared identity reader, not alias names.
                        const Node* a = type_pick->ast_node
                            ? ast_helpers::alias_target_of(*type_pick->ast_node) : nullptr;
                        const Node* b = d->ast_node
                            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
                        if (!a || !b
                            || !same_canonical_type(*a, *b, st.target_info())) {
                            multiple_types = true;
                            break;
                        }
                        continue;
                    }
                    type_pick = d;
                }
                if (type_pick && !multiple_types) {
                    node.resolved_decl = type_pick;
                }
                // #1496 r2 — a RE-OPENED namespace. scope_builder files
                // one Declaration per `namespace std {` block, all
                // sharing ONE body scope, so the single-candidate rule
                // above pinned a namespace opened once (`a` in `a::
                // string::value_type`) and left every re-opened one
                // (`std`) unpinned — and a consumer that re-derives the
                // rest of the path from the FIRST component's pin
                // (instantiate_members.cpp `try_reduce_qname_member`) had no
                // scope to start from. Every candidate naming the SAME
                // namespace is one entity, so the pin is stable.
                if (!type_pick && parent_kind == NodeKind::QualifiedName
                    && index_in_parent == 0) {
                    const Declaration* ns_pick = nullptr;
                    bool one_ns = true;
                    for (const Declaration* d : res.candidates) {
                        if (!d || d->is_dependent
                            || d->kind != DeclKind::Namespace
                            || !d->introduced_scope
                            || (ns_pick && ns_pick->introduced_scope
                                               != d->introduced_scope)) {
                            one_ns = false;
                            break;
                        }
                        if (!ns_pick) ns_pick = d;
                    }
                    if (one_ns && ns_pick) node.resolved_decl = ns_pick;
                }
            } else if (!defining && !wrong_scope_for_this_name) {
                // #3112 — a class or enumeration and a variable (or
                // enumerator) of the same name in one scope: the
                // non-type name hides the type ([basic.scope.hiding]/2).
                // An elaborated-type-specifier (`struct P` — the class-key
                // #1825 leaves in `keyword_id`) finds the type alone
                // ([basic.lookup.elab]/1); any other name discards the
                // class and enumeration declarations once another is
                // found ([basic.lookup.general]/4), so `P[1]` after
                // `struct P {…}; int P[3];` names the array.
                const bool elaborated = node.is_elaborated_type
                    || node.keyword_id == KeywordId::Struct
                    || node.keyword_id == KeywordId::Class
                    || node.keyword_id == KeywordId::Union;
                auto is_tag = [](const Declaration* d) {
                    return d && d->kind == DeclKind::Type && d->ast_node
                        && (d->ast_node->kind == NodeKind::ClassDecl
                            || d->ast_node->kind == NodeKind::EnumDecl);
                };
                const Declaration* tag = nullptr;
                const Declaration* other = nullptr;
                bool unique = true;
                for (const Declaration* d : res.candidates) {
                    if (!d || d->is_dependent || d->is_specialization) {
                        unique = false;
                        break;
                    }
                    const Declaration*& slot = is_tag(d) ? tag : other;
                    if (slot && slot != d) { unique = false; break; }
                    slot = d;
                }
                if (unique && tag && other
                    && (other->kind == DeclKind::Variable
                        || other->kind == DeclKind::Enumerator)) {
                    node.resolved_decl = elaborated ? tag : other;
                }
            }
        }
    } else if (node.kind == NodeKind::QualifiedName && node.children.size() >= 2
               && (!node.resolved_decl || waits_for_instance(*node.resolved_decl, here))) {
        // Multi-component lookup for `A::B::…` when the leading
        // component is concrete. Post-substitute this also handles
        // `T::value_type` after the template-param T was replaced by
        // a concrete class — the alias / member resolves to a stable
        // Declaration that lower_type / the picker can consume.
        // Skip when any component is dependent (the whole name is
        // dependent and only phase-2 / instance-time substitution
        // can pin it down) or non-NameRef-shaped (template-id
        // components live under a richer rule and the multi-step
        // walk_chain doesn't model them — except the leading-
        // TemplateId variant handled below).
        LookupRequest req;
        req.path.reserve(node.children.size());
        bool ok = true;
        bool any_template_id = false;
        const Node* first = &node;   // whose `::` it starts with
        // `flag<true>::value` with `template <bool B> using flag = constant<bool, B>;`.
        NodePtr named;
        const Node* front = node.children[0].get();
        if (front && front->kind == NodeKind::TemplateId && !front->is_dependent)
            if (const Node* cls = written_class(*front, named); cls && cls->kind == NodeKind::TemplateId)
                front = cls;
        for (std::size_t k = 0; k < node.children.size(); ++k) {
            const Node* const c = k == 0 ? front : node.children[k].get();
            if (!c) { ok = false; break; }
            if (c->kind == NodeKind::NameRef) {
                if (c->is_dependent) { ok = false; break; }
                req.path.push_back(c->text);
            } else if (c->kind == NodeKind::QualifiedName && k == 0
                       && std::all_of(c->children.begin(), c->children.end(), [](const NodePtr& part) {
                              return part && part->kind == NodeKind::NameRef && !part->is_dependent;
                          })) {
                // `T::f` where `T` is `ns::C`.
                for (const NodePtr& part : c->children) req.path.push_back(part->text);
                first = c;
            } else if (c->kind == NodeKind::TemplateId
                       && k + 1 < node.children.size()) {
                // `…::Tmpl<args>::member` form (allowed at any
                // non-leaf position). The instantiator registers
                // each concrete instance under its canonical
                // spelling (e.g. `allocator_traits<allocator
                // <int>>`) **in the namespace where the primary
                // lives** — `std::` for `allocator_traits`. So
                // when the TemplateId's head is itself a
                // QualifiedName (`std::allocator_traits<…>`), the
                // namespace prefix has to become *separate* path
                // components so `walk_chain` first descends into
                // `std` and only then looks up the bare
                // `allocator_traits<…>` registered there. Without
                // the split the lookup would search for a literal
                // `"std::allocator_traits<allocator<int>>"`
                // identifier (which doesn't exist — the symbol
                // is filed as `"allocator_traits<allocator<int>>"`
                // inside the std namespace scope).
                if (c->is_dependent) { ok = false; break; }
                if (c->children.empty()) { ok = false; break; }
                const Node& head = *c->children[0];
                std::string leaf_spell;
                if (head.kind == NodeKind::NameRef) {
                    // Unqualified TemplateId head — spell the whole
                    // node as one path entry.
                    if (!spell_canonical(*c, leaf_spell, st.target_info())) {
                        ok = false; break;
                    }
                    req.path.push_back(st.intern(leaf_spell));
                } else if (head.kind == NodeKind::QualifiedName) {
                    // Qualified head — push each prefix NameRef as
                    // its own path entry, then spell the leaf
                    // template-id (`Name<args>`) without the
                    // namespace qualifier and push that as the
                    // final TID path entry.
                    if (head.children.empty()) { ok = false; break; }
                    for (std::size_t hi = 0; hi + 1 < head.children.size(); ++hi) {
                        const auto& hc = head.children[hi];
                        if (!hc || hc->kind != NodeKind::NameRef
                            || hc->is_dependent) { ok = false; break; }
                        req.path.push_back(hc->text);
                    }
                    if (!ok) break;
                    // The namespace path selects the owning scope;
                    // the entry within it still has the full canonical
                    // instance name. Use the same TemplateId spelling
                    // as the unqualified-head leg, including std and
                    // placeholder NTTP type identity.
                    if (!spell_canonical(*c, leaf_spell, st.target_info())) {
                        ok = false; break;
                    }
                    req.path.push_back(st.intern(leaf_spell));
                } else {
                    ok = false; break;
                }
                any_template_id = true;
            } else {
                ok = false; break;
            }
        }
        if (ok) {
            req.from_scope = here;
            req.kind = LookupKind::Ordinary;
            req.tu = node.tu_index;   // #798, as above
            apply_global_qualifier(st, *first, req);   // #1242
            // A template argument was written, or deduced, elsewhere: its
            // name means the class it is pinned to, which `here` need not
            // see.
            const Declaration* cls = node.children[0]->resolved_decl;
            if (cls && cls->kind == DeclKind::Type && !cls->template_decl_node && cls->owning_scope
                && (node.children[0]->kind == NodeKind::QualifiedName || node.children[0]->kind == NodeKind::NameRef)
                && cls->name == (first == &node ? *first->children[0] : *first->children.back()).text) {
                if (first != &node)
                    req.path.erase(req.path.begin(), req.path.begin() + static_cast<std::ptrdiff_t>(first->children.size() - 1));
                req.from_scope = cls->owning_scope;
                req.global_qualified = false;
                if (cls->tu_local_index) req.tu = cls->tu_local_index;   // the unit that wrote it, not the template
            }
            // So with the head of a template-id: `X_t<int>` inlined to
            // `X<int>::type` names the `X` the alias's own namespace
            // declares, and the instance is filed beside that template.
            if (const Node* tid = front; tid->kind == NodeKind::TemplateId
                && tid->children[0]->kind == NodeKind::NameRef) {
                const Declaration* tmpl = tid->children[0]->resolved_decl;
                if (tmpl && tmpl->kind == DeclKind::Type && tmpl->is_template
                    && tmpl->name == tid->children[0]->text && tmpl->owning_scope
                    && tmpl->owning_scope->kind == ScopeKind::Namespace) {
                    req.from_scope = tmpl->owning_scope;
                    req.global_qualified = false;
                }
            }
            LookupResult res = lookup(st, req);
            if (g_ambiguous_names && node.kind == NodeKind::QualifiedName && node.children.back()) {
                if (res.is_ambiguous) report_member_of_two_bases(*node.children.back(), req, st);
                else report_two_entities(*node.children.back(), res.candidates, false, st);
            }
            const Declaration* picked = nullptr;
            if (!node.children.back()->is_elaborated_type && !node.is_elaborated_type
                && !is_type_context(parent_kind, index_in_parent) && !is_bare_type_slot(parent_kind, index_in_parent)) discard_hidden_tags(res);
            if (res.found_any() && !res.is_ambiguous) {
                if (res.candidates.size() == 1) {
                    picked = res.candidates.front();
                } else if (any_template_id
                           && parent_kind == NodeKind::CallExpr
                           && index_in_parent == 0
                           && parent_node) {
                    // Multi-candidate QN+TID callee — disambiguate
                    // by the parent CallExpr's arg count. Each
                    // overload's `ast_node` is a FuncDef with a
                    // ParamList at children[2]; count its
                    // ParamDecls and match against the call's
                    // ArgList. Only used as a tiebreak (not full
                    // overload ranking) — sufficient for the
                    // `allocator_traits::allocate(a, n)` vs
                    // `allocate(a, n, hint)` pair, which the
                    // standard distinguishes purely by arity.
                    // The richer ranking lives in
                    // `resolve_overloads`; this is the QN+TID
                    // shortcut so a call-site whose target
                    // wasn't pinned earlier still resolves
                    // before lower runs.
                    std::size_t call_arg_count = 0;
                    if (parent_node->children.size() >= 2
                        && parent_node->children[1]
                        && parent_node->children[1]->kind
                                == NodeKind::ArgList) {
                        for (const auto& a :
                                parent_node->children[1]->children) {
                            if (a) ++call_arg_count;
                        }
                    }
                    for (const Declaration* c : res.candidates) {
                        if (!c || !c->ast_node) continue;
                        const Node& a = *c->ast_node;
                        if (a.kind != NodeKind::FuncDef
                            && a.kind != NodeKind::FuncDecl) continue;
                        if (a.children.size() < 3
                            || !a.children[2]
                            || a.children[2]->kind != NodeKind::ParamList) continue;
                        std::size_t pc = 0;
                        for (const auto& pd : a.children[2]->children) {
                            if (pd && pd->kind == NodeKind::ParamDecl) ++pc;
                        }
                        if (pc == call_arg_count) {
                            picked = c;
                            break;
                        }
                    }
                }
            }
            // Of the template still: as it was.
            if (picked && node.resolved_decl && scope_inside_template(picked->owning_scope)) picked = nullptr;
            // `using A = Str<char>;` then `A::iterator`: the alias in the template, `T*`, is
            // not the type.
            if (picked && !any_template_id && picked->ast_node && !picked->is_template
                && ast_helpers::alias_target_of(*picked->ast_node) && in_another_template(*picked, here))
                picked = nullptr;
            // `using Two::e;` with `struct Two : A<5> {}`: the enumerator of `A<5>`, when that is made.
            if (picked && !any_template_id && picked->kind == DeclKind::Enumerator && in_another_template(*picked, here))
                picked = nullptr;
            // `A::k` in `struct D : A<int*>`: the constant of the base, no class yet, and not that of the template `A`.
            if (picked && picked->kind == DeclKind::Variable && in_another_template(*picked, here)) {
                LookupRequest of = req;
                of.kind = LookupKind::TypeOnly;
                for (of.path.pop_back(); picked && !of.path.empty(); of.path.pop_back()) {
                    const LookupResult named = lookup(st, of);
                    if (named.candidates.size() == 1 && named.candidates.front()->is_template
                        && named.candidates.front()->kind == DeclKind::Type) picked = nullptr;
                }
            }
            // The type of `&S::size` names the class, `unsigned long (Str<char>::*)() const`.
            if (picked && picked->kind == DeclKind::Function && !picked->is_static_member
                && parent_kind == NodeKind::UnaryOp && parent_node && parent_node->punct_id == PunctuatorId::Amp
                && node.children.back()->kind == NodeKind::NameRef && in_another_template(*picked, here)) {
                LookupRequest of = req;
                of.path.pop_back();
                of.kind = LookupKind::TypeOnly;
                const LookupResult found = lookup(st, of);
                NodePtr keep;
                const Node* const named = found.candidates.size() == 1
                    ? instance_that_declares(*found.candidates.front(), *picked, keep) : nullptr;
                if (named) {
                    NodePtr owner = deep_copy(*named);
                    owner->start_loc = node.children[0]->start_loc;
                    owner->end_loc = node.children[node.children.size() - 2]->end_loc;
                    NodePtr leaf = std::move(node.children.back());
                    leaf->resolved_decl = nullptr;
                    node.children.clear();
                    node.children.push_back(std::move(owner));
                    node.children.push_back(std::move(leaf));
                }
                picked = nullptr;
            }
            if (picked) {
                node.resolved_decl = picked;
                // Pin the leaf-NameRef as well when the head is a
                // TemplateId: the IR's call-expr lowering reads
                // `resolved_decl` off the QN-leaf to pick the
                // target Function, and the walker below won't
                // recurse a NameRef leaf carrying no `is_dependent`
                // hint into the same lookup path.
                if (any_template_id
                    && !node.children.empty()
                    && node.children.back()
                    && node.children.back()->kind == NodeKind::NameRef
                    && (!node.children.back()->resolved_decl
                        || waits_for_instance(*node.children.back()->resolved_decl, here))) {
                    node.children.back()->resolved_decl = picked;
                }
            }
        }
    }

    struct UnevaluatedDepth {
        int saved = g_unevaluated_operand_depth;
        int saved_template_argument = g_template_argument_depth;
        int saved_constant = g_constant_expression_depth;
        const bool saved_requires_clause = g_in_requires_clause;
        explicit UnevaluatedDepth(NodeKind k) {
            if (k == NodeKind::TemplateArgList) ++g_template_argument_depth;
            else if (k == NodeKind::LambdaExpr) g_template_argument_depth = 0;
            if (k == NodeKind::LambdaExpr) g_constant_expression_depth = 0;
            if (k == NodeKind::RequiresClause) g_in_requires_clause = true;
            else if (k == NodeKind::LambdaExpr || k == NodeKind::Block) g_in_requires_clause = false;
            if (k == NodeKind::SizeofExpr || k == NodeKind::DecltypeExpr
                || k == NodeKind::NoexceptExpr) {
                ++g_unevaluated_operand_depth;
            } else if (k == NodeKind::LambdaExpr) {
                g_unevaluated_operand_depth = 0;
            }
        }
        ~UnevaluatedDepth() {
            g_unevaluated_operand_depth = saved;
            g_template_argument_depth = saved_template_argument;
            g_constant_expression_depth = saved_constant;
            g_in_requires_clause = saved_requires_clause;
        }
    } unevaluated_depth{node.kind};
    // The class of a lambda stands before the class or the function that the lambda is in: its names are bound after the
    // names it sees there.
    std::vector<std::size_t> order;
    if (node.kind == NodeKind::Root || node.kind == NodeKind::NamespaceDecl) {
        const auto is_closure = [&](const NodePtr& c) {
            const Scope* const members = c && c->kind == NodeKind::ClassDecl ? st.scope_for(c.get()) : nullptr;
            return members && members->lambda_enclosing;
        };
        for (const bool closures : {false, true})
            for (std::size_t i = 0; i < node.children.size(); ++i)
                if (is_closure(node.children[i]) == closures) order.push_back(i);
    }
    for (std::size_t at = 0; at < node.children.size(); ++at) {
        const std::size_t i = order.empty() ? at : order[at];
        if (node.children[i]) {
            const bool child_declaration_head = node.kind == NodeKind::ExprStmt
                || (declaration_head && i == 0
                    && ((node.kind == NodeKind::BinaryOp
                         && node.punct_id == PunctuatorId::Assign)
                        || node.kind == NodeKind::CommaExpr));
            // A name in a base-clause, or in the arguments of the
            // specialization (`struct S<A*> : H`), is looked up from the scope that
            // ENCLOSES the class: the class's own scope is its member-
            // specification ([basic.scope.class]/1), and the members of
            // its bases are not known before the clause is read. From the
            // class scope the lookup asked the class for its bases, whose
            // keys ask what the names in the clause denote — for a
            // `decltype` argument, that same lookup again, without end.
            Scope* child_scope = here;
            const NodeKind ck = node.children[i]->kind;
            if (node.kind == NodeKind::ClassDecl && here && here->parent
                && here->kind == ScopeKind::Class
                && (ck == NodeKind::BaseSpec || ck == NodeKind::BaseSpecList
                    || (ck == NodeKind::TemplateId && i == 0)))
                child_scope = here->parent;
            const bool constant = ast_helpers::requires_constant(node, i);
            g_constant_expression_depth += constant;
            if (node.kind == NodeKind::TemplateId && i == 0)
                g_head_of_member_template = wrong_scope_for_this_name ? node.children[0].get() : nullptr;
            mark_walk(st, *node.children[i], child_scope, node.kind, i, &node,
                      child_declaration_head);
            g_head_of_member_template = nullptr;
            g_constant_expression_depth -= constant;
            if (node.kind == NodeKind::TemplateArgList || (node.kind == NodeKind::ArrayType && i == 1))
                mark_variables_of_dependent_type(*node.children[i]);
            if (&node == g_requires_parameters.list && node.children[i]->kind == NodeKind::ParamDecl
                && node.children[i]->children.size() > 1 && node.children[i]->children[1]) {
                g_requires_parameters.names.push_back(node.children[i]->children[1]->text);
            }
            if (node.kind == NodeKind::QualifiedName && i == 0
                && (ck == NodeKind::NameRef || ck == NodeKind::TemplateId)) {
                if (node.children[0]->kind != ck) node.resolved_decl = nullptr;   // `C::n` is `Base<long>::C::n` now
                name_through_uninstantiated_base(st, node);
            }
        }
    }
    if (node.kind == NodeKind::VarDecl) name_constants_in_initializer(st, node, here);
    if (node.kind == NodeKind::CallExpr) pin_overload_in_template_argument(st, node, here);
    if (node.kind == NodeKind::TemplateId) {
        pin_function_of_parameter_type(st, node, here);
        add_defaults_of_template_parameter(st, node, here);
    }
    // #2729 — [temp.dep.type]/10: `decltype(e)` with a type-dependent
    // `e` is a dependent type. No NameRef under it carries the flag
    // when `e` names a VARIABLE of dependent type (`decltype(u)` for
    // `U u`, `decltype(x)` for `auto x = u;`), so without a stamp on
    // the DecltypeExpr itself a template-id over it (`Id<decltype(u)>
    // ::type`, `std::decay_t<decltype(u)>`) read as concrete, and the
    // trait over it was folded against the primary in the pattern.
    // Decided after the operand's names are pinned, and re-decided
    // (both ways) when this walk re-fires on a substituted instance,
    // whose copy carries the pattern's flag (#472).
    if (node.kind == NodeKind::DecltypeExpr) {
        node.is_dependent = decltype_is_type_dependent(node, &st);
    }
    // `R(name) = init;` at the head of a statement is a declaration,
    // not a reference cast assignment. Do not make the parser's still
    // unresolved declarator shape executable as a cast. An extra outer
    // paren or parenthesized callee makes the expression reading explicit.
    bool parenthesized_declarator = false;
    if (declaration_head && node.kind == NodeKind::CallExpr
        && node.children.size() == 2 && node.children[0]
        && node.children[0]->kind != NodeKind::ParenExpr
        && node.children[1] && node.children[1]->kind == NodeKind::ArgList
        && node.children[1]->children.size() == 1) {
        const Node* arg = node.children[1]->children[0].get();
        parenthesized_declarator = arg
            && parenthesized_declarator_shape(*arg, here, st);
    }
    // #2442 — [expr.prim.paren]/1: a parenthesised expression designates
    // what the expression inside does, so a call through a parenthesised
    // FUNCTION designator is the call of that function, never an
    // indirect call:
    //  - `(f)(args)`, `(ns::f)(args)`, `(f<T>)(args)` is `f(args)` —
    //    implicit `this` for a member, virtual dispatch, default
    //    arguments — with ONE difference: the postfix-expression is no
    //    unqualified-id, so the call has no ADL half
    //    ([basic.lookup.argdep]/1). The unwrapped callee carries that as
    //    `is_adl_suppressed`, which `collect_call_candidates` reads.
    //  - `(&f)(args)`: [over.match.call.general]/1 — overload resolution
    //    on the set whose address is taken, again without ADL; only for
    //    functions a pointer to function can designate (a non-static
    //    member's `&B::f` is a pointer to member, which is not callable).
    // (`(a.f)(args)` is the same question about a MEMBER, which needs
    // the object's class: overload.cpp's walk asks it.)
    // A parenthesised VARIABLE (a function pointer or reference, a
    // callable object), a template parameter or a type is left alone:
    // that is an indirect call, an object call or the `(T)(expr)` cast
    // below. Exposing the name lets the one named-call path rank, pin,
    // type and lower it; the parenthesised shape lowered as an indirect
    // call, which knows none of the three.
    if (node.kind == NodeKind::CallExpr && node.children.size() == 2
        && node.children[0] && node.children[1]
        && node.children[0]->kind == NodeKind::ParenExpr
        && node.children[1]->kind == NodeKind::ArgList) {
        NodePtr* slot = &node.children[0];
        while ((*slot)->kind == NodeKind::ParenExpr
               && (*slot)->children.size() == 1 && (*slot)->children[0]) {
            slot = &(*slot)->children[0];
        }
        bool address_taken = false;
        if ((*slot)->kind == NodeKind::UnaryOp
            && (*slot)->punct_id == PunctuatorId::Amp
            && (*slot)->children.size() == 1 && (*slot)->children[0]) {
            slot = &(*slot)->children[0];
            address_taken = true;
        }
        if (names_functions_only(**slot, here, st, address_taken)) {
            NodePtr name = std::move(*slot);
            name->is_adl_suppressed = true;
            node.children[0] = std::move(name);
        }
    }
    // `(T)(expr)` shares the parser's parenthesised-callee shape with
    // `(callable)(args)`. Once lookup proves T is a type, expose it to
    // the ordinary construction path before deduction and overloads,
    // including class-template ids whose declaration is on the head.
    if (node.kind == NodeKind::CallExpr && node.children.size() == 2
        && node.children[0] && node.children[1]
        && node.children[1]->kind == NodeKind::ArgList
        && !node.children[1]->children.empty()) {
        Node* callee = node.children[0].get();
        if (callee->kind == NodeKind::ParenExpr
            && callee->children.size() == 1 && callee->children[0]) {
            callee = callee->children[0].get();
        }
        if (callee != node.children[0].get()
            && names_type_only(*callee, here, st)) {
            NodePtr type = deep_copy(*callee);
            node.children[0] = std::move(type);
            node.resolved_decl = nullptr;
            // These parentheses enclose ONE cast operand. Commas are
            // operators, not constructor-argument separators.
            Node& args = *node.children[1];
            if (args.children.size() > 1) {
                auto comma = std::make_unique<Node>();
                copy_node_payload(*comma, args);
                comma->kind = NodeKind::CommaExpr;
                comma->children = std::move(args.children);
                auto paren = std::make_unique<Node>();
                copy_node_payload(*paren, args);
                paren->kind = NodeKind::ParenExpr;
                paren->children.push_back(std::move(comma));
                args.children.push_back(std::move(paren));
            }
        }
    }
    // A one-expression functional cast to a reference alias is the same
    // cast as `(R)expr` ([expr.type.conv]); it does not construct a class
    // prvalue. Normalize before inference/category analysis and lowering,
    // also after substitution has exposed a ReferenceType callee (#2199).
    // Empty/multiple operands and braced initialization keep their own rules.
    if (!parenthesized_declarator && node.kind == NodeKind::CallExpr
        && node.children.size() == 2
        && node.children[0] && node.children[1]
        && node.children[1]->kind == NodeKind::ArgList
        && node.children[1]->children.size() == 1
        && node.children[1]->children[0]) {
        const Node* target = node.children[0].get();
        if (const Node* alias = canonical::peel_alias_target(*target)) target = alias;
        NodePtr denoted;
        if (target->kind == NodeKind::DecltypeExpr) {
            denoted = reduce_decltype_template_arg(*target, st);
            if (denoted) target = denoted.get();
        }
        const auto category = value_category::return_type_category(target);
        if (category == value_category::OpCallCategory::LValue
            || category == value_category::OpCallCategory::XValue) {
            NodePtr operand = std::move(node.children[1]->children[0]);
            node.kind = NodeKind::CastExpr;
            node.resolved_decl = nullptr;
            node.children[1] = std::move(operand);
        }
    }
    // Explicit conversion calls keep an OperatorName under the member
    // NameRef so substituting `s.operator T()` cannot freeze a primary
    // template's spelling. Use the declaration speller on every walk.
    if (node.kind == NodeKind::NameRef && node.children.size() == 1
        && node.children[0]) {
        if (const Node* target = conv_target_of_operator_name(*node.children[0])) {
            std::string name = "operator ";
            if (spell_conversion_target(*target, name)) node.text = st.intern(name);
        }
    }
    // `M::step(4)`, `M::step<int>(4)` with `using M = decltype(e);`: a member template is found in the class only.
    if (node.kind == NodeKind::QualifiedName && node.children.size() > 1 && index_in_parent == 0
        && (parent_kind == NodeKind::CallExpr || parent_kind == NodeKind::TemplateId)
        && node.children[0] && node.children[0]->kind == NodeKind::NameRef && !node.children[0]->is_dependent) {
        const Scope* at = nullptr;
        const Node* named = node.children[0].get();
        for (int hop = 0; hop < 16; ++hop) {
            const Node* const next = value_category::alias_hop_through_pin(named);
            if (!next) break;
            at = named->resolved_decl->owning_scope;
            named = next;
        }
        NodePtr type = named->kind == NodeKind::DecltypeExpr && named != node.children[0].get()
            ? reduce_decltype_template_arg(*named, st, at) : nullptr;
        if (type && (type->kind == NodeKind::NameRef || type->kind == NodeKind::TemplateId
                     || type->kind == NodeKind::QualifiedName) && !tree_has_dependent_name_ref(*type)) {
            node.children[0] = std::move(type);
            mark_walk(st, node, here, parent_kind, index_in_parent, parent_node);
        }
    }
    if (node.kind == NodeKind::TemplateArgList)
        for (NodePtr& argument : node.children) name_types_of_casts(argument.get(), st);
    if (node.kind == NodeKind::TemplateNonTypeParam && node.children.size() > 2) name_types_of_casts(node.children[2].get(), st);
    // A decltype nested-name-specifier denotes a class, just like a
    // written class name. Reduce only after its operand's names are
    // pinned, using the same concrete-type contract as template args.
    // This also exposes member template names to the ordinary scanner.
    if (node.kind == NodeKind::QualifiedName && !node.children.empty()
        && node.children[0] && node.children[0]->kind == NodeKind::DecltypeExpr) {
        if (NodePtr type = reduce_decltype_template_arg(*node.children[0], st)) {
            if (type->kind == NodeKind::NameRef || type->kind == NodeKind::TemplateId
                || type->kind == NodeKind::QualifiedName) {
                node.children[0] = std::move(type);
                mark_walk(st, node, here, parent_kind, index_in_parent, parent_node);
            }
        }
    }
}

}  // namespace

void resolve_ambiguous(SymbolTable& st, Node& root) {
    walk(st, root, &st.root());
}

void mark_dependent_names(SymbolTable& st, Node& root, Diagnostics* ambiguous_names) {
    g_ambiguous_names = ambiguous_names;
    mark_walk(st, root, &st.root(), NodeKind::Root, 0);
    g_ambiguous_names = nullptr;
    // Instantiation/alias expansion can supply the evidence missing in
    // PRE. Resolve through the same chain reassociation walk (#2402).
    const NamesBound bound;
    walk(st, root, &st.root());
}

void mark_dependent_names_with_instances(SymbolTable& st, Node& root,
                                          InstanceRegistry& registry) {
    mark_walk(st, root, &st.root(), NodeKind::Root, 0);
    // Instantiation/alias expansion can supply the evidence missing in
    // PRE. Resolve through the same chain reassociation walk (#2402).
    const NamesBound bound;
    const std::size_t reads = st.member_variable_template_reads;
    walk(st, root, &st.root());
    if (st.member_variable_template_reads != reads)   // #3128
        semantics::fold_variable_templates_in(root, {&root}, &st);
    mark_dependent_names_in_registry_tail(st, registry, 0);
}

bool names_member_variable_template(const Node& n, const SymbolTable& st) {
    if (n.kind == NodeKind::TemplateId && !n.children.empty() && n.children[0]
        && n.children[0]->kind == NodeKind::QualifiedName && !n.children[0]->children.empty()) {
        const Node* leaf = n.children[0]->children.back().get();
        if (leaf && leaf->kind == NodeKind::NameRef
            && st.member_variable_template_names.count(leaf->text)) return true;
    }
    for (const auto& c : n.children) {
        if (c && names_member_variable_template(*c, st)) return true;
    }
    return false;
}

void mark_dependent_names_in_registry_tail(SymbolTable& st,
                                           InstanceRegistry& registry,
                                           std::size_t from) {
    // This writes into the bodies of instances only: the declarations of the program are the same from the first
    // to the last. Each alias or specialization that a name goes through asked for a fresh collection of them.
    const semantics::FoldMapWindow fold_maps(st, "mark_dependent_names_in_registry_tail");
    // Iterate by index rather than range-for so we still cover any
    // instance entries appended during the walk (none today, but
    // future passes that lazily materialise from the resolver
    // shouldn't silently lose coverage). Snapshot the size up front
    // — a walk that triggers new instantiation can extend the
    // registry, and we want those new bodies covered on this same
    // pass.
    for (std::size_t i = from; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        // For a function-template instance whose decl was registered
        // inside a class scope (member-template-of-class-template
        // instance), start the walk at that class scope so unqualified
        // field references (`first_`) in the substituted body re-resolve
        // to the class instance's field rather than failing through
        // root scope. Without this, member templates of class templates
        // lose their class context for field lookup once substitute
        // drops the primary's Variable pins per CB-75. CB-135 follow-on.
        Scope* start = &st.root();
        if (inst->decl && inst->decl->owning_scope
            && inst->decl->owning_scope->kind == ScopeKind::Class) {
            start = inst->decl->owning_scope;
        }
        mark_walk(st, *inst->tree, start, NodeKind::Root, 0);
        const NamesBound bound;
        const std::size_t reads = st.member_variable_template_reads;
        walk(st, *inst->tree, start);
        if (registry.root_ast()
            && (st.member_variable_template_reads != reads
                || (!st.member_variable_template_names.empty()
                    && names_member_variable_template(*inst->tree, st)))) {
            semantics::fold_variable_templates_in(*inst->tree, {registry.root_ast()}, &st);
        }
    }
}
