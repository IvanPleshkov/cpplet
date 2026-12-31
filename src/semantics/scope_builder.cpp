#include "semantics/scope_builder.h"

#include "semantics/abbreviated_templates.h"

#include "parser/ast.h"
#include "parser/rule_helpers.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/builtin_kinds.h"
#include "semantics/deduce.h"
#include "semantics/constraint.h"
#include "semantics/default_args.h"
#include "semantics/desugar_tuple_like_bindings.h"
#include "semantics/canonical_name.h"
#include "semantics/fold_constants.h"
#include "semantics/lower_lambdas.h"
#include "semantics/lookup.h"
#include "semantics/merge_out_of_line_template_members.h"
#include "semantics/overload.h"
#include "semantics/resolve_auto.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"
#include "semantics/value_category.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <iostream>
#include <unordered_map>
#include <unordered_set>

namespace {

thread_local bool g_c_language_linkage = false;
thread_local bool g_internal_linkage = false;


// For an OperatorName node, map (punct_id, keyword_id) to a stable
// string view living in static storage. Used so operator-named
// declarations (`Vec operator+(...)`) get registered in the symbol
// table under a consistent key that callsite resolution can look up.
std::string_view operator_name_text(const Node& n, SymbolTable& st) {
    // #2300 T7d-2b review r1 B2 — the array forms are distinct
    // functions ([new.delete.array]); `lower_collect` spells the IR
    // handle `operator new[]` / `operator delete[]`, and so does the
    // symbol key, or `::operator new(n)` would see `operator new[]` as an
    // equally good candidate.
    if (n.keyword_id == KeywordId::New)
        return n.punct_id == PunctuatorId::LeftBracket ? "operator new[]" : "operator new";
    if (n.keyword_id == KeywordId::Delete)
        return n.punct_id == PunctuatorId::LeftBracket ? "operator delete[]"
                                                       : "operator delete";
    if (n.keyword_id == KeywordId::CoAwait) return "operator co_await";  // #775
    // #814 — cv-qualified conversion target (`operator const char*`).
    // The parser carries the whole target type as the OperatorName's
    // one child; spell it through the SHARED speller so this key and
    // `lower_collect`'s IR handle cannot drift. Keeping `const` in the
    // key is also what stops it colliding with a sibling `operator
    // char*` — a class may legitimately declare both.
    if (const Node* cv = conv_target_of_operator_name(n)) {
        std::string name = "operator ";
        if (!spell_conversion_target(*cv, name)) return {};
        return st.intern(name);
    }
    // #1223 r2 — the flat conversion encoding (`keyword_id` +
    // `type_modifiers` for `operator unsigned long`, `text` for
    // `operator MyClass`) is gone: the operator-name rule rides EVERY
    // conversion target as the child above, and this function used to
    // keep a hand-rolled twin of `spell_conversion_target` for the flat
    // form (lower_collect kept a second one, which dropped the
    // modifiers). A flat conversion OperatorName reaching here is an
    // internal-invariant break — some producer re-grew the old
    // encoding — and is loud rather than silently spelled a third way.
    if (n.punct_id == PunctuatorId::Invalid && n.ud_suffix.empty()
        && (n.keyword_id != KeywordId::Invalid || !n.text.empty())) {
        std::cerr << "cpplet: internal error: flat conversion-function "
                     "name encoding at "
                  << n.start_loc.line << ':' << n.start_loc.column
                  << " (#1223: the target must ride as the OperatorName's "
                     "child)\n";
        std::abort();
    }
    // User-defined literal operator (`operator""_kg`): ud_suffix is
    // the marker set by the parser rule.
    if (!n.ud_suffix.empty() && n.punct_id == PunctuatorId::Invalid) {
        std::string name = "operator\"\"";
        name.append(n.ud_suffix.data(), n.ud_suffix.size());
        return st.intern(name);
    }
    return simple_operator_name_text(n);
}

}  // namespace

// #2133 — the static-storage spelling of a plain operator-function
// name (`operator+=`, `operator[]`, `operator new`): the part of
// `operator_name_text` that needs no string pool. Empty for a
// conversion function or a literal operator, whose spellings are
// composite, and for any other shape.
std::string_view simple_operator_name_text(const Node& n) {
    if (n.kind != NodeKind::OperatorName) return {};
    // #2300 T7d-2b review r1 B2 — the array forms are distinct
    // functions ([new.delete.array]); `lower_collect` spells the IR
    // handle `operator new[]` / `operator delete[]`, and so does the
    // symbol key, or `::operator new(n)` would see `operator new[]` as an
    // equally good candidate.
    if (n.keyword_id == KeywordId::New)
        return n.punct_id == PunctuatorId::LeftBracket ? "operator new[]" : "operator new";
    if (n.keyword_id == KeywordId::Delete)
        return n.punct_id == PunctuatorId::LeftBracket ? "operator delete[]"
                                                       : "operator delete";
    if (n.keyword_id == KeywordId::CoAwait) return "operator co_await";  // #775
    if (conv_target_of_operator_name(n) || !n.ud_suffix.empty()) return {};
    switch (n.punct_id) {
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
        case PunctuatorId::LeftParen:      return "operator()";
        case PunctuatorId::LeftBracket:    return "operator[]";
        default:                           return {};
    }
}

namespace {

// Pull a NameRef-shaped name out of a declaration's name slot. Returns
// an empty string_view if the shape isn't what we expect — caller
// skips. Composite OperatorName names (`operator unsigned int`,
// `operator MyClass`, `operator""_kg`) intern into `st`'s string pool.
std::string_view name_of(const Node& n, SymbolTable& st) {
    if (n.kind == NodeKind::NameRef) return n.text;
    if (n.kind == NodeKind::OperatorName) return operator_name_text(n, st);
    return {};
}

void visit(SymbolTable& st, const Node& node, Scope* current);

// #1825 — [dcl.type.elab]/2 + [basic.scope.pdecl]/7: an elaborated-
// type-specifier `struct W` in the decl-specifier-seq or the parameter-
// declaration-clause of a namespace-scope declaration that names no
// visible TYPE declares `W` as a class in that namespace. The parser's
// elaborated-type-spec rule folds `struct W` to a NameRef carrying the
// class-key in `keyword_id` (the one marker); here, before the
// declaration is visited, each such name that ordinary lookup finds no
// type for gets a synthesized forward declaration `struct W;` INSERTED
// into the namespace's children right before the declaration — the
// shape `struct W; int get(W* w);` has, so a later `struct W { … };` in
// this or another TU merges with it exactly as with a written forward
// declaration, and the Lowerer's collect_classes sees the class.
// Function bodies, class bodies and initialisers are NOT walked: an
// elaborated specifier there declares into the block / is out of this
// step's scope.
void collect_elaborated_names(const Node& n, std::vector<const Node*>& out) {
    switch (n.kind) {
        case NodeKind::Block:
        case NodeKind::ClassBody:
        case NodeKind::LambdaExpr:
        case NodeKind::InitList:
        case NodeKind::TemplateParamList:
            return;
        case NodeKind::NameRef:
            if (n.keyword_id == KeywordId::Struct
                || n.keyword_id == KeywordId::Class
                || n.keyword_id == KeywordId::Union) {
                out.push_back(&n);
            }
            return;
        default:
            break;
    }
    for (const auto& c : n.children) {
        if (c) collect_elaborated_names(*c, out);
    }
}

// The member-declaration arm of `declare_elaborated_classes`: the
// elaborated names of `cls`'s member declarations (not their bodies,
// not friends), recursing into nested classes, minus every type name
// the class subtree declares itself. Empty for a class with a base.
void collect_type_names_declared(const Node& n,
                                 std::vector<std::string_view>& out) {
    switch (n.kind) {
        case NodeKind::Block:
        case NodeKind::LambdaExpr:
            return;
        case NodeKind::ClassDecl:
        case NodeKind::EnumDecl:
            if (!n.children.empty() && n.children[0]
                && n.children[0]->kind == NodeKind::NameRef) {
                out.push_back(n.children[0]->text);
            }
            break;
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl:
            if (const Node* nm = ast_helpers::alias_name_of(n)) {
                if (nm->kind == NodeKind::NameRef) out.push_back(nm->text);
            }
            break;
        default:
            break;
    }
    for (const auto& c : n.children) {
        if (c) collect_type_names_declared(*c, out);
    }
}

void collect_member_elaborated_names(const Node& cls,
                                     std::vector<const Node*>& out) {
    const Node* body = nullptr;
    for (const auto& c : cls.children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec
            || c->kind == NodeKind::BaseSpecList) return;
        if (c->kind == NodeKind::ClassBody) body = c.get();
    }
    if (!body) return;
    std::vector<const Node*> found;
    for (const auto& m : body->children) {
        const Node* inner = m.get();
        bool is_friend = false;
        while (inner) {
            if (inner->kind == NodeKind::DeclModifierList) {
                for (const auto& k : inner->children) {
                    if (k && k->kind == NodeKind::TokenKw
                        && k->keyword_id == KeywordId::Friend) {
                        is_friend = true;
                    }
                }
                inner = inner->children.empty()
                          ? nullptr : inner->children.back().get();
                continue;
            }
            if (inner->kind == NodeKind::TemplateDecl) {
                inner = template_wrapped_decl(*inner);
                continue;
            }
            break;
        }
        if (!inner || is_friend) continue;
        switch (inner->kind) {
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
            case NodeKind::CtorDef:
            case NodeKind::CtorDecl:
                for (const auto& c : inner->children) {
                    if (c && c->kind != NodeKind::Block
                        && c->kind != NodeKind::MemInitList) {
                        collect_elaborated_names(*c, found);
                    }
                }
                break;
            case NodeKind::VarDecl:
            case NodeKind::TypedefDecl:
            case NodeKind::UsingAliasDecl:
                if (!inner->children.empty() && inner->children[0]) {
                    collect_elaborated_names(*inner->children[0], found);
                }
                break;
            case NodeKind::ClassDecl:
                collect_member_elaborated_names(*inner, found);
                break;
            default:
                break;
        }
    }
    if (found.empty()) return;
    std::vector<std::string_view> own;
    collect_type_names_declared(*body, own);
    for (const Node* f : found) {
        if (std::find(own.begin(), own.end(), f->text) == own.end()) {
            out.push_back(f);
        }
    }
}

// #1825 round 2 — [class.mem]/7: a member-function body (and a lambda
// or local class in it) defined inside its class is a COMPLETE-CLASS
// context, so `struct W` there names a member class `W` declared LATER
// in the class — one this source-order scope build has not registered
// yet, so `lookup` alone cannot see it. True when some enclosing CLASS
// scope of `s` may declare a type `name`: its whole body (later members
// included, read from the AST) declares one, or it has a base (`W` may
// be an inherited member type, possibly of a dependent base), or its
// AST is not a shape this walk can read. Then no block-scope class is
// synthesized — the elaborated specifier NAMES that class, it does not
// declare one ([dcl.type.elab]/2 declares only when lookup finds none).
bool enclosing_class_may_declare_type(const Scope* s, std::string_view name) {
    for (; s; s = s->parent) {
        if (s->kind != ScopeKind::Class) continue;
        const Node* cls = s->ast_node;
        if (!cls) return true;
        const Node* body = nullptr;
        for (const auto& c : cls->children) {
            if (!c) continue;
            if (c->kind == NodeKind::BaseSpec
                || c->kind == NodeKind::BaseSpecList) return true;
            if (c->kind == NodeKind::ClassBody) body = c.get();
        }
        if (!body) return true;
        std::vector<std::string_view> own;
        collect_type_names_declared(*body, own);
        if (std::find(own.begin(), own.end(), name) != own.end()) return true;
    }
    return false;
}

// #1825 round 2 — BLOCK-scope synthesis is DEFERRED to the end of
// `build_scopes`, where every lookup it needs is complete: an inline
// member-function body is a complete-class context ([class.mem]/7), so
// `struct W` there must see a member class `W` declared LATER in the
// class, and a hoisted lambda body (lower_lambdas parks the closure at
// namespace scope before this walk) reaches its enclosing block and
// class only through the `lambda_enclosing` edge, which is set at the
// end of the walk. A source-order decision made mid-walk synthesized a
// block-local `struct W;` shadowing S::W. Namespace-scope synthesis
// stays in source order: there, lookup at the point of the declaration
// is exactly what [dcl.type.elab]/2 asks. Outside `build_scopes` (a
// late `register_declaration`) the pointer is null and the decision is
// immediate — every class is complete by then.
struct PendingBlockElaborated {
    const Node* block;
    const Node* decl;
    std::vector<const Node*> names;
    Scope* current;
};
std::vector<PendingBlockElaborated>* g_pending_block_elaborated = nullptr;

void synthesize_elaborated_classes(SymbolTable& st, const Node& parent,
                                   std::size_t idx, const Node* decl,
                                   const std::vector<const Node*>& names,
                                   Scope* current);

void declare_elaborated_classes(SymbolTable& st, const Node& parent,
                                std::size_t idx, Scope* current) {
    const Node* decl = parent.children[idx].get();
    if (!decl) return;
    const Node* inner = decl;
    while (inner) {
        if (inner->kind == NodeKind::DeclModifierList) {
            inner = inner->children.empty()
                      ? nullptr : inner->children.back().get();
            continue;
        }
        if (inner->kind == NodeKind::TemplateDecl) {
            inner = template_wrapped_decl(*inner);
            continue;
        }
        break;
    }
    if (!inner) return;
    std::vector<const Node*> names;
    switch (inner->kind) {
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            for (const auto& c : inner->children) {
                if (c && c->kind != NodeKind::Block) {
                    collect_elaborated_names(*c, names);
                }
            }
            break;
        case NodeKind::VarDecl:
        case NodeKind::TypedefDecl:
            if (!inner->children.empty() && inner->children[0]) {
                collect_elaborated_names(*inner->children[0], names);
            }
            break;
        case NodeKind::UsingAliasDecl:   // the name is the first child, the type follows
            for (const auto& c : inner->children) {
                if (c) collect_elaborated_names(*c, names);
            }
            break;
        case NodeKind::ClassDecl:
            // `struct Id : Strong<int, struct IdTag> {}`
            for (const auto& c : inner->children) {
                if (c && (c->kind == NodeKind::BaseSpec || c->kind == NodeKind::BaseSpecList))
                    collect_elaborated_names(*c, names);
            }
            // A MEMBER declaration's `struct W` declares `W` in the
            // nearest enclosing namespace (or block) too — the scope
            // this class definition sits in — unless the class itself
            // declares a type `W` (`struct A { struct T {}; void
            // f(class T*); }` names A::T). A class with a base is left
            // alone: `W` may be an inherited member type.
            if (parent.kind == NodeKind::Block) return;
            collect_member_elaborated_names(*inner, names);
            break;
        default:
            return;
    }
    if (names.empty()) return;
    if (parent.kind == NodeKind::Block && g_pending_block_elaborated) {
        g_pending_block_elaborated->push_back(
            {&parent, decl, std::move(names), current});
        return;
    }
    synthesize_elaborated_classes(st, parent, idx, decl, names, current);
}

void synthesize_elaborated_classes(SymbolTable& st, const Node& parent,
                                   std::size_t idx, const Node* decl,
                                   const std::vector<const Node*>& names,
                                   Scope* current) {
    std::size_t at = idx;
    for (const Node* nm : names) {
        // The decision is made ONCE, here, at the first scope build and
        // in the specifier's SOURCE context: the marker is consumed
        // whatever the outcome. A later rebuild sees the tree in a
        // context that is no longer the source one — lower_lambdas
        // hoists a closure body out of its member function to a
        // namespace-scope `__lambda_N`, where the enclosing class's `W`
        // is out of reach — and must not decide again (a synthesized
        // declaration, when there is one, is already in the tree).
        const KeywordId class_key = nm->keyword_id;
        const_cast<Node*>(nm)->keyword_id = KeywordId::Invalid;
        LookupRequest req;
        req.path = {nm->text};
        req.from_scope = current;
        req.kind = LookupKind::Ordinary;
        req.tu = decl->tu_index;
        // #3072 — the specifier's lookup ignores NON-type names
        // ([basic.lookup.elab]/1): a scope whose only `W` is a variable
        // (`int W = 1; struct W* p;`) is stepped over and the walk goes
        // on outward, so an outer class `W` is found (and nothing is
        // declared) while, with none, the class IS declared — the
        // variable then hides it from a plain `W` ([basic.scope.hiding]
        // /2), which the resolver applies to a class + variable pair in
        // one scope since #3112 ([basic.lookup.general]/4).
        // The walk resumes after the scope that FOUND the name — a
        // using-declaration's, not the named declaration's own
        // (`scope_where_found`); a hit no scope on the walk holds (a
        // using-directive's nominee) stops it, declaring nothing.
        LookupResult res = lookup(st, req);
        bool has_type = false;
        bool stuck = false;
        for (int hop = 0; hop < 64 && res.found_any() && !res.is_ambiguous;
             ++hop) {
            for (const Declaration* d : res.candidates) {
                if (d && d->kind == DeclKind::Type) { has_type = true; break; }
            }
            if (has_type) break;
            const Declaration* hit = res.candidates.front();
            const Scope* where = scope_where_found(
                req.from_scope, nm->text,
                hit && hit->owning_scope
                    && hit->owning_scope->kind == ScopeKind::Class);
            if (!where) { stuck = true; break; }
            const Scope* next = where->lambda_enclosing
                ? where->lambda_enclosing : where->parent;
            if (!next) break;   // only non-types, up to the global scope
            req.from_scope = const_cast<Scope*>(next);
            res = lookup(st, req);
        }
        if (has_type || res.is_ambiguous || stuck) continue;
        // A block inside an inline member function: the enclosing
        // classes' LATER members are visible here too (see above).
        if (parent.kind == NodeKind::Block
            && enclosing_class_may_declare_type(current, nm->text)) {
            continue;
        }
        auto fwd = std::make_unique<Node>();
        fwd->kind = NodeKind::ClassDecl;
        fwd->keyword_id = class_key;
        fwd->start_loc = nm->start_loc;
        fwd->end_loc = nm->end_loc;
        fwd->tu_index = decl->tu_index;
        fwd->tu_order = decl->tu_order;
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->text = nm->text;
        name->start_loc = nm->start_loc;
        name->end_loc = nm->end_loc;
        name->tu_index = decl->tu_index;
        name->tu_order = decl->tu_order;
        fwd->children.push_back(std::move(name));
        Node& mut = const_cast<Node&>(parent);
        mut.children.insert(mut.children.begin()
                                + static_cast<std::ptrdiff_t>(at),
                            std::move(fwd));
        // Register it now, so a second `struct W` in the same
        // declaration finds it instead of synthesizing a twin.
        visit(st, *mut.children[at], current);
        ++at;
    }
}

Scope* scope_for_path(SymbolTable& st, std::vector<std::string_view> path,
                      Scope* parent, const Node& name_node);

NodePtr binary_node(PunctuatorId op, NodePtr l, NodePtr r) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BinaryOp;
    n->punct_id = op;
    n->start_loc = l->start_loc;
    n->end_loc = r->end_loc;
    n->tu_index = l->tu_index;
    n->tu_order = l->tu_order;
    n->children.push_back(std::move(l));
    n->children.push_back(std::move(r));
    return n;
}

// Joins `head <` in front of the expression `e`, or `> tail` behind it, as the
// grammar would have: under every operator of `e` that binds looser than a
// relational one. `<` also goes under a relational operator, which associates
// to the left.
void join_comparison(NodePtr& e, NodePtr operand, bool in_front) {
    NodePtr* at = &e;
    for (;;) {
        Node& n = **at;
        if (n.kind == NodeKind::TernaryExpr && n.children.size() == 3) {
            at = &n.children[in_front ? 0 : 2];
            continue;
        }
        if (n.kind != NodeKind::BinaryOp || n.children.size() != 2) break;
        bool descend = false;
        switch (n.punct_id) {
            case PunctuatorId::Equal: case PunctuatorId::NotEqual:
            case PunctuatorId::Amp: case PunctuatorId::Caret:
            case PunctuatorId::Pipe: case PunctuatorId::LogicalAnd:
            case PunctuatorId::LogicalOr:
                descend = true;
                break;
            case PunctuatorId::Less: case PunctuatorId::LessEqual:
            case PunctuatorId::Greater: case PunctuatorId::GreaterEqual:
                descend = in_front;
                break;
            default:
                break;
        }
        if (!descend) break;
        at = &n.children[in_front ? 0 : 1];
    }
    *at = in_front ? binary_node(PunctuatorId::Less, std::move(operand),
                                 std::move(*at))
                   : binary_node(PunctuatorId::Greater, std::move(*at),
                                 std::move(operand));
}

// The initializer expressions a parameter `a<b | c> d` / `a<b, c> *d` spells
// when `a` is a value: `a < b | c > d`, and `a < b`, `c > *d`.
void comparison_operands(Node& pd, std::vector<NodePtr>& out) {
    NodePtr ty = std::move(pd.children[0]);
    NodePtr tail = std::move(pd.children[1]);
    if (ty->kind != NodeKind::TemplateId) {
        auto un = std::make_unique<Node>();
        un->kind = NodeKind::UnaryOp;
        un->punct_id = ty->kind == NodeKind::PointerType ? PunctuatorId::Star
                                                         : PunctuatorId::Amp;
        un->start_loc = tail->start_loc;
        un->end_loc = tail->end_loc;
        un->tu_index = tail->tu_index;
        un->tu_order = tail->tu_order;
        un->children.push_back(std::move(tail));
        tail = std::move(un);
        NodePtr inner = std::move(ty->children[0]);
        ty = std::move(inner);
    }
    auto& list = ty->children[1]->children;
    join_comparison(list[0], std::move(ty->children[0]), true);
    join_comparison(list[list.size() - 1], std::move(tail), false);
    for (auto& e : list) out.push_back(std::move(e));
}

NodePtr node_at(NodeKind kind, const Node& from) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = from.start_loc;
    n->end_loc = from.end_loc;
    n->tu_index = from.tu_index;
    n->tu_order = from.tu_order;
    return n;
}

// The parameter `n` that a template head declares, or null.
const Node* parameter_of_head(const Node* head, std::string_view n) {
    if (!head) return nullptr;
    for (const auto& tp : head->children) {
        if (tp && !tp->children.empty() && tp->children[0]
            && tp->children.back()
            && tp->children.back()->kind == NodeKind::NameRef
            && tp->children.back()->text == n) return tp.get();
        if (tp && tp->children.size() >= 2 && tp->children[1]
            && tp->children[1]->kind == NodeKind::NameRef
            && tp->children[1]->text == n) return tp.get();
        if (tp && !tp->children.empty() && tp->children[0]
            && tp->children[0]->kind == NodeKind::NameRef
            && tp->children[0]->text == n) return tp.get();
    }
    return nullptr;
}

// A qualified declarator (`int S::x(ge);`, a static data member's definition)
// looks the names after it up in the scope it names first — the initializer of
// a static data member's definition and the parameters of an out-of-line member
// are both in the scope of the class ([class.static.data]/3,
// [basic.scope.class]). With `in_template` the members of `X<int>` in
// `X<int>::m<long>(k)` are looked up in the primary template. Null: not known.
Scope* declarator_scope(SymbolTable& st, const Node& name, bool in_template, Scope* current) {
    if (name.kind != NodeKind::QualifiedName || name.children.size() < 2) return current;
    std::vector<std::string_view> prefix;
    for (std::size_t k = 0; k + 1 < name.children.size(); ++k) {
        const Node* c = name.children[k].get();
        if (c && in_template && c->kind == NodeKind::TemplateId && !c->children.empty()) c = c->children[0].get();
        if (!c || c->kind != NodeKind::NameRef) return nullptr;
        prefix.push_back(c->text);
    }
    return scope_for_path(st, std::move(prefix), current, name);
}

// #2932 / #1546 — [dcl.ambig.res]/1 resolves `T x(v);` toward a
// declaration only when `(v)` CAN be a parameter-declaration-clause.
// At namespace scope prefold marks the `Type Name (` group as a
// declarator, so the parser folds `int& gr(ge);` / `V h(s0);` /
// `int S::x(ge);` into a FuncDecl whose every parameter is an unnamed
// bare name — the one shape both readings share, and the parser has
// no lookup to tell them apart. Here, in source order (lookup at the
// point of the declaration, as for the elaborated specifiers above),
// a FuncDecl of exactly that shape whose every parameter "type" is a
// name lookup finds only VALUES for (a variable, a function, an
// enumerator, a non-type template parameter) cannot be a function
// declaration: it is rewritten, before it is registered, into the
// direct-initialised VarDecl the parser builds for every other
// parenthesised initializer — `ParenExpr(e)` for one argument,
// `ParenGroup{ArgList(e…)}` for several, as `int g(ge + 2);` and
// `V h(a, 1);` already are. A name that is a type, is ambiguous, or
// is found nowhere keeps the function reading. An entry `f()`, read as a
// parameter of function type, is a value when `f` is one; `T()` can be both.
// Block scope takes the variable reading in the parser already; the same rule
// applies if a FuncDecl of this shape ever reaches a Block.
void reread_value_paren_declarator(SymbolTable& st, const Node& parent,
                                   std::size_t idx, Scope* current) {
    Node* decl = parent.children[idx].get();
    if (decl && decl->kind == NodeKind::DeclModifierList) {
        decl = decl->children.empty() ? nullptr
                                      : decl->children.back().get();
    }
    // #3254 — `template <> int vt<int>(k);`: an explicit specialisation of
    // a variable template (an empty template head adds no scope). The names a
    // non-empty head declares are asked for before lookup, below.
    const Node* head = nullptr;
    if (decl && decl->kind == NodeKind::TemplateDecl
        && decl->children.size() == 2 && decl->children[0]
        && decl->children[0]->kind == NodeKind::TemplateParamList) {
        if (!decl->children[0]->children.empty()) head = decl->children[0].get();
        decl = decl->children[1].get();
        if (decl && decl->kind == NodeKind::DeclModifierList) {
            decl = decl->children.empty() ? nullptr
                                          : decl->children.back().get();
        }
    }
    if (!decl || decl->kind != NodeKind::FuncDecl) return;
    Node& fd = *decl;
    // Exactly (return type, declarator name, parameters): a trailing
    // noexcept condition, requires-clause or contract, a cv- or ref-
    // qualifier, `= delete` / `= default` / `= 0`, `final` — any of
    // them proves the function reading.
    if (fd.children.size() != 3 || !fd.children[0] || !fd.children[1]
        || !fd.children[2]) {
        return;
    }
    if (fd.keyword_id != KeywordId::Invalid || fd.is_volatile_method
        || fd.punct_id != PunctuatorId::Invalid || fd.is_noexcept
        || fd.is_defaulted || fd.is_deleted || fd.is_pure_virtual
        || fd.is_final) {
        return;
    }
    const bool is_specialization = fd.children[1]->kind == NodeKind::TemplateId
        && !fd.children[1]->children.empty() && fd.children[1]->children[0];
    const Node& name = is_specialization ? *fd.children[1]->children[0]
                                         : *fd.children[1];
    if (name.kind != NodeKind::NameRef
        && name.kind != NodeKind::QualifiedName) {
        return;
    }
    Node& params = *fd.children[2];
    if (params.kind != NodeKind::ParamList || params.children.empty()) {
        return;
    }
    Scope* const from = declarator_scope(st, name, is_specialization || head, current);
    if (!from) return;
    const auto head_parameter = [head](std::string_view n) { return parameter_of_head(head, n); };
    const auto names = [&](const Node& spelled, bool type) {
        LookupRequest req;
        const Node& ty = spelled.kind == NodeKind::TemplateId && !spelled.children.empty() && spelled.children[0]
            ? *spelled.children[0] : spelled;
        if (ty.kind == NodeKind::NameRef) {
            if (const Node* tp = head_parameter(ty.text)) {
                if (type) return tp->kind != NodeKind::TemplateNonTypeParam;
                // `C1 N` may be a constrained type parameter.
                return tp->kind == NodeKind::TemplateNonTypeParam
                    && tp->children[0]->kind == NodeKind::BuiltinType
                    && tp->children[0]->keyword_id != KeywordId::Auto;
            }
            req.path.push_back(ty.text);
        } else if (ty.kind == NodeKind::QualifiedName) {
            for (const auto& child : ty.children) {
                // What `q` is in `Z<int>::q` its primary template says.
                const Node* const c = child && child->kind == NodeKind::TemplateId && !child->children.empty()
                    ? child->children[0].get() : child.get();
                if (!c || c->kind != NodeKind::NameRef || (req.path.empty() && head_parameter(c->text))) return false;
                req.path.push_back(c->text);
            }
        } else {
            return false;
        }
        if (req.path.empty()) return false;
        req.from_scope = from;
        req.kind = LookupKind::Ordinary;
        req.tu = fd.tu_index;
        apply_global_qualifier(st, ty, req);
        const LookupResult res = lookup(st, req);
        return !res.is_ambiguous && (type ? res.is_type_only() : res.is_value_only());
    };
    const auto names_value = [&](const Node& ty) { return names(ty, false); };
    // The `f` of an entry `f()`.
    const auto called_name = [](const Node& pd) -> NodePtr* {
        Node* const ptr = pd.children.size() == 1 ? pd.children[0].get() : nullptr;
        Node* const fn = ptr && ptr->kind == NodeKind::PointerType && ptr->children.size() == 1
            ? ptr->children[0].get() : nullptr;
        return fn && fn->kind == NodeKind::FunctionType && fn->children.size() == 2 && fn->children[0]
                && fn->children[1] && fn->children[1]->kind == NodeKind::ParamList && fn->children[1]->children.empty()
            ? &fn->children[0] : nullptr;
    };
    // `int x(a * b);`, `(a & b)`, `(a && b)` fold as a named pointer or
    // reference parameter (#713): the operator is the type's ptr-operator.
    const auto is_operator_form = [](const Node& pd) {
        return pd.children.size() == 2 && pd.children[0] && pd.children[1]
            && (pd.children[0]->kind == NodeKind::PointerType
                || pd.children[0]->kind == NodeKind::ReferenceType)
            && pd.children[0]->children.size() == 1
            && pd.children[0]->children[0]
            && pd.children[1]->kind == NodeKind::NameRef;
    };
    // `int x(a < b | c > d);` folds as a parameter `d` of type `a<b | c>`: the
    // parser reads the list, an argument looser than `<` proves nothing
    // before lookup.
    const auto comparison_head = [](const Node& pd) -> const Node* {
        if (pd.children.size() != 2 || !pd.children[0] || !pd.children[1]
            || pd.children[1]->kind != NodeKind::NameRef) return nullptr;
        const Node* ty = pd.children[0].get();
        if ((ty->kind == NodeKind::PointerType
             || ty->kind == NodeKind::ReferenceType)
            && ty->children.size() == 1
            && (ty->kind == NodeKind::PointerType
                || ty->punct_id == PunctuatorId::Amp)) {
            ty = ty->children[0].get();
        }
        if (!ty || ty->kind != NodeKind::TemplateId || ty->children.size() != 2
            || !ty->children[0] || !ty->children[1]
            || ty->children[1]->kind != NodeKind::TemplateArgList
            || ty->children[1]->children.empty()) return nullptr;
        for (const auto& a : ty->children[1]->children) {
            if (!a) return nullptr;
        }
        return ty->children[0].get();
    };
    // `T x(a = b);` folds as a parameter without a name, of type `a`, with the
    // default argument `b`.
    const auto is_assignment_form = [](const Node& pd) {
        return pd.children.size() == 3 && pd.children[0] && pd.children[1] && pd.children[2]
            && pd.children[1]->kind == NodeKind::NameRef && pd.children[1]->text.empty();
    };
    bool any_value = false;
    for (const auto& pd : params.children) {
        if (!pd || pd->kind != NodeKind::ParamDecl || pd->is_pack) return;
        if (const NodePtr* const callee = called_name(*pd)) {
            if ((*callee)->kind == NodeKind::BuiltinType || names(**callee, true)) continue;
            if (!names_value(**callee)) return;
        } else if (const Node* head = comparison_head(*pd)) {
            if (!names_value(*head)) return;
        } else if (is_operator_form(*pd)) {
            if (!names_value(*pd->children[0]->children[0])
                || !names_value(*pd->children[1])) return;
        } else if ((pd->children.size() != 1 && !is_assignment_form(*pd)) || !pd->children[0]
                   || !names_value(*pd->children[0])) {
            return;
        }
        any_value = true;
    }
    if (!any_value) return;
    // An object declaration.
    std::vector<NodePtr> args;
    for (auto& pd : params.children) {
        if (comparison_head(*pd)) {
            comparison_operands(*pd, args);
            continue;
        }
        if (NodePtr* const callee = called_name(*pd)) {
            auto call = node_at(NodeKind::CallExpr, *pd);
            call->children.push_back(std::move(*callee));
            call->children.push_back(node_at(NodeKind::ArgList, *pd));
            args.push_back(std::move(call));
            continue;
        }
        if (is_assignment_form(*pd)) {
            auto assign = node_at(NodeKind::BinaryOp, *pd);
            assign->punct_id = PunctuatorId::Assign;
            assign->children.push_back(std::move(pd->children[0]));
            assign->children.push_back(std::move(pd->children[2]));
            args.push_back(std::move(assign));
            continue;
        }
        if (!is_operator_form(*pd)) {
            args.push_back(std::move(pd->children[0]));
            continue;
        }
        Node& ty = *pd->children[0];
        auto op = std::make_unique<Node>();
        op->kind = NodeKind::BinaryOp;
        op->punct_id = ty.kind == NodeKind::PointerType ? PunctuatorId::Star
                                                        : ty.punct_id;
        op->start_loc = pd->start_loc;
        op->end_loc = pd->end_loc;
        op->tu_index = pd->tu_index;
        op->tu_order = pd->tu_order;
        op->children.push_back(std::move(ty.children[0]));
        op->children.push_back(std::move(pd->children[1]));
        args.push_back(std::move(op));
    }
    auto init = std::make_unique<Node>();
    init->start_loc = params.start_loc;
    init->end_loc = params.end_loc;
    init->tu_index = params.tu_index;
    init->tu_order = params.tu_order;
    if (args.size() == 1) {
        init->kind = NodeKind::ParenExpr;
        init->children.push_back(std::move(args[0]));
    } else {
        auto list = std::make_unique<Node>();
        list->kind = NodeKind::ArgList;
        list->start_loc = params.start_loc;
        list->end_loc = params.end_loc;
        list->tu_index = params.tu_index;
        list->tu_order = params.tu_order;
        for (auto& a : args) list->children.push_back(std::move(a));
        init->kind = NodeKind::ParenGroup;
        init->children.push_back(std::move(list));
    }
    fd.kind = NodeKind::VarDecl;
    fd.children[2] = std::move(init);
}

bool is_call_node(const Node* n) {
    return n && n->kind == NodeKind::CallExpr && n->children.size() == 2
        && n->children[0] && n->children[1]
        && n->children[1]->kind == NodeKind::ArgList;
}

// Does `n` read as a declarator: `* & [n] ( )` layers over a name?
bool is_declarator_shape(const Node* n) {
    while (n) {
        if (n->kind == NodeKind::NameRef) return true;
        const bool layer = (n->kind == NodeKind::ParenExpr && n->children.size() == 1)
            || (n->kind == NodeKind::UnaryOp && n->children.size() == 1
                && (n->punct_id == PunctuatorId::Star
                    || n->punct_id == PunctuatorId::Amp
                    || n->punct_id == PunctuatorId::LogicalAnd))
            || (n->kind == NodeKind::SubscriptExpr && n->children.size() == 2);
        if (!layer) return false;
        n = n->children[0].get();
    }
    return false;
}

// `T<A>(D)` with a name `A` can also be two comparisons, and the parser keeps
// both readings. The call among them, or `n` itself.
const Node* template_call_reading(const Node* n) {
    if (!n || n->kind != NodeKind::Ambiguous || n->children.empty()) return n;
    const Node* call = n->children[0].get();
    return is_call_node(call)
            && call->children[0]->kind == NodeKind::TemplateId ? call : n;
}

// Is `n` the `T(D)` that opens a declaration, as far as the syntax goes?
bool is_declaring_call(const Node* n) {
    if (!is_call_node(n)) return false;
    const NodeKind k = n->children[0]->kind;
    return (k == NodeKind::NameRef || k == NodeKind::QualifiedName
            || k == NodeKind::TemplateId)
        && n->children[1]->children.size() == 1
        && is_declarator_shape(n->children[1]->children[0].get());
}

// `int(&a)[2]`, `T(a)[2]`: the `T(D)` under the subscripts of such a parameter.
bool is_declaring_conversion(const Node* n) {
    if (is_declaring_call(n)) return true;
    return is_call_node(n) && n->children[0]->kind == NodeKind::BuiltinType
        && n->children[0]->keyword_id != KeywordId::Auto && n->children[1]->children.size() == 1
        && is_declarator_shape(n->children[1]->children[0].get());
}

// The TemplateParams scopes of the template heads being registered,
// outermost first. `register_template_decl` splices such a scope above the
// entity's own scope only after the entity has been visited, so a lookup
// made during the visit does not reach the parameters through the chain.
// A template parameter cannot be redeclared within its scope
// ([temp.local]/6), so asking here first gives the same answer.
thread_local std::vector<const Scope*> g_open_template_heads;

struct OpenTemplateHead {
    explicit OpenTemplateHead(const Scope* s) { g_open_template_heads.push_back(s); }
    ~OpenTemplateHead() { g_open_template_heads.pop_back(); }
    OpenTemplateHead(const OpenTemplateHead&) = delete;
    OpenTemplateHead& operator=(const OpenTemplateHead&) = delete;
};

// Is the point where `current` is open inside a class: in a member body, or
// in the body of a lambda (its closure class was hoisted to the top)? What a
// name means there is settled only when the whole tree is registered: a
// member declared LATER is visible in the body ([basic.scope.class]/1), and
// a closure body is walked before the function it was written in. The scope
// of a friend defined in a class is put under the class only after its walk
// (#1202), so the friend arm of `visit` counts itself in.
thread_local int g_open_friend_definitions = 0;

bool stands_in_class(const Scope* current) {
    if (g_open_friend_definitions > 0) return true;
    for (const Scope* s = current; s; s = s->parent) {
        if (s->kind == ScopeKind::Class) return true;
        if (s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global) {
            return false;
        }
    }
    return false;
}

// The expression statements `reread_call_as_declaration` may not decide yet,
// because they stand in a class (see `stands_in_class`). `build_scopes` asks
// again, with `complete` set, when every declaration is registered.
struct CallRereads {
    struct Pending {
        const Node* block;
        const Node* stmt;
        Scope* current;
        // #3232 — `stmt` is the SUBSTATEMENT of `block` (an `if`, a loop),
        // to be wrapped in a block of its own before it is reread.
        bool substatement = false;
    };
    std::vector<Pending> pending;
    bool complete = false;
};
CallRereads* g_call_rereads = nullptr;     // set while `build_scopes` runs

// For a closure around `current` that no `lambda_enclosing` edge links to
// its block: the scope it was written in, into `site`. False when that is not
// known.
bool unlinked_lambda_site(const SymbolTable& st, const Scope* current, Scope*& site) {
    for (const Scope* s = current; s;
         s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        if (s->kind != ScopeKind::Class || s->lambda_enclosing
            || !s->owning_decl
            || s->owning_decl->name.rfind("__lambda_", 0) != 0) continue;
        site = st.lambda_site(s->owning_decl->name);
        return site != nullptr;
    }
    return true;
}

bool is_name_node(const Node* n) {
    return n && (n->kind == NodeKind::NameRef
                 || n->kind == NodeKind::QualifiedName
                 || n->kind == NodeKind::TemplateId);
}

bool target_mentions_dependent(const Node& n, const Scope* from);

}  // namespace

// Without `typename` a member of a dependent scope is no type
// ([temp.res.general]/5). `using T::T;` names constructors and introduces no
// name ([class.qual]/2). A list `using T::a, T::b;` is still loose tokens, like
// `using typename T::S;`.
const Node* using_declaration_of_value(const Declaration& cls, std::string_view name) {
    if (!cls.ast_node || cls.ast_node->kind != NodeKind::ClassDecl) return nullptr;
    auto names = [&](const Node* n) {
        if (n && n->kind == NodeKind::PackExpansion && !n->children.empty())
            n = n->children[0].get();
        if (!n || n->kind != NodeKind::QualifiedName || n->children.size() < 2) return false;
        const Node* leaf = n->children.back().get();
        const Node* scope = n->children[n->children.size() - 2].get();
        if (scope && scope->kind == NodeKind::TemplateId
            && !scope->children.empty()) scope = scope->children[0].get();
        return leaf && leaf->kind == NodeKind::NameRef && leaf->text == name
            && !(scope && scope->kind == NodeKind::NameRef
                 && scope->text == name);
    };
    for (const auto& body : cls.ast_node->children) {
        if (!body || body->kind != NodeKind::ClassBody) continue;
        bool in_list = false;                      // after a loose `using`
        for (const auto& m : body->children) {
            if (!m) continue;
            if (m->kind == NodeKind::TokenKw) {
                in_list = m->keyword_id == KeywordId::Using;
            } else if (m->kind == NodeKind::TokenPunct) {
                if (m->punct_id != PunctuatorId::Comma) in_list = false;
            } else if (in_list || m->kind == NodeKind::UsingDecl
                       || m->kind == NodeKind::PackExpansion) {
                const Node* target = m.get();
                const Node* used = target->kind == NodeKind::PackExpansion
                    && !target->children.empty() ? target->children[0].get() : target;
                if (used && used->kind == NodeKind::UsingDecl
                    && used->keyword_id != KeywordId::Enum && !used->children.empty())
                    target = used->children[0].get();
                if (names(target)) return target;
            }
        }
    }
    return nullptr;
}

namespace {

// May the class `cls` have a member `name` that no scope holds while
// `build_scopes` runs? A using-declaration can name one, and so can a base
// that is a specialization: it is not instantiated yet, so only the members
// its primary template spells are known. A DEPENDENT base of the class the
// name is written in is not searched at all ([temp.dep.type]/10,
// [temp.dep]/3); with `instantiated`, `cls` is the template of such a
// specialization, and its dependent bases are classes by then.
bool may_have_unknown_member(SymbolTable& st, const Declaration& cls,
                             std::string_view name, bool instantiated,
                             int depth = 0) {
    if (depth > 16 || using_declaration_of_value(cls, name)) return true;
    if (!cls.ast_node || cls.ast_node->kind != NodeKind::ClassDecl) return false;
    // `Declaration::bases` has one slot per BaseSpec, null = unknown.
    std::size_t slot = 0;
    auto base_may = [&](const Node& spec) {
        const Declaration* base =
            slot < cls.bases.size() ? cls.bases[slot] : nullptr;
        ++slot;
        if (!spec.children.empty()
            && target_mentions_dependent(*spec.children[0],
                                         cls.introduced_scope)) {
            return instantiated;
        }
        if (!base) return true;
        const bool specialization =
            scope_pred::is_template_params(base->introduced_scope);
        if (specialization && !st.specializations_of(base).empty()) return true;
        return may_have_unknown_member(st, *base, name, specialization,
                                       depth + 1);
    };
    for (const auto& c : cls.ast_node->children) {
        if (!c) continue;
        if (c->kind == NodeKind::BaseSpec && base_may(*c)) return true;
        if (c->kind != NodeKind::BaseSpecList) continue;
        for (const auto& b : c->children) {
            if (!b) continue;
            if (b->kind == NodeKind::BaseSpec ? base_may(*b) : instantiated) {
                return true;
            }
        }
    }
    return false;
}

// Lookup of `name` from `from` found the type `found`. May a class between
// the two hide it with a member that is not known yet?
bool unknown_member_may_hide(SymbolTable& st, std::string_view name,
                             const Declaration& found, const Scope* from) {
    for (const Scope* s = from; s;
         s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
        const auto* direct = s->find_direct(name);
        if (direct && std::find(direct->begin(), direct->end(), &found)
                          != direct->end()) return false;
        if (s->kind != ScopeKind::Class || !s->owning_decl) continue;
        // The injected-class-name of the class or of a base of it.
        if (is_derived_from(s->owning_decl, &found)) return false;
        if (may_have_unknown_member(st, *s->owning_decl, name, false)) {
            return true;
        }
        // A type member of a base.
        if (found.owning_scope && found.owning_scope->owning_decl
            && is_derived_from(s->owning_decl,
                               found.owning_scope->owning_decl)) return false;
    }
    return false;
}

// The template heads around a declaration that is read again before they have a scope.
thread_local std::vector<const Node*> g_unregistered_heads;

// Does lookup find only TYPES for the name a declaration would start with?
bool names_a_type_only(SymbolTable& st, const Node& spelled, Scope* current) {
    // `std::vector<int>` is a TemplateId over the qualified name.
    const Node& t = spelled.kind == NodeKind::TemplateId
                        && !spelled.children.empty() && spelled.children[0]
        ? *spelled.children[0] : spelled;
    LookupRequest req;
    auto add = [&](const Node* c) {
        if (c && c->kind == NodeKind::TemplateId && !c->children.empty()) {
            c = c->children[0].get();
        }
        if (!c || c->kind != NodeKind::NameRef) return false;
        req.path.push_back(c->text);
        return true;
    };
    if (t.kind == NodeKind::QualifiedName) {
        for (std::size_t k = 0; k < t.children.size(); ++k) {
            const Node* c = t.children[k].get();
            // A member of a specialization needs the instance.
            if (c && c->kind == NodeKind::TemplateId
                && k + 1 < t.children.size()) return false;
            if (!add(c)) return false;
        }
    } else if (!add(&t)) {
        return false;
    }
    if (req.path.empty()) return false;
    if (req.path.size() == 1 && !is_global_qualified_name(t)) {
        for (const Node* const head : g_unregistered_heads) {
            if (const Node* p = parameter_of_head(head, req.path[0]))
                return p->kind == NodeKind::TemplateTypeParam || p->kind == NodeKind::TemplateTemplateParam;
        }
        for (std::size_t k = g_open_template_heads.size(); k-- > 0;) {
            const auto& names = g_open_template_heads[k]->by_name;
            const auto it = names.find(req.path[0]);
            if (it == names.end() || it->second.empty()) continue;
            const Node* p = it->second.front()->ast_node;
            return p && (p->kind == NodeKind::TemplateTypeParam
                         || p->kind == NodeKind::TemplateTemplateParam);
        }
    }
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    req.tu = t.tu_index;
    // What the name means where it is WRITTEN: a local a lambda does not
    // capture hides an outer type all the same, and so does a parameter of
    // an enclosing template.
    req.lambda_template_stop = false;
    req.unevaluated_operand = true;
    apply_global_qualifier(st, t, req);
    auto type_only = [&] {
        const LookupResult res = lookup_visible_at(st, req, t.tu_order);
        if (res.candidates.size() == 1
            && res.candidates[0]->kind == DeclKind::TemplateParam
            && res.candidates[0]->ast_node
            && res.candidates[0]->ast_node->kind
                   == NodeKind::TemplateTemplateParam) return true;
        if (res.is_ambiguous || !res.is_type_only()) return false;
        return req.path.size() != 1 || is_global_qualified_name(t)
            || !unknown_member_may_hide(st, req.path[0], *res.candidates[0],
                                        req.from_scope);
    };
    if (!type_only()) return false;
    Scope* site = nullptr;
    if (!unlinked_lambda_site(st, current, site)) return false;
    req.from_scope = site;
    return !site || type_only();
}

// What the parenthesised list after a declarator is ([dcl.ambig.res]/1): a
// parameter clause when every entry can be a parameter, an initializer when
// none of them is a type, and nothing a declaration can hold otherwise.
enum class ParenList { Params, Init, Neither };

bool is_type_operand(SymbolTable& st, const Node* n, Scope* current) {
    if (!n) return false;
    switch (n->kind) {
        case NodeKind::BuiltinType: case NodeKind::PointerType:
        case NodeKind::ReferenceType: case NodeKind::QualifiedType:
        case NodeKind::ArrayType: case NodeKind::FunctionType:
            return true;
        default:
            return is_name_node(n) && names_a_type_only(st, *n, current);
    }
}

// `T* a`, `T& a`, `T&& a` of a named type, folded as a binary operation.
bool is_ptr_operator_param(SymbolTable& st, const Node& n, Scope* current) {
    return n.kind == NodeKind::BinaryOp && n.children.size() == 2
        && (n.punct_id == PunctuatorId::Star || n.punct_id == PunctuatorId::Amp
            || n.punct_id == PunctuatorId::LogicalAnd)
        && is_type_operand(st, n.children[0].get(), current)
        && is_declarator_shape(n.children[1].get());
}

// The operand of the subscripts `[n]…`, or null.
const Node* subscripted(const Node& n) {
    const Node* base = &n;
    while (base->kind == NodeKind::SubscriptExpr && base->children.size() == 2 && base->children[0]
           && base->children[1]) base = base->children[0].get();
    return base == &n ? nullptr : base;
}

ParenList classify_paren_list(SymbolTable& st, const Node& args,
                              Scope* current) {
    bool only_params = true;
    bool any_type = false;
    for (const auto& a : args.children) {
        if (!a) return ParenList::Neither;
        const Node* t = a->kind == NodeKind::PackExpansion
                && a->children.size() == 1
            ? a->children[0].get() : a.get();
        if (a->kind == NodeKind::ParamDecl || is_type_operand(st, t, current)
            || is_ptr_operator_param(st, *a, current)) {
            any_type = true;
        } else if (is_call_node(a.get())
                   && is_type_operand(st, a->children[0].get(), current)
                   && (a->children[1]->children.empty()
                       || (a->children[1]->children.size() == 1
                           && is_declarator_shape(
                                  a->children[1]->children[0].get())))) {
            // `T()` and `T(a)` can be either.
        } else if (is_call_node(a.get())
                   && is_type_operand(st, a->children[0].get(), current)
                   && classify_paren_list(st, *a->children[1], current) == ParenList::Params) {
            any_type = true;                      // `T(U, U)`
        } else if (const Node* const base = subscripted(*a)) {
            // `T(a)[2]` can be either, `T[2]` is a type.
            if (is_type_operand(st, base, current)) any_type = true;
            else if (!is_declaring_conversion(base) || !is_type_operand(st, base->children[0].get(), current))
                only_params = false;
        } else {
            only_params = false;
        }
    }
    if (only_params) return ParenList::Params;
    return any_type ? ParenList::Neither : ParenList::Init;
}

// One declarator of `T(D) …, D2 …;` read out of the expression it folded
// as (see `reread_call_as_declaration`).
struct ReadDeclarator {
    NodePtr type;
    NodePtr name;
    NodePtr init;      // may be null
};

bool read_declarator(SymbolTable& st, Scope* current, NodePtr d, NodePtr type,
                     bool opens, ReadDeclarator& out);

// The parameter clause that `classify_paren_list` found in `args`.
NodePtr read_params(SymbolTable& st, Scope* current, Node& args) {
    auto params = node_at(NodeKind::ParamList, args);
    for (auto& a : args.children) {
        if (a->kind == NodeKind::ParamDecl) {
            params->children.push_back(std::move(a));
            continue;
        }
        auto pd = node_at(NodeKind::ParamDecl, *a);
        if (is_call_node(a.get())) {
            Node& list = *a->children[1];
            const Node* inner = list.children.empty()
                ? nullptr : list.children[0].get();
            while (inner && inner->kind == NodeKind::ParenExpr
                   && inner->children.size() == 1) {
                inner = inner->children[0].get();
            }
            const bool is_single = !inner || is_type_operand(st, inner, current);
            if (is_single || list.children.size() != 1 || !is_declarator_shape(inner)) {
                // `T()` / `T(U)` / `T(U, V)` — a function, adjusted to a pointer
                // ([dcl.fct]/5).
                auto fn = node_at(NodeKind::FunctionType, *a);
                fn->children.push_back(std::move(a->children[0]));
                auto own = is_single && list.children.size() < 2 ? node_at(NodeKind::ParamList, list)
                                                                 : read_params(st, current, list);
                if (!own) return nullptr;
                if (inner && is_single && list.children.size() == 1) {
                    auto one = node_at(NodeKind::ParamDecl, list);
                    one->children.push_back(deep_copy(*inner));
                    own->children.push_back(std::move(one));
                }
                fn->children.push_back(std::move(own));
                auto ptr = node_at(NodeKind::PointerType, *a);
                ptr->children.push_back(std::move(fn));
                pd->children.push_back(std::move(ptr));
            } else {
                ReadDeclarator rd;
                NodePtr t = std::move(a->children[0]);
                NodePtr d = std::move(list.children[0]);
                if (!read_declarator(st, current, std::move(d), std::move(t),
                                     false, rd) || rd.init) {
                    return nullptr;
                }
                pd->children.push_back(std::move(rd.type));
                pd->children.push_back(std::move(rd.name));
            }
        } else if (a->kind == NodeKind::BinaryOp) {
            auto t = node_at(a->punct_id == PunctuatorId::Star
                                 ? NodeKind::PointerType
                                 : NodeKind::ReferenceType, *a);
            if (t->kind == NodeKind::ReferenceType) t->punct_id = a->punct_id;
            t->children.push_back(std::move(a->children[0]));
            ReadDeclarator rd;
            NodePtr d = std::move(a->children[1]);
            if (!read_declarator(st, current, std::move(d), std::move(t),
                                 false, rd) || rd.init) {
                return nullptr;
            }
            pd->children.push_back(std::move(rd.type));
            pd->children.push_back(std::move(rd.name));
        } else if (const Node* const base = subscripted(*a)) {
            ReadDeclarator rd;
            if (is_call_node(base)) {             // `T(a)[2]`
                NodePtr t = deep_copy(*base->children[0]);
                if (!read_declarator(st, current, std::move(a), std::move(t), true, rd) || rd.init) return nullptr;
                pd->children.push_back(std::move(rd.type));
                pd->children.push_back(std::move(rd.name));
            } else {
                NodePtr t = deep_copy(*base);
                for (Node* s = a.get(); s->kind == NodeKind::SubscriptExpr; s = s->children[0].get()) {
                    // The last bound stands next to the element type.
                    auto array = node_at(NodeKind::ArrayType, *s);
                    array->children.push_back(std::move(t));
                    array->children.push_back(std::move(s->children[1]));
                    t = std::move(array);
                }
                pd->children.push_back(std::move(t));
            }
        } else if (a->kind == NodeKind::PackExpansion) {
            pd->is_pack = true;
            pd->children.push_back(std::move(a->children[0]));
        } else {
            pd->children.push_back(std::move(a));
        }
        params->children.push_back(std::move(pd));
    }
    return params;
}

// The arguments of a call as the `( expression-list )` initializer, in the
// shape the parser gives it.
NodePtr read_direct_init(Node& args) {
    if (args.children.size() == 1) {
        auto init = node_at(NodeKind::ParenExpr, args);
        init->children.push_back(std::move(args.children[0]));
        return init;
    }
    auto list = node_at(NodeKind::ArgList, args);
    for (auto& a : args.children) list->children.push_back(std::move(a));
    auto init = node_at(NodeKind::ParenGroup, args);
    init->children.push_back(std::move(list));
    return init;
}

// Peel the declarator `d` over `type`: `* & [n] ( ) (params)` layers over a
// name, and the initializer, which stands outside all of them but the
// leading `*` / `&`. The tree nests the way the declarator binds, so each
// layer wraps the type built so far. With `opens` the innermost callee is
// the declaration's own type, `T(D)`, whose group holds the rest.
bool read_declarator(SymbolTable& st, Scope* current, NodePtr d, NodePtr type,
                     bool opens, ReadDeclarator& out) {
    bool may_init = !out.init;
    while (d) {
        if (opens && template_call_reading(d.get()) != d.get()) {
            NodePtr call = std::move(d->children[0]);
            d = std::move(call);
        }
        if (d->kind == NodeKind::NameRef) {
            if (opens) return false;
            out.type = std::move(type);
            out.name = std::move(d);
            return true;
        }
        NodePtr layer;
        if (d->kind == NodeKind::ParenExpr && d->children.size() == 1) {
            may_init = false;
        } else if (d->kind == NodeKind::UnaryOp && d->children.size() == 1
                   && d->punct_id == PunctuatorId::Star) {
            layer = node_at(NodeKind::PointerType, *d);
        } else if (d->kind == NodeKind::UnaryOp && d->children.size() == 1
                   && (d->punct_id == PunctuatorId::Amp || d->punct_id == PunctuatorId::LogicalAnd)) {
            layer = node_at(NodeKind::ReferenceType, *d);
            layer->punct_id = d->punct_id;
        } else if (d->kind == NodeKind::SubscriptExpr
                   && d->children.size() == 2) {
            layer = node_at(NodeKind::ArrayType, *d);
            may_init = false;
        } else if (d->kind == NodeKind::CallExpr && d->children.size() == 2
                   && d->children[0] && d->children[1]) {
            Node& list = *d->children[1];
            if (opens && (is_name_node(d->children[0].get()) || d->children[0]->kind == NodeKind::BuiltinType)) {
                if (list.kind != NodeKind::ArgList
                    || list.children.size() != 1) return false;
                opens = false;
                may_init = false;
                NodePtr inner = std::move(list.children[0]);
                d = std::move(inner);
                continue;
            }
            if (list.kind == NodeKind::InitList) {
                if (!may_init) return false;
                out.init = std::move(d->children[1]);
            } else if (list.kind != NodeKind::ArgList) {
                return false;
            } else {
                const ParenList what = classify_paren_list(st, list, current);
                if (what == ParenList::Neither) return false;
                if (what == ParenList::Params) {
                    layer = node_at(NodeKind::FunctionType, *d);
                } else if (may_init) {
                    out.init = read_direct_init(list);
                } else {
                    return false;
                }
            }
            may_init = false;
        } else {
            return false;
        }
        if (layer) {
            const NodeKind k = layer->kind;
            layer->children.push_back(std::move(type));
            if (k == NodeKind::ArrayType) {
                layer->children.push_back(std::move(d->children[1]));
            } else if (k == NodeKind::FunctionType) {
                NodePtr params = read_params(st, current, *d->children[1]);
                if (!params) return false;
                layer->children.push_back(std::move(params));
            }
            type = std::move(layer);
        }
        NodePtr inner = std::move(d->children[0]);
        d = std::move(inner);
    }
    return false;
}

// #968 — [dcl.ambig.res]/1, /3: `int h(T);` and `int h(void (T));` with `T`
// a type declare functions; the second takes a `void(T)` (adjusted to a
// pointer, [dcl.fct]/5). The parser folds the group as the initializer of a
// variable, `void(T)` as the functional cast of a value; only lookup can
// tell. Every argument must be a type or such a "cast" of a type name. In a
// class the name may still turn out to be a later member (`stands_in_class`):
// only `void(T)`, which cannot initialize anything, is read there. `int h(T* a);`
// is folded as a product, `int h(T* a[2]);` as one by `a[2]`, `int h(T (&a)[2]);`
// as a subscript of the cast `T(&a)`. `int h(int(a));` declares a parameter `a`. Not for
// `S *h(T)`: the parser gives `S (*h)(T)` in a list the same tree.
//
// `S h(T(a), T(b));` at namespace scope comes as an initializer too, with the
// group marked (`take_initializer_list` of the parser).
void reread_cast_as_function_parameter(SymbolTable& st, const Node& parent,
                                       std::size_t idx, Scope* current) {
    if (!g_call_rereads) return;
    Node* decl = parent.children[idx].get();
    std::vector<const Node*> heads;
    while (decl && (decl->kind == NodeKind::DeclModifierList || decl->kind == NodeKind::TemplateDecl)) {
        if (decl->kind == NodeKind::TemplateDecl) heads.push_back(decl->children.empty() ? nullptr : decl->children[0].get());
        decl = decl->children.empty() ? nullptr : decl->children.back().get();
    }
    if (!decl || decl->kind != NodeKind::VarDecl || decl->children.size() != 3
        || !decl->children[0] || !decl->children[2]
        || decl->children[2]->children.size() != 1) return;
    Node* args = decl->children[2].get();
    const bool either = args->kind == NodeKind::ParenGroup && args->is_pack
        && (parent.kind == NodeKind::Root || parent.kind == NodeKind::NamespaceBody);
    if (!heads.empty() && !either) return;
    if (args->kind == NodeKind::ParenGroup && args->children[0]
        && args->children[0]->kind == NodeKind::ArgList) {
        args = args->children[0].get();
    } else if (args->kind != NodeKind::ParenExpr) {
        return;
    }
    if (either) {
        g_unregistered_heads.swap(heads);
        Scope* const from = declarator_scope(st, *decl->children[1], !g_unregistered_heads.empty(), current);
        NodePtr params;
        if (from && classify_paren_list(st, *args, from) == ParenList::Params) params = read_params(st, from, *args);
        g_unregistered_heads.swap(heads);
        if (!params) return;
        decl->kind = NodeKind::FuncDecl;
        decl->children[2] = std::move(params);
        return;
    }
    const bool in_class = stands_in_class(current);
    const bool bare = !in_class
        && decl->children[0]->kind != NodeKind::PointerType
        && decl->children[0]->kind != NodeKind::ReferenceType;
    for (const auto& a : args->children) {
        if (!a) return;
        const Node* conversion = subscripted(*a);
        if (!conversion && is_call_node(a.get()) && a->children[0]->kind == NodeKind::BuiltinType) conversion = a.get();
        if (bare && is_declaring_conversion(conversion)) {
            if (!is_type_operand(st, conversion->children[0].get(), current)) return;
        } else if (is_call_node(a.get())
            && a->children[0]->kind == NodeKind::BuiltinType) {
            if ((in_class && a->children[0]->keyword_id != KeywordId::Void)
                || a->children[1]->children.size() != 1
                || !is_name_node(a->children[1]->children[0].get())
                || !names_a_type_only(st, *a->children[1]->children[0],
                                      current)) return;
        } else if (!bare || (!is_type_operand(st, a.get(), current)
                             && !is_ptr_operator_param(st, *a, current))) {
            return;
        }
    }
    if (args->children.empty()) return;
    NodePtr params = read_params(st, current, *args);
    if (!params) return;
    decl->kind = NodeKind::FuncDecl;
    decl->children[2] = std::move(params);
}

// How an expression statement may open a declaration, by its first item.
struct DeclarationOpening {
    enum Form {
        None,
        Call,        // `T(D) …`
        Operator,    // `T * (D) …`, `T & (D) …`, `T & D{…}`
        List,        // `T < A & (B) > D …`, a template argument list
    };
    Form form = None;
    const Node* type = nullptr;     // the name that must be a type
};

// An operator looser than `<` / `>`: the one a template argument
// `E&(E)`, `1 && 2` is folded with when its list reads as comparisons.
bool is_looser_than_relational(const Node* n) {
    if (!n || n->kind != NodeKind::BinaryOp || n->children.size() != 2) {
        return false;
    }
    switch (n->punct_id) {
        case PunctuatorId::Amp: case PunctuatorId::Pipe:
        case PunctuatorId::Caret: case PunctuatorId::LogicalAnd:
        case PunctuatorId::LogicalOr: case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:
            return true;
        default:
            return false;
    }
}

// The two ends of `T < A & (B) > D`, folded `(T < A) & ((B) > D)`: the
// `<` node at the end of the left spine and the `>` node at the end of the
// right one. A call `D(x)` may be folded around the `>` node.
struct ComparedList {
    NodePtr* less = nullptr;
    NodePtr* greater = nullptr;
    NodePtr* call = nullptr;       // may be null
};

bool find_compared_list(NodePtr& e, ComparedList& out) {
    if (!is_looser_than_relational(e.get())) return false;
    auto relational = [](const Node* n, PunctuatorId op) {
        return n && n->kind == NodeKind::BinaryOp && n->punct_id == op
            && n->children.size() == 2 && n->children[0] && n->children[1];
    };
    NodePtr* l = &e;
    while (is_looser_than_relational(l->get())) l = &(*l)->children[0];
    NodePtr* r = &e;
    while (is_looser_than_relational(r->get())) r = &(*r)->children[1];
    if (is_call_node(r->get())) {
        out.call = r;
        r = &(*r)->children[0];
    }
    if (!relational(l->get(), PunctuatorId::Less)
        || !relational(r->get(), PunctuatorId::Greater)) return false;
    const NodeKind head = (*l)->children[0]->kind;
    if (head != NodeKind::NameRef && head != NodeKind::QualifiedName) {
        return false;
    }
    out.less = l;
    out.greater = r;
    return true;
}

// Split `T < A & (B) > D` into the type `T<A & (B)>`, returned, and the
// declarator `D`, left in `e`.
NodePtr read_compared_list(NodePtr& e) {
    ComparedList at;
    if (!find_compared_list(e, at)) return nullptr;
    auto id = node_at(NodeKind::TemplateId, **at.less);
    id->children.push_back(std::move((*at.less)->children[0]));
    NodePtr left = std::move((*at.less)->children[1]);
    NodePtr right = std::move((*at.greater)->children[0]);
    NodePtr declarator = std::move((*at.greater)->children[1]);
    if (at.call) {
        NodePtr call = std::move(*at.call);
        call->children[0] = std::move(declarator);
        declarator = std::move(call);
        *at.call = std::move(right);
    } else {
        *at.greater = std::move(right);
    }
    *at.less = std::move(left);
    auto list = node_at(NodeKind::TemplateArgList, *e);
    list->children.push_back(std::move(e));
    id->children.push_back(std::move(list));
    e = std::move(declarator);
    return id;
}

// `(D)`, `*(D)`, `(D)[2]`, `(D)(x)`: a declarator with parentheses around its name.
bool has_parenthesised_name(const Node* n) {
    while (n && !n->children.empty()) {
        if (n->kind == NodeKind::ParenExpr) return is_declarator_shape(n);
        const bool layer = n->kind == NodeKind::SubscriptExpr || n->kind == NodeKind::CallExpr
            || (n->kind == NodeKind::UnaryOp
                && (n->punct_id == PunctuatorId::Star || n->punct_id == PunctuatorId::Amp));
        if (!layer) return false;
        n = n->children[0].get();
    }
    return false;
}

DeclarationOpening declaration_opening(const NodePtr& item) {
    using O = DeclarationOpening;
    const Node* first = item.get();
    if (first && first->kind == NodeKind::BinaryOp
        && first->children.size() == 2 && first->children[0]
        && first->children[1]) {
        const Node* l = first->children[0].get();
        const Node* r = first->children[1].get();
        const bool assigned = first->punct_id == PunctuatorId::Assign;
        if ((first->punct_id == PunctuatorId::Amp
             || first->punct_id == PunctuatorId::LogicalAnd)
            && is_name_node(l) && r->kind == NodeKind::CallExpr
            && r->children.size() == 2 && r->children[0] && r->children[1]
            && r->children[0]->kind == NodeKind::NameRef
            && r->children[1]->kind == NodeKind::InitList) {
            return {O::Operator, l};
        }
        const Node* const op = assigned ? l : first;
        if (op->kind == NodeKind::BinaryOp && op->children.size() == 2 && is_name_node(op->children[0].get())
            && (op->punct_id == PunctuatorId::Star || op->punct_id == PunctuatorId::Amp
                || op->punct_id == PunctuatorId::LogicalAnd)
            && has_parenthesised_name(op->children[1].get())) {
            return {O::Operator, op->children[0].get()};
        }
        ComparedList list;
        if (find_compared_list(const_cast<NodePtr&>(
                                   assigned ? first->children[0] : item),
                               list)) {
            return {O::List, (*list.less)->children[0].get()};
        }
        if (assigned) first = l;
    }
    // `T(D)` under its `[n]`, `(params)` and `(init)`.
    while ((first = template_call_reading(first))
           && !is_declaring_call(first)) {
        const bool postfix = first->children.size() == 2
            && (first->kind == NodeKind::SubscriptExpr
                || (first->kind == NodeKind::CallExpr && first->children[1]
                    && (first->children[1]->kind == NodeKind::ArgList
                        || first->children[1]->kind == NodeKind::InitList)));
        if (!postfix) return {};
        first = first->children[0].get();
    }
    if (!first) return {};
    return {O::Call, first->children[0].get()};
}

// Read `whole`, an expression that opens a declaration, into the
// declarations the parser builds for it, one per declarator. False, with
// `whole` consumed, when some part of it is no declarator.
bool read_declaration(SymbolTable& st, Scope* current, NodePtr whole,
                      const Node& stmt, std::vector<NodePtr>& decls) {
    std::vector<NodePtr> items;                 // last declarator first
    while (whole->kind == NodeKind::CommaExpr && !whole->children.empty()) {
        for (std::size_t k = whole->children.size(); k-- > 1;) {
            items.push_back(std::move(whole->children[k]));
        }
        NodePtr first = std::move(whole->children[0]);
        whole = std::move(first);
    }
    items.push_back(std::move(whole));

    const DeclarationOpening opening = declaration_opening(items.back());
    if (opening.form == DeclarationOpening::None) return false;
    NodePtr base = deep_copy(*opening.type);
    for (std::size_t k = items.size(); k-- > 0;) {
        const bool first = k + 1 == items.size();
        NodePtr e = std::move(items[k]);
        NodePtr type = deep_copy(*base);
        ReadDeclarator rd;
        bool opens = false;
        if (e->kind == NodeKind::BinaryOp
            && e->punct_id == PunctuatorId::Assign
            && e->children.size() == 2) {
            rd.init = std::move(e->children[1]);
            NodePtr lhs = std::move(e->children[0]);
            e = std::move(lhs);
        }
        if (first && opening.form == DeclarationOpening::Operator) {
            const bool pointer = e->punct_id == PunctuatorId::Star;
            auto layer = node_at(pointer ? NodeKind::PointerType : NodeKind::ReferenceType, *e);
            if (!pointer) layer->punct_id = e->punct_id;
            layer->children.push_back(std::move(type));
            type = std::move(layer);
            NodePtr d = std::move(e->children[1]);
            e = std::move(d);
        } else {
            opens = first;
            if (first && opening.form == DeclarationOpening::List) {
                base = read_compared_list(e);
                if (!base) return false;
                type = deep_copy(*base);
                opens = false;
            }
        }
        if (!read_declarator(st, current, std::move(e), std::move(type),
                             opens, rd)) return false;
        NodePtr decl;
        if (rd.type->kind == NodeKind::FunctionType) {
            // `T (f)(U);` declares a function.
            if (rd.init) return false;
            decl = node_at(NodeKind::FuncDecl, stmt);
            decl->children.push_back(std::move(rd.type->children[0]));
            decl->children.push_back(std::move(rd.name));
            decl->children.push_back(std::move(rd.type->children[1]));
        } else {
            decl = node_at(NodeKind::VarDecl, stmt);
            decl->children.push_back(std::move(rd.type));
            decl->children.push_back(std::move(rd.name));
            if (rd.init) decl->children.push_back(std::move(rd.init));
        }
        decl->declaration_continues = k != 0;
        decls.push_back(std::move(decl));
    }
    return true;
}

// #2747 / #3132 / #2460 / #2555 — [stmt.ambig]/1: a statement that can be a
// declaration IS one. `S(s);`, `S (*p), t;`, `S (s)(42);`, `S(a)[2] = {…};`,
// `S& r{s};` and `S<E&(E)> f;` declare when `S` names a type, and are
// expressions when it names a function or an object. The parser has no
// lookup, so it folds them all as expressions (for a builtin type, which no
// expression can call or AND, its own rules decide). Here the name is looked up as of the
// statement; if it finds only types and every part of the expression reads
// as a declarator, the statement is rewritten into the declarations the
// parser builds without the parentheses, one per declarator. In a class the
// answer waits for the end of `build_scopes` (`stands_in_class`), and a class
// that may have an unknown member of that name keeps the expression
// (`unknown_member_may_hide`). Outside `build_scopes` there is nothing to decide:
// an instance is a copy of a pattern that was read already, and it is walked
// before its own later members are registered.
void reread_call_as_declaration(SymbolTable& st, const Node& parent,
                                std::size_t idx, Scope* current) {
    const Node* stmt = parent.children[idx].get();
    if (!stmt || stmt->kind != NodeKind::ExprStmt || stmt->children.size() != 1) {
        return;
    }
    const NodePtr* first = &stmt->children[0];
    const bool listed = *first && (*first)->kind == NodeKind::CommaExpr;
    while (*first && (*first)->kind == NodeKind::CommaExpr
           && !(*first)->children.empty()) {
        first = &(*first)->children[0];
    }
    const DeclarationOpening opening = declaration_opening(*first);
    if (opening.form == DeclarationOpening::None) return;
    // The init-statement of an `if` / `switch` / `for` holds one node.
    if (listed && parent.kind != NodeKind::Root
        && parent.kind != NodeKind::NamespaceBody
        && parent.kind != NodeKind::Block) return;
    if (!g_call_rereads) return;
    if (!g_call_rereads->complete && stands_in_class(current)) {
        g_call_rereads->pending.push_back({&parent, stmt, current});
        return;
    }
    if (!names_a_type_only(st, *opening.type, current)) return;

    // Try on a copy; the rewrite itself then MOVES the operands, so a node
    // the first walk bound to a scope keeps its identity.
    std::vector<NodePtr> decls;
    if (!read_declaration(st, current, deep_copy(*stmt->children[0]), *stmt,
                          decls)) return;
    decls.clear();
    Node& mut = const_cast<Node&>(parent);
    Node& old = *mut.children[idx];
    if (!read_declaration(st, current, std::move(old.children[0]), old,
                          decls)) return;
    for (std::size_t k = decls.size(); k-- > 1;) {
        mut.children.insert(mut.children.begin()
                                + static_cast<std::ptrdiff_t>(idx + 1),
                            std::move(decls[k]));
    }
    mut.children[idx] = std::move(decls[0]);
}

// #3274 — `typename T::type(x);`: the parser leaves the disambiguator as a
// loose `typename` keyword in front of the `T::type(x)` call statement it
// folded. The keyword makes the qualified name a type ([temp.res.general]/5),
// so [stmt.ambig]/1 reads the statement as the declaration of `x` without
// the lookup `reread_call_as_declaration` needs (the name is dependent and
// has nothing to find). Called at the keyword: on success the keyword goes
// and the declarations take its place, so the walk visits them next. A
// statement that cannot be a declaration (`typename T::type(x).f();`) is left
// alone.
void reread_typename_call_as_declaration(SymbolTable& st, const Node& parent,
                                         std::size_t idx, Scope* current) {
    if (parent.kind != NodeKind::Block || idx + 1 >= parent.children.size()) {
        return;
    }
    const Node* kw = parent.children[idx].get();
    if (!kw || kw->kind != NodeKind::TokenKw
        || kw->keyword_id != KeywordId::Typename) return;
    const Node* stmt = parent.children[idx + 1].get();
    if (!stmt || stmt->kind != NodeKind::ExprStmt || stmt->children.size() != 1) {
        return;
    }
    const NodePtr* first = &stmt->children[0];
    while (*first && (*first)->kind == NodeKind::CommaExpr
           && !(*first)->children.empty()) {
        first = &(*first)->children[0];
    }
    const DeclarationOpening opening = declaration_opening(*first);
    if ((opening.form != DeclarationOpening::Call && opening.form != DeclarationOpening::Operator)
        || !opening.type
        || !(opening.type->kind == NodeKind::QualifiedName
             // `typename T::template X<int>(b);` (#3295)
             || (opening.type->kind == NodeKind::TemplateId
                 && !opening.type->children.empty()
                 && opening.type->children[0]
                 && opening.type->children[0]->kind
                     == NodeKind::QualifiedName))) return;
    std::vector<NodePtr> decls;
    if (!read_declaration(st, current, deep_copy(*stmt->children[0]), *stmt,
                          decls)) return;
    decls.clear();
    Node& mut = const_cast<Node&>(parent);
    Node& old = *mut.children[idx + 1];
    if (!read_declaration(st, current, std::move(old.children[0]), old,
                          decls)) return;
    for (std::size_t k = decls.size(); k-- > 1;) {
        mut.children.insert(mut.children.begin()
                                + static_cast<std::ptrdiff_t>(idx + 2),
                            std::move(decls[k]));
    }
    mut.children[idx + 1] = std::move(decls[0]);
    mut.children.erase(mut.children.begin() + static_cast<std::ptrdiff_t>(idx));
}

// #3232 — the substatement of an `if` / `else`, `while`, `switch`, `do`,
// `for` or range-`for` is a statement too, so [stmt.ambig]/1 reads
// `if (x) S(x);` as the declaration of a local `x` of type `S` when `S`
// names a type; and that substatement implicitly defines a block scope
// of its own ([stmt.select.general]/2, [stmt.iter.general]/2), so the
// declaration neither leaks into nor collides with the statement's
// header. The parser folds
// the expression; when it opens a declaration whose type name lookup
// finds only types, wrap it in that Block here, before it is walked,
// and the Block's own walk rereads it like any statement of a block.
// A substatement that stays an expression (`if (x) f(x);`) is not
// touched.
void wrap_declaring_substatement(SymbolTable& st, const Node& parent,
                                 std::size_t idx, Scope* current) {
    if (idx >= parent.children.size()) return;
    const Node* stmt = parent.children[idx].get();
    const auto wrap = [&] {
        Node& mut = const_cast<Node&>(parent);
        auto block = node_at(NodeKind::Block, *stmt);
        block->children.push_back(std::move(mut.children[idx]));
        mut.children[idx] = std::move(block);
    };
    // `if (x) lbl: S x;`: the declaration behind the labels is in that scope too.
    if (stmt && stmt->kind == NodeKind::LabelStmt) {
        const Node* labeled = stmt;
        while (labeled && labeled->kind == NodeKind::LabelStmt && !labeled->children.empty())
            labeled = labeled->children.back().get();
        if (labeled && labeled->kind != NodeKind::Block && labeled->kind != NodeKind::LabelStmt
            && (labeled->kind != NodeKind::ExprStmt
                || (labeled->children.size() == 1
                    && declaration_opening(labeled->children[0]).form != DeclarationOpening::None))) wrap();
        return;
    }
    if (!stmt || stmt->kind != NodeKind::ExprStmt
        || stmt->children.size() != 1) {
        return;
    }
    const NodePtr* first = &stmt->children[0];
    while (*first && (*first)->kind == NodeKind::CommaExpr
           && !(*first)->children.empty()) {
        first = &(*first)->children[0];
    }
    const DeclarationOpening opening = declaration_opening(*first);
    if (opening.form == DeclarationOpening::None) return;
    // In a class — a member body, a hoisted closure's `operator()` — the
    // decision waits for the whole class, as `reread_call_as_declaration`'s
    // does: a later member may hide the type, and a closure is walked
    // before the block it was written in is known.
    if (g_call_rereads && !g_call_rereads->complete
        && stands_in_class(current)) {
        g_call_rereads->pending.push_back({&parent, stmt, current, true});
        return;
    }
    if (names_a_type_only(st, *opening.type, current)) wrap();
}

// #2919 — does every name in a type copied from `from_src` (where the
// function type was spelled) find the same declaration from `from_cls`
// (the class the member is declared in)? A name that means something
// else there (a member of the class, a nearer declaration) would rebind
// silently, so the copy is refused.
bool copied_names_mean_the_same(SymbolTable& st, const Node& t,
                                Scope* from_src, Scope* from_cls, int tu) {
    std::vector<std::string_view> path;
    if (t.kind == NodeKind::NameRef) {
        path.push_back(t.text);
    } else if (t.kind == NodeKind::QualifiedName && !t.children.empty()
               && t.children[0]) {
        if (t.children[0]->kind == NodeKind::NameRef) {
            path.push_back(t.children[0]->text);
        } else if (t.children[0]->kind != NodeKind::TemplateId) {
            return false;
        }
    }
    if (!path.empty()) {
        auto first = [&](Scope* from) -> const Declaration* {
            LookupRequest req;
            req.path = path;
            req.from_scope = from;
            req.kind = LookupKind::Ordinary;
            req.tu = tu;
            apply_global_qualifier(st, t, req);
            const LookupResult res = lookup(st, req);
            if (res.is_ambiguous || !res.found_any()) return nullptr;
            return res.candidates.front();
        };
        const Declaration* a = first(from_src);
        if (!a || a != first(from_cls)) return false;
        if (t.kind == NodeKind::NameRef) return true;
    }
    for (std::size_t k = 0; k < t.children.size(); ++k) {
        const Node* c = t.children[k].get();
        if (!c) continue;
        // A later component of a qualified name is a member of its
        // qualifier, not looked up on its own.
        if (t.kind == NodeKind::QualifiedName && k > 0
            && c->kind == NodeKind::NameRef) {
            continue;
        }
        if (!copied_names_mean_the_same(st, *c, from_src, from_cls, tu)) {
            return false;
        }
    }
    return true;
}

// #2919 — [dcl.fct]/16 (a typedef of function type may declare a
// function) and [class.mem.general]/4: a member declared with a FUNCTION
// type is a member FUNCTION, whether the type is spelled through
// `decltype(fn)` or a typedef / alias-declaration of function type —
// `struct F1 { decltype(fn) m; };` with `int fn(int);` declares
// `int m(int)`, which `int F1::m(int a) {…}` then defines. The parser has
// no lookup and reads such a declarator as a data member (a VarDecl),
// which has no byte layout. Here, in source order, before it is
// registered, a member VarDecl `T m;` (no initializer, no bit-field)
// whose `T` is
//   - `decltype(f)` where lookup finds exactly ONE non-template
//     namespace-scope function `f` (redeclarations of it agree), or
//   - a name that lookup finds as a typedef / alias (through at most
//     four alias hops) of an unqualified function type `R(P…)`
// is rewritten in place into the FuncDecl `R m(P…)`: the return type,
// the parameter TYPES (a parameter's name and default argument are not
// part of the type) and the non-throwing exception specification. A
// copied name that means something else from the class keeps the data
// member reading, as does anything else (an overload set — ill-formed
// under `decltype` —, a deduced return type, a pack, a cv- or ref-
// qualified function type).
// So does `F f;` in a namespace or a block, `scope`.
void reread_function_typed_declaration(SymbolTable& st, const Node& member,
                                       Scope* scope) {
    const Node* decl = &member;
    while (decl && decl->kind == NodeKind::DeclModifierList) {
        decl = decl->children.empty() ? nullptr : decl->children.back().get();
    }
    if (!decl || decl->kind != NodeKind::VarDecl || decl->children.size() != 2
        || !decl->children[0] || !decl->children[1]
        || decl->children[1]->kind != NodeKind::NameRef) {
        return;
    }
    const int tu = decl->tu_index;
    const Node& written = *decl->children[0];
    auto path_of = [](const Node& n, auto& path) {
        if (n.kind == NodeKind::NameRef) {
            path.push_back(n.text);
            return true;
        }
        if (n.kind != NodeKind::QualifiedName) return false;
        for (const auto& c : n.children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
            path.push_back(c->text);
        }
        return !path.empty();
    };
    auto find = [&](const Node& name, Scope* from) -> LookupResult {
        LookupRequest req;
        if (!path_of(name, req.path)) return LookupResult{};
        req.from_scope = from;
        req.kind = LookupKind::Ordinary;
        req.tu = tu;
        apply_global_qualifier(st, name, req);
        return lookup(st, req);
    };
    const Node* ret = nullptr;
    const Node* params = nullptr;
    bool is_noexcept = false;
    Scope* spelled_in = nullptr;
    if (written.kind == NodeKind::DecltypeExpr) {
        if (written.children.size() != 1 || !written.children[0]) return;
        const LookupResult res = find(*written.children[0], scope);
        if (res.is_ambiguous || res.candidates.empty()) return;
        const Declaration* fn = res.candidates.front();
        auto params_of = [](const Declaration* d) -> const Node* {
            if (!d || !d->ast_node || d->ast_node->children.size() < 3
                || !d->ast_node->children[2]
                || d->ast_node->children[2]->kind != NodeKind::ParamList) {
                return nullptr;
            }
            return d->ast_node->children[2].get();
        };
        for (const Declaration* d : res.candidates) {
            if (!d || d->kind != DeclKind::Function || d->is_template) return;
            if (d == fn) continue;
            // A redeclaration of the same function, not an overload set.
            const Node* a = params_of(fn);
            const Node* b = params_of(d);
            if (!a || !b || a->children.size() != b->children.size()) return;
            for (std::size_t k = 0; k < a->children.size(); ++k) {
                const Node* pa = a->children[k].get();
                const Node* pb = b->children[k].get();
                if (!pa || !pb || pa->children.empty() || pb->children.empty()
                    || !pa->children[0] || !pb->children[0]
                    || !types_equal(*pa->children[0], *pb->children[0])) {
                    return;
                }
            }
        }
        if (!fn->ast_node || !fn->owning_scope
            || (fn->owning_scope->kind != ScopeKind::Namespace
                && fn->owning_scope->kind != ScopeKind::Global)) {
            return;
        }
        const Node& f = *fn->ast_node;
        if ((f.kind != NodeKind::FuncDecl && f.kind != NodeKind::FuncDef)
            || f.children.size() < 3 || !f.children[0] || !f.children[2]
            || f.children[2]->kind != NodeKind::ParamList
            || f.keyword_id != KeywordId::Invalid || f.is_volatile_method
            || f.punct_id != PunctuatorId::Invalid) {
            return;
        }
        // Past the ParamList a FuncDecl carries a trailing clause (a
        // noexcept condition, a requires-clause, a contract) this copy
        // does not model; a FuncDef carries its body.
        if (f.children.size() > 3
            && (f.kind == NodeKind::FuncDecl || f.children.size() != 4
                || !f.children[3]
                || f.children[3]->kind != NodeKind::Block)) {
            return;
        }
        ret = f.children[0].get();
        params = f.children[2].get();
        is_noexcept = f.is_noexcept;
        spelled_in = fn->owning_scope;
    } else if (written.kind == NodeKind::NameRef
               || written.kind == NodeKind::QualifiedName) {
        const Node* name = &written;
        Scope* from = scope;
        for (int hop = 0; hop < 4 && name; ++hop) {
            const LookupResult res = find(*name, from);
            if (res.is_ambiguous || res.candidates.size() != 1) return;
            const Declaration* a = res.candidates.front();
            if (!a || !a->ast_node || !a->owning_scope) return;
            // `F f;` in `template <class F> struct H` beside `using F = int(int);`: the parameter hides the alias.
            if (hop == 0 && name->kind == NodeKind::NameRef
                && std::any_of(g_open_template_heads.begin(), g_open_template_heads.end(),
                               [&](const Scope* head) { return head->by_name.count(name->text) != 0; })) return;
            const Node& ad = *a->ast_node;
            const Node* tgt = nullptr;
            if (ad.kind == NodeKind::UsingAliasDecl && ad.children.size() == 2) {
                tgt = ad.children[1].get();
            } else if (ad.kind == NodeKind::TypedefDecl
                       && ad.children.size() == 2) {
                tgt = ad.children[0].get();
            }
            if (!tgt) return;   // a class, an enum, a template parameter …
            from = const_cast<Scope*>(a->owning_scope);
            if (tgt->kind == NodeKind::FunctionType) {
                if (tgt->children.size() != 2 || !tgt->children[0]
                    || !tgt->children[1]
                    || tgt->children[1]->kind != NodeKind::ParamList
                    || tgt->keyword_id != KeywordId::Invalid
                    || tgt->is_volatile_method
                    || tgt->punct_id != PunctuatorId::Invalid) {
                    return;
                }
                ret = tgt->children[0].get();
                params = tgt->children[1].get();
                is_noexcept = tgt->is_noexcept;
                spelled_in = from;
                break;
            }
            if (tgt->kind != NodeKind::NameRef
                && tgt->kind != NodeKind::QualifiedName) {
                return;
            }
            name = tgt;
        }
        if (!ret) return;
    } else {
        return;
    }
    // A deduced return type (`auto fn(int)`, `decltype(auto)`) is not
    // known yet; a trailing one is already folded into the slot.
    auto has_placeholder = [](const Node& n, auto& self) -> bool {
        if ((n.kind == NodeKind::BuiltinType
             && (n.keyword_id == KeywordId::Auto || n.text == "auto"))
            || n.kind == NodeKind::ConstrainedAutoType) {
            return true;
        }
        for (const auto& c : n.children) {
            if (c && self(*c, self)) return true;
        }
        return false;
    };
    if (has_placeholder(*ret, has_placeholder)) return;
    if (!copied_names_mean_the_same(st, *ret, spelled_in, scope, tu)) {
        return;
    }
    auto copy = std::make_unique<Node>();
    copy->kind = NodeKind::ParamList;
    copy->start_loc = written.start_loc;
    copy->end_loc = written.end_loc;
    copy->tu_index = decl->tu_index;
    copy->tu_order = decl->tu_order;
    for (const auto& pd : params->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl || pd->is_pack
            || pd->children.empty() || !pd->children[0]) {
            return;
        }
        const Node& pt = *pd->children[0];
        if (!copied_names_mean_the_same(st, pt, spelled_in, scope, tu)) {
            return;
        }
        auto p = std::make_unique<Node>();
        p->kind = NodeKind::ParamDecl;
        p->start_loc = pd->start_loc;
        p->end_loc = pd->end_loc;
        p->tu_index = decl->tu_index;
        p->tu_order = decl->tu_order;
        p->children.push_back(deep_copy(pt));
        copy->children.push_back(std::move(p));
    }
    Node& mut = const_cast<Node&>(*decl);
    mut.kind = NodeKind::FuncDecl;
    mut.children[0] = deep_copy(*ret);
    mut.children.push_back(std::move(copy));
    mut.is_noexcept = is_noexcept;
}

// The requirement-body being visited: its braces hold requirements, never
// declarations ([expr.prim.req.general]/1).
thread_local const Node* g_requirement_body = nullptr;

void visit_children(SymbolTable& st, const Node& node, Scope* current) {
    // [basic.scope.pdecl]/7: the smallest enclosing namespace or BLOCK.
    const bool ns_level = node.kind == NodeKind::Root
                          || node.kind == NodeKind::NamespaceBody
                          || (node.kind == NodeKind::Block && &node != g_requirement_body);
    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (node.kind == NodeKind::RequiresExpr && node.children[i]
            && node.children[i]->kind == NodeKind::Block) g_requirement_body = node.children[i].get();
        if (ns_level) {
            reread_typename_call_as_declaration(st, node, i, current);
            reread_value_paren_declarator(st, node, i, current);
            reread_cast_as_function_parameter(st, node, i, current);
            reread_call_as_declaration(st, node, i, current);
            if (node.children[i]) reread_function_typed_declaration(st, *node.children[i], current);
            const std::size_t before = node.children.size();
            declare_elaborated_classes(st, node, i, current);
            // Each synthesized forward declaration was inserted AT `i`
            // and already visited; skip past them to the declaration.
            i += node.children.size() - before;
        } else if (i == 1 && node.kind == NodeKind::LabelStmt) {
            // `lbl: T& r{x};` declares in the block of the label.
            reread_call_as_declaration(st, node, i, current);
        }
        visit(st, *node.children[i], current);
    }
}

// B3 (coroutines) — Tier 0 detection. Walks `body` and returns true
// when it contains any `co_await` / `co_yield` / `co_return`. Stops
// descent at the body of a `LambdaExpr` so a `co_yield` inside a nested lambda
// does NOT classify the enclosing function as a coroutine (the
// lambda's own `operator()` is a separate function whose body is
// lowered later under `lower_lambdas`).
//
// Also stops at unevaluated-operand contexts (`DecltypeExpr`,
// `NoexceptExpr`, `SizeofExpr`) — `co_*` inside those is ill-formed
// per [expr.await]/2, but we don't diagnose here; just don't
// misclassify the function.
bool body_has_co_construct(const Node& body) {
    switch (body.kind) {
        case NodeKind::CoAwaitExpr:
        case NodeKind::CoYieldExpr:
        case NodeKind::CoReturnStmt:
            return true;
        case NodeKind::LambdaExpr:
            return ast_helpers::any_capture_initializer(body, [](const NodePtr& e) { return body_has_co_construct(*e); });
        case NodeKind::DecltypeExpr:
        case NodeKind::NoexceptExpr:
        case NodeKind::SizeofExpr:
            return false;
        default:
            break;
    }
    for (const NodePtr& c : body.children) {
        if (c && body_has_co_construct(*c)) return true;
    }
    return false;
}

// Scope half of a function definition, shared by the ordinary and
// the out-of-line paths: make the Function scope under `parent`,
// bind it to the FuncDef node, register the parameters in it, and
// give the body its own Block scope. `parent` is the enclosing
// namespace/class scope for an in-line definition and the OWNER's
// scope for an out-of-line one.
// The scopes of the lambdas in `n`, a part of a function outside of its body: a default argument or
// the list of the member initializers.
void visit_lambdas(SymbolTable& st, const Node& n, Scope* scope) {
    if (n.kind == NodeKind::LambdaExpr) return visit(st, n, scope);
    for (const NodePtr& c : n.children)
        if (c) visit_lambdas(st, *c, scope);
}

void visit_lambdas_of_default_arguments(SymbolTable& st, const Node& params, Scope* scope) {
    for (const NodePtr& p : params.children)
        if (p && p->kind == NodeKind::ParamDecl && p->children.size() > 2 && p->children[2])
            visit_lambdas(st, *p->children[2], scope);
}

Scope* register_func_scope(SymbolTable& st, const Node& fd, Scope* parent) {
    Scope* func_scope = st.make_scope(ScopeKind::Function, parent, &fd);
    st.bind_node_scope(&fd, func_scope);

    // Parameters live in the function scope.
    if (fd.children.size() >= 3 && fd.children[2]->kind == NodeKind::ParamList) {
        for (const auto& pd : fd.children[2]->children) {
            if (pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.size() < 2) continue;
            const std::string_view pn = name_of(*pd->children[1], st);
            if (pn.empty()) continue;
            Declaration* p = st.make_declaration(pn, DeclKind::Variable,
                                                 func_scope, pd.get());
            p->location = pd->start_loc;
        }
        visit_lambdas_of_default_arguments(st, *fd.children[2], func_scope);
    }

    // Body — either a Block or a TryStmt for the function-try-block
    // form `int f() try { ... } catch (...) { ... }`. In the latter
    // case the TryStmt sits at the function-body slot instead of a
    // wrapping Block; we still need to recurse so the try-body's
    // Block and each CatchClause register their own scopes (handler
    // params end up unresolved otherwise).
    if (fd.children.size() >= 4) {
        const Node& body = *fd.children[3];
        if (body.kind == NodeKind::Block) {
            Scope* block_scope = st.make_scope(ScopeKind::Block, func_scope, &body);
            st.bind_node_scope(&body, block_scope);
            visit_children(st, body, block_scope);
        } else if (body.kind == NodeKind::TryStmt) {
            visit(st, body, func_scope);
        }
    }
    return func_scope;
}

// Resolve a `ns::…::C` name path to the scope it introduces. Returns
// null on an empty path or when the lookup doesn't land on exactly one
// scope-introducing declaration.
//
// `name_node` is the name the path was spelled from; it is passed so
// this request goes through the ONE `::`-qualifier helper (#1253) —
// `int ::C::get() {…}` must find the GLOBAL `C`, never an enclosing
// scope's.
Scope* scope_for_path(SymbolTable& st, std::vector<std::string_view> path,
                      Scope* parent, const Node& name_node) {
    if (path.empty()) return nullptr;
    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = parent;
    req.kind = LookupKind::Ordinary;
    // Under `--program`, from the TU that wrote the definition: another
    // TU's TU-local `P` (a typedef-name, an unnamed-namespace class) is
    // not the `P` of `int P::g() {…}`.
    req.tu = name_node.tu_index;
    apply_global_qualifier(st, name_node, req);
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return nullptr;
    for (const Declaration* d : res.candidates) {
        if (d && d->introduced_scope
            && (d->kind == DeclKind::Type
                || d->kind == DeclKind::Namespace)) {
            return d->introduced_scope;
        }
    }
    // #1922 — the LAST component names a typedef / alias of a class
    // (`typedef struct { int g(); } T; int T::g() {…}`, a class-scope
    // `using FF = F; int O::FF::g() {…}`): [class.mfct]/[dcl.meaning]
    // qualify through the class the alias denotes. An alias introduces
    // no scope, so peel it through the ONE alias-target predicate and
    // look its target up from the scope the alias is declared in. A
    // chain of aliases is followed, bounded; a target that is not a
    // path of plain names (a TemplateId, a builtin) stays null.
    for (const Declaration* d : res.candidates) {
        for (int hops = 0; d && hops < 8; ++hops) {
            if (d->kind != DeclKind::Type || !d->ast_node
                || !d->owning_scope) {
                break;
            }
            const Node* tgt = ast_helpers::alias_target_of(*d->ast_node);
            if (!tgt) break;
            std::vector<std::string_view> tpath;
            if (tgt->kind == NodeKind::NameRef) {
                tpath.push_back(tgt->text);
            } else if (tgt->kind == NodeKind::QualifiedName) {
                for (const auto& c : tgt->children) {
                    if (!c || c->kind != NodeKind::NameRef) {
                        tpath.clear();
                        break;
                    }
                    tpath.push_back(c->text);
                }
            }
            if (tpath.empty()) break;
            LookupRequest treq;
            treq.path = std::move(tpath);
            treq.from_scope = d->owning_scope;
            treq.kind = LookupKind::Ordinary;
            treq.tu = name_node.tu_index;
            apply_global_qualifier(st, *tgt, treq);
            LookupResult tres = lookup(st, treq);
            if (!tres.found_any() || tres.is_ambiguous) break;
            const Declaration* next = nullptr;
            for (const Declaration* t : tres.candidates) {
                if (t && t->kind == DeclKind::Type) {
                    if (t->introduced_scope) return t->introduced_scope;
                    if (!next) next = t;
                }
            }
            if (next == d) break;
            d = next;
        }
    }
    return nullptr;
}

// Resolve the qualifier of an out-of-line definition's
// `QualifiedName` (`C` in `int C::get() { … }`, `ns::C` in
// `int ns::C::get() { … }`) to the class/namespace scope the body
// should be nested in. Returns null when any component isn't a
// plain `NameRef` (a `TemplateId` qualifier is the class-template
// case, which `merge_out_of_line_template_members` splices instead)
// or the lookup doesn't land on a single scope-introducing
// declaration.
Scope* out_of_line_owner_scope(SymbolTable& st, const Node& qn,
                                Scope* parent) {
    if (qn.kind != NodeKind::QualifiedName || qn.children.size() < 2) {
        return nullptr;
    }
    std::vector<std::string_view> path;
    for (std::size_t i = 0; i + 1 < qn.children.size(); ++i) {
        const Node* c = qn.children[i].get();
        if (!c || c->kind != NodeKind::NameRef) return nullptr;
        path.push_back(c->text);
    }
    return scope_for_path(st, std::move(path), parent, qn);
}

// The class scope that the introduced scope `s` of a class or a class template is or holds.
Scope* class_scope_in(Scope* s) {
    if (!s || s->kind == ScopeKind::Class) return s;
    if (s->kind != ScopeKind::TemplateParams) return nullptr;
    Scope* cls = nullptr;
    for (Scope* c : s->children) {
        if (!c || c->kind != ScopeKind::Class) continue;
        if (cls) return nullptr;
        cls = c;
    }
    return cls;
}
// `owner` is what qualifies the member in `template <> int C<int>::f() {...}`: the scope of the
// template `C`. A name in the body is looked up in the class first ([class.member.lookup],
// [basic.lookup.unqual]/8); the instantiator binds a copy of the body to the members of the
// instance (`apply_member_specializations`). Null for a qualifier without template arguments, and
// for a member of the template itself, `template <class T> int C<T>::f() {...}`.
Scope* template_owner_scope(SymbolTable& st, const std::vector<const Node*>& owner, Scope* parent) {
    if (g_open_template_heads.empty() || !g_open_template_heads.front()->by_name.empty()) return nullptr;
    std::vector<std::string_view> path;
    Scope* cls = nullptr;
    for (const Node* c : owner) {
        const bool id = c && c->kind == NodeKind::TemplateId;
        if (id) c = c->children.empty() ? nullptr : c->children[0].get();
        if (c && c->kind == NodeKind::QualifiedName && !cls) {           // `n::C<int>`
            for (const auto& part : c->children) {
                if (!part || part->kind != NodeKind::NameRef) return nullptr;
                path.push_back(part->text);
            }
        } else if (!c || c->kind != NodeKind::NameRef) {
            return nullptr;
        } else if (cls) {                                                // a class of the template
            const auto* found = cls->find_direct(c->text);
            Scope* inner = nullptr;
            for (const Declaration* d : found ? *found : std::vector<Declaration*>{})
                if (d && d->kind == DeclKind::Type && d->introduced_scope) inner = d->introduced_scope;
            cls = class_scope_in(inner);
            if (!cls) return nullptr;
        } else {
            path.push_back(c->text);
        }
        if (id && !cls) {
            cls = class_scope_in(scope_for_path(st, path, parent, *owner.front()));
            if (!cls) return nullptr;
        }
    }
    return cls;
}
// The same for the name of the member, `C<int>::f`.
Scope* template_owner_scope(SymbolTable& st, const Node& name, Scope* parent) {
    std::vector<const Node*> owner;
    if (name.kind != NodeKind::QualifiedName) return nullptr;
    for (std::size_t i = 0; i + 1 < name.children.size(); ++i) owner.push_back(name.children[i].get());
    return owner.empty() ? nullptr : template_owner_scope(st, owner, parent);
}

// FuncDef children = (ReturnType, Name, ParamList, [Block]).
// If `Name` is a `QualifiedName` this is an out-of-line definition —
// it doesn't add a fresh declaration to `parent`; it should bind to
// the in-class declaration (deferred). We still walk the body so any
// shape inside gets visited cleanly.
// #1124 — defined below, next to the template-decl wiring that was
// its only caller: a trailing requires-clause is a property of the
// DECLARATOR, so it belongs to a non-template declaration too.
const Node* trailing_requires_clause_of(const Node& wrapped);

// #2150 r3 — a function declarator whose name is QUALIFIED binds to no
// Declaration of its own; record it by its leaf name so the defaults it
// adds ([dcl.fct.default]/4,6) are not invisible to a proof that reads
// the redeclarations (overload_proofs.cpp `merged_param_count_min`).
void note_qualified_function_declarator(SymbolTable& st, const Node& fd,
                                        Scope* parent) {
    const Node* const name = ast_helpers::child_at(fd, fd.kind == NodeKind::CtorDef ? 0 : 1);
    if (!name) return;
    const Node& name_node = *name;
    if (name_node.kind != NodeKind::QualifiedName
        || name_node.children.empty() || !name_node.children.back()) {
        return;
    }
    const Node& leaf = *name_node.children.back();
    if (leaf.kind == NodeKind::NameRef) {
        st.note_out_of_line_function(
            leaf.text, &fd, out_of_line_owner_scope(st, name_node, parent));
    }
}

void register_func_def(SymbolTable& st, const Node& fd, Scope* parent) {
    if (fd.children.size() < 2) return;
    const Node& name_node = *fd.children[1];
    const std::string_view nm = name_of(name_node, st);
    if (nm.empty()) {
        note_qualified_function_declarator(st, fd, parent);
        // Out-of-line (`int C::get() { return v_; }`) — no fresh
        // declaration in `parent`, but the body still needs a
        // Function scope nested in the OWNER's scope, otherwise
        // unqualified member names inside it have nothing to look
        // up through: the IR lowerer reads `scope_for(&fd)` and
        // lowered every body expression to a `Placeholder "no
        // enclosing scope"` when that came back null.
        Scope* owner = out_of_line_owner_scope(st, name_node, parent);
        if (!owner) owner = template_owner_scope(st, name_node, parent);
        if (owner) {
            register_func_scope(st, fd, owner);
            return;
        }
        // Unresolvable qualifier — keep the old behaviour so the
        // shapes we still can't bind (TemplateId qualifiers) don't
        // regress: walk the body under `parent` so locals don't leak.
        if (fd.children.size() >= 4
            && fd.children[3]->kind == NodeKind::Block) {
            visit_children(st, *fd.children[3], parent);
        }
        return;
    }

    Declaration* decl = st.make_declaration(nm, DeclKind::Function,
                                            parent, &fd);
    if (scope_pred::is_namespace_like(parent)) {
        decl->has_c_language_linkage = g_c_language_linkage;
        decl->has_internal_linkage = g_internal_linkage;
        if (decl->has_c_language_linkage) parent->c_linkage_declarations.push_back(decl);
    }
    decl->location = fd.start_loc;
    decl->is_noexcept = fd.is_noexcept;
    decl->is_static_member = parent && parent->kind == ScopeKind::Class
                             && ast_helpers::is_static_without_the_keyword(fd);
    if (ast_helpers::has_explicit_object_parameter(fd)) st.note_explicit_object_function();
    // #1124 — a NON-template function can carry a trailing
    // requires-clause: it is what a constrained member of a class
    // TEMPLATE turns into once the class is instantiated
    // (`constexpr iterator end() const requires (!same_as<Bound,
    // unreachable_sentinel_t>)` in `repeat_view`). Only the
    // TemplateDecl path wired the constraint, so in the instance
    // the clause was dropped on the floor: the constrained and the
    // unconstrained `end()` became two indistinguishable
    // user-written candidates, `pick_best` had no tie-break for
    // them and the call resolved to NOTHING.
    decl->trailing_constraint_holder = trailing_requires_clause_of(fd);
    // C++26 reflection — Tier 5 modifier predicates read these:
    // method cv-qualifier (`void f() const`) is stored on the
    // FuncDef node's keyword_id slot; `final` rides on `is_final`.
    // Pure-virtual (`= 0`) is `is_pure_virtual`. `override` was
    // parsed but not stored — see follow-on if needed.
    if (fd.keyword_id == KeywordId::Const) {
        decl->is_const_method = true;
    }
    decl->is_final_member = fd.is_final;
    decl->is_pure_virtual = fd.is_pure_virtual;
    decl->is_deleted = fd.is_deleted;
    decl->deleted_reason = fd.deleted_reason;
    // B3 Tier 0: classify as coroutine when the body holds any
    // `co_*` construct (lambdas excluded). Promise type resolution
    // is a separate pass that runs after instantiation.
    if (fd.children.size() >= 4) {
        const Node& body = *fd.children[3];
        if (body_has_co_construct(body)) decl->is_coroutine = true;
    }

    Scope* func_scope = register_func_scope(st, fd, parent);
    decl->introduced_scope = func_scope;

    // C2 / P2900 — process trailing ContractClause children. Each
    // pre/post clause's cond expression is walked under a scope
    // where parameters and (for `post(r: ...)`) the result-name
    // resolve. `post(r: ...)` clauses introduce `r` as a Declaration
    // typed as the function's return type into a synthetic scope
    // chained off `func_scope`.
    for (std::size_t ci = 4; ci < fd.children.size(); ++ci) {
        const Node* c = fd.children[ci].get();
        if (!c || c->kind != NodeKind::ContractClause) continue;
        decl->contract_clauses.push_back(c);
        Scope* clause_scope = func_scope;
        // Result-name form: 2 children (NameRef name, Expr cond).
        if (c->children.size() == 2 && c->children[0]
            && c->children[0]->kind == NodeKind::NameRef) {
            if (!decl->contract_post_scope) {
                decl->contract_post_scope =
                    st.make_scope(ScopeKind::Block, func_scope, c);
            }
            clause_scope = decl->contract_post_scope;
            const std::string_view rn = c->children[0]->text;
            if (!rn.empty()) {
                Declaration* r = st.make_declaration(
                    rn, DeclKind::Variable, clause_scope,
                    c->children[0].get());
                r->location = c->children[0]->start_loc;
            }
        }
        // Walk the cond expression in `clause_scope`. The cond is
        // the LAST child of the clause (index 0 for anonymous, 1
        // for the result-name form).
        const Node* cond = c->children.back().get();
        if (cond) {
            st.bind_node_scope(cond, clause_scope);
            visit(st, *cond, clause_scope);
        }
    }
}

// The scope of the parameters `params` of a declaration without a body, for its trailing requires-clause or its
// exception specification `clause`, where that names one of them ([basic.scope.param]): the scope of `node`.
// `register_template_decl` puts it under the template's.
void scope_clause_of_declaration(SymbolTable& st, const Node* clause, const Node& params, Scope* parent, const Node* node) {
    if (!clause || params.kind != NodeKind::ParamList) return;
    const auto declares = [](const NodePtr& p, std::string_view name) {
        return p && p->kind == NodeKind::ParamDecl && p->children.size() > 1 && p->children[1]
            && p->children[1]->kind == NodeKind::NameRef && !name.empty() && p->children[1]->text == name;
    };
    const std::function<bool(const Node&)> names_one = [&](const Node& n) {
        return (n.kind == NodeKind::NameRef && std::any_of(params.children.begin(), params.children.end(),
                    [&](const NodePtr& p) { return declares(p, n.text); }))
            || std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && names_one(*c); });
    };
    if (!names_one(*clause)) return;
    Scope* const scope = st.make_scope(ScopeKind::Function, parent, node);
    st.bind_node_scope(node, scope);
    for (const NodePtr& p : params.children)
        if (p && p->children.size() > 1 && p->children[1] && declares(p, p->children[1]->text))
            st.make_declaration(p->children[1]->text, DeclKind::Variable, scope, p.get())->location = p->start_loc;
}

// FuncDecl children = (ReturnType, Name, ParamList). No body — just
// register the declaration. Lookup uses this for forward declarations
// and method declarations inside a ClassBody.
void register_func_decl(SymbolTable& st, const Node& fd, Scope* parent) {
    if (fd.children.size() < 2) return;
    const std::string_view nm = name_of(*fd.children[1], st);
    if (nm.empty()) {
        note_qualified_function_declarator(st, fd, parent);
        return;
    }
    Declaration* decl = st.make_declaration(nm, DeclKind::Function,
                                            parent, &fd);
    if (scope_pred::is_namespace_like(parent)) {
        decl->has_c_language_linkage = g_c_language_linkage;
        decl->has_internal_linkage = g_internal_linkage;
        if (decl->has_c_language_linkage) parent->c_linkage_declarations.push_back(decl);
    }
    decl->location = fd.start_loc;
    decl->is_noexcept = fd.is_noexcept;
    decl->is_static_member = parent && parent->kind == ScopeKind::Class
                             && ast_helpers::is_static_without_the_keyword(fd);
    if (ast_helpers::has_explicit_object_parameter(fd)) st.note_explicit_object_function();
    decl->trailing_constraint_holder = trailing_requires_clause_of(fd);   // #1124, as above
    if (fd.children.size() > 2 && fd.children[2]) {
        visit_lambdas_of_default_arguments(st, *fd.children[2], parent);
        scope_clause_of_declaration(st, decl->trailing_constraint_holder, *fd.children[2], parent, decl->trailing_constraint_holder);
        scope_clause_of_declaration(st, semantics::exception_spec_of(fd), *fd.children[2], parent, &fd);
    }
    if (fd.keyword_id == KeywordId::Const) {
        decl->is_const_method = true;
    }
    decl->is_final_member = fd.is_final;
    decl->is_pure_virtual = fd.is_pure_virtual;
    decl->is_deleted = fd.is_deleted;
    decl->deleted_reason = fd.deleted_reason;
    // No body scope to bind — but a Function-shaped scope is useful as
    // an anchor for future param-lookup inside the declaration. Skip
    // it for now; the declaration itself is enough.

    // C2 / P2900 — collect ContractClause children. A FuncDecl has
    // no body so the only consumers are downstream phases that
    // process clauses on the matching definition; we still record
    // them here so reflection / diagnostics can see them when the
    // decl is the only thing in the TU. Resolution of the cond is
    // deferred — without a body scope, parameter lookup would need
    // a synthetic function scope which we don't build for FuncDecls.
    for (const auto& c : fd.children) {
        if (c && c->kind == NodeKind::ContractClause) {
            decl->contract_clauses.push_back(c.get());
        }
    }
}

// Constructors and destructors. They're functions (kind=Function); the
// names are special — for ctor the NameRef is the class's own name,
// for dtor the dump renders as `~Class`. We use `name_of` on the
// inner NameRef when possible.
void register_ctor_or_dtor(SymbolTable& st, const Node& cd, Scope* parent,
                            bool is_dtor) {
    if (cd.children.empty()) return;
    // Out-of-line definition — `S::S(...) { … }` at namespace scope,
    // where the in-class form carries a bare `NameRef`. `name_of` on a
    // `QualifiedName` is empty, so this used to fall out below and the
    // definition got NO scope at all: params were never declared and
    // every member name in the body lowered to a Placeholder. Same
    // treatment `register_func_def` gives `int C::get() { … }` — no
    // fresh declaration (the in-class `S(...);` already made one), a
    // Function scope nested in the OWNER's scope so unqualified member
    // names resolve. #548.
    Declaration* decl = nullptr;
    if (cd.children[0]->kind == NodeKind::QualifiedName) {
        Scope* owner = out_of_line_owner_scope(st, *cd.children[0], parent);
        if (!owner) owner = template_owner_scope(st, *cd.children[0], parent);
        if (!owner) return;   // qualifier we can't resolve — as before
        parent = owner;
    } else {
        const std::string_view nm = name_of(*cd.children[0], st);
        if (nm.empty()) return;
        // Decorate dtor name with a leading '~' would require building a
        // string; we skip that and rely on the kind context. The name
        // string view points to the class identifier in source either way.
        decl = st.make_declaration(nm, DeclKind::Function, parent, &cd);
        decl->location = cd.start_loc;
        decl->trailing_constraint_holder = trailing_requires_clause_of(cd);
        if (cd.kind == NodeKind::CtorDecl && cd.children.size() > 1 && cd.children[1]) {
            visit_lambdas_of_default_arguments(st, *cd.children[1], parent);
            scope_clause_of_declaration(st, decl->trailing_constraint_holder, *cd.children[1], parent, decl->trailing_constraint_holder);
            scope_clause_of_declaration(st, semantics::exception_spec_of(cd), *cd.children[1], parent, &cd);
        }
        decl->is_noexcept = cd.is_noexcept;
        decl->is_deleted = cd.is_deleted;
        decl->deleted_reason = cd.deleted_reason;
    }
    // Function scope (for params, body) — only meaningful for defs.
    if (cd.kind == NodeKind::CtorDef || cd.kind == NodeKind::DtorDef) {
        Scope* func_scope = st.make_scope(ScopeKind::Function, parent, &cd);
        if (decl) decl->introduced_scope = func_scope;
        st.bind_node_scope(&cd, func_scope);
        note_qualified_function_declarator(st, cd, parent);
        // ParamList for ctor lives in children[1]; for dtor there is
        // none (dtor takes no params).
        if (!is_dtor && cd.children.size() >= 2
            && cd.children[1]->kind == NodeKind::ParamList) {
            for (const auto& pd : cd.children[1]->children) {
                if (pd->kind != NodeKind::ParamDecl) continue;
                if (pd->children.size() < 2) continue;
                const std::string_view pn = name_of(*pd->children[1], st);
                if (pn.empty()) continue;
                Declaration* p = st.make_declaration(pn, DeclKind::Variable,
                                                     func_scope, pd.get());
                p->location = pd->start_loc;
            }
            visit_lambdas_of_default_arguments(st, *cd.children[1], func_scope);
        }
        for (const NodePtr& c : cd.children)
            if (c && c->kind == NodeKind::MemInitList) visit_lambdas(st, *c, func_scope);
        // Body block — last child of a constructor, children[1] of a
        // destructor, whose written `noexcept(cond)` follows the body
        // (#3205). A ctor function-try-block
        // (`W(int v) try : m(v) {} catch (...) {}`) puts a TryStmt in
        // the body slot instead, exactly as the FuncDef form does;
        // recurse so the try-body's Block and each CatchClause get
        // their own scopes, or the handler param stays unresolved.
        // #568 stage D.
        const std::size_t body_idx =
            is_dtor && cd.children.size() > 1 ? 1 : cd.children.size() - 1;
        const Node& body = *cd.children[body_idx];
        if (body.kind == NodeKind::Block) {
            Scope* block_scope = st.make_scope(ScopeKind::Block, func_scope, &body);
            st.bind_node_scope(&body, block_scope);
            visit_children(st, body, block_scope);
        } else if (body.kind == NodeKind::TryStmt) {
            visit(st, body, func_scope);
        }
    }
}

// #1283 gap 4i — a base spelled through a type ALIAS (`using BaseD =
// Base<double>; template <class T> struct V : BaseD {…};`, and the
// `typedef` / alias-template / alias-of-alias spellings of the same)
// resolves to the ALIAS Declaration, which carries no class scope and
// no bases of its own. `decl->bases` then holds a node the base graph
// cannot walk THROUGH: `collect_from_bases` (lookup.cpp) found no
// inherited member and `try_member_operator`'s `collect_member_fns`
// (overload_operators.cpp) no inherited operator, so `va.at(1)` / `va[1]` pinned
// NO Declaration at all — and with `expr.resolved_decl` null, the
// CB-72 / #1283-gap-4d return-type mapping in deduce_members.cpp
// (`substitute_member_ret`) was never even called. `auto& av = va[1];`
// stayed undeduced and lowered to a half-typed `(Reference ?)`, which
// happened to carry the reference BIT and therefore still ran — until
// C2 stage (c) turns that half-type into an honest refusal.
//
// So chase the alias to the class it NAMES and record THAT, which is
// exactly the Declaration a direct spelling of the same base records
// (CB-211: the PRIMARY template for `Base<double>`); everything that
// reads `bases` — name lookup, member-operator dispatch,
// `is_derived_from` — then behaves as if the base had been written
// out. Bounded to 4 hops like the alias loops in `try_member_operator`
// / `resolve_member_call`, and each hop is resolved from the ALIAS's
// OWN scope, because an alias target is spelled where the alias was
// declared (`using string = basic_string<…>` inside `std`).
//
// Deliberately narrow: only a Declaration that has NO scope of its own
// and whose ast_node is an alias is followed, and a target that is not
// a plain type NAME (a pointer, an array, a decltype) is left alone —
// such a base is ill-formed anyway and guessing would be worse than
// today's dead end.
Declaration* peel_alias_base(SymbolTable& st, Declaration* base) {
    for (int hop = 0; base && hop < 4; ++hop) {
        const Node* ad = base->ast_node;
        if (!ad) break;
        // Only an ALIAS is followed — a class / enum Declaration is
        // already the answer. (An alias TEMPLATE carries a parameter
        // scope of its own, so `introduced_scope` is not the test.)
        const Node* tgt = nullptr;
        if (ad->kind == NodeKind::UsingAliasDecl && ad->children.size() >= 2) {
            tgt = ad->children[1].get();
        } else if (ad->kind == NodeKind::TypedefDecl && !ad->children.empty()) {
            tgt = ad->children[0].get();
        }
        if (!tgt) break;
        // `using CB = const Base<double>;` — the cv-qualifier is not
        // part of the base's identity here (a cv-qualified base is
        // ill-formed), so look through it to the name.
        while (tgt && tgt->kind == NodeKind::QualifiedType
               && !tgt->children.empty()) {
            tgt = tgt->children[0].get();
        }
        if (!tgt) break;
        // The name path, exactly as the base-specifier handler below
        // extracts it: a bare NameRef, a QualifiedName of NameRefs, or
        // a TemplateId reduced to its head (CB-211 — the ARGUMENTS are
        // recovered later, from the BaseSpec node, by
        // `instantiated_base_scope` / `owner_base_specialization`).
        const Node* name_n = tgt;
        if (name_n->kind == NodeKind::TemplateId && !name_n->children.empty()
            && name_n->children[0]) {
            name_n = name_n->children[0].get();
        }
        std::vector<std::string_view> path;
        if (name_n->kind == NodeKind::NameRef) {
            path.push_back(name_n->text);
        } else if (name_n->kind == NodeKind::QualifiedName) {
            for (const auto& part : name_n->children) {
                if (!part || part->kind != NodeKind::NameRef) {
                    path.clear();
                    break;
                }
                path.push_back(part->text);
            }
        }
        if (path.empty()) break;
        LookupRequest req;
        req.path = std::move(path);
        req.from_scope = base->owning_scope;
        req.kind = LookupKind::Ordinary;
        if (!req.from_scope) break;
        LookupResult res = lookup(st, req);
        if (!res.found_any() || res.is_ambiguous) break;
        Declaration* next = nullptr;
        for (const Declaration* d : res.candidates) {
            if (d && d->kind == DeclKind::Type) {
                next = const_cast<Declaration*>(d);
                break;
            }
        }
        if (!next || next == base) break;
        base = next;
    }
    return base;
}

// #3222 — the class, not a template of one, that a base specifier written in
// `at` names through an alias: `Id<B>` for `template <class T> using Id = T;`,
// `E<int>::type` for a class template `E` that has no specialization. Null when
// that is not certain.
Declaration* class_named_by_alias(SymbolTable& st, const Node& written, Scope* at,
                                  int depth = 0) {
    if (depth > 8) return nullptr;
    const Node* n = &written;
    while (n->kind == NodeKind::QualifiedType && !n->children.empty()) n = n->children[0].get();
    auto type_of = [&](const Node& name, Scope* from) -> Declaration* {
        LookupRequest req;
        if (name.kind == NodeKind::NameRef) {
            if (name.resolved_decl) return const_cast<Declaration*>(name.resolved_decl);
            req.path = {name.text};
        } else if (name.kind == NodeKind::QualifiedName) {
            for (const auto& part : name.children) {
                if (!part || part->kind != NodeKind::NameRef) return nullptr;
                req.path.push_back(part->text);
            }
        }
        if (req.path.empty()) return nullptr;
        req.from_scope = from;
        apply_global_qualifier(st, name, req);
        const LookupResult res = lookup(st, req);
        if (res.is_ambiguous) return nullptr;
        Declaration* type = nullptr;
        for (const Declaration* d : res.candidates) {
            if (d->kind != DeclKind::Type) continue;
            if (type) return nullptr;
            type = const_cast<Declaration*>(d);
        }
        return type;
    };
    // `target` of the template `of` for the instance `id`.
    auto through = [&](const Declaration& of, const Node& target, const Node& id) {
        NodePtr instance = deep_copy(id);
        pin_type_names(st, *instance, at);
        const NodePtr type = type_in_instance(target, *instance, of, st.target_info());
        return type ? class_named_by_alias(st, *type, of.introduced_scope, depth + 1) : nullptr;
    };
    if (n->kind == NodeKind::TemplateId && !n->children.empty() && n->children[0]) {
        const Declaration* of = type_of(*n->children[0], at);
        if (!of || !of->template_decl_node || !of->ast_node) return nullptr;
        const Node* target = ast_helpers::alias_target_of(*of->ast_node);
        return target ? through(*of, *target, *n) : nullptr;
    }
    if (n->kind == NodeKind::QualifiedName && n->children.size() == 2 && n->children[0]
        && n->children[0]->kind == NodeKind::TemplateId && n->children[0]->children[0]
        && n->children[1] && n->children[1]->kind == NodeKind::NameRef) {
        const Declaration* of = type_of(*n->children[0]->children[0], at);
        Scope* body = of && of->template_decl_node
            ? scope_pred::class_body_of_template_params(of->introduced_scope) : nullptr;
        const auto* own = body ? body->find_direct(n->children[1]->text) : nullptr;
        if (!own || own->size() != 1 || own->front()->kind != DeclKind::Type
            || own->front()->template_decl_node || !own->front()->ast_node
            || !st.specializations_of(of).empty()) return nullptr;
        const Node* target = ast_helpers::alias_target_of(*own->front()->ast_node);
        return target ? through(*of, *target, *n->children[0]) : nullptr;
    }
    Declaration* d = type_of(*n, at);
    if (!d || d->template_decl_node || !d->ast_node) return nullptr;
    if (const Node* target = ast_helpers::alias_target_of(*d->ast_node))
        return class_named_by_alias(st, *target, d->owning_scope, depth + 1);
    return d->ast_node->kind == NodeKind::ClassDecl && d->introduced_scope ? d : nullptr;
}

// `struct D : private B`: the members of `B` are not public members of `D`. `cls.bases` has a
// slot for every base specifier.
void note_members_of_non_public_bases(SymbolTable& st, const Node& sd, const Declaration& cls) {
    std::size_t slot = 0;
    const auto one = [&](const Node& spec) {
        const Declaration* const base = slot < cls.bases.size() ? cls.bases[slot] : nullptr;
        ++slot;
        const bool written = spec.keyword_id == KeywordId::Private || spec.keyword_id == KeywordId::Protected;
        if (!written && (sd.keyword_id != KeywordId::Class || spec.keyword_id == KeywordId::Public)) return;
        const Scope* const members = base && !base->is_template && base->bases.empty()
            ? base->introduced_scope : nullptr;
        if (!members || members->kind != ScopeKind::Class) return st.note_unread_non_public_base();
        for (const auto& [name, _] : members->by_name) st.note_non_public_member(name);
    };
    for (const NodePtr& c : sd.children) {
        if (c->kind == NodeKind::BaseSpec) one(*c);
        if (c->kind == NodeKind::BaseSpecList)
            for (const NodePtr& b : c->children)
                if (b->kind == NodeKind::BaseSpec) one(*b);
    }
}

// Walks the ClassBody of the class `sd`, declared by `decl`, so that member declarations land in
// `class_scope`. It is sequential rather than `visit_children`, for it keeps the access level
// that `public:` / `private:` / `protected:` set and gives it to each member's Declaration. At
// first it is public in a `struct` / `union` and private in a `class` ([class.access.general]).
void visit_class_body(SymbolTable& st, const Node& sd, const Declaration& decl, Scope* class_scope) {
    note_members_of_non_public_bases(st, sd, decl);
    Declaration::Access current_access = Declaration::Access::Public;
    if (sd.keyword_id == KeywordId::Class) {
        current_access = Declaration::Access::Private;
    }
    for (const auto& c : sd.children) {
        if (c->kind != NodeKind::ClassBody) continue;
        for (const auto& member : c->children) {
            if (!member) continue;
            if (member->kind == NodeKind::AccessSpec) {
                switch (member->keyword_id) {
                    case KeywordId::Public:
                        current_access = Declaration::Access::Public; break;
                    case KeywordId::Private:
                        current_access = Declaration::Access::Private; break;
                    case KeywordId::Protected:
                        current_access = Declaration::Access::Protected; break;
                    default: break;
                }
                continue;
            }
            // Visit the member. Whatever Declaration(s) it registers
            // land in `class_scope->by_name`; walk back from
            // ast_node to apply the current access. For chained
            // DeclModifierList wrappers (`static inline …`) the
            // inner registers the Declaration; we find it via
            // member's ast_node by chasing through wrappers.
            // #2919 — a member of function type is a member function.
            reread_function_typed_declaration(st, *member, class_scope);
            const Node* registration_target = member.get();
            // Strip DeclModifierList wrappers — the inner declaration
            // is what carries the Declaration's `ast_node`. Stop at
            // the inner-most non-modifier-list node.
            while (registration_target
                   && registration_target->kind == NodeKind::DeclModifierList
                   && !registration_target->children.empty()) {
                registration_target =
                    registration_target->children.back().get();
            }
            visit(st, *member, class_scope);
            // `using B::f;`, read by `using_declaration_access`.
            if (current_access != Declaration::Access::Public && member->kind == NodeKind::UsingDecl
                && !member->children.empty() && member->children[0] && !member->children[0]->children.empty()) {
                const Node* const leaf = member->children[0]->children.back().get();
                if (leaf && !leaf->text.empty()) st.note_non_public_member(st.intern(leaf->text));
            }
            if (current_access != Declaration::Access::Unspecified
                && registration_target) {
                // An unscoped enumeration's enumerators are members too.
                const auto declares_enumerator = [&](const Declaration& d) {
                    return d.kind == DeclKind::Enumerator
                        && registration_target->kind == NodeKind::EnumDecl
                        && std::any_of(registration_target->children.begin(),
                                       registration_target->children.end(),
                                       [&](const NodePtr& c) { return c.get() == d.ast_node; });
                };
                for (auto& [_, decls] : class_scope->by_name) {
                    for (Declaration* d : decls) {
                        // #2237 — a member TEMPLATE registers its
                        // Declaration on the wrapped FuncDef/ClassDecl;
                        // the TemplateDecl is the class-body member.
                        if (d->ast_node == registration_target
                            || declares_enumerator(*d)
                            || (d->template_decl_node
                                && d->template_decl_node
                                       == registration_target)) {
                            d->access = current_access;
                            if (current_access != Declaration::Access::Public) st.note_non_public_member(d->name);
                        }
                    }
                }
            }
        }
        break;
    }
}

// Resolve direct base classes via ordinary lookup in the class's
// enclosing scope. We populate `decl->bases` with the resolved
// Declarations so `is_derived_from` can walk the graph for B5
// catch matching and overload-resolution derived-to-base
// conversions. Unresolvable bases (forward decls, dependent
// templates, names this walk cannot spell) leave a null slot —
// callers must skip them; there is exactly one slot per BaseSpec, and one
// for a pack of them.
void record_base_classes(SymbolTable& st, const Node& sd, Declaration* decl, Scope* parent) {
    for (const auto& c : sd.children) {
        if (c->kind != NodeKind::BaseSpec
            && c->kind != NodeKind::BaseSpecList) continue;
        auto handle = [&](const Node& bs) {
            // H6 r2 — ONE slot per BaseSpec, by construction: a base
            // this walk cannot name (a qualified name through a
            // template-id, `W<int>::V`; a decltype; an empty spec)
            // takes the same null slot as an unresolvable one, so
            // `bases[i]` stays the i-th BaseSpec and every reader that
            // zips the two (member lookup's virtual flags, reflection's
            // access / virtual bits) keeps them. A reader treats a null
            // slot as UNKNOWN, never as absent.
            auto unnamed = [&] {
                decl->bases.push_back(bs.children.empty() || !bs.children[0]
                    || target_mentions_dependent(*bs.children[0], parent)
                    ? nullptr : class_named_by_alias(st, *bs.children[0], parent));
                if (!decl->bases.back()) st.classes_with_unnamed_base.push_back(decl);
            };
            if (bs.children.empty()) { unnamed(); return; }
            const Node& name = *bs.children[0];
            std::vector<std::string_view> path;
            if (name.kind == NodeKind::NameRef) {
                path.push_back(name.text);
            } else if (name.kind == NodeKind::QualifiedName) {
                for (const auto& part : name.children) {
                    if (part->kind != NodeKind::NameRef) { path.clear(); break; }
                    path.push_back(part->text);
                }
            } else if (name.kind == NodeKind::TemplateId
                       && !name.children.empty()
                       && name.children[0]) {
                // CB-211: CRTP base `Derived : Base<Args>` — record
                // the primary template's Declaration as the base
                // for ADL / hidden-friend reachability. The IR-side
                // `resolve_class_decl` upgrades this to the
                // instantiated Class via the registry at lowering
                // time. The TemplateId head can be a bare NameRef
                // (`Base<…>`) or a QualifiedName (`ns::Base<…>`).
                const Node& head = *name.children[0];
                if (head.kind == NodeKind::NameRef) {
                    path.push_back(head.text);
                } else if (head.kind == NodeKind::QualifiedName) {
                    for (const auto& part : head.children) {
                        if (part->kind != NodeKind::NameRef) {
                            path.clear();
                            break;
                        }
                        path.push_back(part->text);
                    }
                }
            } else {
                unnamed();
                return;
            }
            if (path.empty()) { unnamed(); return; }
            LookupRequest req;
            req.path = std::move(path);
            req.from_scope = parent;
            req.kind = LookupKind::Ordinary;
            // #1253: `struct Outer { struct B{}; struct D : ::B {…}; }`
            // — the base clause is resolved from the ENCLOSING scope,
            // so without this the class-scope walk hands back
            // `Outer::B`. `::B` is [basic.lookup.qual]/1 global-only.
            apply_global_qualifier(st, name, req);
            LookupResult res = lookup(st, req);
            if (!res.found_any() || res.is_ambiguous) {
                decl->bases.push_back(nullptr);
                return;
            }
            Declaration* base_decl = nullptr;
            for (const Declaration* d : res.candidates) {
                if (d->kind == DeclKind::Type) {
                    base_decl = const_cast<Declaration*>(d);
                    break;
                }
            }
            // `face<item>` inside a class derived from `face<view>`: the word alone finds the name that this base
            // brings along, one specialization; before `<` it names the template ([temp.local]/1).
            if (base_decl && !base_decl->is_template && name.kind == NodeKind::TemplateId) {
                if (const Declaration* named = class_template_primary(*name.children[0])) base_decl = const_cast<Declaration*>(named);
            }
            // #1283 gap 4i — a base written through a type alias
            // resolves to the alias, which no base walk can step
            // through; record the class it names instead.
            base_decl = peel_alias_base(st, base_decl);
            if (base_decl && base_decl->ast_node
                && ast_helpers::alias_target_of(*base_decl->ast_node)
                && !target_mentions_dependent(name, parent)) {
                if (Declaration* d = class_named_by_alias(st, name, parent)) base_decl = d;
            }
            // #1625 — a class TEMPLATE whose base names ANOTHER
            // specialisation of the SAME template (`template<long A,
            // long B> struct G : G<B, A % B> {}` + a terminating
            // `G<A, 0>`): the CB-211 approximation above answers the
            // head `G` with the primary's own Declaration, so the
            // primary became ITS OWN BASE and every recursive walk of
            // the base graph (`any_in_hierarchy`, lookup's base walk,
            // `is_derived_from`, …) recursed until the host stack died
            // (SIGSEGV). A class is never its own base
            // ([class.derived]/2 — a base must be a complete class, and
            // the class is incomplete inside its own base clause); the
            // base here is a DEPENDENT specialisation this pattern
            // cannot name, so it takes the null slot the contract above
            // gives every unresolvable base. An instance (`G<14, 7>`)
            // is a different Declaration and keeps its edge to the
            // primary, whose own slot is now null — the walk ends.
            if (base_decl == decl) base_decl = nullptr;
            decl->bases.push_back(base_decl);
            if (base_decl && base_decl->ast_node   // still the alias
                && ast_helpers::alias_target_of(*base_decl->ast_node))
                st.classes_with_unnamed_base.push_back(decl);
        };
        if (c->kind == NodeKind::BaseSpec) {
            handle(*c);
        } else {
            for (const auto& bs : c->children) {
                if (bs->kind == NodeKind::BaseSpec) handle(*bs);
                // `struct Mx : B... {};`: what an instance inherits is unknown here.
                else if (bs->kind == NodeKind::PackExpansion) decl->bases.push_back(nullptr);
            }
        }
    }
}

// #3301 — a closure stands in front of the namespace that its lambda is in, and of
// the bases of the classes in its body: they are looked up when all is registered.
struct ClassOfClosure { const Node* cls; Declaration* decl; Scope* parent; };
std::vector<ClassOfClosure>* g_classes_of_closures = nullptr;    // set while `build_scopes` runs

void note_class_of_closure(const Node& sd, Declaration* decl, Scope* parent) {
    if (!g_classes_of_closures || decl->bases.empty()) return;
    for (const Scope* s = parent; s && !scope_pred::is_namespace_like(s); s = s->parent)
        if (s->kind == ScopeKind::Class && s->owning_decl && s->owning_decl->name.rfind("__lambda_", 0) == 0) {
            g_classes_of_closures->push_back({&sd, decl, parent});
            return;
        }
}

void register_struct_decl(SymbolTable& st, const Node& sd, Scope* parent) {
    if (sd.children.empty()) return;
    // Anonymous union/struct (no leading NameRef child) — inject members
    // into the enclosing scope. This is the C++ semantic for
    // `union { int a; float b; };` and the GCC-extension form for
    // anonymous structs in a class body.
    const bool anonymous = (sd.children.front()->kind == NodeKind::ClassBody);
    if (anonymous) {
        visit_children(st, *sd.children.front(), parent);
        return;
    }
    // Out-of-line definition of a forward-declared NESTED class:
    // `struct R::Ctx { … };` completes the `struct Ctx;` declared
    // inside `R` ([class.nest]/3), and `struct ns::C { … };` does the
    // same through a namespace. The declaration belongs in the OWNER's
    // scope, not in the scope the definition is written at, so
    // re-target `parent` and take the LAST component as the name — the
    // forward → body upgrade below (which already coalesces
    // `struct X;` with a later `struct X { … };`) then does the rest,
    // including re-pointing the existing Declaration's `ast_node` at
    // this body. Same treatment `register_func_def` gives
    // `int C::get() { … }`. Before #844 `name_of` on a QualifiedName
    // came back empty, this function bailed, and the body was dropped
    // whole: `R::Ctx` stayed incomplete for the rest of the TU and
    // every member access through it lowered to a Placeholder.
    const Node* name_slot = sd.children[0].get();
    const bool qualified_head = name_slot->kind == NodeKind::QualifiedName;
    if (qualified_head) {
        const Node* last = name_slot->children.empty()
                             ? nullptr : name_slot->children.back().get();
        if (!last || last->kind != NodeKind::NameRef) return;
        // A `TemplateId` qualifier (`Tmpl<T>::Ctx`) resolves to no
        // single scope — `out_of_line_owner_scope` returns null and we
        // leave the shape alone, exactly as the function-definition
        // path does.
        Scope* owner = out_of_line_owner_scope(st, *name_slot, parent);
        if (!owner) return;
        parent = owner;
        name_slot = last;
    }
    const std::string_view nm = name_of(*name_slot, st);
    if (nm.empty()) return;

    // Detect redeclaration: forward decl `struct X;` followed by body
    // `struct X { ... };`, or two forward decls. Both shapes must
    // coalesce into a single Declaration so specializations registered
    // against the name (which iterate parent->by_name and pick the
    // first matching candidate) and template-decl bindings (via
    // bind_template_decl, keyed off the body's TemplateDecl AST) end
    // up pointing to the same primary. Without coalescing, scope_builder
    // registers specs against the forward's Declaration while
    // materialize_one looks up the body's Declaration, finds zero specs,
    // and falls through to the primary body — wrong instance selected.
    bool has_body = false;
    for (const auto& c : sd.children) {
        if (c && c->kind == NodeKind::ClassBody) { has_body = true; break; }
    }
    Declaration* existing = nullptr;
    if (const auto* hit = parent->find_direct(nm)) {
        for (Declaration* cand : *hit) {
            if (cand->kind != DeclKind::Type) continue;
            if (!cand->ast_node) continue;
            if (cand->ast_node->kind != NodeKind::ClassDecl) continue;
            // #798: never coalesce across TUs. Two TUs may each define
            // `struct Checker` in their own unnamed namespace — merged,
            // they are siblings in ONE scope, and coalescing them fused
            // both member sets into one class scope AND re-pointed the
            // Declaration at the later TU's body. That is how a call in
            // TU 1 came to be checked against TU 2's member.
            if (!decl_visible_in_tu(cand, sd.tu_index)) continue;
            existing = cand;
            break;
        }
    }
    // A qualified head only ever COMPLETES a member that the owner
    // already declares — it may never introduce one. `struct R::Ctx
    // { … };` with no `struct Ctx;` inside `R` is ill-formed
    // ([class.nest]/3, and [namespace.memdef]/2 for the namespace
    // spelling), and registering it here would hide the mistake AND
    // make `validate_out_of_line_defs`'s sibling check (#562/#844)
    // structurally unable to see it — the name it looks for would be
    // the one this call had just created.
    if (qualified_head && !existing) return;
    Declaration* decl;
    Scope* class_scope;
    if (existing) {
        decl = existing;
        // #1779 — this TU declares the name too (a forward declaration
        // of, or the definition for, another TU's class).
        st.note_tu_declares(parent, nm, &sd);
        if (has_body) {
            // Upgrade forward → body: re-point ast_node to the body
            // so member walks / aggregate field enumeration see the
            // body. Refresh the class scope's `ast_node` too —
            // downstream code walks `scope->ast_node` (injected-
            // class-name lookup, aggregate-init shape) to reach
            // ClassBody, and the forward decl carries no body.
            // #2612 — the class is DECLARED at the forward
            // declaration: keep its position for point-of-declaration
            // lookup (`struct S; S* p; struct S { … };` in a block).
            if (!decl->first_decl_order && decl->ast_node)
                decl->first_decl_order = decl->ast_node->tu_order;
            decl->ast_node = &sd;
        }
        class_scope = decl->introduced_scope;
        // #1202 — a PREVIOUS `TemplateDecl` of this same class spliced
        // its own TemplateParams scope between the class scope and the
        // enclosing one and re-pointed `introduced_scope` at THAT (see
        // the redeclaration path in the TemplateDecl handler below).
        // So on a forward -> definition upgrade of a class TEMPLATE
        // `introduced_scope` is the FORWARD declaration's parameter
        // scope, not the class scope. Binding the body to it put every
        // member into the prior declaration's parameter scope, whose
        // parent is the enclosing namespace — so this declaration's own
        // template parameters were NOT on the body's lookup path
        // (`template<class... T> class tuple;` in std/utility followed
        // by `template<class... Types> class tuple {...}` left every
        // `Types` in the body unresolved: no pin and no `is_dependent`,
        // which reached the instantiation request scan as an
        // UNRESOLVED name instead of a DEPENDENT one) while the prior
        // declaration's parameter NAMES were, silently shadowing them
        // when the two spellings happen to match. Unwrap to the class
        // scope, exactly as that handler does.
        if (class_scope && class_scope->kind == ScopeKind::TemplateParams) {
            for (Scope* child : class_scope->children) {
                if (child && child->kind == ScopeKind::Class
                    && child->owning_decl == decl) {
                    class_scope = child;
                    break;
                }
            }
        }
        if (!class_scope) {
            class_scope = st.make_scope(ScopeKind::Class, parent, &sd);
            class_scope->owning_decl = decl;
            decl->introduced_scope = class_scope;
        } else if (has_body) {
            class_scope->ast_node = &sd;
            // The class scope was made from the FORWARD declaration and
            // carries that node's TU, which is the TU every lookup from
            // inside the body asks as (`LookupRequest::tu` falls back
            // to the scope's). Under `--program` the forward declaration
            // may come from a TU that never sees the definition's own
            // dependencies (`class SymbolTable;` in a TU that includes
            // no semantics/ header, then a later TU's definition naming
            // `SharedNodeTus`): asking as that TU hid every name the
            // body's header pulls in. The body is the definition's
            // source; ask as its TU.
            if (sd.tu_index != 0) class_scope->tu_index = sd.tu_index;
        }
        st.bind_node_scope(&sd, class_scope);
    } else {
        decl = st.make_declaration(nm, DeclKind::Type, parent, &sd);
        decl->location = sd.start_loc;
        // Create the Class scope. `owning_decl` makes the round-trip
        // Scope ↔ Declaration O(1) so `walk_chain` can reach the class's
        // `bases` when extending an unqualified lookup with inherited
        // members.
        class_scope = st.make_scope(ScopeKind::Class, parent, &sd);
        class_scope->owning_decl = decl;
        decl->introduced_scope = class_scope;
        st.bind_node_scope(&sd, class_scope);
    }
    record_base_classes(st, sd, decl, parent);
    note_class_of_closure(sd, decl, parent);
    visit_class_body(st, sd, *decl, class_scope);
}

void register_namespace_decl(SymbolTable& st, const Node& nd, Scope* parent) {
    if (nd.children.empty()) return;
    // A language-linkage block is not an unnamed namespace and does
    // not introduce a scope. Its declarations belong to the enclosing one.
    if (nd.is_linkage_spec && nd.children[0]->kind == NodeKind::NamespaceBody) {
        st.bind_node_scope(&nd, parent);
        visit_children(st, *nd.children[0], parent);
        return;
    }
    // Anonymous namespace — the parser emits (NamespaceDecl
    // (NamespaceBody ...)) with NO name child, so the body is
    // children[0]. [namespace.unnamed]/1: behaves as
    // `inline namespace <unique> { ... }`, so reuse the
    // inline-namespace fold: the body gets its own scope marked
    // inline and the members become visible from the enclosing
    // scope via find_direct's inline walk. No Declaration is
    // created — nothing can refer to the namespace by name.
    // (Internal linkage is irrelevant for the interpreter
    // backend; issue #381.)
    //
    // Like a named namespace, it is RE-OPENED rather than restarted:
    // [namespace.unnamed]/1 gives one enclosing scope exactly one
    // unnamed namespace, so every `namespace { … }` block here shares
    // a single body scope (#763). Starting a fresh scope per block put
    // a function's declaration and its out-of-line definition into
    // different scopes, so a call in the later block found only the
    // definition and lost the default arguments spelled on the earlier
    // declaration. The reuse slot lives on the enclosing scope because
    // that scope is exactly what identifies the unnamed namespace.
    if (nd.children[0]->kind == NodeKind::NamespaceBody) {
        Scope* body_scope = parent->anon_namespace_scope;
        if (!body_scope) {
            body_scope = st.make_scope(ScopeKind::Namespace, parent, &nd);
            body_scope->is_inline_namespace = true;
            // #798: under `--program` the reuse slot above is shared by
            // every TU that opened an unnamed namespace in this
            // enclosing scope — the merged tree has exactly one of them.
            // Keeping the single scope preserves the within-TU re-open
            // semantics (#763) intact; TU separation is done per
            // Declaration instead (`tu_local_index`, tagged in
            // `make_declaration` off this flag) and enforced by lookup.
            body_scope->is_unnamed_namespace = true;
            parent->inline_namespace_children.push_back(body_scope);
            parent->anon_namespace_scope = body_scope;
        }
        st.bind_node_scope(&nd, body_scope);
        visit_children(st, *nd.children[0], body_scope);
        return;
    }
    if (nd.children.size() < 2) return;
    const std::string_view nm = name_of(*nd.children[0], st);
    if (nm.empty()) return;

    // C++ namespaces may be re-opened. If a Declaration of the same name
    // already exists in this scope and is a Namespace, re-use its body
    // scope. Otherwise create a fresh one.
    //
    // A namespace ALIAS is a Namespace Declaration too, but its
    // `introduced_scope` is the TARGET's body: re-opening through it
    // filed this namespace's members into the aliased namespace. Within
    // one TU `namespace al = x; namespace al { }` is ill-formed
    // ([namespace.def]/2), so the only alias this can meet is ANOTHER
    // TU's under `--program` — a header's `namespace hz = hq;` in TUs
    // that never see this TU's own `namespace hz { int z; }`, whose `z`
    // landed in `hq` next to the header's `hq::z`.
    Scope* body_scope = nullptr;
    if (const auto* hit = parent->find_direct(nm)) {
        for (Declaration* d : *hit) {
            if (d->ast_node && d->ast_node->kind == NodeKind::UsingDirective) {
                continue;
            }
            if (d->kind == DeclKind::Namespace && d->introduced_scope) {
                body_scope = d->introduced_scope;
                break;
            }
        }
    }

    // One Declaration a translation unit: a later re-opening says nothing the
    // first did not, and every `std::x` reads all the Declarations of `std`
    // (a header opens it, so a program of 200 units had 8000).
    bool declared = false;
    if (auto it = parent->by_name.find(nm); body_scope && it != parent->by_name.end()) {
        // The last one of this unit, if any, is near the end.
        for (auto d = it->second.rbegin(); d != it->second.rend() && !declared; ++d) {
            declared = (*d)->kind == DeclKind::Namespace && (*d)->introduced_scope == body_scope
                       && (*d)->ast_node && (*d)->ast_node->kind == NodeKind::NamespaceDecl
                       && (*d)->ast_node->tu_index == nd.tu_index;
        }
    }
    if (!body_scope) {
        body_scope = st.make_scope(ScopeKind::Namespace, parent, &nd);
        parent->nested_namespaces.push_back(body_scope);
    }
    if (!declared) {
        Declaration* decl = st.make_declaration(nm, DeclKind::Namespace,
                                                parent, &nd);
        decl->location = nd.start_loc;
        decl->introduced_scope = body_scope;
    }
    // #989 — canonical spelling qualifies a class's registry key with
    // its enclosing namespaces, and the Scope is the only handle it
    // has. Written here (once per namespace; a re-open reuses the
    // scope and rewrites the same name).
    body_scope->name = nm;
    st.bind_node_scope(&nd, body_scope);
    // Mark inline namespace per [namespace.def]/8 — names declared
    // inside fold into the enclosing namespace as if declared
    // there. The parser stamps `keyword_id = Inline` on inline
    // namespace heads.
    if (nd.keyword_id == KeywordId::Inline) {
        // Register with the parent so its `find_direct` folds this
        // child in without scanning every child scope — ONCE: a
        // re-opened inline namespace reuses its scope, and `std`'s
        // `inline namespace literals` is re-opened in every header
        // that adds a literal suffix (and once more per TU under
        // `--program`), so pushing on every head made every lookup
        // MISS in `std` probe the same child scope dozens of times —
        // 83.5 M `find_direct` calls per resolve round on a 25-TU
        // program against 2.1 M before time1 (time5's count).
        const bool first = !body_scope->is_inline_namespace;
        body_scope->is_inline_namespace = true;
        if (Scope* parent = body_scope->parent; parent && first) {
            parent->inline_namespace_children.push_back(body_scope);
        }
    }

    // Recurse into the NamespaceBody contents.
    if (nd.children[1]->kind == NodeKind::NamespaceBody) {
        visit_children(st, *nd.children[1], body_scope);
    }
}

// LambdaExpr children = (CaptureList, [TemplateParamList], ParamList,
// [ReturnType], Body).
// Tier 1 of B1: open a function-like inner scope and register the
// lambda's params + named captures there, then walk the body. We
// don't yet synthesise a closure-type class with `operator()` — that
// (and the call-via-operator-() dispatch) is Tier 2. For now the
// lambda body's free name references fall through the scope chain
// to the enclosing scope, which is close-enough for parse-and-bind
// fidelity.
//
// Init-capture init expressions live syntactically inside the
// brackets but semantically in the enclosing scope (they're
// evaluated at lambda-construction time). Walk them with `parent`,
// not the inner scope.
void register_lambda_expr(SymbolTable& st, const Node& le, Scope* parent) {
    if (le.children.size() < 3) return;
    const Node& captures = *le.children[0];
    const Node* tparams = le.children[1]->kind == NodeKind::TemplateParamList
        ? le.children[1].get() : nullptr;
    const Node& params = *le.children[tparams ? 2 : 1];

    Scope* inner = st.make_scope(ScopeKind::Function, parent, &le);
    st.bind_node_scope(&le, inner);
    // `[]<class a>(a x)`: they hide the names of the enclosing scopes
    // ([basic.scope.temp]).
    if (tparams) {
        for (const auto& p : tparams->children) {
            const Node* name = p ? ast_helpers::template_param_name_node(*p) : nullptr;
            const std::string_view pn = name ? name_of(*name, st) : std::string_view{};
            if (pn.empty()) continue;
            Declaration* d = st.make_declaration(pn, DeclKind::TemplateParam, inner, p.get());
            d->location = p->start_loc;
            d->is_dependent = true;
        }
    }
    if (g_call_rereads && !le.text.empty()) {
        st.note_lambda_site(le.text, parent);
    }
    if (semantics::is_generic_lambda(le) && classify_lambda_pointer_conversion(le) != LambdaPointerConversion::Unavailable)
        st.note_generic_closure_as_pointer();

    // Captures — name binds in the inner scope; the init expression
    // (when present) is evaluated in `parent`.
    if (captures.kind == NodeKind::CaptureList) {
        for (const auto& cap_ptr : captures.children) {
            const Node& cap = *cap_ptr;
            if (cap.children.empty()) continue;
            if (cap.children[0]->kind != NodeKind::NameRef) continue;
            const std::string_view cn = cap.children[0]->text;
            if (cn.empty()) continue;
            Declaration* d = st.make_declaration(cn, DeclKind::Variable,
                                                  inner, &cap);
            d->location = cap.start_loc;
            if (cap.children.size() >= 2) {
                // Preserve the initializer's enclosing scope for later
                // generic resolver walks, including a single NameRef.
                // A scope-introducing initializer may override this in visit.
                st.bind_node_scope(cap.children[1].get(), parent);
                visit(st, *cap.children[1], parent);
            }
        }
    }

    // Params live in the inner scope, mirroring register_func_def.
    if (params.kind == NodeKind::ParamList) {
        for (const auto& pd : params.children) {
            if (pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.size() < 2) continue;
            const std::string_view pn = name_of(*pd->children[1], st);
            if (pn.empty()) continue;
            Declaration* p = st.make_declaration(pn, DeclKind::Variable,
                                                  inner, pd.get());
            p->location = pd->start_loc;
        }
        visit_lambdas_of_default_arguments(st, params, inner);
    }

    // Body — Block (or TryStmt for the function-try-block variant)
    // is the last child after the optional return-type slot.
    const Node& body = *le.children.back();
    if (body.kind == NodeKind::Block) {
        Scope* block_scope = st.make_scope(ScopeKind::Block, inner, &body);
        st.bind_node_scope(&body, block_scope);
        visit_children(st, body, block_scope);
    } else {
        visit(st, body, inner);
    }
}

// Non-zero while `register_template_decl` visits a TemplateDecl's
// wrapped declaration — see the full note at its first reader below.
int g_template_wrapped_depth = 0;

// #2879 — the `ast_helpers::linkage_cv_bits` of the alias a bare type
// name `name` denotes from `from` in TU `tu`: `typedef const int CI;`
// answers const, through a chain of aliases (`typedef CI CI2;`), each
// link looked up from the scope that declared it. 0 — the shape test's
// own answer — for anything that is not ONE unambiguous plain alias: a
// class, an enumeration, an alias template, an unresolved or ambiguous
// name.
unsigned alias_linkage_cv(SymbolTable& st, const Scope* from, const Node& name,
                          std::uint32_t tu, int depth) {
    if (depth > 16 || name.kind != NodeKind::NameRef || name.text.empty()
        || name.is_global_qualified || !from) {
        return 0;
    }
    LookupRequest req;
    req.path.push_back(name.text);
    req.from_scope = const_cast<Scope*>(from);
    req.kind = LookupKind::Ordinary;
    req.tu = tu;
    const LookupResult res = lookup(st, req);
    if (res.is_ambiguous || res.candidates.size() != 1) return 0;
    const Declaration* d = res.candidates.front();
    if (!d || d->kind != DeclKind::Type || d->is_template || !d->ast_node) {
        return 0;
    }
    const Node* target = ast_helpers::alias_target_of(*d->ast_node);
    if (!target) return 0;
    const ast_helpers::AliasCvFn next = [&](const Node& n) {
        return alias_linkage_cv(st, d->owning_scope, n, tu, depth + 1);
    };
    return ast_helpers::linkage_cv_bits(target, &next);
}

// `decltype(S::pair) S::pair = {3, 4};`, the one way to name an unnamed type there: the specifier denotes the type that
// was declared before ([dcl.type.decltype]/1.3). Written in its place, or typing `S::pair` asks for the type of `S::pair`.
void write_type_declared_before(SymbolTable& st, const Declaration& declared, const Node& definition) {
    const Node* const before = declared.ast_node;
    if (definition.children.size() < 2 || !definition.children[0] || !definition.children[1] || !before
        || before->kind != NodeKind::VarDecl || before->children.empty() || !before->children[0]) return;
    Node* slot = const_cast<Node*>(definition.children[0].get());
    while (slot->kind == NodeKind::QualifiedType && !slot->children.empty() && slot->children[0]) slot = slot->children[0].get();
    if (slot->kind != NodeKind::DecltypeExpr || slot->children.size() != 1 || !slot->children[0]) return;
    std::string asked, name;
    append_node_shape(*slot->children[0], asked);
    append_node_shape(*definition.children[1], name);
    if (asked != name) return;
    NodePtr type = deep_copy(*before->children[0]);
    *slot = std::move(*type);
    if (declared.owning_scope) st.bind_node_scope(slot, st.make_scope(ScopeKind::Block, declared.owning_scope, slot));
}

// VarDecl children = (Type, Name) or (Type, Name, Init).
//
// Out-of-line static-member definition path: when `Name` is a
// `QualifiedName` (`X::less` for `inline constexpr X X::less{-1};`
// at namespace scope), this VarDecl is the *definition* of a
// previously-declared in-class static data member. We don't add a
// new Declaration to `parent`; instead we look up the in-class
// Declaration via the qualified path and re-point its `ast_node`
// at the out-of-line VarDecl so downstream IR lowering reads the
// initializer from here. The in-class side carried only the
// `static const T name;` forward declaration with no init.
//
// `mods` is the `DeclModifierList` wrapper the declaration was
// reached through (null when there was none) — the out-of-line
// path reads its keywords itself; see the flag-hoisting comment
// below for why the generic hoist can't do it.
void register_var_decl(SymbolTable& st, const Node& vd, Scope* parent,
                        const Node* mods = nullptr) {
    if (vd.children.size() < 2) return;
    // An unnamed bit-field has (Type, Width), even when Width is a
    // NameRef. It contributes layout but never introduces a member.
    if (vd.kind == NodeKind::BitFieldDecl && vd.children.size() < 3) return;
    const Node& name_slot = *vd.children[1];
    if (name_slot.kind == NodeKind::QualifiedName) {
        // Build the lookup path from the QualifiedName parts. Skip
        // the body walk: an out-of-line static-member init isn't a
        // scope-introducing form for the surrounding namespace.
        std::vector<std::string_view> path;
        for (const auto& c : name_slot.children) {
            if (!c || c->kind != NodeKind::NameRef) return;
            path.push_back(c->text);
        }
        if (path.size() < 2) return;
        LookupRequest req;
        req.path = std::move(path);
        req.from_scope = parent;
        req.kind = LookupKind::Ordinary;
        apply_global_qualifier(st, name_slot, req);   // #1253
        LookupResult res = lookup(st, req);
        if (!res.found_any() || res.is_ambiguous) return;
        Declaration* in_class = nullptr;
        for (const Declaration* d : res.candidates) {
            if (d && d->kind == DeclKind::Variable) {
                in_class = const_cast<Declaration*>(d);
                break;
            }
        }
        if (!in_class) return;
        // Re-point the in-class Declaration at the out-of-line VarDecl
        // so the initializer is reachable from the in-class entry.
        // The IR lowerer reads `Declaration::ast_node->children[2]`
        // to find the init; before this, the in-class ast_node was
        // a no-init `static const T name;` shape.
        // The two declarations MERGE ([class.static.data]/4): an
        // initializer-less definition (`const int S::k;`) of a member
        // whose IN-CLASS declaration carries the initializer (`static
        // const int k = 4;`) adds storage only, so the in-class node —
        // the one with the value every constant read folds from — stays
        // the Declaration's node; the lowerer gives it storage from
        // there (`collect_static_data_members`). Re-pointing it at the
        // bare definition made `S::k * 10` read 0.
        if (ast_helpers::static_member_def_supersedes(in_class->ast_node,
                                                      vd)) {
            write_type_declared_before(st, *in_class, vd);
            in_class->ast_node = &vd;
        }
        // Hoist the DEFINITION's own `inline` / `constexpr`
        // modifiers onto the in-class Decl. The generic
        // `DeclModifierList` flag-hoisting pass (see that case in
        // `visit`) walks the OUT-OF-LINE parent scope's `by_name`
        // looking for a Decl whose `ast_node` is the wrapped
        // VarDecl, but our in-class Decl lives in the CLASS scope
        // and isn't visible to that walk — so read `mods` here
        // instead. Only ever set flags, never clear them: the
        // in-class side may already be `static constexpr`.
        // Asserting them unconditionally (as this did before)
        // made a plain `int C::x = 5;` definition constexpr, so
        // every `C::x` read folded to a constant and the member
        // became unassignable (#385). `constexpr` implies
        // `inline` for a static data member ([dcl.constexpr]/1).
        for (const Node* m = mods;
             m && m->kind == NodeKind::DeclModifierList
                && !m->children.empty();
             m = m->children.back().get()) {
            for (const auto& kw : m->children) {
                if (!kw || kw->kind != NodeKind::TokenKw) continue;
                if (kw->keyword_id == KeywordId::Constexpr) {
                    in_class->is_constexpr = true;
                    in_class->is_inline = true;
                } else if (kw->keyword_id == KeywordId::Inline) {
                    in_class->is_inline = true;
                }
            }
        }
        // #2639 — the initializer of the DEFINITION is in the scope of
        // the entity's owner: [basic.scope.class]/[class.static.data]/3
        // ("the initializer expression in the definition of a static
        // data member is in the scope of its class"), and
        // [basic.lookup.unqual]/[namespace.memdef] for a namespace
        // member (`int N::v = x;` finds `N::x`). Every walker moves its
        // scope cursor through `scope_for(&node)`, so the initializer
        // gets a Block scope nested in the OWNER and bound to it — the
        // same shape an out-of-line member function's body gets
        // (`register_func_scope` under `out_of_line_owner_scope`). Only
        // the initializer: the decl-specifiers before the declarator-id
        // (`Q D::s`) are still looked up from `parent`. Walking it under
        // `parent`, every reader (the resolver, overload resolution,
        // `validate_ambiguous_calls`) typed `int D::s = f(x);`'s `x` as
        // a namespace-scope `x` instead of `D::x`. An array bound of the
        // declarator (`int D::a[N]`) follows the declarator-id too, so
        // it is in the owner's scope as well: each bound of the
        // declarator's array suffixes gets the same nested Block scope.
        Scope* owner_scope = in_class->owning_scope ? in_class->owning_scope
                                                    : parent;
        for (const Node* t = vd.children[0].get();
             t && t->kind == NodeKind::ArrayType && t->children.size() >= 2;
             t = t->children[0].get()) {
            if (const Node* bound = t->children[1].get()) {
                Scope* bound_scope =
                    st.make_scope(ScopeKind::Block, owner_scope, bound);
                st.bind_node_scope(bound, bound_scope);
            }
        }
        if (vd.children.size() >= 3 && vd.children[2]) {
            const Node& init = *vd.children[2];
            Scope* init_scope =
                st.make_scope(ScopeKind::Block, owner_scope, &init);
            st.bind_node_scope(&init, init_scope);
            // Walk the init for scope-introducing forms inside it.
            visit(st, init, init_scope);
        }
        return;
    }
    const std::string_view nm = name_of(name_slot, st);
    if (nm.empty()) return;
    if (parent && parent->kind == ScopeKind::Class) {
        const Node* t = ast_helpers::peel_cv(vd.children[0].get());
        if (t && t->kind == NodeKind::ArrayType) st.member_array_names.insert(nm);
    }

    // #956 — `extern T g;` and the matching `T g = …;` declare ONE
    // entity ([basic.def]/1, [basic.link]/6). Registering a second
    // `Declaration` for the second spelling made every reference find
    // two candidates and lower to a Placeholder — the unqualified
    // path reported "ambiguous or unresolved name", the qualified one
    // "qualified-name: unresolved" — with nothing diagnosed until the
    // program trapped at the first use. This is the same merge the
    // out-of-line static-member path at the top of this function
    // performs (find the existing Declaration, re-point its
    // `ast_node`), one declaration shape over.
    //
    // Namespace / global scope only, and `static` is excluded: at
    // namespace scope it means INTERNAL linkage, so two TUs' `static
    // g` are different entities and merging them is the #798 bug in
    // reverse. Block-scope `extern` never reaches here (its scope is
    // a Function / Block).
    const bool at_namespace_scope =
        parent && (parent->kind == ScopeKind::Global
                    || parent->kind == ScopeKind::Namespace);
    bool mod_extern = false;
    bool mod_static = false;
    bool mod_inline = false;
    bool mod_constexpr = false;
    for (const Node* m = mods;
         m && m->kind == NodeKind::DeclModifierList
            && !m->children.empty();
         m = m->children.back().get()) {
        for (const auto& kw : m->children) {
            if (!kw || kw->kind != NodeKind::TokenKw) continue;
            if (kw->keyword_id == KeywordId::Extern) mod_extern = true;
            if (kw->keyword_id == KeywordId::Static) mod_static = true;
            if (kw->keyword_id == KeywordId::Inline) mod_inline = true;
            if (kw->keyword_id == KeywordId::Constexpr) mod_constexpr = true;
        }
    }
    // `extern T g = 0;` IS a definition ([dcl.stc]/6) — only the
    // initializer-less form is a pure declaration.
    const bool has_init = vd.children.size() >= 3 && vd.children[2];
    const bool is_pure_extern_decl = mod_extern && !has_init;
    // #1902 — a BLOCK-scope `extern T g;` declares no object of its own:
    // it names the variable `g` of the innermost enclosing namespace
    // ([basic.link]/6; the block-scope entity "is a member of the
    // innermost enclosing namespace"). Registering a fresh block-scope
    // Declaration made it a local — a write through it never reached
    // `::g`, a read trapped on an uninitialised slot, and a lambda or a
    // coroutine saw one object or the other. Bind the block name to the
    // namespace variable instead, exactly as a block-scope using-
    // declaration does (`apply_using_directive`: the same Declaration
    // re-registered under the local name, its position noted so a use
    // BEFORE the `extern` still walks outward, #2612). When no such
    // variable is declared yet (the definition follows the function),
    // the `extern` declares it there, the way a namespace-scope
    // `extern` would, and the later definition merges into it (#956
    // below). The lowerer emits no slot for the statement (lower_stmt.cpp
    // `DeclModifierList`).
    if (is_pure_extern_decl && !mod_static && vd.kind == NodeKind::VarDecl
        && name_slot.kind == NodeKind::NameRef && parent
        && (parent->kind == ScopeKind::Block
            || parent->kind == ScopeKind::Function)) {
        Scope* ns = parent;
        while (ns && ns->kind != ScopeKind::Global
               && ns->kind != ScopeKind::Namespace) {
            ns = ns->lambda_enclosing ? ns->lambda_enclosing : ns->parent;
        }
        if (ns) {
            Declaration* target = nullptr;
            if (const auto* bucket = ns->find_direct(nm)) {
                for (Declaration* d : *bucket) {
                    if (!d || d->kind != DeclKind::Variable) continue;
                    if (!decl_visible_in_tu(d, vd.tu_index)) continue;
                    target = d;
                    break;
                }
            }
            if (!target) {
                target = st.make_declaration(nm, DeclKind::Variable, ns, &vd);
                target->location = vd.start_loc;
                target->is_extern_decl = true;
            } else {
                // #1779 — under `--program` this TU now declares the
                // entity too, whichever TU's spelling the Declaration
                // keeps (`int g = 1;` in one TU, `extern int g;` in a
                // function of another).
                st.note_tu_declares(ns, nm, &vd);
            }
            auto& slot = parent->by_name[nm];
            if (std::find(slot.begin(), slot.end(), target) == slot.end()) {
                slot.push_back(target);
            }
            parent->note_using_origin(target, nullptr, vd.tu_index,
                                      vd.tu_order);
            return;
        }
    }
    // [basic.link]/3.2 — under `--program` (`tu_index` is stamped only
    // when linking several TUs), a namespace-scope `const` / `constexpr`
    // variable that is neither `extern` nor `inline` nor a template is
    // its own TU's entity, exactly like a namespace-scope `static`: the
    // ProgramMerger keeps every TU's copy (merge_program.cpp
    // `classify`), and each copy is visible to its TU alone. The one
    // exception is the rule's own: a variable this TU ALREADY declared
    // with external linkage (`extern const int K;` from a header, then
    // `const int K = 3;`) keeps it, and is that entity's definition.
    // #2879 — a `const` through a typedef / alias (`typedef const int
    // CI; CI TC = 2;`) counts too: `alias_linkage_cv` resolves the name.
    const ast_helpers::AliasCvFn alias_cv = [&](const Node& n) {
        return alias_linkage_cv(st, parent, n, vd.tu_index, 0);
    };
    const bool internal_const =
        at_namespace_scope && !mod_static && vd.tu_index != 0
        && g_template_wrapped_depth == 0
        && ast_helpers::const_gives_internal_linkage(vd, mod_constexpr,
                                                     mod_extern, mod_inline,
                                                     &alias_cv);
    if (at_namespace_scope && !mod_static) {
        Declaration* prev = nullptr;
        if (const auto* bucket = parent->find_direct(nm)) {
            for (Declaration* d : *bucket) {
                if (!d || d->kind != DeclKind::Variable) continue;
                if (d->tu_local_index != 0
                    && d->tu_local_index != vd.tu_index) continue;
                // Another TU's declaration of the name is not a prior
                // declaration IN this TU.
                if (internal_const && d->tu_local_index == 0
                    && !(d->ns_name_tus && d->ns_name_tus->has(vd.tu_index))) {
                    continue;
                }
                prev = d;
                break;
            }
        }
        if (prev) {
            // #1779 — the entity is ONE, but this TU declares its name
            // too, whichever TU's spelling the Declaration keeps.
            st.note_tu_declares(parent, nm, &vd);
            if (is_pure_extern_decl) {
                // Re-declaring what is already declared adds nothing.
                return;
            }
            if (prev->is_extern_decl) {
                // This is the DEFINITION of the entity the earlier
                // `extern` declared. Re-point so downstream lowering
                // reads the initializer from here, exactly as the
                // out-of-line static-member path does.
                // #2612 — declared at the `extern`: keep its position.
                if (!prev->first_decl_order && prev->ast_node)
                    prev->first_decl_order = prev->ast_node->tu_order;
                write_type_declared_before(st, *prev, vd);
                // #2868 — `decltype(hv) hv = 42;` after `extern int hv;`:
                // the definition's type is spelled through the entity's
                // own name, which denotes the type the `extern` declared
                // ([dcl.type.decltype]/1.3, [basic.link]/11). Keep that
                // type as the entity's, or typing `hv` asks the
                // definition's `decltype(hv)`, which asks `hv` again.
                if (!vd.children.empty() && vd.children[0]
                    && !prev->synthesized_type && prev->ast_node
                    && prev->ast_node->kind == NodeKind::VarDecl
                    && !prev->ast_node->children.empty()
                    && prev->ast_node->children[0]) {
                    const Node* written =
                        ast_helpers::peel_cv(vd.children[0].get());
                    if (written && written->kind == NodeKind::DecltypeExpr)
                        prev->synthesized_type =
                            deep_copy(*prev->ast_node->children[0]);
                }
                prev->ast_node = &vd;
                prev->location = vd.start_loc;
                prev->is_extern_decl = false;
                if (vd.children.size() >= 3) {
                    visit(st, *vd.children[2], parent);
                }
                return;
            }
        }
    }

    Declaration* decl = st.make_declaration(nm, DeclKind::Variable,
                                            parent, &vd);
    decl->location = vd.start_loc;
    decl->is_extern_decl = at_namespace_scope && is_pure_extern_decl;
    decl->has_c_language_linkage = at_namespace_scope && g_c_language_linkage;
    if (internal_const && decl->ns_name_tus) {
        decl->tu_local_index = vd.tu_index;
        st.unnote_tu_declares(decl);
    }
    // The initializer may carry scope-introducing forms (LambdaExpr,
    // future generic lambdas, …). Walk it so those get their own
    // scope binding.
    if (vd.children.size() >= 3) {
        visit(st, *vd.children[2], parent);
    }
}

// Walk a structured-binding Type slot to detect the user-written
// qualifier set: `&`/`&&` (any ReferenceType wrap) and `const` /
// `volatile` (QualifiedType wraps). The parser builds this slot in a
// canonical [optional ReferenceType] [QualifiedType cv]* [BuiltinType
// auto] shape: one reference peel, then the cv chain.
void inspect_binding_qualifiers(const Node& type_slot, bool& has_ref,
                                 bool& has_const,
                                 PunctuatorId& ref_punct,
                                 bool* has_volatile = nullptr) {
    has_ref = false;
    has_const = false;
    if (has_volatile) *has_volatile = false;
    ref_punct = PunctuatorId::Invalid;
    const Node* cur = &type_slot;
    if (cur->kind == NodeKind::ReferenceType
        && !cur->children.empty()) {
        has_ref = true;
        // #1227 — `punct_id` is the `&`/`&&` discriminator and the
        // per-binding wrapper below must re-stamp it; an unstamped
        // ReferenceType is UNDEFINED and the canonical speller refuses
        // it. `auto&& [a, b]` keeps `&&`.
        ref_punct = cur->punct_id;
        cur = cur->children[0].get();
    }
    while (cur && cur->kind == NodeKind::QualifiedType) {
        if (cur->keyword_id == KeywordId::Const) has_const = true;
        if (cur->keyword_id == KeywordId::Volatile && has_volatile) {
            *has_volatile = true;
        }
        cur = cur->children.empty() ? nullptr : cur->children[0].get();
    }
}

// #2587 / #2590 — add `const` / `volatile` to the OBJECT type `t` the
// way the declarator grammar spells it: a cv-qualified array type is an
// array of cv elements ([basic.type.qualifier]/3), and the parser files
// `const S a[2]` as `ArrayType(QualifiedType<const>(S), 2)`, so the cv
// goes onto the innermost ELEMENT type — wrapped around the ArrayType it
// was invisible to every element reader (`arr[0].f()` picked the
// non-const `f`). A reference is left alone ([dcl.ref]/1: cv applied to
// a reference type is ignored), and a qualifier already WRITTEN on the
// type is not added twice. One behind an alias or a substituted
// parameter (`T1` = `const K`) is re-stated, as the written `const`
// always was: the IR type and the key read the spelling, not the alias.
static void add_cv_to_object_type(NodePtr& t, bool add_const,
                                  bool add_volatile) {
    if (!t || t->kind == NodeKind::ReferenceType) return;
    if (t->kind == NodeKind::ArrayType && !t->children.empty()
        && t->children[0]) {
        add_cv_to_object_type(t->children[0], add_const, add_volatile);
        return;
    }
    const auto wrap = [&t](KeywordId q) {
        for (const Node* w = t.get();
             w && w->kind == NodeKind::QualifiedType;
             w = w->children.empty() ? nullptr : w->children[0].get()) {
            if (w->keyword_id == q) return;
        }
        auto qt = std::make_unique<Node>();
        qt->kind = NodeKind::QualifiedType;
        qt->keyword_id = q;
        qt->start_loc = t->start_loc;
        qt->end_loc = t->end_loc;
        qt->children.push_back(std::move(t));
        t = std::move(qt);
    };
    if (add_volatile) wrap(KeywordId::Volatile);
    if (add_const) wrap(KeywordId::Const);
}

// Wrap a base per-binding type in the same qualifier chain the user
// wrote on the binding declaration (plus the cv a reference binding
// inherits from its source). Order matches the parser's: cv inside the
// reference, so `const auto& [a]` materialises as
// `ReferenceType(QualifiedType<const>(T))` for each binding.
NodePtr wrap_per_binding_type(const Node& base, bool add_const,
                               bool add_volatile, bool has_ref,
                               PunctuatorId ref_punct) {
    NodePtr cur = deep_copy(base);
    add_cv_to_object_type(cur, add_const, add_volatile);
    if (has_ref) {
        auto rt = std::make_unique<Node>();
        rt->kind = NodeKind::ReferenceType;
        // #1231 + #1227 — STAMP the `&` vs `&&` discriminator. An
        // unstamped `ReferenceType` is not "defaulted", it is
        // UNDEFINED: the two consumers read it OPPOSITE ways
        // (lower_type.cpp tests `== LogicalAnd` so unstamped reads
        // `&`; substitute.cpp's [dcl.ref]/6 collapser tests `== Amp`
        // so unstamped reads `&&`), and
        // `value_category::is_lvalue_ref_type` reads it as neither.
        // The stamp is the one the USER wrote on the binding
        // declaration (#1227), not a fixed `Amp`: `decltype(a)` over
        // `auto&& [a, b]` is a DIFFERENT type from the same name under
        // `auto& [c, d]`, and since #1227 the ONE canonical speller
        // reads `punct_id`, so the two must not collapse onto one
        // registry key. A slot the parser somehow left unstamped falls
        // back to `&` — the value category of a binding NAME is an
        // lvalue naming the subobject either way, which is the same
        // conclusion lower_stmt.cpp's `lower_structured_binding_decl`
        // reaches for the hidden `__sb` and for each binding's IR type.
        rt->punct_id = (ref_punct == PunctuatorId::LogicalAnd)
                           ? PunctuatorId::LogicalAnd
                           : PunctuatorId::Amp;
        rt->start_loc = cur->start_loc;
        rt->end_loc = cur->end_loc;
        rt->children.push_back(std::move(cur));
        cur = std::move(rt);
    }
    return cur;
}

// [dcl.struct.bind] — the ONE per-binding type computation, shared by
// the scope builder's first attempt (below) and resolve_auto.cpp's late
// retry (`type_structured_binding_names`, declared in scope_builder.h).
//
// Two protocols are covered: an array source (T[N]) gives every binding
// `T`, and a class source gives the i-th binding the i-th public data
// member's DECLARED type. The tuple-like protocol
// (`std::tuple_size`/`get<I>`) is not here — `desugar_tuple_like_bindings`
// rewrites those sources into ordinary VarDecls: at build_scopes time
// when the initializer's type is already inferable, otherwise from the
// resolve fixpoint once it is (#2678), ahead of this function's retry.
// A class source that is tuple-like (`is_tuple_like_binding_source`, the
// one predicate both rewrite passes ask) is REFUSED here, so this
// function never types a binding the rewrite is going to take over.
//
// `registry` may be null (it is at build_scopes time, when no instance
// exists yet); with one, `class_decl_for_type` reaches a class-template
// INSTANCE, whose `ClassDecl` carries the members already substituted —
// `pair<const string, vector<D*>>::second` is `vector<D*>`, not `T2`.
// Returns how many bindings it newly typed, so the caller can count it
// as fixpoint progress.
//
// #1231: the first attempt cannot succeed for the shape that matters
// most — `for (auto& [k, v] : container)`, whose synthesized initializer
// is `*__it_K` over an `auto` iterator that nothing has deduced yet at
// build_scopes time. Every binding then stayed TYPELESS for the rest of
// the run, so `infer_type` answered null for the NAME and any later
// `auto`/`auto&` deduced from it (`for (T x : v)` over a binding, i.e.
// the inner loop) collapsed to the half type `(Reference ?)`.
// #2534 — is the `index`-th non-static data member of class `cls`
// declared `mutable`? 1 yes, 0 no, -1 its Declaration was not found.
static int member_is_mutable(const Declaration& cls, std::size_t index) {
    if (!cls.ast_node || !cls.introduced_scope) return -1;
    const Node* m = ast_helpers::field_decl_node_at(*cls.ast_node, index);
    if (!m || m->children.size() < 2 || !m->children[1]
        || m->children[1]->kind != NodeKind::NameRef) {
        return -1;
    }
    const auto* hit = cls.introduced_scope->find_direct(m->children[1]->text);
    if (!hit) return -1;
    for (const Declaration* d : *hit) {
        if (d && d->kind == DeclKind::Variable && d->ast_node == m) {
            return d->is_mutable_member ? 1 : 0;
        }
    }
    return -1;
}

// The binding NAME nodes of `sbd` (NameRef children of its bracket),
// and the Declarations it introduced, still keyed by it. A tuple-like
// source has had its Declarations re-pointed at synthesized VarDecls by
// `desugar_tuple_like_bindings`, which also cleared the type — those
// must NOT be typed from here, and the `ast_node == &sbd` test is what
// keeps both callers below off them (their slot stays null).
static void structured_binding_names_and_decls(
    const Node& sbd, const Scope& scope, std::vector<const Node*>& names,
    std::vector<Declaration*>& decls) {
    names.clear();
    decls.clear();
    if (sbd.children.size() < 3 || !sbd.children[1]
        || sbd.children[1]->kind != NodeKind::BracketGroup) {
        return;
    }
    for (const auto& c : sbd.children[1]->children) {
        if (c && c->kind == NodeKind::NameRef) names.push_back(c.get());
    }
    decls.assign(names.size(), nullptr);
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto* hit = scope.find_direct(names[i]->text);
        if (!hit) continue;
        for (Declaration* d : *hit) {
            if (d->ast_node == &sbd) { decls[i] = d; break; }
        }
    }
}

// The per-binding types of `sbd`'s `n_names` bindings, computed from the
// initializer's type as it can be inferred NOW. `out[i]` stays null for a
// binding no type was found for; false when the source answers nothing
// (no inferable type, not an array, not a class with exactly `n_names`
// data members). `source_ok`, when given, may veto the inferred source
// type before anything is derived from it.
static bool compute_structured_binding_types(
    const Node& sbd, std::size_t n_names, SymbolTable& st,
    const Scope* scope, const InstanceRegistry* registry,
    std::vector<NodePtr>& out, bool (*source_ok)(const Node&) = nullptr) {
    out.clear();
    if (!scope || sbd.children.size() < 3 || n_names == 0
        || !sbd.children[0] || !sbd.children[2]) {
        return false;
    }
    const Node& type_slot = *sbd.children[0];
    const Node& init = *sbd.children[2];

    bool has_ref = false;
    bool has_const = false;
    PunctuatorId ref_punct = PunctuatorId::Invalid;
    bool has_volatile = false;
    inspect_binding_qualifiers(type_slot, has_ref, has_const, ref_punct,
                               &has_volatile);

    // Resolve source type via the initializer.
    NodePtr source_type = infer_type(init, st, scope, registry);
    if (NodePtr literal = string_literal_lvalue_type(init)) source_type = std::move(literal);   // an array (#2517)
    if (!source_type || semantics::is_undeduced_class(*source_type, scope)) return false;
    if (source_ok && !source_ok(*source_type)) return false;
    // #2586 — E is declared as `auto& e = init;` would be
    // ([dcl.struct.bind]/1), so its type carries the cv of a member
    // access exactly as that deduction's does (resolve_auto.cpp
    // `resolve_var_decl`): `auto& [c, n] = t;` in a const member function
    // names a subobject of a const `t`. `infer_type` answers a member's
    // DECLARED type; the one member-access cv rule adds the object's.
    source_type = qualify_member_expression_type(
        std::move(source_type), init,
        DecltypeCategoryContext{&st, scope, registry});
    if (!source_type) return false;

    // Array source: peel the reference/cv the initializer's inferred
    // type may carry (`auto& [a, b] = arr;` infers `int (&)[2]`) before
    // asking whether it is an array at all.
    const Node* array_elem_type = nullptr;
    // #2534 — [dcl.struct.bind]/1: a REFERENCE binding declaration
    // (`auto&` / `auto&&`) deduces E from the initializer, so a const
    // source makes E `const P` and each binding names a subobject of a
    // const object — `const S` for a non-mutable, non-reference data
    // member ([basic.type.qualifier]/1, [dcl.struct.bind]/5), an element
    // of a const array alike. The written `const` (`has_const`) was the
    // only one the per-binding type carried, so `const P p; auto& [x] =
    // p;` typed `x` as a plain `S&` and every const-sensitive reader
    // (the receiver of a member call, the implicit object of a
    // conversion function, `decltype(x)`) saw a non-const object. A
    // by-value `auto [x] = p` copies into a non-const E: no const.
    bool source_const = false;
    bool source_volatile = false;  // #2590 — the same rule for volatile
    {
        const Node* base = source_type.get();
        while (base && (base->kind == NodeKind::ReferenceType
                        || base->kind == NodeKind::QualifiedType)) {
            base = ast_helpers::child_at(*base, 0);
        }
        // The one cv predicate: it walks the reference and the cv
        // chain, and peels a pinned alias (`using CP = const P;`).
        source_const = value_category::is_cv_qualified_type(
            source_type.get(), KeywordId::Const, {});
        source_volatile = value_category::is_cv_qualified_type(
            source_type.get(), KeywordId::Volatile, {});
        if (base && base->kind == NodeKind::ArrayType
            && !base->children.empty()) {
            array_elem_type = base->children[0].get();
        }
    }
    // Class source: the member-wise protocol. `class_decl_for_type`
    // does the reference / cv / alias peeling and the instance-key
    // ladder itself, so it is handed the inferred type as it came.
    const Declaration* class_decl =
        array_elem_type ? nullptr
                        : class_decl_for_type(*source_type, st, scope,
                                              registry);
    if (!array_elem_type && !class_decl) return false;
    // #2678 — [dcl.struct.bind]/4 decides by the `std::tuple_size<E>`
    // trigger ALONE, ahead of the member-wise protocol: a class that is
    // tuple-like is never decomposed member-wise, even when it is also
    // an aggregate with exactly as many members as bindings (`get<0>`
    // may well name the SECOND member). The binding stays untyped here
    // and `desugar_tuple_like_bindings` rewrites it — early, or from the
    // resolve fixpoint once E is known — before anything is deduced
    // from a member-wise answer that would then go stale.
    // #2783 — asked of E with its cv: the written one, and for a
    // reference binding the source's (`const M cm; auto& [a, b] = cm;`
    // asks `tuple_size<const M>`), the rule the rewrite applies.
    if (class_decl
        && is_tuple_like_binding_source(
               st, scope, *source_type, has_const || (has_ref && source_const),
               has_volatile || (has_ref && source_volatile), has_ref))
        return false;
    if (class_decl) {
        // #2589 — [dcl.struct.bind]/5: the members are E's direct ones
        // or ALL those of ONE unambiguous base (`struct D : B {};`
        // binds `B::a`, `B::n`). A hierarchy that splits them over two
        // classes, or holds them in two subobjects, is ill-formed and
        // types nothing here (the lowering diagnoses it); one this
        // layer cannot read answers nothing either.
        const StructuredBindingMemberClass mc =
            structured_binding_member_class(class_decl);
        if (mc.verdict != StructuredBindingMemberClass::Found || !mc.cls) {
            return false;
        }
        class_decl = mc.cls;
        // [dcl.struct.bind]/4 — the member-wise protocol applies only
        // when the class has EXACTLY as many data members as there are
        // bindings. The check is what keeps this off a tuple-like
        // source that the `get<I>` rewrite is the right answer for and
        // that reached here anyway because its initializer was not
        // inferable when `desugar_tuple_like_bindings` ran: cpplet's
        // `std::tuple` holds its elements in ONE recursive `__elems_`
        // member, so a member-wise walk would confidently hand binding
        // 0 the type of the whole storage. Without a count that
        // matches, answer nothing and leave the binding untyped.
        if (!class_decl->ast_node) return false;
        if (!ast_helpers::field_decl_type_at(*class_decl->ast_node,
                                             n_names - 1)
            || ast_helpers::field_decl_type_at(*class_decl->ast_node,
                                               n_names)) {
            return false;
        }
    }

    out.resize(n_names);
    for (std::size_t i = 0; i < n_names; ++i) {
        const Node* per_type =
            array_elem_type
                ? array_elem_type
                : (class_decl->ast_node
                       ? ast_helpers::field_decl_type_at(*class_decl->ast_node, i)
                       : nullptr);
        if (!per_type) continue;
        // #2534 — [dcl.stc]/9: a `mutable` member of a const object is
        // not const, whether the const is WRITTEN on the binding
        // (`const auto& [a, b] = p;`) or INHERITED from a const source
        // (`auto& [a, b] = cp;`). Read from the member's Declaration
        // (`is_mutable_member`, the one datum every mutable reader
        // uses); -1 = the Declaration was not found, which keeps the
        // pre-#2534 answer: the written const applies, nothing is
        // inherited.
        int member_mutable = 0;
        if (!array_elem_type) {
            member_mutable = member_is_mutable(*class_decl, i);
        }
        // The source object's cv reaches a reference binding's
        // subobject, except a mutable member's const ([dcl.stc]/9 — its
        // volatile still applies, [expr.ref]/6.2) and anything on a
        // reference member (the cv would apply to the reference itself
        // and is ignored, [dcl.ref]/1 — `add_cv_to_object_type`). A
        // qualifier the member already has is not added twice.
        const bool inherit_const =
            has_ref && source_const && member_mutable == 0;
        const bool inherit_volatile = has_ref && source_volatile;
        const bool written_const = has_const && member_mutable != 1;
        out[i] = wrap_per_binding_type(
            *per_type, written_const || inherit_const,
            has_volatile || inherit_volatile, has_ref, ref_punct);
    }
    return true;
}

int type_structured_binding_names_impl(const Node& sbd, SymbolTable& st,
                                        const Scope* scope,
                                        const InstanceRegistry* registry) {
    if (!scope) return 0;
    std::vector<const Node*> names;
    std::vector<Declaration*> decls;
    structured_binding_names_and_decls(sbd, *scope, names, decls);
    bool any_open = false;
    for (const Declaration* d : decls) {
        if (d && !d->synthesized_type) any_open = true;
    }
    if (!any_open) return 0;
    std::vector<NodePtr> types;
    if (!compute_structured_binding_types(sbd, names.size(), st, scope,
                                          registry, types)) {
        return 0;
    }
    int typed = 0;
    for (std::size_t i = 0; i < names.size(); ++i) {
        Declaration* d = decls[i];
        if (!d || d->synthesized_type || !types[i]) continue;
        d->synthesized_type = std::move(types[i]);
        ++typed;
    }
    return typed;
}

// Register names introduced by a `StructuredBindingDecl` against the
// current scope. Children layout: (Type, BracketGroup(NameRefs), Init).
// The Declarations are created here unconditionally; their TYPE is a
// separate question answered by `type_structured_binding_names_impl`
// above, which is re-asked from resolve_auto.cpp for as long as the
// resolve fixpoint runs.
//
// Reference / const qualifiers on the binding (`auto&`, `const auto&`,
// `auto&&`) are mirrored into each binding's `synthesized_type`,
// including the `&` vs `&&` `punct_id` stamp the user wrote (#1227 —
// see `wrap_per_binding_type`).
void register_structured_binding(SymbolTable& st, const Node& sbd,
                                  Scope* parent) {
    if (sbd.children.size() < 3) return;
    const Node& bracket = *sbd.children[1];
    if (bracket.kind != NodeKind::BracketGroup) return;

    for (const auto& c : bracket.children) {
        if (!c || c->kind != NodeKind::NameRef) continue;
        const std::string_view nm = name_of(*c, st);
        if (nm.empty()) continue;
        Declaration* d = st.make_declaration(nm, DeclKind::Variable,
                                              parent, &sbd);
        d->location = c->start_loc;
    }
    // Type bindings in resolve_auto_types, after name resolution has
    // populated the source field types. A snapshot taken while building
    // scopes has unpinned template heads and never sees their defaults.
    // The fixpoint already revisits every binding whose type is absent.
}

// #1496 family 3 — the scope a class BODY is lexically enclosed by,
// i.e. the scope that owns the class's own Declaration. While a body is
// being visited that is `class_scope->parent` in every case but one:
// the forward -> definition upgrade of a class TEMPLATE
// (`template<class D> class C;` … `template<class D> class C { … };`).
// There the class scope is the FORWARD declaration's, already spliced
// under the forward's TemplateParams scope, and the definition's own
// TemplateDecl handler re-parents it only AFTER the body visit — so a
// body-time `parent` is a TemplateParams scope, never the scope the
// class is declared in. Template-parameter scopes never own a class, a
// friend or a namespace member, so skipping them yields the enclosing
// scope in both shapes.
Scope* class_body_enclosing_scope(Scope* class_scope) {
    Scope* s = class_scope ? class_scope->parent : nullptr;
    while (s && s->kind == ScopeKind::TemplateParams && s->parent) {
        s = s->parent;
    }
    return s;
}

// [temp.friend]/1, [temp.inst]/3 — a friend FUNCTION declared (not
// defined) in the body of a class TEMPLATE is a templated entity, not
// a function: `template<class T> class W { friend int peek(const W&); };`
// declares nothing callable until a specialization is instantiated,
// and then `W<int>`'s instantiated friend declares `peek(const W<int>&)`
// — the SAME function a namespace-scope `int peek(const W<int>&) {…}`
// defines ([basic.def]/1, [class.friend]/6). The DeclModifierList
// friend arm registered the PATTERN's declaration in the enclosing
// namespace exactly as it does a non-template class's, so every
// overload set for `peek` held a bodyless `peek(const W&)` whose `W`
// is the pattern's injected-class-name next to the definition: the two
// tie, the call is left unpinned (`call target unresolved: peek` when
// only ADL can reach the definition — a call from outside the
// namespace — and silent luck through the lowering's by-name fallback
// otherwise). The instance's own friend redeclaration, which the
// instantiator registers from the instantiated body, is the real
// namespace member and collapses onto the definition through
// `drop_forward_redeclarations`. So the pattern's declaration leaves
// `by_name`, exactly as an inline (hidden) friend's does; it stays on
// the class's `hidden_friends` for ADL on a still-dependent argument
// (adl.cpp's CB-211 fallback) and in `decls_`. Nested (member) classes
// of the pattern are templated too; a member class TEMPLATE runs this
// from its own TemplateDecl.
void retire_pattern_friend_declarations(Declaration* cls) {
    if (!cls) return;
    for (Declaration* fd : cls->hidden_friends) {
        if (!fd || !fd->ast_node || !fd->owning_scope) continue;
        const NodeKind k = fd->ast_node->kind;
        if (k != NodeKind::FuncDecl && k != NodeKind::FuncDef) continue;
        auto it = fd->owning_scope->by_name.find(fd->name);
        if (it == fd->owning_scope->by_name.end()) continue;
        auto& v = it->second;
        v.erase(std::remove(v.begin(), v.end(), fd), v.end());
    }
    Scope* cs = cls->introduced_scope;
    if (cs && cs->kind == ScopeKind::TemplateParams) {
        Scope* ci = nullptr;
        for (Scope* ch : cs->children) {
            if (ch && ch->kind == ScopeKind::Class && ch->owning_decl == cls) {
                ci = ch;
                break;
            }
        }
        cs = ci;
    }
    if (!cs || cs->kind != ScopeKind::Class) return;
    for (auto& [_, decls] : cs->by_name) {
        for (Declaration* m : decls) {
            if (!m || m == cls || m->kind != DeclKind::Type) continue;
            if (m->is_template || !m->introduced_scope) continue;
            if (m->introduced_scope->kind != ScopeKind::Class
                || m->introduced_scope->parent != cs) continue;
            retire_pattern_friend_declarations(m);
        }
    }
}

// Forward decl so register_template_decl can dispatch back into the
// general visitor for the wrapped declaration.
void visit(SymbolTable& st, const Node& node, Scope* current);

// Non-zero while `register_template_decl` is visiting the declaration
// wrapped by a TemplateDecl. The alias-redeclaration merge (#1024)
// stands down inside a template: an alias TEMPLATE's Declaration is
// the one `register_template_decl` step 3 pins `template_decl_node` /
// the TemplateParams scope onto, and coalescing two of them would
// leave the second TemplateDecl's parameter scope spliced under the
// first alias's Declaration. (Defined above `register_var_decl`, which
// reads it too: a variable TEMPLATE is not [basic.link]/3.2's.)

// D7 (C-5) — the local copy is gone; the ONE shape accessor lives in
// `ast_helpers.h` so merge_program's cross-TU dedup can share the
// alias-equivalence predicate built on it.
using ast_helpers::alias_target_of;

// w59-r3 (#1515) — [dcl.typedef]/2 with [temp.arg]/9: the two alias
// targets name ONE class-template specialization when they differ only
// in a defaulted trailing template argument written out on one side —
// `using ofstream = basic_ofstream<char>;` (iosfwd) and `using ofstream
// = basic_ofstream<char, char_traits<char>>;` (fstream). The structural
// predicate cannot see that (the defaults live on the class template),
// and a second Declaration left EVERY lookup of `std::ofstream`
// ambiguous: the name stayed unpinned, the receiver of `o << "ab"` had
// no class and a built-in shift — or, with a better candidate set, the
// member `operator<<(const void*)` — was bound silently. The scope
// builder runs before the resolver pins the head, so the head is found
// here by name from the alias's own scope outward (a class template
// is declared before any alias naming it), and both targets are
// completed by the ONE [temp.arg]/9 completer
// (`complete_defaulted_template_args`) before the structural compare.
// One-sided: anything it cannot pin keeps the second Declaration.
bool alias_targets_equal_modulo_defaults(const Node& a, const Node& b,
                                         const Scope* from, const target::TargetInfo& ti) {
    if (a.kind != NodeKind::TemplateId || b.kind != NodeKind::TemplateId
        || a.children.size() < 2 || b.children.size() < 2 || !a.children[0]
        || !b.children[0] || !a.children[1] || !b.children[1]
        || a.children[0]->kind != NodeKind::NameRef
        || !types_equal(*a.children[0], *b.children[0])
        || a.children[1]->children.size()
               == b.children[1]->children.size()) {
        return false;
    }
    const std::string_view head = a.children[0]->text;
    const Declaration* tmpl = nullptr;
    for (const Scope* s = from; s && !tmpl; s = s->parent) {
        const auto* hit = s->find_direct(head);
        if (!hit) continue;
        for (const Declaration* d : *hit) {
            if (d && d->kind == DeclKind::Type && d->is_template
                && d->template_decl_node && d->ast_node
                && d->ast_node->kind == NodeKind::ClassDecl) {
                tmpl = d;
                break;
            }
        }
        if (!hit->empty()) break;  // the nearest declaration hides outer ones
    }
    if (!tmpl) return false;
    auto complete = [&](const Node& t) -> NodePtr {
        NodePtr c = deep_copy(t);
        if (!c) return nullptr;
        c->children[0]->resolved_decl = const_cast<Declaration*>(tmpl);
        NodePtr filled = complete_defaulted_template_args(*c, ti);
        return filled ? std::move(filled) : std::move(c);
    };
    NodePtr ca = complete(a);
    NodePtr cb = complete(b);
    return ca && cb && types_equal(*ca, *cb);
}

std::vector<NodePtr> take_type_constraints(SymbolTable& st, Node& params_mut, const Node* written_head, Scope* parent);
NodePtr put_type_constraints_first(std::vector<NodePtr> head_atoms, Node* clause);

// `concept Name = <constraint-Expr> ;` → register a Declaration of
// DeclKind::Concept under `Name` in `current`. The constraint
// expression itself is left as a borrowed pointer for the picker's
// future constraint evaluator. C++20 requires concepts be templated
// (wrapped by a TemplateDecl); this function handles only the inner
// shape — the wrapping template-params scope is built by
// register_template_decl.
// Attach a `DeductionGuide` AST node to its target class-template's
// Declaration. Children: (TemplateParamList, ArgList of guide params,
// result TemplateId). The result TemplateId's head NameRef names the
// class — we look it up in `parent` and append to its
// `deduction_guides` list. Unresolvable targets (forward decls in
// other namespaces, name typos, …) are silently dropped — the guide
// just never participates in CTAD.
void register_deduction_guide(SymbolTable& st, const Node& dg, Scope* parent) {
    if (dg.children.size() < 3) return;
    const Node& tpl_params = *dg.children[0];
    const Node& result_tid = *dg.children[2];
    if (result_tid.kind != NodeKind::TemplateId
        || result_tid.children.empty()) return;
    const Node& head = *result_tid.children[0];
    if (head.kind != NodeKind::NameRef) return;
    if (head.text.empty()) return;
    if (!parent) return;
    // `template<C T> S(T) -> S<T>;` is constrained by `C<T>`, as a template of a function is.
    if (tpl_params.kind == NodeKind::TemplateParamList) {
        Node& guide = const_cast<Node&>(dg);
        const auto clause = std::find_if(guide.children.begin(), guide.children.end(), [](const NodePtr& c) {
            return c && c->kind == NodeKind::RequiresClause; });
        Node* const written = clause != guide.children.end() ? clause->get() : nullptr;
        std::vector<NodePtr> atoms = take_type_constraints(
            st, *guide.children[0], written && !written->children.empty() ? written->children[0].get() : nullptr, parent);
        if (!atoms.empty())
            if (NodePtr made = put_type_constraints_first(std::move(atoms), written)) guide.children.push_back(std::move(made));
    }
    // Build a TemplateParams scope under `parent` so the guide's
    // `T` / `U` references inside its ArgList and result TemplateId
    // resolve to `TemplateParam` Declarations. Without this,
    // `mark_dependent_names` can't flag them as `is_dependent`, and
    // `substitute` in `apply_ctad::try_apply_guide` won't replace
    // them with the deduced types.
    Scope* tparam_scope = st.make_scope(ScopeKind::TemplateParams,
                                          parent, &dg);
    st.bind_node_scope(&dg, tparam_scope);
    if (tpl_params.kind == NodeKind::TemplateParamList) {
        for (const auto& p : tpl_params.children) {
            if (!p) continue;
            const Node* name_node = nullptr;
            if (p->kind == NodeKind::TemplateTypeParam) {
                if (!p->children.empty()) {
                    name_node = p->children[0].get();
                }
            } else if (p->kind == NodeKind::TemplateNonTypeParam) {
                if (p->children.size() >= 2) {
                    name_node = p->children[1].get();
                }
            }
            if (!name_node || name_node->kind != NodeKind::NameRef) continue;
            if (name_node->text.empty()) continue;
            Declaration* pd = st.make_declaration(name_node->text,
                                                   DeclKind::TemplateParam,
                                                   tparam_scope, p.get());
            pd->location = p->start_loc;
            pd->is_dependent = true;
        }
    }
    const auto* hits = parent->find_direct(head.text);
    if (!hits) return;
    for (Declaration* d : *hits) {
        if (d->kind != DeclKind::Type) continue;
        if (!d->is_template) continue;
        // #798: a guide belongs to the TU that wrote it; it must not
        // attach to another TU's same-named unnamed-namespace template.
        if (!decl_visible_in_tu(d, dg.tu_index)) continue;
        d->deduction_guides.push_back(&dg);
        return;
    }
}

void register_concept_decl(SymbolTable& st, const Node& cd, Scope* parent) {
    if (cd.children.size() < 2) return;
    const Node& name_n = *cd.children[0];
    if (name_n.kind != NodeKind::NameRef) return;
    const std::string_view nm = name_n.text;
    if (nm.empty()) return;
    Declaration* d = st.make_declaration(nm, DeclKind::Concept,
                                          parent, &cd);
    d->location = cd.start_loc;
    d->constraint_holder = &cd;   // the body, children[1]
}

// Pull the trailing `RequiresClause` child off a FuncDecl / FuncDef
// if the source had a non-empty trailing requires-clause on the
// declarator. Returns the CLAUSE (the Expr is its child 0 — see
// `Declaration::trailing_constraint_holder`), or null. Borrowed pointer into
// the AST.
const Node* trailing_requires_clause_of(const Node& wrapped) {
    if (wrapped.kind != NodeKind::FuncDecl && wrapped.kind != NodeKind::FuncDef
        && wrapped.kind != NodeKind::CtorDecl && wrapped.kind != NodeKind::CtorDef)
        return nullptr;
    for (const auto& child : wrapped.children) {
        if (child && child->kind == NodeKind::RequiresClause
            && !child->children.empty()) return child.get();
    }
    return nullptr;
}

// Synthesise a `Concept<ParamName>` TemplateId node. Locations are
// inherited from the source TemplateNonTypeParam so any diagnostics
// point at the right span.
NodePtr synth_concept_id(std::string_view concept_name,
                          std::string_view param_name,
                          const Node& src) {
    auto cname = std::make_unique<Node>();
    cname->kind = NodeKind::NameRef;
    cname->text = concept_name;
    cname->start_loc = src.start_loc;
    cname->end_loc = src.end_loc;

    auto pname = std::make_unique<Node>();
    pname->kind = NodeKind::NameRef;
    pname->text = param_name;
    pname->start_loc = src.start_loc;
    pname->end_loc = src.end_loc;
    pname->is_dependent = true;

    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = src.start_loc;
    args->end_loc = src.end_loc;
    args->children.push_back(std::move(pname));

    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = src.start_loc;
    tid->end_loc = src.end_loc;
    tid->children.push_back(std::move(cname));
    tid->children.push_back(std::move(args));
    return tid;
}

// Structural equality of two constraint subtrees (kind, spelling,
// operator, value), locations and pins ignored.
bool same_constraint_tree(const Node& a, const Node& b) {
    if (a.kind != b.kind || a.text != b.text || a.keyword_id != b.keyword_id
        || a.punct_id != b.punct_id || a.int_value != b.int_value
        || a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        if (!a.children[i] || !b.children[i]) {
            if (a.children[i] != b.children[i]) return false;
            continue;
        }
        if (!same_constraint_tree(*a.children[i], *b.children[i])) return false;
    }
    return true;
}

// Does the `&&` spine of `expr` have a conjunct equal to `atom`?
bool conjunct_spine_contains(const Node& expr, const Node& atom) {
    if (expr.kind == NodeKind::BinaryOp
        && expr.punct_id == PunctuatorId::LogicalAnd
        && expr.children.size() == 2 && expr.children[0] && expr.children[1]) {
        return conjunct_spine_contains(*expr.children[0], atom)
            || conjunct_spine_contains(*expr.children[1], atom);
    }
    return same_constraint_tree(expr, atom);
}

NodePtr synth_logical_and(NodePtr lhs, NodePtr rhs) {
    auto out = std::make_unique<Node>();
    out->kind = NodeKind::BinaryOp;
    out->punct_id = PunctuatorId::LogicalAnd;
    out->start_loc = lhs->start_loc;
    out->end_loc = rhs->end_loc;
    out->children.push_back(std::move(lhs));
    out->children.push_back(std::move(rhs));
    return out;
}

// Helper: pull the (NameRef, TemplateArgList) pair out of a wrapped
// decl whose name slot is a TemplateId. Returns true on the spec
// shape; the out-params point into the source AST.
bool declares_a_function(const Node& n) {
    return n.kind == NodeKind::FuncDef || n.kind == NodeKind::FuncDecl || n.kind == NodeKind::CtorDef
        || n.kind == NodeKind::CtorDecl;
}
// The return type, which a constructor has not, comes before the name.
std::size_t function_name_index(const Node& fn) {
    return fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::CtorDecl ? 0 : 1;
}

bool wrapped_template_id_head(const Node& wrapped,
                               const Node*& out_name,
                               const Node*& out_args) {
    const Node* head = nullptr;
    if (wrapped.kind == NodeKind::ClassDecl || wrapped.kind == NodeKind::CtorDef
        || wrapped.kind == NodeKind::CtorDecl) {
        if (!wrapped.children.empty()) head = wrapped.children[0].get();
    } else if (wrapped.kind == NodeKind::FuncDef
                || wrapped.kind == NodeKind::FuncDecl
                || wrapped.kind == NodeKind::VarDecl) {
        if (wrapped.children.size() >= 2) head = wrapped.children[1].get();
    }
    if (!head || head->kind != NodeKind::TemplateId) return false;
    if (head->children.size() < 2) return false;
    const Node& name = *head->children[0];
    // #3065 — an operator-function-id (`operator< <long>`, the member
    // `operator()<char>` moved into its class) specialises like a name. A
    // conversion-function-id takes no template arguments; it has a list
    // here as the specialisation of a conversion function template.
    if (name.kind != NodeKind::NameRef && name.kind != NodeKind::OperatorName) return false;
    out_name = head->children[0].get();
    out_args = head->children[1].get();
    return true;
}

// #3165 — the head of a specialisation declared through a QUALIFIED
// name, outside the scope of its template: an explicit specialisation
// may be declared in any scope in which the primary may be defined
// ([temp.expl.spec]/3), a partial one likewise
// ([temp.spec.partial.general]/6), and its name is then looked up in
// the scope the qualifier nominates ([dcl.meaning.general]/2):
// `template<> struct ns::End<int*>`, `template<class T> struct
// ns::Outer::In<T*>`, `template<> int ns::f<int>(int)`. The parser
// spells the head either `(TemplateId (QualifiedName ns End) args)` or
// `(QualifiedName ns (TemplateId End args))`. Returns the namespace or
// class scope the qualifier names, with the leaf name and the argument
// list in the out-params; null when the head is not that shape or the
// qualifier denotes no single scope — a TemplateId qualifier (a member
// of a class template's specialisation, `template<> template<> struct
// A<int>::B<char>`) among them, whose head stays unregistered.
Scope* qualified_template_id_head(SymbolTable& st, const Node& wrapped,
                                  Scope* parent, const Node*& out_name,
                                  const Node*& out_args) {
    const Node* head = nullptr;
    if (wrapped.kind == NodeKind::ClassDecl) {
        if (!wrapped.children.empty()) head = wrapped.children[0].get();
    } else if (wrapped.kind == NodeKind::FuncDef
                || wrapped.kind == NodeKind::FuncDecl
                || wrapped.kind == NodeKind::VarDecl) {
        if (wrapped.children.size() >= 2) head = wrapped.children[1].get();
    }
    if (!head) return nullptr;
    const Node* qn = nullptr;
    const Node* tid = nullptr;
    const Node* leaf = nullptr;
    if (head->kind == NodeKind::TemplateId && head->children.size() >= 2
        && head->children[0]
        && head->children[0]->kind == NodeKind::QualifiedName
        && head->children[0]->children.size() >= 2) {
        qn = head->children[0].get();
        tid = head;
        leaf = qn->children.back().get();
    } else if (head->kind == NodeKind::QualifiedName
               && head->children.size() >= 2 && head->children.back()
               && head->children.back()->kind == NodeKind::TemplateId
               && head->children.back()->children.size() >= 2) {
        qn = head;
        tid = head->children.back().get();
        leaf = tid->children[0].get();
    }
    if (!leaf || !tid->children[1]
        || tid->children[1]->kind != NodeKind::TemplateArgList) {
        return nullptr;
    }
    // The same leaf shapes `wrapped_template_id_head` accepts (#3065).
    if (leaf->kind != NodeKind::NameRef
        && !(leaf->kind == NodeKind::OperatorName
             && !conv_target_of_operator_name(*leaf))) {
        return nullptr;
    }
    Scope* owner = out_of_line_owner_scope(st, *qn, parent);
    if (!owner
        || (owner->kind != ScopeKind::Namespace
            && owner->kind != ScopeKind::Global
            && owner->kind != ScopeKind::Class)) {
        return nullptr;
    }
    out_name = leaf;
    out_args = tid->children[1].get();
    return owner;
}

// #2842 — the redeclaration test for a class specialisation. A
// specialisation may be declared without a body and defined later
// ([temp.expl.spec]/1, [temp.spec.partial]/1); both declare ONE entity,
// and two declarations of a template entity are the same one when their
// template-heads and argument lists are EQUIVALENT ([temp.over.link]/5-7:
// token for token, a template parameter matching the parameter at the
// same position of the other head). The written trees are compared under
// that positional renaming — never by deduction, which would merge two
// distinct partial specialisations whose patterns merely absorb each
// other under different constraints.
bool spec_trees_equivalent(const Node* a, const Node* b,
                           const std::vector<std::string_view>& a_names,
                           const std::vector<std::string_view>& b_names) {
    if (!a || !b) return a == b;
    if (a->kind != b->kind || a->keyword_id != b->keyword_id
        || a->punct_id != b->punct_id || a->is_pack != b->is_pack
        || a->int_value != b->int_value
        || a->is_noexcept != b->is_noexcept
        || a->is_volatile_method != b->is_volatile_method
        || a->type_modifiers != b->type_modifiers
        || a->float_spelling() != b->float_spelling()
        || a->ud_suffix != b->ud_suffix
        || a->children.size() != b->children.size()) {
        return false;
    }
    if (a->text != b->text) {
        bool renamed = false;
        for (std::size_t i = 0; i < a_names.size() && !a->text.empty();
             ++i) {
            if (a_names[i] == a->text) {
                renamed = b_names[i] == b->text;
                break;
            }
        }
        if (!renamed) return false;
    } else if (!a->text.empty()) {
        // The same spelling must not name a parameter on only one side
        // (`template<class T, class U> S<T, U>` vs `<class U, class T>
        // S<T, U>` are two different patterns).
        for (std::size_t i = 0; i < a_names.size(); ++i) {
            const bool in_a = a_names[i] == a->text;
            const bool in_b = b_names[i] == b->text;
            if (in_a != in_b) return false;
        }
    }
    for (std::size_t i = 0; i < a->children.size(); ++i) {
        if (!spec_trees_equivalent(a->children[i].get(), b->children[i].get(),
                                   a_names, b_names)) {
            return false;
        }
    }
    return true;
}

void normalize_template_signature_type(NodePtr& type, SymbolTable& st,
                                       const Scope* scope);

// Do two trees with the same spelling name different entities: the `A` of one namespace and the `A` of another,
// `::A` beside `A`? Each name is looked up where it stands, and an alias is read through, so `n::B` and `m::B` differ
// if they are aliases of different classes, and not if both are `int`. What lookup does not find is no difference.
bool names_differ(const Node* a, const Scope* a_scope, const Node* b, const Scope* b_scope, SymbolTable& st,
                  const std::vector<std::string_view>& parameters, int depth = 0) {
    struct Named {
        SmallVec<const Declaration*, 4> found;
        const Node* type = nullptr;
        const Scope* scope = nullptr;
    };
    const auto read = [&](const Node* n, const Scope* scope) {
        Named out{{}, n, scope};
        for (int hop = 0; hop < 32 && n && scope; ++hop) {
            if (n->kind != NodeKind::NameRef && n->kind != NodeKind::QualifiedName) return out;
            LookupRequest req;
            req.from_scope = const_cast<Scope*>(scope);
            req.tu = n->tu_index;
            if (n->kind == NodeKind::NameRef) req.path.push_back(n->text);
            else for (const auto& c : n->children) {
                if (!c || c->kind != NodeKind::NameRef) return out;
                req.path.push_back(c->text);
            }
            apply_global_qualifier(st, *n, req);
            const LookupResult hit = lookup_visible_at(st, req, n->tu_order);
            out.found.clear();
            for (const Declaration* const d : hit.candidates) out.found.push_back(d);
            const Declaration* const d = hit.candidates.size() == 1 ? hit.candidates[0] : nullptr;
            const Node* const made = d && d->kind == DeclKind::Type && !d->is_template ? d->ast_node : nullptr;
            const std::size_t slot = made && made->kind == NodeKind::UsingAliasDecl ? 1 : 0;
            if (!made || (slot == 0 && made->kind != NodeKind::TypedefDecl) || made->children.size() <= slot
                || !d->owning_scope) return out;
            n = made->children[slot].get();
            scope = d->owning_scope;
            out = Named{{}, n, scope};
        }
        return out;
    };
    if (!a || !b || depth > 32) return false;
    if (a->kind == NodeKind::NameRef
        && std::find(parameters.begin(), parameters.end(), a->text) != parameters.end()) return false;
    const Named x = read(a, a_scope);
    const Named y = read(b, b_scope);
    if (!x.type || !y.type) return false;
    if (!x.found.empty() && !y.found.empty())
        return x.found.size() != y.found.size() || !std::equal(x.found.begin(), x.found.end(), y.found.begin());
    if (x.type->kind != y.type->kind) return !x.found.empty() || !y.found.empty();
    // `X<T>::type`: the names after the first are looked up in it.
    const std::size_t n = std::min(x.type->children.size(), y.type->children.size());
    for (std::size_t i = 0; i < (x.type->kind == NodeKind::QualifiedName ? std::min<std::size_t>(n, 1) : n); ++i)
        if (names_differ(x.type->children[i].get(), x.scope, y.type->children[i].get(), y.scope, st, parameters,
                         depth + 1)) return true;
    return false;
}

// The parts of a specialisation's TemplateDecl that make up its
// identity: the parameter list, the head's requires-clause (type-
// constraints are already folded into it), and the written arguments.
// #2882 — the arguments are the same when they are the same TYPES
// ([temp.type]/1): `S<unsigned long>` and `S<UL>` (a typedef of it), or
// `S<size_t>` on LP64, are one specialisation. Arguments that differ as
// written are compared again with every alias declared so far peeled,
// each side looked up from its own template-head scope — the
// `normalize_template_signature_type` rule the function-specialisation
// matcher (#2271) and the parameter-list match (#2363) already use — so
// a template parameter still renames by position, and a name nothing
// declares yet stays as written.
bool class_specializations_declare_same_entity(SymbolTable& st,
                                               const Node& a_td,
                                               const Node* a_args,
                                               const Node& b_td,
                                               const Node* b_args) {
    if (a_td.children.empty() || b_td.children.empty()) return false;
    const Node* a_params = a_td.children[0].get();
    const Node* b_params = b_td.children[0].get();
    if (!a_params || !b_params
        || a_params->kind != NodeKind::TemplateParamList
        || b_params->kind != NodeKind::TemplateParamList
        || a_params->children.size() != b_params->children.size()) {
        return false;
    }
    std::vector<std::string_view> a_names;
    std::vector<std::string_view> b_names;
    for (std::size_t i = 0; i < a_params->children.size(); ++i) {
        const Node* an = a_params->children[i]
            ? ast_helpers::template_param_name_node(*a_params->children[i])
            : nullptr;
        const Node* bn = b_params->children[i]
            ? ast_helpers::template_param_name_node(*b_params->children[i])
            : nullptr;
        a_names.push_back(an ? an->text : std::string_view{});
        b_names.push_back(bn ? bn->text : std::string_view{});
    }
    // The parameter NODES compare with their name slots renamed, so a
    // kind / pack / non-type-type difference keeps two heads apart.
    if (!spec_trees_equivalent(a_params, b_params, a_names, b_names)) {
        return false;
    }
    auto requires_of = [](const Node& td) -> const Node* {
        return td.children.size() >= 3 && td.children[1]
                   && td.children[1]->kind == NodeKind::RequiresClause
            ? td.children[1].get() : nullptr;
    };
    if (!spec_trees_equivalent(requires_of(a_td), requires_of(b_td),
                               a_names, b_names)) {
        return false;
    }
    const Scope* a_scope = st.scope_for(&a_td);
    const Scope* b_scope = st.scope_for(&b_td);
    if (spec_trees_equivalent(a_args, b_args, a_names, b_names))
        return !names_differ(a_args, a_scope, b_args, b_scope, st, a_names);
    if (!a_args || !b_args
        || a_args->children.size() != b_args->children.size()) {
        return false;
    }
    if (!a_scope || !b_scope) return false;
    for (std::size_t i = 0; i < a_args->children.size(); ++i) {
        const Node* a = a_args->children[i].get();
        const Node* b = b_args->children[i].get();
        if (!a || !b || names_differ(a, a_scope, b, b_scope, st, a_names)) return false;
        if (spec_trees_equivalent(a, b, a_names, b_names)) continue;
        NodePtr an = deep_copy(*a);
        NodePtr bn = deep_copy(*b);
        normalize_template_signature_type(an, st, a_scope);
        normalize_template_signature_type(bn, st, b_scope);
        if (!spec_trees_equivalent(an.get(), bn.get(), a_names, b_names)) {
            return false;
        }
    }
    return true;
}

bool class_decl_has_body(const Node& cls) {
    for (const auto& c : cls.children) {
        if (c && c->kind == NodeKind::ClassBody) return true;
    }
    return false;
}

// Is the declaration of the template `td`, `inner` without its specifiers, a definition? That of a function is
// not asked for here.
bool defines_a_template(const Node& td, const Node& inner, const Scope& owner) {
    if (inner.kind == NodeKind::ClassDecl) return class_decl_has_body(inner);
    if (inner.kind == NodeKind::ConceptDecl) return true;
    if (inner.kind != NodeKind::VarDecl) return false;
    // In a class a member is declared once.
    const Node* const wrapped = td.children.empty() ? nullptr : td.children.back().get();
    return owner.kind == ScopeKind::Class || !wrapped || wrapped->kind != NodeKind::DeclModifierList
        || std::none_of(wrapped->children.begin(), wrapped->children.end(), [](const NodePtr& c) {
               return c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Extern; });
}

// Is `prior` another definition, in one translation unit, of what `td` with the declaration `inner` defines?
bool defined_before(const Node* prior, const Node& td, const Node& inner, const Scope& owner) {
    if (!prior || prior == &td) return false;
    const Node* const other = template_wrapped_decl(*prior);
    return other && other->kind == inner.kind && other->tu_index == inner.tu_index
        && defines_a_template(td, inner, owner) && defines_a_template(*prior, *other, owner);
}

// Says that `td` defines again what a declaration `prior` defines.
void note_second_definition(SymbolTable& st, const Node* prior, const Node& td, const Node& inner,
                            const Scope& owner, std::string_view name) {
    if (defined_before(prior, td, inner, owner))
        st.note_ill_formed_template(inner.start_loc, "redefinition of '" + std::string(name) + "'");
}

// The specializations of class and variable templates, `name` with arguments in `scope`, whose template was not
// declared above them. Non-null while `build_scopes` walks the tree; its end tells what is wrong with each.
struct SpecializationAhead {
    const Node* name = nullptr;
    Scope* scope = nullptr;
};
std::vector<SpecializationAhead>* g_specializations_ahead = nullptr;

// Register the wrapped decl of a specialisation. Skips the
// scope-by-name registration that `register_func_def` /
// `register_struct_decl` would normally do (specialisations are
// reached only via their primary's spec list), but does build the
// inner Function / Class scope and walks the body so members /
// params land in the correct sub-scope.
void register_specialization_body(SymbolTable& st, const Node& wrapped,
                                   Declaration* spec, Scope* parent) {
    if (declares_a_function(wrapped)) {
        Scope* func_scope = st.make_scope(ScopeKind::Function, parent, &wrapped);
        spec->introduced_scope = func_scope;
        st.bind_node_scope(&wrapped, func_scope);
        // Params.
        const std::size_t params = function_name_index(wrapped) + 1;
        if (wrapped.children.size() > params
            && wrapped.children[params]->kind == NodeKind::ParamList) {
            for (const auto& pd : wrapped.children[params]->children) {
                if (pd->kind != NodeKind::ParamDecl) continue;
                if (pd->children.size() < 2) continue;
                const std::string_view pn = name_of(*pd->children[1], st);
                if (pn.empty()) continue;
                Declaration* p = st.make_declaration(pn, DeclKind::Variable,
                                                     func_scope, pd.get());
                p->location = pd->start_loc;
            }
        }
        // Body block.
        const Node* const body_p = wrapped.kind == NodeKind::CtorDef ? wrapped.children.back().get()
            : wrapped.kind == NodeKind::FuncDef && wrapped.children.size() >= 4 ? wrapped.children[3].get() : nullptr;
        if (body_p && body_p->kind == NodeKind::TryStmt) visit(st, *body_p, func_scope);
        if (body_p && body_p->kind == NodeKind::Block) {
            const Node& body = *body_p;
            Scope* block_scope = st.make_scope(ScopeKind::Block, func_scope, &body);
            st.bind_node_scope(&body, block_scope);
            visit_children(st, body, block_scope);
        }
    } else if (wrapped.kind == NodeKind::ClassDecl) {
        Scope* class_scope = st.make_scope(ScopeKind::Class, parent, &wrapped);
        spec->introduced_scope = class_scope;
        // Specialisation class scopes need `owning_decl` set too so
        // round-trip Scope ↔ Declaration is uniform with the primary
        // template's class scope. Member-template canonicalisation
        // (see `materialize_one` in instantiate_materialize.cpp) uses this back-
        // pointer to derive the enclosing-class prefix for member-
        // template instances (`A<void>::operator()<int, int>` vs.
        // `B<void>::operator()<int, int>`).
        class_scope->owning_decl = spec;
        st.bind_node_scope(&wrapped, class_scope);
        record_base_classes(st, wrapped, spec, parent);
        visit_class_body(st, wrapped, *spec, class_scope);
    }
}

// TemplateDecl wraps a ClassDecl / FuncDef / FuncDecl. Build a
// TemplateParams scope between `parent` and the wrapped decl's
// introduced scope so lookups for `T` inside the body resolve to
// the template parameter declaration. The wrapped Declaration itself
// is still registered in `parent` (callers look it up by its plain
// name, not through the TemplateParams scope).
//
// Specialisation shape: when the wrapped decl's name slot is a
// TemplateId (e.g. `Box<int>` / `f<int>`), this is an explicit
// specialisation. We side-register it through
// `SymbolTable::make_specialization` against the primary template's
// Declaration, so ordinary name lookup never sees the spec — only
// the primary, with specs reached through the side table.
// #2271: a function specialization belongs to the primary whose
// substituted function type it declares, not the first same-name template.
void normalize_template_signature_type(NodePtr& type, SymbolTable& st,
                                       const Scope* scope) {
    // Scope construction precedes the ordinary name-resolution pass.
    // Normalize owned signature copies with lookup from each declaration's
    // own scope, so an already-declared alias has its usual type identity.
    auto pin_name = [&](NodePtr& n, const Scope* scope) {
        if (!n) return;
        if (!n->resolved_decl && (n->kind == NodeKind::NameRef
                                  || n->kind == NodeKind::QualifiedName)) {
            LookupRequest req;
            req.kind = LookupKind::TypeOnly;
            req.from_scope = const_cast<Scope*>(scope);
            if (n->kind == NodeKind::NameRef) req.path.push_back(n->text);
            else {
                for (const auto& c : n->children) {
                    if (!c || c->kind != NodeKind::NameRef) {
                        req.path.clear(); break;
                    }
                    req.path.push_back(c->text);
                }
            }
            if (!req.path.empty()) {
                apply_global_qualifier(st, *n, req);
                const LookupResult hit = lookup(st, req);
                if (!hit.is_ambiguous && hit.candidates.size() == 1)
                    n->resolved_decl = const_cast<Declaration*>(hit.candidates[0]);
            }
        }
    };
    auto normalize = [&](auto&& self, NodePtr& n, const Scope* scope,
                         int depth) -> void {
        if (!n || depth > 16) return;
        pin_name(n, scope);
        const Node* peeled = peel_type_alias_chain(n.get(), st, scope, nullptr);
        if (peeled && peeled != n.get()) n = deep_copy(*peeled);
        for (std::size_t k = 0; k < n->children.size(); ++k) {
            // A template head is not a type argument: expanding an alias
            // template's bare head would discard its argument bindings.
            if (n->kind == NodeKind::TemplateId && k == 0) {
                pin_name(n->children[k], scope);
                continue;
            }
            self(self, n->children[k], scope, depth + 1);
        }
    };
    normalize(normalize, type, scope, 0);
}

// The declarations in `owner` of which a specialisation named `name` may be one: for
// `operator int` each conversion function template, `operator T` as well as `operator U*`.
std::vector<Declaration*> declarations_specialised_as(const Scope& owner, const Node& name, SymbolTable& st) {
    std::vector<Declaration*> out;
    if (!conv_target_of_operator_name(name)) {
        if (const auto* hit = owner.find_direct(name_of(name, st))) out = *hit;
        return out;
    }
    for (const auto& entry : owner.by_name) {
        for (Declaration* d : entry.second) {
            const Node* fn = d && d->is_template && d->template_decl_node
                ? template_wrapped_decl(*d->template_decl_node) : nullptr;
            if (fn && fn->kind != NodeKind::CtorDef && fn->kind != NodeKind::CtorDecl && declares_a_function(*fn)
                && fn->children.size() > 1 && fn->children[1] && conv_target_of_operator_name(*fn->children[1]))
                out.push_back(d);
        }
    }
    return out;
}

// Is a template declared that a specialization `name<…>` in `owner` can be one of?
bool template_declared_for(const Scope& owner, const Node& name, SymbolTable& st) {
    const std::vector<Declaration*> found = declarations_specialised_as(owner, name, st);
    return std::any_of(found.begin(), found.end(), [&](const Declaration* d) {
        return d && d->is_template && decl_visible_in_tu(d, name.tu_index); });
}

bool function_specialization_matches(const Node& td, const Node& spec,
                                     const Node* args, NodePtr& completed,
                                     SymbolTable& st, const Scope* primary_scope,
                                     const Scope* spec_scope) {
    const auto& ti = st.target_info();
    const Node* fn = template_wrapped_decl(td);
    const std::size_t at = function_name_index(spec) + 1;
    if (!fn || !declares_a_function(*fn) || function_name_index(*fn) + 1 != at
        || fn->children.size() <= at || !fn->children[at]
        || spec.children.size() <= at || !spec.children[at]
        || td.children.empty() || !td.children[0]) return false;
    const Node& params = *td.children[0];
    SubstitutionMap mapping;
    SubstitutionPackMap packs;
    std::unordered_set<std::string_view> names;
    std::vector<NodePtr> storage;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        if (!params.children[i]) continue;
        const Node* name = ast_helpers::template_param_name_node(*params.children[i]);
        if (!name) continue;
        names.insert(name->text);
        if (args && i < args->children.size() && args->children[i]) {
            NodePtr arg = deep_copy(*args->children[i]);
            normalize_template_signature_type(arg, st, spec_scope);
            // `template <> int s<int>()` beside `template <int N> int s()`
            // and `template <class T> int s()` specialises the second: a
            // written argument of the wrong kind names no specialisation
            // of this primary ([temp.arg]/1), whatever deduction says of a
            // parameter the signature never mentions.
            if (explicit_template_arg_fit(*params.children[i], *arg,
                                          injected_name_at(spec_scope), ti)
                == ExplicitArgFit::Misfits) {
                return false;
            }
            mapping[name->text] = arg.get();
            storage.push_back(std::move(arg));
        }
    }
    auto signature = [at](const Node& f) {
        auto t = std::make_unique<Node>();
        t->kind = NodeKind::FunctionType;
        t->keyword_id = f.keyword_id;
        t->punct_id = f.punct_id;
        t->is_volatile_method = f.is_volatile_method;
        t->is_noexcept = f.is_noexcept;
        if (at == 2) {
            t->children.push_back(deep_copy(*f.children[0]));
        } else {
            t->children.push_back(std::make_unique<Node>());
            t->children.back()->kind = NodeKind::BuiltinType;
            t->children.back()->keyword_id = KeywordId::Void;
        }
        t->children.push_back(deep_copy(*f.children[at]));
        return t;
    };
    if (!fn->children[0] || !spec.children[0]) return false;
    NodePtr pattern = signature(*fn);
    NodePtr actual = signature(spec);
    normalize_template_signature_type(pattern, st, primary_scope);
    normalize_template_signature_type(actual, st, spec_scope);
    // A forwarding reference `T&&` has the type `char&` for `T = char&` ([temp.deduct.type]/10).
    ChildList& declared = pattern->children[1]->children;
    ChildList& written = actual->children[1]->children;
    const auto referent = [](Node& param) -> NodePtr* {
        return !param.children.empty() && param.children[0] && param.children[0]->kind == NodeKind::ReferenceType
            && param.children[0]->children.size() == 1 ? &param.children[0]->children[0] : nullptr;
    };
    for (std::size_t i = 0; i < declared.size(); ++i) {
        NodePtr* const t = declared[i] ? referent(*declared[i]) : nullptr;
        if (!t || declared[i]->children[0]->punct_id != PunctuatorId::LogicalAnd || !*t
            || (*t)->kind != NodeKind::NameRef || !names.count((*t)->text)) continue;
        NodePtr name = std::move(*t);
        declared[i]->children[0] = std::move(name);
        for (std::size_t k = i; k < written.size() && (k == i || declared[i]->is_pack); ++k) {
            NodePtr* const a = written[k] ? referent(*written[k]) : nullptr;
            if (!a) return false;
            if (written[k]->children[0]->punct_id != PunctuatorId::LogicalAnd) continue;
            NodePtr type = std::move(*a);
            written[k]->children[0] = std::move(type);
        }
    }
    if (!deduce_pattern_public(*pattern, *actual, names, mapping, storage,
                                ti, /*strict_partial_spec=*/true, &packs))
        return false;
    auto full = std::make_unique<Node>();
    full->kind = NodeKind::TemplateArgList;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        const Node* p = params.children[i].get();
        if (!p) return false;
        const Node* name = ast_helpers::template_param_name_node(*p);
        if (p->is_pack) {
            if (!name) return false;
            const auto found = packs.find(name->text);
            if (found != packs.end()) {
                for (const Node* arg : found->second)
                    full->children.push_back(deep_copy(*arg));
            }
        } else if (args && i < args->children.size() && args->children[i]) {
            full->children.push_back(deep_copy(*args->children[i]));
        } else {
            const auto found = name ? mapping.find(name->text) : mapping.end();
            if (found != mapping.end()) {
                full->children.push_back(deep_copy(*found->second));
            } else {
                const Node* def = ast_helpers::template_param_default(*p);
                if (!def) return false;
                NodePtr filled = fill_default_arg(*def, mapping, &packs, spec, ti);
                if (!filled) return false;
                if (name) mapping[name->text] = filled.get();
                full->children.push_back(std::move(filled));
            }
        }
    }
    completed = std::move(full);
    return true;
}

// The redeclaration test for a FUNCTION-template explicit
// specialisation: two `template <>` declarations of one primary declare
// the same specialisation when their COMPLETED argument lists (written
// arguments plus deduction's tail, as `function_specialization_matches`
// fills them) name the same arguments ([temp.expl.spec]/1, [temp.spec]/4:
// a function template specialisation is identified by its template and
// its template arguments). Each argument is compared as a type, through
// the alias normalisation the signature match uses, so `f<>(int)` and
// `f<int>(int)` agree; anything the trees cannot prove equal stays two
// entities (the old behaviour).
bool function_specializations_name_same_entity(const Node* a_args,
                                               const Node* b_args,
                                               SymbolTable& st,
                                               const Scope* scope) {
    if (!a_args || !b_args
        || a_args->kind != NodeKind::TemplateArgList
        || b_args->kind != NodeKind::TemplateArgList
        || a_args->children.size() != b_args->children.size()) {
        return false;
    }
    static const std::vector<std::string_view> kNoNames;
    for (std::size_t i = 0; i < a_args->children.size(); ++i) {
        if (!a_args->children[i] || !b_args->children[i]) return false;
        NodePtr a = deep_copy(*a_args->children[i]);
        NodePtr b = deep_copy(*b_args->children[i]);
        normalize_template_signature_type(a, st, scope);
        normalize_template_signature_type(b, st, scope);
        if (!spec_trees_equivalent(a.get(), b.get(), kNoNames, kNoNames)) {
            return false;
        }
    }
    return true;
}

// #2363: names/defaults may change between declarations; parameter
// kinds, pack positions and the types of value parameters may not.
bool template_parameter_lists_match(const Node& old, const Node& fresh,
        SymbolTable& st, const Scope* old_scope, const Scope* new_scope,
        std::unordered_map<std::string_view, std::string_view> renamed = {}) {
    if (old.children.size() != fresh.children.size()) return false;
    for (std::size_t i = 0; i < old.children.size(); ++i) {
        const Node* a = old.children[i].get();
        const Node* b = fresh.children[i].get();
        if (!a || !b) continue;
        if (a->kind != b->kind || a->is_pack != b->is_pack) return false;
        const auto an = ast_helpers::template_param_name(*a);
        const auto bn = ast_helpers::template_param_name(*b);
        if (!an.empty() && !bn.empty()) renamed[an] = bn;
        if (a->kind == NodeKind::TemplateTemplateParam) {
            if (!a->children.empty() && !b->children.empty()
                && !template_parameter_lists_match(*a->children[0], *b->children[0],
                    st, old_scope, new_scope, renamed)) return false;
        } else if (a->kind == NodeKind::TemplateNonTypeParam
                   && !a->children.empty() && !b->children.empty()) {
            NodePtr at = deep_copy(*a->children[0]);
            NodePtr bt = deep_copy(*b->children[0]);
            normalize_template_signature_type(at, st, old_scope);
            normalize_template_signature_type(bt, st, new_scope);
            auto rename = [&](auto&& self, Node& n) -> void {
                if (n.kind == NodeKind::NameRef) {
                    const auto hit = renamed.find(n.text);
                    if (hit != renamed.end()) { n.text = hit->second; n.resolved_decl = nullptr; }
                }
                for (std::size_t j = 0; j < n.children.size(); ++j) {
                    // Only the head of a qualified-id names a parameter.
                    if (n.kind == NodeKind::QualifiedName && j > 0) continue;
                    if (n.children[j]) self(self, *n.children[j]);
                }
            };
            rename(rename, *at);
            // NTTPs apply the same array/function adjustment and discard
            // the same top-level cv as function parameters. Ask the shared
            // canonical parameter speller through a function-type shell.
            auto signature = [](NodePtr t) {
                auto fn = std::make_unique<Node>(); fn->kind = NodeKind::FunctionType;
                auto result = std::make_unique<Node>(); result->kind = NodeKind::BuiltinType;
                result->keyword_id = KeywordId::Void;
                auto pl = std::make_unique<Node>(); pl->kind = NodeKind::ParamList;
                auto pd = std::make_unique<Node>(); pd->kind = NodeKind::ParamDecl;
                pd->children.push_back(std::move(t)); pl->children.push_back(std::move(pd));
                fn->children.push_back(std::move(result)); fn->children.push_back(std::move(pl));
                return fn;
            };
            NodePtr af = signature(std::move(at)), bf = signature(std::move(bt));
            std::string ak, bk;
            if (canonical::spell(*af, ak, st.target_info())
                && canonical::spell(*bf, bk, st.target_info()) && ak != bk) return false;
        }
    }
    return true;
}

// `template <class A> struct S<A>` of `template <class X, class Y = A> struct S`:
// the default completes the argument list of the specialization, and its `A` is
// another one. The parameter gets a name that no source can spell.
void rename_parameters_named_in_defaults(const Node& td, const Node& primary, Scope& params) {
    std::unordered_set<std::string_view> in_defaults;
    std::function<void(const Node&)> names = [&](const Node& n) {
        if (n.kind == NodeKind::NameRef) in_defaults.insert(n.text);
        for (const auto& c : n.children)
            if (c) names(*c);
    };
    const auto parameters = [](const Node& t) -> const ChildList& { return t.children[0]->children; };
    for (const auto& p : parameters(primary))
        if (const Node* value = p ? ast_helpers::template_param_default(*p) : nullptr) names(*value);
    for (const auto& p : parameters(primary))
        if (const Node* own = p ? ast_helpers::template_param_name_node(*p) : nullptr)
            in_defaults.erase(own->text);
    static std::deque<std::string> storage;   // `Node::text` is a string_view
    std::unordered_map<std::string_view, std::string_view> renamed;
    for (const auto& p : parameters(td)) {
        const Node* own = p ? ast_helpers::template_param_name_node(*p) : nullptr;
        if (!own || !in_defaults.count(own->text)) continue;
        storage.push_back("\x01" + std::string(own->text));
        renamed[own->text] = storage.back();
    }
    if (renamed.empty()) return;
    std::function<void(Node&, bool)> rename = [&](Node& n, bool of_member) {
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            Node* c = n.children[i].get();
            if (!c) continue;
            // The name of a member is looked up in its class: `m.A`, `M::template A<int>`.
            const bool member = i == 0 ? n.kind == NodeKind::DesignatedInit || (of_member && n.kind == NodeKind::TemplateId)
                                       : n.kind == NodeKind::QualifiedName || n.kind == NodeKind::MemberAccess;
            const auto it = c->kind == NodeKind::NameRef && !member ? renamed.find(c->text) : renamed.end();
            if (it != renamed.end()) c->text = it->second;
            else rename(*c, member);
        }
    };
    rename(const_cast<Node&>(td), false);
    for (const auto& [from, to] : renamed) {
        auto at = params.by_name.find(from);
        if (at == params.by_name.end()) continue;
        for (Declaration* d : at->second) d->name = to;
        params.by_name[to] = std::move(at->second);
        params.by_name.erase(from);
    }
}

// Reclassify type-constrained params before walking. The parser
// can't disambiguate `template<C T>` (type-constrained: C is a
// concept) from `template<MyAlias N>` (non-type with type-alias),
// so it defaults to `TemplateNonTypeParam(NameRef C, NameRef T)`.
// Now that we have lookup, we can decide: if the first NameRef
// resolves to a `DeclKind::Concept` in the enclosing scope, the
// shape is a type-constrained type parameter. Mutate the AST
// node in place to a `TemplateTypeParam` with just the name —
// and, because that reshape erases the type-constraint from the
// parameter, its `C<T>` contribution is written back INTO the
// tree as the head `requires` clause (`head_atoms`, below), the
// same desugaring abbreviated_templates.cpp gives `f(C auto)`.
// #2715 #2718 — it used to live only on the Declaration built
// here (`synthesized_constraint`), so every OTHER consumer of the
// template's AST saw an unconstrained parameter: a class partial
// specialisation (which returns before that store and is matched
// by its head clause) and a member template of a class template
// (whose instance member is re-registered from the reshaped copy).
// A constrained-placeholder NTTP (`template<C auto V>`) keeps its
// placeholder (deduction reads it), so its `C<decltype(V)>` atom is
// re-synthesised on every registration of the tree; it joins the
// head clause only when that clause does not already carry it.
// Nothing is deep-copied into a Declaration: a copy lives outside
// the tree resolve_names walks, so its `T` is never marked
// dependent and a non-concept atom (`sizeof(T) >= 8`) evaluated
// from it falls open (the round-1 #2715 review).
std::vector<NodePtr> take_type_constraints(SymbolTable& st, Node& params_mut, const Node* written_head, Scope* parent) {
    std::vector<NodePtr> head_atoms;
    if (params_mut.kind == NodeKind::TemplateParamList) {
        for (auto& p : params_mut.children) {
            if (p->kind != NodeKind::TemplateNonTypeParam) continue;
            if (p->children.size() < 2) continue;
            const Node& ty = *p->children[0];
            const Node& nm_n = *p->children[1];
            const Node* placeholder = &ty;
            while (placeholder && (placeholder->kind == NodeKind::QualifiedType
                   || placeholder->kind == NodeKind::ReferenceType
                   || placeholder->kind == NodeKind::PointerType)
                   && !placeholder->children.empty())
                placeholder = placeholder->children[0].get();
            if (placeholder && placeholder->kind == NodeKind::ConstrainedAutoType
                && !placeholder->children.empty() && placeholder->children[0]
                && nm_n.kind == NodeKind::NameRef) {
                // A constrained placeholder NTTP constrains its deduced
                // TYPE, not its value: C<decltype(V), written-args...>.
                const Node& concept_node = *placeholder->children[0];
                auto atom = synth_concept_id({}, nm_n.text, *p);
                auto dtype = std::make_unique<Node>();
                dtype->kind = NodeKind::DecltypeExpr;
                dtype->start_loc = nm_n.start_loc;
                dtype->end_loc = nm_n.end_loc;
                dtype->children.push_back(std::move(atom->children[1]->children[0]));
                atom->children[1]->children[0] = std::move(dtype);
                if (concept_node.kind == NodeKind::TemplateId
                    && concept_node.children.size() == 2) {
                    atom->children[0] = deep_copy(*concept_node.children[0]);
                    const Node& written_args = *concept_node.children[1];
                    for (const auto& arg : written_args.children)
                        atom->children[1]->children.push_back(deep_copy(*arg));
                } else {
                    atom->children[0] = deep_copy(concept_node);
                }
                // Synthesized constraints are outside the source tree
                // walked by resolve_names, so retain the concept identity.
                atom->children[0]->resolved_decl =
                    resolve_concept_id_decl(*atom, st, parent);
                if (p->is_pack) {
                    auto fold = std::make_unique<Node>();
                    fold->kind = NodeKind::FoldExpr;
                    fold->punct_id = PunctuatorId::LogicalAnd;
                    fold->children.push_back(std::move(atom));
                    atom = std::move(fold);
                }
                if (!written_head
                    || !conjunct_spine_contains(*written_head, *atom))
                    head_atoms.push_back(std::move(atom));
                continue;
            }
            // #2707 — the type-constraint's concept name is a bare
            // `C`, a qualified `ns::C`, or either with written
            // arguments (`C<X>`, `ns::C<X>`: the constraint is
            // `C<T, X>`, [temp.param]/4).
            NodePtr atom = type_constraint_of(*p);
            if (!atom) continue;
            // The atom lives outside the source tree resolve_names
            // walks, so pin the concept identity on its head now — a
            // qualified head is unreachable to the evaluator's plain
            // scope walk otherwise. No concept: a genuine NTTP
            // (`std::size_t N`, `std::array<int, 2> A`).
            const Declaration* cd = resolve_concept_id_decl(*atom, st, parent);
            if (!cd) continue;
            atom->children[0]->resolved_decl = cd;
            if (atom->children[0]->kind == NodeKind::QualifiedName
                && !atom->children[0]->children.empty()
                && atom->children[0]->children.back())
                atom->children[0]->children.back()->resolved_decl = cd;
            head_atoms.push_back(take_type_constraint(*p, std::move(atom)));
        }
    }
    return head_atoms;
}

// The type-constraints come first in the associated constraints, then the written head clause
// ([temp.constr.decl]/3.1-3.2); the trailing clause stays on the declarator. `clause` is the written one or null;
// a new one is returned where there was none.
NodePtr put_type_constraints_first(std::vector<NodePtr> head_atoms, Node* clause) {
    NodePtr combined = std::move(head_atoms.front());
    for (std::size_t k = 1; k < head_atoms.size(); ++k)
        combined = synth_logical_and(std::move(combined), std::move(head_atoms[k]));
    if (clause && !clause->children.empty() && clause->children[0]) {
        clause->children[0] = synth_logical_and(std::move(combined), std::move(clause->children[0]));
        return nullptr;
    }
    if (clause) {
        clause->children.clear();
        clause->children.push_back(std::move(combined));
        return nullptr;
    }
    auto rc = std::make_unique<Node>();
    rc->kind = NodeKind::RequiresClause;
    rc->start_loc = combined->start_loc;
    rc->end_loc = combined->end_loc;
    rc->children.push_back(std::move(combined));
    return rc;
}

void register_template_decl(SymbolTable& st, const Node& td, Scope* parent) {
    if (td.children.size() < 2) return;

    // 1. TemplateParams scope, child of `parent`, holding the params.
    Scope* tparam_scope = st.make_scope(ScopeKind::TemplateParams, parent, &td);
    st.bind_node_scope(&td, tparam_scope);
    const OpenTemplateHead open_head(tparam_scope);

    // `template<C T>` constrains a type (see `take_type_constraints`).
    Node& td_mut = const_cast<Node&>(td);
    Node* const written_clause = td.children.size() >= 3 && td.children[1] && td.children[1]->kind == NodeKind::RequiresClause
        ? td.children[1].get() : nullptr;
    std::vector<NodePtr> head_atoms = take_type_constraints(
        st, *td_mut.children[0], written_clause && !written_clause->children.empty() ? written_clause->children[0].get() : nullptr,
        parent);
    if (!head_atoms.empty()) {
        if (NodePtr clause = put_type_constraints_first(std::move(head_atoms), written_clause))
            td_mut.children.insert(td_mut.children.begin() + 1, std::move(clause));
    }

    const Node& params = *td.children[0];
    if (params.kind == NodeKind::TemplateParamList) {
        for (const auto& p : params.children) {
            // An unnamed parameter (`class = void`) has no name node
            // and registers nothing.
            const Node* name_node = ast_helpers::template_param_name_node(*p);
            if (!name_node) continue;
            const std::string_view pn = name_of(*name_node, st);
            if (pn.empty()) continue;
            Declaration* pd = st.make_declaration(pn, DeclKind::TemplateParam,
                                                   tparam_scope, p.get());
            pd->location = p->start_loc;
            pd->is_dependent = true;
        }
    }

    // Locate the wrapped declaration and any template-level
    // `requires` clause. TemplateDecl children are:
    //   [TemplateParamList, RequiresClause?, wrapped-decl]
    // The middle child is present only when the source had a
    // `template<...> requires <Expr>` head.
    std::size_t wrapped_idx = 1;
    const Node* template_clause = nullptr;
    if (td.children.size() >= 3
        && td.children[1]->kind == NodeKind::RequiresClause) {
        if (!td.children[1]->children.empty()) {
            template_clause = td.children[1].get();
        }
        wrapped_idx = 2;
    }
    if (td.children.size() <= wrapped_idx) return;
    const Node& wrapped = *td.children[wrapped_idx];
    // For name-extraction below: if the wrapped decl is wrapped in a
    // `DeclModifierList` (`template<...> constexpr T foo = ...;`),
    // peel through it to find the actual declaration. The visit()
    // call below still uses the DeclModifierList so modifier-
    // dispatch (explicit, …) runs as usual.
    const Node* inner_p = &wrapped;
    bool of_friend = false;
    if (inner_p->kind == NodeKind::DeclModifierList) {
        for (const auto& c : inner_p->children)
            of_friend |= c && c->kind == NodeKind::TokenKw && c->keyword_id == KeywordId::Friend;
        for (std::size_t i = inner_p->children.size(); i > 0; --i) {
            const Node* c = inner_p->children[i - 1].get();
            if (!c) continue;
            if (c->kind == NodeKind::VarDecl
                || c->kind == NodeKind::FuncDef
                || c->kind == NodeKind::FuncDecl
                || c->kind == NodeKind::ClassDecl
                || c->kind == NodeKind::CtorDecl
                || c->kind == NodeKind::CtorDef
                || c->kind == NodeKind::TypedefDecl
                || c->kind == NodeKind::UsingAliasDecl
                || c->kind == NodeKind::ConceptDecl) {
                inner_p = c;
                break;
            }
        }
    }
    const Node& inner_decl = *inner_p;

    // Detect explicit specialisation: wrapped decl's name slot is a
    // TemplateId. Side-register against the primary template rather
    // than the normal scope by-name registration.
    {
        const Node* spec_name = nullptr;
        const Node* spec_args = nullptr;
        // Head extraction reads `inner_decl`, not `wrapped`: a
        // variable-template specialisation (`template<> constexpr
        // bool is_ptr_v<T*> = true;`) parses with the VarDecl inside
        // a DeclModifierList, and the TemplateId declarator sits on
        // the inner VarDecl. For class / function specs the two are
        // the same node.
        // #3165 — a QUALIFIED specialisation head whose qualifier
        // names a namespace or a class (`template<> struct
        // ns::End<int*>`, `template<> int ns::f<int>(int)`) declares a
        // member of THAT scope: its primary is looked up there, the
        // spec is filed there, and the names after its declarator-id
        // are looked up from there ([dcl.meaning.general]/2,
        // [basic.lookup.general]/2), so the TemplateParams scope moves
        // under the owner — the shape the same specialisation written
        // inside `namespace ns { … }` gets.
        // An explicit specialisation of a function template whose
        // template arguments are all deduced ([temp.expl.spec]/11),
        // named through a namespace qualifier (`template<> int
        // ns::f(char) { … }`), is `ns::f<>(char)`: its head gets that
        // empty argument list, so the qualified path below files it as
        // the spelled-out form. Only when the namespace declares a
        // function template of that name — a primary, with parameters.
        // Named in the scope of its template (`template<> int f(int)`) the
        // same, where the declared type fits one of the templates: filed as
        // an ordinary function it answered the calls that deduce, and
        // `f<int>(1)` or `&f<int>` took the primary's body.
        if (!td.children.empty() && td.children[0]
            && td.children[0]->kind == NodeKind::TemplateParamList
            && td.children[0]->children.empty()
            && declares_a_function(inner_decl)
            && inner_decl.children.size() >= 2 && inner_decl.children[function_name_index(inner_decl)]
            && (inner_decl.children[function_name_index(inner_decl)]->kind == NodeKind::NameRef
                || conv_target_of_operator_name(*inner_decl.children[function_name_index(inner_decl)])
                || (inner_decl.children[1]->kind == NodeKind::QualifiedName
                    && !inner_decl.children[1]->children.empty()
                    && inner_decl.children[1]->children.back()
                    && inner_decl.children[1]->children.back()->kind
                           == NodeKind::NameRef))) {
            NodePtr& name_slot = const_cast<Node&>(inner_decl).children[function_name_index(inner_decl)];
            const Node& qn = *name_slot;
            const bool qualified = qn.kind == NodeKind::QualifiedName;
            Scope* owner =
                qualified ? out_of_line_owner_scope(st, qn, parent) : parent;
            bool names_template = false;
            if (owner
                && (!qualified || owner->kind == ScopeKind::Namespace
                    || owner->kind == ScopeKind::Global)) {
                for (const Declaration* cand :
                     declarations_specialised_as(*owner, qualified ? *qn.children.back() : qn, st)) {
                    const Node* ctd = cand ? cand->template_decl_node
                                           : nullptr;
                    if (cand && cand->kind == DeclKind::Function
                        && cand->is_template && ctd
                        && !ctd->children.empty() && ctd->children[0]
                        && ctd->children[0]->kind
                               == NodeKind::TemplateParamList
                        && !ctd->children[0]->children.empty()) {
                        NodePtr completed;
                        names_template = names_template || qualified
                            || function_specialization_matches(
                                   *ctd, inner_decl, nullptr, completed,
                                   st, cand->introduced_scope, parent);
                    }
                }
            }
            if (names_template) {
                auto tid = std::make_unique<Node>();
                tid->kind = NodeKind::TemplateId;
                tid->start_loc = qn.start_loc;
                tid->end_loc = qn.end_loc;
                tid->tu_index = qn.tu_index;
                auto args = std::make_unique<Node>();
                args->kind = NodeKind::TemplateArgList;
                args->start_loc = qn.end_loc;
                args->end_loc = qn.end_loc;
                args->tu_index = qn.tu_index;
                tid->children.push_back(std::move(name_slot));
                tid->children.push_back(std::move(args));
                name_slot = std::move(tid);
            }
        }
        bool qualified_head = false;
        if (Scope* owner = qualified_template_id_head(st, inner_decl, parent,
                                                      spec_name, spec_args)) {
            qualified_head = true;
            if (owner != parent) {
                auto& sib = parent->children;
                sib.erase(std::remove(sib.begin(), sib.end(), tparam_scope),
                          sib.end());
                tparam_scope->parent = owner;
                owner->children.push_back(tparam_scope);
                parent = owner;
            }
        }
        // #2150 r3 — a QUALIFIED class specialisation head the helper
        // above cannot place (`template<class T> struct O::in<false, T>
        // { … };` with a TemplateId among the qualifiers) is not
        // registered below: record that the primary named by its leaf
        // has a specialisation `specializations_of` does not list.
        // The parser spells the head either way round:
        // `(TemplateId (QualifiedName O in) args)` or
        // `(QualifiedName O (TemplateId in args))`.
        if (!qualified_head && inner_decl.kind == NodeKind::ClassDecl
            && !inner_decl.children.empty() && inner_decl.children[0]) {
            const Node* h = inner_decl.children[0].get();
            const Node* tid = nullptr;
            const Node* leaf = nullptr;
            if (h->kind == NodeKind::TemplateId && !h->children.empty()
                && h->children[0]
                && h->children[0]->kind == NodeKind::QualifiedName
                && !h->children[0]->children.empty()) {
                tid = h;
                leaf = h->children[0]->children.back().get();
            } else if (h->kind == NodeKind::QualifiedName
                       && !h->children.empty() && h->children.back()
                       && h->children.back()->kind == NodeKind::TemplateId
                       && !h->children.back()->children.empty()) {
                tid = h->children.back().get();
                leaf = tid->children[0].get();
            }
            // `template <> template <class U> struct O<int>::M { … };`: the member template of one class. It has no argument
            // list; the path stands for it.
            if (!tid && h->kind == NodeKind::QualifiedName && h->children.size() > 1 && !td.children[0]->children.empty()
                && h->children.back() && h->children.back()->kind == NodeKind::NameRef
                && std::any_of(h->children.begin(), h->children.end(),
                               [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; }))
                st.note_qualified_specialization(h->children.back()->text, h, h);
            if (leaf && leaf->kind == NodeKind::NameRef) {
                const Node* args =
                    (tid->children.size() >= 2 && tid->children[1]
                     && tid->children[1]->kind == NodeKind::TemplateArgList)
                        ? tid->children[1].get() : nullptr;
                st.note_qualified_specialization(leaf->text, args, h);
            }
        }
        if (qualified_head
            || wrapped_template_id_head(inner_decl, spec_name, spec_args)) {
            // Class/variable specializations use the named primary.
            // Function overloads additionally match the declared signature
            // and use function-template partial ordering if several match.
            const std::string_view nm = name_of(*spec_name, st);
            Declaration* primary = nullptr;
            NodePtr completed_function_args;
            if (const auto hit = declarations_specialised_as(*parent, *spec_name, st); !hit.empty()) {
                const std::size_t spec_arg_count =
                    spec_args ? spec_args->children.size() : 0;
                for (Declaration* cand : hit) {
                    if (!cand->is_template) continue;
                    if (!cand->template_decl_node) continue;
                    // #798: a specialization can only specialize a
                    // primary its own TU can see.
                    if (!decl_visible_in_tu(cand, spec_name->tu_index)) {
                        continue;
                    }
                    const Node& cand_td = *cand->template_decl_node;
                    if (cand_td.children.empty()) continue;
                    const Node& cand_params = *cand_td.children[0];
                    if (cand_params.kind != NodeKind::TemplateParamList) continue;
                    // Variadic primary: accept any spec arg count
                    // (matching is handled by select_specialization at
                    // instantiation time). Non-variadic primaries
                    // accept spec_arg_count in [required, total] —
                    // i.e. the spec may omit trailing primary params
                    // that carry defaults. Without the lower-bound
                    // tolerance the `iterator_traits<T*>` partial
                    // (1 spec arg) couldn't match the
                    // `template<class Iter, class = void>` primary
                    // (2 params, second defaulted), and the spec
                    // got registered with `primary=null`. CB-97.
                    bool primary_is_variadic = false;
                    for (const auto& p : cand_params.children) {
                        if (p->is_pack) { primary_is_variadic = true; break; }
                    }
                    if (!primary_is_variadic) {
                        std::size_t required = 0;
                        for (const auto& p : cand_params.children) {
                            if (!p) continue;
                            if (!ast_helpers::template_param_default(*p)) ++required;
                        }
                        const std::size_t total = cand_params.children.size();
                        const bool function_spec = declares_a_function(inner_decl);
                        if ((!function_spec && spec_arg_count < required)
                            || spec_arg_count > total) {
                            continue;
                        }
                    }
                    if (declares_a_function(inner_decl)) {
                        NodePtr completed;
                        if (cand->kind != DeclKind::Function
                            || !function_specialization_matches(
                                cand_td, inner_decl, spec_args, completed,
                                st, cand->introduced_scope, parent)) continue;
                        if (!primary || is_more_specialized(cand_td,
                                *primary->template_decl_node, st.target_info())) {
                            primary = cand;
                            completed_function_args = std::move(completed);
                        }
                        continue;
                    }
                    primary = cand;
                    break;
                }
            }
            if (!primary && !qualified_head && g_specializations_ahead && !of_friend
                && spec_name->kind == NodeKind::NameRef
                && (inner_decl.kind == NodeKind::ClassDecl || inner_decl.kind == NodeKind::VarDecl)
                && !template_declared_for(*parent, *spec_name, st))
                g_specializations_ahead->push_back({spec_name, parent});
            if (primary && !declares_a_function(inner_decl))
                rename_parameters_named_in_defaults(td, *primary->template_decl_node, *tparam_scope);
            // #3165 — a qualified class head placed in its owner but
            // naming no primary found there is in no
            // `specializations_of` list: keep the #2150 r3 record, so a
            // completeness proof still declines for its leaf name.
            if (qualified_head && !primary
                && inner_decl.kind == NodeKind::ClassDecl
                && spec_name->kind == NodeKind::NameRef) {
                st.note_qualified_specialization(spec_name->text, spec_args,
                                                 inner_decl.children[0].get());
            }
            // #1785: a FUNCTION specialization spelling a decl-specifier
            // (`template <> constexpr bool s<int>() { … }`, `inline`,
            // `consteval`, …) is the FuncDef behind a DeclModifierList.
            // It is filed, scoped and lowered as that FuncDef — reading
            // `wrapped` filed it as a Variable whose body never got a
            // scope, and every call of it was "call target unresolved".
            // The specifiers land as flags on the spec, as the
            // DeclModifierList visit puts them on an ordinary
            // declaration. A variable specialization keeps its wrapper
            // as the node (its readers peel it already).
            const bool wrapped_function =
                wrapped.kind == NodeKind::DeclModifierList
                && declares_a_function(inner_decl);
            const Node& spec_node = wrapped_function ? inner_decl : wrapped;
            DeclKind dk = DeclKind::Variable;
            if (declares_a_function(spec_node)) dk = DeclKind::Function;
            else if (spec_node.kind == NodeKind::ClassDecl) dk = DeclKind::Type;

            // #2842 — a class specialisation declared before (or again
            // after) its definition is ONE entity: never file a second
            // spec Declaration for it, or `select_specialization` sees
            // two equally specialised candidates, calls the pick
            // ambiguous and every `S<int>` names the PRIMARY. A body-less
            // redeclaration names the entity already filed; a definition
            // of an entity so far only declared takes over its
            // Declaration. Two DEFINITIONS stay two (a redefinition).
            Declaration* spec = nullptr;
            if (dk == DeclKind::Type && primary) {
                const bool defines = class_decl_has_body(wrapped);
                for (Declaration* prior : st.specializations_of(primary)) {
                    if (!prior || prior->kind != DeclKind::Type
                        || !prior->ast_node || !prior->template_decl_node
                        || prior->ast_node->kind != NodeKind::ClassDecl
                        || !class_specializations_declare_same_entity(
                               st, *prior->template_decl_node,
                               prior->specialization_args, td, spec_args)) {
                        continue;
                    }
                    const bool prior_defines =
                        class_decl_has_body(*prior->ast_node);
                    if (!defines) return;
                    if (prior_defines) {
                        note_second_definition(st, prior->template_decl_node, td, inner_decl, *parent, nm);
                        continue;
                    }
                    spec = prior;
                    spec->ast_node = &wrapped;
                    spec->introduced_scope = nullptr;
                    break;
                }
            }
            // And for a static member: `template <> L S::m<int>;` only
            // declares it ([temp.expl.spec]/14), with an initializer it is the
            // definition.
            if (dk == DeclKind::Variable && primary && primary->owning_scope
                && primary->owning_scope->kind == ScopeKind::Class) {
                const auto defines = [](const Node* n) {
                    while (n && n->kind == NodeKind::DeclModifierList && !n->children.empty())
                        n = n->children.back().get();
                    return n && n->kind == NodeKind::VarDecl && n->children.size() >= 3;
                };
                for (Declaration* prior : st.specializations_of(primary)) {
                    if (!prior || prior->kind != DeclKind::Variable || !prior->ast_node
                        || !prior->template_decl_node
                        || !class_specializations_declare_same_entity(
                               st, *prior->template_decl_node, prior->specialization_args, td,
                               spec_args)) continue;
                    if (!defines(&wrapped)) return;
                    if (defines(prior->ast_node)) {
                        note_second_definition(st, prior->template_decl_node, td, inner_decl, *parent, nm);
                        continue;
                    }
                    spec = prior;
                    spec->ast_node = &wrapped;
                    break;
                }
            }
            // In a namespace each is a definition.
            else if (dk == DeclKind::Variable && primary) {
                for (const Declaration* const prior : st.specializations_of(primary))
                    if (prior && prior->kind == DeclKind::Variable && prior->template_decl_node
                        && class_specializations_declare_same_entity(
                               st, *prior->template_decl_node, prior->specialization_args, td, spec_args))
                        note_second_definition(st, prior->template_decl_node, td, inner_decl, *parent, nm);
            }
            // Retain deduction's omitted tail in the source-owned list,
            // so later specialization matching sees f<int>, not f<>.
            if (spec_args && completed_function_args) {
                Node& written = *const_cast<Node*>(spec_args);
                for (std::size_t i = written.children.size();
                     i < completed_function_args->children.size(); ++i) {
                    written.children.push_back(
                        std::move(completed_function_args->children[i]));
                }
            }
            // The same rule for a FUNCTION specialisation: `template <>
            // int f<int>(int);` followed by its definition is one entity
            // too. Filed twice, the pick saw two matching specs, called
            // it ambiguous and materialised `f<int>` from the PRIMARY's
            // body, silently. The completed argument lists decide it.
            if (dk == DeclKind::Function && primary && spec_args) {
                const auto is_definition = [](const Node& n) {
                    return n.kind == NodeKind::FuncDef || n.kind == NodeKind::CtorDef;
                };
                const bool defines = is_definition(spec_node);
                for (Declaration* prior : st.specializations_of(primary)) {
                    if (!prior || prior->kind != DeclKind::Function
                        || !prior->ast_node
                        || !declares_a_function(*prior->ast_node)
                        || !function_specializations_name_same_entity(
                               prior->specialization_args, spec_args, st,
                               parent)) {
                        continue;
                    }
                    const bool prior_defines = is_definition(*prior->ast_node);
                    if (!defines) return;
                    if (prior_defines) continue;
                    spec = prior;
                    spec->ast_node = &spec_node;
                    spec->introduced_scope = nullptr;
                    break;
                }
            }
            if (!spec) {
                spec = st.make_specialization(nm, dk, parent, &spec_node,
                                              primary);
            }
            spec->location = wrapped.start_loc;
            if (wrapped_function
                || (dk == DeclKind::Variable
                    && wrapped.kind == NodeKind::DeclModifierList)) {
                for (const auto& c : wrapped.children) {
                    if (!c || c->kind != NodeKind::TokenKw) continue;
                    if (c->keyword_id == KeywordId::Inline) spec->is_inline = true;
                    if (c->keyword_id == KeywordId::Constexpr) {
                        spec->is_constexpr = true;
                    }
                    if (c->keyword_id == KeywordId::Consteval) {
                        spec->is_consteval = true;
                    }
                }
            }
            spec->specialization_args = spec_args;
            // Specs (both explicit and partial) record the wrapping
            // TemplateDecl so the matcher can read the spec's own
            // template parameter list. For explicit specs this list
            // is empty; for partial specs it carries the deducible
            // names (e.g. `T` in `template<T> struct Box<T*>`).
            spec->template_decl_node = &td;
            register_specialization_body(st, spec_node, spec, parent);

            // Splice the TemplateParams scope between parent and the
            // spec's introduced scope (so any `T` references inside
            // resolve through the spec's own params — relevant once
            // partial specs land).
            if (spec->introduced_scope) {
                Scope* inner = spec->introduced_scope;
                if (inner->parent && inner->parent != tparam_scope) {
                    auto& sib = inner->parent->children;
                    sib.erase(std::remove(sib.begin(), sib.end(), inner),
                              sib.end());
                    inner->parent = tparam_scope;
                    tparam_scope->children.push_back(inner);
                }
                spec->introduced_scope = tparam_scope;
            } else {
                spec->introduced_scope = tparam_scope;
            }
            return;
        }
    }

    // #1229 — a class template DEFINED through a qualified name outside
    // the scope that declares it (`namespace ns { template<class T>
    // struct Q; } template<class U> struct ns::Q { … };`, [class.pre]/3,
    // [namespace.memdef]/2) defines the template that scope declares:
    // the visit below (`register_struct_decl`) completes THAT
    // Declaration in the owner, so step 3 must find it there by its
    // leaf name and splice its class scope under THIS head's
    // parameters — the body's `U` is this head's, not the forward's
    // `T` — and those parameters move under the owner, from which the
    // body's names are looked up ([dcl.meaning.general]/2). A TemplateId
    // qualifier names no single scope and keeps the old path.
    Scope* qualified_owner = nullptr;
    std::string_view qualified_leaf;
    if (inner_decl.kind == NodeKind::ClassDecl
        && !inner_decl.children.empty() && inner_decl.children[0]
        && inner_decl.children[0]->kind == NodeKind::QualifiedName) {
        const Node& qn = *inner_decl.children[0];
        const Node* last =
            qn.children.empty() ? nullptr : qn.children.back().get();
        if (last && last->kind == NodeKind::NameRef) {
            Scope* owner = out_of_line_owner_scope(st, qn, parent);
            if (owner
                && (owner->kind == ScopeKind::Namespace
                    || owner->kind == ScopeKind::Global
                    || owner->kind == ScopeKind::Class)) {
                qualified_owner = owner;
                qualified_leaf = last->text;
            }
        }
    }

    // `template<class V> int H::b = sizeof(V);` defines the static member
    // variable template `b` that the class declares.
    const bool defines_member_variable =
        inner_decl.kind == NodeKind::VarDecl && inner_decl.children.size() >= 2
        && inner_decl.children[1] && inner_decl.children[1]->kind == NodeKind::QualifiedName;
    if (defines_member_variable) {
        const Node& qn = *inner_decl.children[1];
        const Node* last = qn.children.empty() ? nullptr : qn.children.back().get();
        Scope* owner = last && last->kind == NodeKind::NameRef
            ? out_of_line_owner_scope(st, qn, parent) : nullptr;
        if (owner && owner->kind == ScopeKind::Class) {
            qualified_owner = owner;
            qualified_leaf = last->text;
        }
    }

    // 2. Visit the wrapped declaration with `parent` so the inner
    //    declaration name lives in the outer scope.
    const std::size_t scopes_before = parent->children.size();
    ++g_template_wrapped_depth;
    visit(st, wrapped, parent);
    --g_template_wrapped_depth;
    if (qualified_owner && qualified_owner != parent) {
        auto& sib = parent->children;
        sib.erase(std::remove(sib.begin(), sib.end(), tparam_scope),
                  sib.end());
        tparam_scope->parent = qualified_owner;
        qualified_owner->children.push_back(tparam_scope);
        parent = qualified_owner;
    }
    // #3068 — a variable template has no scope of its own to splice
    // under `tparam_scope` (step 3 splices a class's or a function's),
    // so a scope its INITIALIZER opens — the body Block of a
    // requires-expression (`template<class F, class T> constexpr bool c =
    // requires(F f) { static_cast<T>(f); };`) — was a child of `parent`,
    // where `T` and `F` are not visible: the names stayed unmarked, the
    // instance kept a literal `T`, and the requirement held whatever the
    // arguments. Every scope the visit opened belongs to that
    // initializer: it moves under the template parameters, as the
    // class / function scope does below.
    if (qualified_owner && defines_member_variable) {
        Scope* init = inner_decl.children.size() >= 3 && inner_decl.children[2]
            ? st.scope_for(inner_decl.children[2].get()) : nullptr;
        if (init && init->parent == qualified_owner) {
            auto& sib = init->parent->children;
            sib.erase(std::remove(sib.begin(), sib.end(), init), sib.end());
            init->parent = tparam_scope;
            tparam_scope->children.push_back(init);
        }
    } else if (inner_decl.kind == NodeKind::VarDecl
        && parent->children.size() > scopes_before) {
        for (std::size_t k = scopes_before; k < parent->children.size(); ++k) {
            Scope* opened = parent->children[k];
            opened->parent = tparam_scope;
            tparam_scope->children.push_back(opened);
        }
        parent->children.resize(scopes_before);
    }

    // 3. Find the inner Declaration and splice the TemplateParams
    //    scope between it and the outer scope.
    std::string_view nm;
    switch (inner_decl.kind) {
        case NodeKind::ClassDecl:
            if (qualified_owner) {
                nm = qualified_leaf;
            } else if (!inner_decl.children.empty()) {
                nm = name_of(*inner_decl.children[0], st);
            }
            break;
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            if (inner_decl.children.size() >= 2) nm = name_of(*inner_decl.children[1], st);
            break;
        case NodeKind::CtorDef:
        case NodeKind::CtorDecl:
            // Member-template ctor: `template<class U> Cls(U&&)`.
            // Name slot is children[0] (the class name). Without
            // this case, the inner template's TemplateParams scope
            // never gets spliced as the ctor's function-scope
            // parent, so a NameRef U inside the param-type or
            // body can't be looked up via the scope chain and
            // mark_dependent_names doesn't tag the use as
            // dependent. That breaks downstream substitution
            // during on-demand ctor-template instantiation (the
            // substituted U stays as a literal NameRef "U"
            // instead of the deduced type). CB-72.
            if (!inner_decl.children.empty()) nm = name_of(*inner_decl.children[0], st);
            break;
        case NodeKind::ConceptDecl:
            if (!inner_decl.children.empty()) nm = name_of(*inner_decl.children[0], st);
            break;
        case NodeKind::VarDecl:
            // Variable template — name slot is children[1].
            if (qualified_owner) nm = qualified_leaf;
            else if (inner_decl.children.size() >= 2) nm = name_of(*inner_decl.children[1], st);
            break;
        case NodeKind::UsingAliasDecl:
            // Alias template — name slot is children[0] (the
            // NameRef that introduces the alias). Without this
            // case, the alias's Declaration never gets
            // `template_decl_node` pinned, so use-site inlining
            // (`Cls<X>::alias<U>`) can't recover the template's
            // param list for substitution.
            if (!inner_decl.children.empty()) nm = name_of(*inner_decl.children[0], st);
            break;
        case NodeKind::TypedefDecl:
            // `typedef …` doesn't take template params per
            // standard, but cpplet's `typedef`-template handling
            // mirrors UsingAliasDecl for completeness — name slot
            // is children[1] (the bare typedef name).
            if (inner_decl.children.size() >= 2) nm = name_of(*inner_decl.children[1], st);
            break;
        default:
            break;
    }
    if (nm.empty()) return;
    // The declaration that was made for this one. A friend's is not in the
    // class: the visit of the `DeclModifierList` moved it to the enclosing
    // namespace and left it on the class's `hidden_friends` for ADL (CB-114).
    const auto of_this = [&](const Declaration* c) { return c && c->name == nm && c->ast_node == &inner_decl; };
    const auto* hit = parent->find_direct(nm);
    Declaration* d = nullptr;
    if (hit) {
        const auto it = std::find_if(hit->rbegin(), hit->rend(), of_this);
        if (it != hit->rend()) d = *it;
    }
    const bool in_class = parent->kind == ScopeKind::Class && parent->owning_decl;
    if (!d && in_class) {
        const auto& friends = parent->owning_decl->hidden_friends;
        const auto it = std::find_if(friends.begin(), friends.end(), of_this);
        if (it != friends.end()) d = *it;
    }
    // Otherwise it declares again what the scope has: the last one that this
    // TU can see (#798: another TU's unnamed namespace may have the name, too).
    // A friend declares nothing of the class, whatever member has its name:
    // `template <class U, class A, class B> friend long operator-(const I<U, A>&,
    // const I<U, B>&);` beside `I operator-(long) const`, `template <class>
    // friend class P;` beside a constructor template of `P`.
    if (!d && hit && !(in_class && of_friend)) {
        const auto it = std::find_if(hit->rbegin(), hit->rend(), [&](const Declaration* c) {
            return decl_visible_in_tu(c, inner_decl.tu_index);
        });
        if (it != hit->rend()) d = *it;
    }
    if (!d) return;
    // A template of a class, a variable or a concept has one definition, and its name one meaning.
    if (hit && !qualified_owner && !of_friend && inner_decl.kind != NodeKind::TypedefDecl
        && !declares_a_function(inner_decl)) {
        for (const Declaration* const prior : *hit) {
            const Node* const other = prior && prior->template_decl_node && prior->template_decl_node != &td
                ? template_wrapped_decl(*prior->template_decl_node) : nullptr;
            if (!other || other->tu_index != inner_decl.tu_index || declares_a_function(*other)) continue;
            if (other->kind != inner_decl.kind)
                st.note_ill_formed_template(inner_decl.start_loc,
                    "redefinition of '" + std::string(nm) + "' as different kind of template");
            else note_second_definition(st, prior->template_decl_node, td, inner_decl, *parent, nm);
        }
    }
    if (!d) return;
    // #1229 — a qualified definition only completes a TEMPLATE its owner
    // already declares; one naming a non-template class is ill-formed
    // and makes nothing a template.
    if (qualified_owner && (!d->is_template || d->ast_node != &inner_decl)) {
        return;
    }
    d->is_template = true;
    if (d->kind == DeclKind::Variable && d->owning_scope
        && d->owning_scope->kind == ScopeKind::Class) {
        st.member_variable_template_names.insert(d->name);
    }
    if (inner_decl.kind == NodeKind::ClassDecl) {
        retire_pattern_friend_declarations(d);
    }
    // Redeclaration: merge default-arg subtrees from the prior
    // TemplateDecl into this one. Common pattern:
    //   template<class Rep, class P = ratio<1>> class duration;
    //   template<class Rep, class P> class duration { ... };
    // Body members reference Body's template-param Declarations,
    // so we must pin `template_decl_node` to the body's td (else
    // substitution misses by-Decl). But default-arg lookup at call
    // sites (`seconds = duration<long long>`) reads param-default
    // subtrees off the same td — so before overwriting, copy any
    // default the prior td carries that the new one lacks.
    if (d->template_decl_node && d->template_decl_node != &td
        && !d->template_decl_node->children.empty()
        && !td.children.empty()
        && d->template_decl_node->children[0]->kind == NodeKind::TemplateParamList
        && td.children[0]->kind == NodeKind::TemplateParamList) {
        Node& new_params = const_cast<Node&>(*td.children[0]);
        const Node& old_params = *d->template_decl_node->children[0];
        if (inner_decl.kind == NodeKind::ClassDecl
            && !template_parameter_lists_match(old_params, new_params, st,
                st.scope_for(d->template_decl_node), tparam_scope)) {
            st.note_incompatible_template_parameters(td.start_loc);
            return;
        }
        const std::size_t n = std::min(new_params.children.size(),
                                         old_params.children.size());
        // `template <class A, class B> struct pair;` after the definition: the template is the
        // definition's still, with the default arguments that this one adds.
        const Node* const prior = template_wrapped_decl(*d->template_decl_node);
        const bool after_definition = inner_decl.kind == NodeKind::ClassDecl && !class_decl_has_body(inner_decl)
            && prior && prior->kind == NodeKind::ClassDecl && class_decl_has_body(*prior);
        for (std::size_t i = 0; i < n; ++i) {
            Node& np = *new_params.children[i];
            const Node& op = *old_params.children[i];
            if (np.kind != op.kind) continue;
            const Node* ndef = ast_helpers::template_param_default(np);
            const Node* odef = ast_helpers::template_param_default(op);
            if (ndef) {
                // #2188: the same parameter cannot acquire a second
                // default, even an identical one. Copied defaults keep
                // their originating TU: repeated headers in different
                // TUs do not constitute a redeclaration in one TU.
                if (odef && ndef->tu_index == odef->tu_index) {
                    st.note_redefined_template_default(ndef->start_loc);
                }
                continue;
            }
            if (!odef) continue;
            semantics::take_template_argument_default(np, deep_copy(*odef), i);
        }
        if (after_definition) {
            Node& kept = const_cast<Node&>(old_params);
            for (std::size_t i = 0; i < n; ++i) {
                const Node* const added = ast_helpers::template_param_default(*new_params.children[i]);
                if (added && kept.children[i]->kind == new_params.children[i]->kind
                    && !ast_helpers::template_param_default(*kept.children[i]))
                    semantics::take_template_argument_default(*kept.children[i], deep_copy(*added), i);
            }
            st.bind_template_decl(&td, d);
            return;
        }
    }
    d->template_decl_node = &td;
    st.bind_template_decl(&td, d);

    // Wire the constraint expressions. Their sources, in the order
    // [temp.constr.decl]/3 conjoins them — the type-constraints
    // (`template<C T>`, `template<C auto V>`), the template-level
    // `template<...> requires <Expr>` and the trailing `<Decl>
    // requires <Expr>` — live in TWO clauses of the tree: the first
    // two in the head clause (the type-constraint atoms were written
    // into it above), the third in the trailing clause, which stays on
    // the declarator because only there do the function parameters
    // scope its names. `associated_constraints()` reads both roots and
    // every consumer conjoins them (#2715). A concept's holder (its own
    // ConceptDecl, set when the concept was registered) is kept.
    if (template_clause) d->constraint_holder = template_clause;
    if (const Node* trailing = trailing_requires_clause_of(inner_decl))
        d->trailing_constraint_holder = trailing;
    if (d->introduced_scope) {
        Scope* inner = d->introduced_scope;
        // Redeclaration path: a previous TemplateDecl of the same
        // template already spliced its own tparam_scope between the
        // class and the namespace, so `d->introduced_scope` is now
        // a TemplateParams scope wrapping the actual class scope.
        // Unwrap it — we want to splice the class scope into THIS
        // call's tparam_scope, not the prior tparam_scope itself
        // (which would nest tparam_scopes and leave template-param
        // references resolving through the wrong T/Allocator chain).
        if (inner->kind == ScopeKind::TemplateParams) {
            Scope* class_inner = nullptr;
            for (Scope* child : inner->children) {
                if (child && child->kind == ScopeKind::Class
                    && child->owning_decl == d) {
                    class_inner = child;
                    break;
                }
            }
            if (class_inner) inner = class_inner;
        }
        if (inner->parent && inner->parent != tparam_scope) {
            auto& sib = inner->parent->children;
            sib.erase(std::remove(sib.begin(), sib.end(), inner), sib.end());
            inner->parent = tparam_scope;
            tparam_scope->children.push_back(inner);
        }
        // Point the Decl at the TemplateParams scope so dumps render
        // the params + inner scope as one nested group, and so a
        // qualified lookup like `Pair::first` walks through the
        // params on its way down to the class body.
        d->introduced_scope = tparam_scope;
    } else {
        // No introduced scope (e.g. FuncDecl forward declaration) —
        // still attach the TemplateParams scope so qualified lookup
        // and dumps work.
        for (const Node* const node : {d->trailing_constraint_holder, d->ast_node}) {
            Scope* const own = node ? st.scope_for(node) : nullptr;
            if (!own || !own->parent || own->parent == tparam_scope || own->ast_node != node) continue;
            auto& siblings = own->parent->children;
            siblings.erase(std::remove(siblings.begin(), siblings.end(), own), siblings.end());
            own->parent = tparam_scope;
            tparam_scope->children.push_back(own);
        }
        d->introduced_scope = tparam_scope;
    }
}

// A `UsingDirective` the in-order walk could not apply because its
// target was not registered yet, plus the scope it was written in
// (#848). See `apply_using_directive` / `build_scopes` for why the
// retry exists.
struct PendingUsing {
    const Node* node = nullptr;
    Scope* scope = nullptr;
};

// Collector for the above, non-null only while `build_scopes` is
// walking. `register_declaration`'s standalone `visit` entry (the
// slice-4 instantiator) leaves it null and therefore keeps the old
// drop-on-miss behaviour — it re-registers one already-scoped subtree
// and has no whole-tree pass to retry from. Append-only during the
// walk and read only after it finishes, so unlike the #387 lookup
// scratch there is no iterator to invalidate mid-traversal.
std::vector<PendingUsing>* g_pending_using = nullptr;

// Apply one `UsingDirective` node to `current`.
//
// Returns false ONLY for the retryable failure "the target name is
// not registered yet"; every other outcome (malformed shape, nothing
// to do, ambiguous target, successfully applied) returns true and
// ends the node's life. `build_scopes` re-drives the false ones once
// the whole tree has been walked.
//
// Why a retry is needed at all (#848): scope building is a single
// in-order walk, so a directive naming a namespace that the walk has
// not reached yet used to be dropped silently. Source order normally
// makes that unreachable — C++ requires the namespace to be declared
// first — but `lower_lambdas` runs BEFORE `build_scopes` and hoists
// every closure class to the FRONT of its enclosing namespace (or
// Root). A `using namespace N;` inside a lambda body therefore ends
// up textually ahead of `namespace N`, was dropped, and the calls it
// was supposed to make visible lowered to a Placeholder that trapped
// at run time. The hoist itself is deliberate (the closure type must
// dominate the `VarDecl` that names it), so the fix belongs here: on
// a miss, park the node and try again when every declaration is in.
// w110 (#2122) — a scope inside a template DEFINITION (a TemplateParams
// scope encloses it): a TemplateId written there may depend on the
// template's parameters, so no specialisation can be chosen for it yet.
// An instance body is registered in a namespace / class scope with no
// TemplateParams above it, and every TemplateId in it is concrete.
bool inside_template_definition(const Scope* s) {
    for (; s; s = s->parent) {
        if (s->kind == ScopeKind::TemplateParams) return true;
    }
    return false;
}

// Resolve the template named by a using qualifier before reading its
// members. Alias templates expand with their arguments; an injected
// base instance used as a template name denotes its primary. Concrete
// qualifiers select a specialization's pattern when available. Dependent
// qualifiers import the primary set, which lookup maps to the named base
// instance later. No default completion mutates the written qualifier.
bool using_members_from_template(SymbolTable& st, const Node& tgt,
                                       const Node& tid,
                                       const std::vector<std::string_view>&
                                           head_path,
                                       Scope* current,
                                       std::string_view name,
                                       std::vector<Declaration*>& out,
                                       int depth = 0) {
    if (depth > 16 || head_path.size() < 2) {
        return false;
    }
    LookupRequest req;
    req.path.assign(head_path.begin(), head_path.end() - 1);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    apply_global_qualifier(st, tgt, req);
    LookupResult res = lookup(st, req);
    if (!res.found_any()) return false;
    const Declaration* cls = nullptr;
    for (const Declaration* d : res.candidates) {
        if (!res.is_ambiguous && d && d->is_template && d->ast_node
            && d->ast_node->kind == NodeKind::UsingAliasDecl) {
            NodePtr expanded = expand_alias_template_pattern(tid, *d);
            if (!expanded || expanded->kind != NodeKind::TemplateId
                || expanded->children.empty() || !expanded->children[0]) continue;
            const Node& head = *expanded->children[0];
            std::vector<std::string_view> alias_path;
            if (head.kind == NodeKind::NameRef) {
                alias_path.push_back(head.text);
            } else if (head.kind == NodeKind::QualifiedName) {
                for (const auto& c : head.children) {
                    if (!c || c->kind != NodeKind::NameRef) return false;
                    alias_path.push_back(c->text);
                }
            } else {
                return false;
            }
            alias_path.push_back(name);
            return using_members_from_template(st, head, *expanded,
                alias_path, d->owning_scope, name, out, depth + 1);
        }
        const Declaration* primary = d;
        while (primary && primary->specialization_of) {
            primary = primary->specialization_of;
        }
        if (primary && primary->kind == DeclKind::Type && primary->is_template
            && primary->template_decl_node) {
            // A template-id uses an injected name as a template name,
            // not as the already-instantiated base type. Distinct base
            // specializations of one primary agree on that identity.
            if (cls && cls != primary) return false;
            cls = primary;
        }
    }
    if (!cls) return false;
    const Declaration* spec = inside_template_definition(current) ? nullptr
        : specialization_for_template_id(st, *cls, tid);
    if (!spec) spec = cls;
    const Scope* body =
        scope_pred::class_body_of_template_params(spec->introduced_scope);
    if (!body) return false;
    class_own_member_set(body, name, out);
    if (out.empty() && body->owning_decl) {
        bool ambiguous = false;
        // `using Mid<T>::v;`: a data member of the base `Base<T>` of `Mid<T>` too.
        collect_class_base_members(body->owning_decl, name, out, ambiguous, nullptr,
                                   /*inspect_primary_members=*/true);
        if (ambiguous) out.clear();
    }
    return !out.empty();
}

void visit(SymbolTable& st, const Node& node, Scope* current);

// `using B<int>::it;` in a class, for a type `it` that `found`, the members of the template `B`, declare: it is
// `using it = typename B<int>::it;` ([namespace.udecl]/1; `typename` is needed for a dependent `B<T>` only). The type of
// the template is none of `B<int>`: `T*` for `int*`. Writes the declaration so, and registers it.
bool declare_used_type(SymbolTable& st, const Node& node, const std::vector<Declaration*>& found, Scope* current) {
    const Node& named = *node.children[0];
    if (current->kind != ScopeKind::Class || named.kind != NodeKind::QualifiedName || named.children.size() < 2
        || named.children.back()->kind != NodeKind::NameRef || found.empty()
        || std::any_of(found.begin(), found.end(), [](const Declaration* d) {
               return d->kind != DeclKind::Type || d->is_template || !inside_template_definition(d->owning_scope)
                   || !d->owning_scope || d->owning_scope->kind != ScopeKind::Class || d == d->owning_scope->owning_decl;
           })
        || (inside_template_definition(current) && target_mentions_dependent(named, current))) return false;
    Node& decl = const_cast<Node&>(node);
    decl.kind = NodeKind::UsingAliasDecl;
    decl.children.insert(decl.children.begin(), deep_copy(*named.children.back()));
    visit(st, decl, current);
    return true;
}

bool apply_using_directive(SymbolTable& st, const Node& node,
                           Scope* current) {
    // Both `UsingDirective` (`using namespace X;` and the namespace
    // alias `namespace al = a::b;`) and `UsingDecl` (`using X::name;`,
    // `using enum E;`) land here: they resolve their target via
    // ordinary lookup of the same qualified path and differ only in
    // what they do with the result. Since #1064 the two are distinct
    // node kinds, so the branches below key on `node.kind` first and
    // use `keyword_id` only to pick the enum flavour of a
    // declaration / the alias flavour of a directive.
    if (node.children.empty() || !node.children[0]) return true;
    std::vector<std::string_view> path;
    const Node& tgt = *node.children[0];
    // w110 (#2122) — the TemplateId that designates the class whose
    // member a using-declaration names (`sel<B>` in `using sel<B>::F;`).
    const Node* class_tid = nullptr;
    if (tgt.kind == NodeKind::NameRef) {
        path.push_back(tgt.text);
    } else if (tgt.kind == NodeKind::QualifiedName) {
        for (const auto& c : tgt.children) {
            if (!c) return true;
            if (c->kind == NodeKind::NameRef) {
                path.push_back(c->text);
                continue;
            }
            // `using A<int>::f;` — a class-template
            // specialization as the qualifier. No instance of
            // `A<int>` exists yet at scope-build time, so walk
            // the PRIMARY template's scope instead: the member
            // set a using-declaration names is the template's,
            // and every specialization repeats it. Dropping the
            // node instead (the pre-existing `return`) left the
            // derived class's own same-name member hiding the
            // whole inherited overload set, so `b.f(5)`
            // silently called a zero-parameter `B::f()`.
            if (c->kind == NodeKind::TemplateId
                && !c->children.empty() && c->children[0]) {
                const Node& head = *c->children[0];
                if (head.kind == NodeKind::NameRef) {
                    path.push_back(head.text);
                } else if (head.kind == NodeKind::QualifiedName) {
                    for (const auto& part : head.children) {
                        if (!part || part->kind != NodeKind::NameRef) return true;
                        path.push_back(part->text);
                    }
                } else {
                    return true;
                }
                if (tgt.children.size() >= 2
                    && c.get() == tgt.children[tgt.children.size() - 2].get()) {
                    class_tid = c.get();
                }
                continue;
            }
            // w10 — `using Base::operator();` (any operator-function
            // leaf): the member is registered under its operator
            // spelling (`name_of`), so the using-declaration names that
            // bucket. Dropped before, the derived class's own
            // `operator()(double)` hid the base's `operator()(int)`
            // and `d(7)` called the derived overload.
            if (c->kind == NodeKind::OperatorName && c == tgt.children.back()) {
                const std::string_view on = name_of(*c, st);
                if (on.empty()) return true;
                path.push_back(on);
                continue;
            }
            return true;
        }
    } else {
        return true;
    }
    if (path.empty()) return true;
    const std::string_view local_name = path.back();
    // w110 (#2122) — when the qualifier is a TemplateId naming a
    // class-template specialisation the scope can already decide
    // (`using sel<B>::F;` / `using sel<>::F;` in an INSTANCE body, where
    // the arguments are concrete), the class it designates is the
    // explicit / partial specialisation the instance is (or will be)
    // built from — `specialization_for_template_id`, the pick the
    // instantiator makes — and the PRIMARY's members are not its
    // members: the primary of libc++'s FUN(T_i) chain declares no `F`
    // at all, so the primary walk below found nothing and the derived class's
    // own `F` hid the whole inherited set, silently. The member set is
    // then that pattern's, by qualified lookup in its body; lookup.cpp
    // `map_using_primary_member_to_instance` reads each entry as the
    // base INSTANCE's member set once the instance exists, exactly as
    // it does for the primary's. Inside a template definition the
    // arguments may be dependent and no pattern can be chosen: the
    // primary's members stand in as before (the instance's own body is
    // registered again, concrete, when it is instantiated).
    std::vector<Declaration*> from_spec;
    if (class_tid && node.kind == NodeKind::UsingDecl
        && node.keyword_id != KeywordId::Enum
        && using_members_from_template(st, tgt, *class_tid, path,
                                             current, local_name,
                                             from_spec)) {
        if (declare_used_type(st, node, from_spec, current)) return true;
        auto& sslot = current->by_name[local_name];
        for (Declaration* dd : from_spec) {
            bool dup = false;
            for (Declaration* e : sslot) {
                if (e == dd) { dup = true; break; }
            }
            if (!dup) sslot.push_back(dd);
        }
        return true;
    }
    LookupRequest req;
    req.path = path;
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    apply_global_qualifier(st, tgt, req);   // #1253: `using ::ns::T;`
    LookupResult res = lookup(st, req);
    // `using Two::d;` with `struct Two : A<5> {}`: ordinary lookup reads only the functions of a base
    // that is not instantiated yet.
    if (!res.found_any() && node.kind == NodeKind::UsingDecl && node.keyword_id != KeywordId::Enum
        && scope_pred::is_class(current) && path.size() >= 2) {
        LookupRequest qualifier = req;
        qualifier.path.pop_back();
        const LookupResult named = lookup(st, qualifier);
        const Declaration* const cls = named.candidates.size() == 1 ? named.candidates.front() : nullptr;
        std::vector<Declaration*> inherited;
        bool ambiguous = false;
        if (cls && cls->kind == DeclKind::Type && scope_pred::is_class(cls->introduced_scope))
            collect_class_base_members(cls, local_name, inherited, ambiguous, nullptr, /*inspect_primary_members=*/true);
        if (!ambiguous) res.candidates.assign(inherited.begin(), inherited.end());
    }
    // Not found = "not walked yet" as far as this pass can tell, so
    // it is the one retryable verdict. An AMBIGUOUS target is a real
    // answer and registering more declarations can only keep it
    // ambiguous — give up on it exactly as before.
    if (!res.found_any()) return false;
    if (res.is_ambiguous) return true;

    if (node.kind == NodeKind::UsingDecl
        && node.keyword_id == KeywordId::Enum) {
        // using-enum-declaration `using enum E;`
        // ([enum.udecl], #384) — introduce every enumerator of
        // `E` into the current scope under its own name. The
        // parser reuses the UsingDirective shape with
        // `keyword_id == Enum`; without this branch the node
        // fell through to the using-*declaration* code below,
        // which merely re-registered the enum TYPE under its
        // own name and left the enumerators unreachable.
        //
        // Both flavours are covered by walking the EnumDecl's
        // `Enumerator` children and re-registering the
        // Declaration the EnumDecl case already made: for
        // `enum class E` those live in `introduced_scope`,
        // for a plain `enum E` in the enum's own owning scope.
        for (const Declaration* d : res.candidates) {
            if (d->kind != DeclKind::Type || !d->ast_node) continue;
            if (d->ast_node->kind != NodeKind::EnumDecl) continue;
            Scope* src = d->introduced_scope ? d->introduced_scope
                                             : d->owning_scope;
            if (!src) continue;
            for (const auto& c : d->ast_node->children) {
                if (!c || c->kind != NodeKind::Enumerator) continue;
                if (c->children.empty()) continue;
                const std::string_view en = name_of(*c->children[0], st);
                if (en.empty()) continue;
                auto it = src->by_name.find(en);
                if (it == src->by_name.end()) continue;
                auto& dst = current->by_name[en];
                if (current->kind == ScopeKind::Class) {
                    st.member_enumerator_names.insert(en);
                }
                for (Declaration* e : it->second) {
                    if (e->kind != DeclKind::Enumerator) continue;
                    if (e->ast_node != c.get()) continue;
                    bool dup = false;
                    for (Declaration* q : dst) {
                        if (q == e) { dup = true; break; }
                    }
                    if (!dup) dst.push_back(e);
                    if (e->owning_scope != current)
                        current->note_using_origin(e, nullptr, node.tu_index, node.tu_order);
                }
            }
            return true;
        }
        // The name resolved to something that is not (yet) an
        // EnumDecl — the enum's own registration may still be
        // ahead of us in the walk.
        return false;
    }
    if (node.kind == NodeKind::UsingDirective
        && !node.text.empty()) {
        // Namespace alias `namespace al = a::b;` (#383/#317)
        // — the parser reuses the UsingDirective shape with
        // the alias name stamped in `text` (a plain
        // `using namespace X;` leaves it empty). Register
        // `al` as a Namespace Declaration whose
        // introduced_scope IS the target's scope, so
        // qualified lookup through `al::` walks the aliased
        // namespace; nothing is merged into unqualified
        // lookup (the old fallthrough behaved like a
        // using-directive and leaked the target's names —
        // std/ranges relied on that leak, see the explicit
        // `using namespace views;` there).
        for (const Declaration* d : res.candidates) {
            if (d->kind == DeclKind::Namespace
                && d->introduced_scope) {
                Declaration* alias = st.make_declaration(
                    node.text, DeclKind::Namespace, current, &node);
                alias->location = node.start_loc;
                alias->introduced_scope = d->introduced_scope;
                // #798: a namespace alias is a declaration of
                // the TU that wrote it, never a program-wide
                // one. Merged into one scope tree, TU 3's
                // `namespace fs = std::filesystem;` otherwise
                // makes `fs::path` resolve in TU 7 too — which
                // silently DELETES TU 7's genuine "undeclared
                // identifier 'fs'" diagnostic.
                if (current
                    && (current->kind == ScopeKind::Global
                        || current->kind == ScopeKind::Namespace)) {
                    alias->tu_local_index = node.tu_index;
                    st.unnote_tu_declares(alias);
                }
                return true;
            }
        }
        // No namespace candidate carries a body scope yet.
        return false;
    }
    if (node.kind == NodeKind::UsingDirective) {
        // `using namespace X;` — union X's direct names into
        // unqualified lookup via `using_directives`.
        for (const Declaration* d : res.candidates) {
            if (d->kind == DeclKind::Namespace
                && d->introduced_scope) {
                // Dedup — re-opening `using namespace std;` in
                // the same scope shouldn't accumulate copies.
                // #1759 — under `--program` the directive is TU 1's
                // even when the global scope is shared: stamp the TU
                // on the (possibly re-used) entry.
                std::size_t at = current->using_directives.size();
                for (std::size_t i = 0; i < current->using_directives.size();
                     ++i) {
                    if (current->using_directives[i]
                        == d->introduced_scope) {
                        at = i;
                        break;
                    }
                }
                if (at == current->using_directives.size()) {
                    current->using_directives.push_back(
                        d->introduced_scope);
                }
                st.note_tu_directive(current, at, &node);
                current->note_using_origin(nullptr, d->introduced_scope,
                                             node.tu_index, node.tu_order);
                return true;
            }
        }
        return false;
    }

    // using-declaration `using X::name;` ([namespace.udecl]):
    // introduce `name` into the current scope as a synonym for
    // the target's declaration(s), so a later unqualified
    // reference resolves to the same entity / overload set. We
    // re-register the existing Declaration pointers under the
    // local name (they remain owned by the symbol table; the
    // const_cast only drops the read-only view the lookup
    // returns). `using enum E;` is a separate flavour and is
    // handled by the `keyword_id == Enum` branch above.
    std::vector<Declaration*> found;
    for (const Declaration* const d : res.candidates) found.push_back(const_cast<Declaration*>(d));
    if (declare_used_type(st, node, found, current)) return true;
    auto& slot = current->by_name[local_name];
    for (const Declaration* d : res.candidates) {
        Declaration* dd = const_cast<Declaration*>(d);
        bool dup = false;
        for (Declaration* e : slot) { if (e == dd) { dup = true; break; } }
        if (!dup) slot.push_back(dd);
        current->note_using_origin(dd, nullptr, node.tu_index, node.tu_order);
    }
    return true;
}

void visit(SymbolTable& st, const Node& node, Scope* current) {
    struct LinkageRestore {
        bool c = g_c_language_linkage;
        bool internal = g_internal_linkage;
        ~LinkageRestore() {
            g_c_language_linkage = c;
            g_internal_linkage = internal;
        }
    } restore;
    if (node.is_linkage_spec) g_c_language_linkage = node.is_c_linkage_spec;
    if (node.kind == NodeKind::DeclModifierList) {
        bool ext = false;
        const Node* language = nullptr;
        for (const auto& child : node.children) {
            if (!child) continue;
            ext |= child->kind == NodeKind::TokenKw && child->keyword_id == KeywordId::Extern;
            if (child->kind == NodeKind::StringLit) language = child.get();
            if (child->kind == NodeKind::TokenKw && child->keyword_id == KeywordId::Static)
                g_internal_linkage = true;
        }
        if (ext && language) g_c_language_linkage = language->text == "C";
    }
    // Keep the enclosing linkage across a class for namespace-scope
    // friends. register_func_* applies it only to namespace owners,
    // so ordinary member functions retain C++ linkage.
    if (node.kind == NodeKind::TemplateDecl || node.kind == NodeKind::Block) {
        g_c_language_linkage = false;
        g_internal_linkage = false;
    }
    switch (node.kind) {
        case NodeKind::FuncDef:
            register_func_def(st, node, current);
            return;
        case NodeKind::FuncDecl:
            register_func_decl(st, node, current);
            return;
        case NodeKind::CtorDecl:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/false);
            return;
        case NodeKind::CtorDef:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/false);
            return;
        case NodeKind::DtorDecl:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/true);
            return;
        case NodeKind::DtorDef:
            register_ctor_or_dtor(st, node, current, /*is_dtor*/true);
            return;
        case NodeKind::OutOfLineDtorDef: {
            // Out-of-line dtor definition is the body of an already-
            // declared class member. We don't create a new declaration
            // here; just open a function/block scope so locals in the
            // body land in their own scope. Its qualifier names the
            // OWNER itself (`C` / `ns::C`, unlike the member-naming
            // `ns::C::get` an out-of-line method carries), and nesting
            // the body there is what lets an unqualified member name
            // inside it resolve — same reason `register_func_def`
            // nests an out-of-line method in its owner.
            Scope* owner = nullptr;
            if (!node.children.empty() && node.children[0]) {
                const Node& q = *node.children[0];
                std::vector<std::string_view> path;
                if (q.kind == NodeKind::NameRef) {
                    path.push_back(q.text);
                } else if (q.kind == NodeKind::QualifiedName) {
                    for (const auto& c : q.children) {
                        if (!c || c->kind != NodeKind::NameRef) {
                            path.clear();
                            break;
                        }
                        path.push_back(c->text);
                    }
                }
                owner = scope_for_path(st, std::move(path), current, q);
                if (!owner) {
                    std::vector<const Node*> names;
                    if (q.kind == NodeKind::TemplateId) names.push_back(&q);
                    else for (const auto& c : q.children) names.push_back(c.get());
                    owner = names.empty() ? nullptr : template_owner_scope(st, names, current);
                }
            }
            Scope* func_scope =
                st.make_scope(ScopeKind::Function, owner ? owner : current, &node);
            st.bind_node_scope(&node, func_scope);
            // The body is children[2]: a written `noexcept(cond)` follows
            // it (#3205). A function-try-block is a TryStmt, visited as
            // `register_func_def` visits one.
            if (node.children.size() >= 3 && node.children[2]) {
                const Node& body = *node.children[2];
                if (body.kind == NodeKind::Block) {
                    Scope* block_scope = st.make_scope(ScopeKind::Block, func_scope, &body);
                    st.bind_node_scope(&body, block_scope);
                    visit_children(st, body, block_scope);
                } else if (body.kind == NodeKind::TryStmt) {
                    visit(st, body, func_scope);
                }
            }
            return;
        }
        case NodeKind::ClassDecl:
            register_struct_decl(st, node, current);
            return;
        case NodeKind::NamespaceDecl:
            register_namespace_decl(st, node, current);
            return;
        case NodeKind::TemplateDecl:
            register_template_decl(st, node, current);
            return;
        case NodeKind::ConceptDecl:
            register_concept_decl(st, node, current);
            return;
        case NodeKind::DeductionGuide:
            register_deduction_guide(st, node, current);
            return;
        case NodeKind::LambdaExpr:
            register_lambda_expr(st, node, current);
            return;
        case NodeKind::DeclModifierList: {
            // Modifier-prefixed declaration: dispatch to the wrapped
            // decl. The modifier keywords themselves don't introduce
            // scopes or declarations — but some modifiers (`explicit`,
            // including the C++20 `explicit(condition)` form) attach
            // as flags on the inner Declaration.
            if (node.children.empty()) return;
            bool has_explicit = false;
            bool explicit_disabled = false;  // explicit(false) — non-explicit
            for (std::size_t k = 0; k + 1 < node.children.size(); ++k) {
                const Node& c = *node.children[k];
                if (c.kind == NodeKind::TokenKw
                    && c.keyword_id == KeywordId::Explicit) {
                    has_explicit = true;
                    // Look one ahead for the optional condition arg
                    // (`explicit(true)` / `explicit(false)`). The IR
                    // reads it through the same helper (#665) — see
                    // fold_constants.h.
                    if (k + 2 < node.children.size()
                        && node.children[k + 1]
                        && semantics::explicit_condition_is_false(
                               *node.children[k + 1], st.target_info())) {
                        explicit_disabled = true;
                    }
                    break;
                }
            }
            // Hidden-friend detection: when one of the modifier
            // keywords is `friend` and we're inside a class body, the
            // wrapped function/declaration is *not* a class member.
            // C++ [class.friend] / [basic.lookup.argdep]/4 splits two
            // cases:
            //   * forward declaration  `friend void f(X);` — declares
            //     a name in the enclosing namespace, findable by
            //     ordinary lookup AND ADL. We reroute the visit target
            //     to the enclosing scope and leave the Declaration in
            //     `by_name` as usual.
            //   * inline definition    `friend void f(X) { … }` —
            //     "hidden friend": the declaration belongs to the
            //     enclosing namespace but is **only** findable through
            //     ADL on the class. We register normally, then
            //     immediately pull the Decl out of `by_name` so the
            //     generic `walk_chain` can't reach it. The Decl still
            //     lives in `decls_` for IR collection (lower.cpp
            //     walks ClassBody directly) and on the class's
            //     `hidden_friends` list for ADL routing.
            bool has_friend = false;
            for (std::size_t k = 0; k + 1 < node.children.size(); ++k) {
                const Node& c = *node.children[k];
                if (c.kind == NodeKind::TokenKw
                    && c.keyword_id == KeywordId::Friend) {
                    has_friend = true;
                    break;
                }
            }
            const Node& inner = *node.children.back();
            Scope* visit_target = current;
            const bool reroute_friend = has_friend
                && current && current->kind == ScopeKind::Class
                && current->parent
                && (inner.kind == NodeKind::FuncDef
                    || inner.kind == NodeKind::FuncDecl);
            const bool inline_friend = reroute_friend
                && inner.kind == NodeKind::FuncDef;
            // The scope that owns the class's Declaration — NOT
            // `current->parent`, which is a TemplateParams scope while
            // the body of a forward-declared class template is visited
            // (see `class_body_enclosing_scope`). Registering there put
            // the friend in the forward's parameter scope, the class
            // Declaration search below missed, the friend never reached
            // `hidden_friends`, and the TemplateDecl handler could not
            // splice the friend TEMPLATE's own parameter scope over its
            // function scope: every `R` in `template<class R> friend
            // auto operator|(R&& r, …)` of std/ranges'
            // `range_adaptor_closure` resolved past its own template
            // parameter to a user's global `R` (#1496 family 3).
            Scope* const class_enclosing =
                reroute_friend ? class_body_enclosing_scope(current) : nullptr;
            if (reroute_friend) {
                // Skip the class scope: register at the enclosing
                // namespace / global scope instead. #1604 — skip EVERY
                // enclosing class, not just the befriending one: a friend
                // declared in a NESTED class (`struct O { struct I {
                // friend int f(const I&); }; };`) targets the innermost
                // enclosing namespace ([dcl.meaning]/2), or the innermost
                // enclosing block for a local class ([class.friend]/11).
                // Registered in `O`'s scope it was a member of no
                // namespace: `int f(const O::I&) {…}` in that namespace
                // never merged with it, and ADL from outside saw two
                // candidates — a bodyless one among them — and left the
                // call unresolved.
                Scope* target = class_enclosing;
                while (target && target->kind == ScopeKind::Class) {
                    Scope* outer = class_body_enclosing_scope(target);
                    if (!outer) break;
                    target = outer;
                }
                visit_target = target;
            }
            // `friend class X;` / `friend struct X;` — an elaborated-type-
            // specifier friend declaration ([class.friend]/3,
            // [basic.lookup.elab], [namespace.memdef]/3). It declares no
            // MEMBER of the befriending class, and — unlike the function
            // form above, which always re-registers one level out — it
            // usually declares NOTHING AT ALL:
            //   * the name is first looked up, unqualified, starting
            //     OUTSIDE the befriending class and walking outward. On a
            //     hit the declaration introduces no name, so `namespace a
            //     { class X{…}; namespace b { class L{friend class X;};
            //     … X x; … } }` keeps naming `a::X`.
            //   * only on a MISS is the name declared, in the innermost
            //     enclosing NAMESPACE — never in a class and never in a
            //     block, so a local class befriending a not-yet-declared
            //     `Q` does not bury `Q` inside the function.
            // Registering it in the CLASS scope (the pre-#996 behaviour)
            // minted an EMPTY nested `X` that then won every unqualified
            // lookup of `X` inside the class's own member functions, so
            // `X* p; … p->m` saw a class with no members and lowered to a
            // Placeholder — `Preprocessor` befriends `HeaderTokenCache`
            // and reads `header_cache_->entries` in a member function,
            // cascading 14 sites in one function. A body is impossible
            // here (`friend class X {};` is ill-formed), and a
            // QualifiedName / TemplateId head (`friend class A::B;`,
            // `friend class Box<T>;`) can only ever refer to an existing
            // class, so both fall into the "declares nothing" arm.
            bool friend_class_has_body = false;
            for (const auto& c : inner.children) {
                if (c && c->kind == NodeKind::ClassBody) {
                    friend_class_has_body = true;
                    break;
                }
            }
            const bool friend_elaborated_class = has_friend
                && current && current->kind == ScopeKind::Class
                && current->parent
                && inner.kind == NodeKind::ClassDecl
                && !friend_class_has_body;
            bool friend_class_declares_nothing = false;
            if (friend_elaborated_class) {
                std::string_view fname;
                if (!inner.children.empty()
                    && inner.children[0]
                    && inner.children[0]->kind == NodeKind::NameRef) {
                    fname = name_of(*inner.children[0], st);
                }
                // Go through the real `lookup()` rather than a hand-rolled
                // `find_direct` walk: only it consults
                // `Scope::using_directives`, so `namespace a { class X; }
                // using namespace a; class L { friend class X; };` finds
                // `a::X` instead of minting an empty `::X` that then
                // captures every later use of the name.
                bool found = fname.empty();
                if (!found) {
                    LookupRequest req;
                    req.path.push_back(fname);
                    req.from_scope = class_body_enclosing_scope(current);
                    req.kind = LookupKind::TypeOnly;
                    req.tu = inner.tu_index;
                    // #1253: `friend class ::X;` names the global X.
                    apply_global_qualifier(st, *inner.children[0], req);
                    for (const Declaration* d : lookup(st, req).candidates) {
                        if (d && d->kind == DeclKind::Type) {
                            found = true;
                            break;
                        }
                    }
                }
                if (found) {
                    friend_class_declares_nothing = true;
                } else {
                    Scope* ns = current->parent;
                    while (ns->parent && ns->kind != ScopeKind::Global
                           && ns->kind != ScopeKind::Namespace) {
                        ns = ns->parent;
                    }
                    visit_target = ns;
                }
            }
            if (friend_class_declares_nothing) {
                // Nothing to register; the modifier hoists below key off
                // `inner`'s ast_node and find no Declaration either.
            } else if (inner.kind == NodeKind::VarDecl
                || inner.kind == NodeKind::BitFieldDecl) {
                // Same dispatch `visit` would do, but handing over
                // this wrapper: an out-of-line static-member
                // definition re-points a Decl in the CLASS scope,
                // which the generic flag hoist further down can't
                // see, so it hoists its own modifiers (#385).
                register_var_decl(st, inner, visit_target, &node);
            } else {
                g_open_friend_definitions += inline_friend ? 1 : 0;
                visit(st, inner, visit_target);
                g_open_friend_definitions -= inline_friend ? 1 : 0;
            }
            if (inline_friend) {
                // #1202 — a friend DEFINED inside a class body is a
                // member of the enclosing namespace (which is why the
                // Declaration was registered in `visit_target`), but it
                // is LEXICALLY inside the class, and name lookup in its
                // signature and body proceeds as in a member function
                // ([class.friend]/6, [basic.lookup.unqual]/9): the
                // class's members, its base classes and — the reason
                // this issue exists — the enclosing class TEMPLATE's
                // parameters are all visible. Registering the
                // Declaration outward is right; parenting its own
                // scope outward is not, and it left every class-scope
                // name in a hidden friend's signature unresolved:
                // `friend constexpr bool operator==(const iterator_t<
                // Base>&, ...)` in std/ranges and `friend constexpr
                // iter_rvalue_reference_t<I> iter_move(const
                // common_iterator&)` in std/iterator reached the
                // instantiation request scan with `Base` / `I` carrying
                // neither a pin nor `is_dependent`. Re-parent the
                // function's own scope at the class; the Declaration
                // itself stays where it was registered.
                if (Scope* fs = st.scope_for(&inner)) {
                    if (fs->parent && fs->parent != current) {
                        auto& sib = fs->parent->children;
                        sib.erase(std::remove(sib.begin(), sib.end(), fs),
                                  sib.end());
                        fs->parent = current;
                        current->children.push_back(fs);
                    }
                }
            }
            // #3253 — an inline hidden friend's Declaration leaves
            // `by_name` below; the modifier flags further down still
            // belong on it (`friend constexpr int operator|(E, E)`).
            Declaration* unlisted_hidden_friend = nullptr;
            if (reroute_friend) {
                // Locate the class's own Declaration (in current's
                // parent's by_name) and append the just-registered
                // friend Declaration to `hidden_friends`. ADL will
                // walk that list when this class shows up as an
                // associated class.
                Declaration* class_decl = nullptr;
                if (current->ast_node) {
                    for (auto& [_, decls] : class_enclosing->by_name) {
                        for (Declaration* d : decls) {
                            if (d->ast_node == current->ast_node
                                && d->kind == DeclKind::Type) {
                                class_decl = d;
                                break;
                            }
                        }
                        if (class_decl) break;
                    }
                }
                Declaration* friend_decl = nullptr;
                for (auto& [_, decls] : visit_target->by_name) {
                    for (Declaration* d : decls) {
                        if (d->ast_node == &inner) {
                            friend_decl = d;
                            break;
                        }
                    }
                    if (friend_decl) break;
                }
                if (class_decl && friend_decl) {
                    class_decl->hidden_friends.push_back(friend_decl);
                    friend_decl->declared_as_friend = true;
                }
                if (inline_friend && friend_decl) {
                    // Strict hidden-friend invisibility: pull the
                    // Declaration out of `by_name` so ordinary
                    // lookup can't reach it. We walk `visit_target`'s
                    // by_name buckets and erase the entry matching
                    // the friend's `ast_node`.
                    for (auto& [_, decls] : visit_target->by_name) {
                        for (auto it = decls.begin(); it != decls.end(); ) {
                            if (*it == friend_decl) {
                                it = decls.erase(it);
                            } else {
                                ++it;
                            }
                        }
                    }
                    unlisted_hidden_friend = friend_decl;
                }
            }
            if (has_explicit && !explicit_disabled) {
                // Find the Declaration the inner visit registered by
                // its ast_node back-pointer. We walk the scope's
                // by_name buckets — small constant-time vs scope
                // size in practice.
                for (auto& [_, decls] : visit_target->by_name) {
                    for (Declaration* d : decls) {
                        if (d->ast_node == &inner) d->is_explicit = true;
                    }
                }
            }

            // C++26 reflection (Tier 5) — hoist remaining modifier
            // keywords onto the Declaration. We re-scan the modifier
            // list collecting flags, then walk the visit_target's
            // by_name buckets once to apply them to whichever
            // Declaration just got registered.
            bool mod_virtual = false;
            bool mod_static = false;
            bool mod_thread_local = false;
            bool mod_inline = false;
            bool mod_constexpr = false;
            bool mod_consteval = false;
            bool mod_constinit = false;
            bool mod_mutable = false;
            bool mod_extern = false;
            for (std::size_t k = 0; k + 1 < node.children.size(); ++k) {
                const Node& c = *node.children[k];
                if (c.kind != NodeKind::TokenKw) continue;
                switch (c.keyword_id) {
                    case KeywordId::Virtual:     mod_virtual      = true; break;
                    case KeywordId::Static:      mod_static       = true; break;
                    case KeywordId::ThreadLocal: mod_thread_local = true; break;
                    case KeywordId::Inline:      mod_inline       = true; break;
                    case KeywordId::Constexpr:   mod_constexpr    = true; break;
                    case KeywordId::Consteval:   mod_consteval    = true; break;
                    case KeywordId::Constinit:   mod_constinit    = true; break;
                    case KeywordId::Mutable:     mod_mutable      = true; break;
                    case KeywordId::Extern:      mod_extern       = true; break;
                    default: break;
                }
            }
            const bool any_mod = mod_virtual || mod_static || mod_thread_local
                || mod_inline || mod_constexpr || mod_consteval
                || mod_constinit || mod_mutable || mod_extern;
            // Collect any AttributeList siblings (`[[nodiscard]]`,
            // `[[deprecated("reason")]]`, …) — Tier 15 metafunction
            // `annotations_of` reads these. Borrowed pointers; the
            // AttributeList nodes live in the source AST.
            std::vector<const Node*> mod_annotations;
            for (std::size_t k = 0; k + 1 < node.children.size(); ++k) {
                const Node& c = *node.children[k];
                if (c.kind == NodeKind::AttributeList) {
                    mod_annotations.push_back(&c);
                }
            }
            if (any_mod || !mod_annotations.empty()) {
                const bool in_class = current
                    && current->kind == ScopeKind::Class;
                // The Declarations the inner visit registered: found by
                // their ast_node back-pointer, plus an inline hidden
                // friend already taken out of `by_name` (#3253: a
                // `friend constexpr` function was not constexpr).
                std::vector<Declaration*> flagged;
                for (auto& [_, decls] : visit_target->by_name) {
                    for (Declaration* d : decls) {
                        if (d->ast_node == &inner) flagged.push_back(d);
                    }
                }
                if (unlisted_hidden_friend
                    && std::find(flagged.begin(), flagged.end(),
                                 unlisted_hidden_friend) == flagged.end()) {
                    flagged.push_back(unlisted_hidden_friend);
                }
                {
                    for (Declaration* d : flagged) {
                        if (mod_virtual) d->is_virtual = true;
                        if (mod_static && in_class) d->is_static_member = true;
                        // Function/block-scope `static` or `thread_local`
                        // variable: the storage outlives the frame, so a
                        // returned reference to it is NOT a dangling-local
                        // (P2748 exemption — #594).
                        if ((mod_static || mod_thread_local) && !in_class
                            && d->kind == DeclKind::Variable) {
                            d->is_static_local = true;
                        }
                        // #2505 review r2 — a BLOCK-scope `extern T x;`
                        // declares an object of static storage duration
                        // ([basic.stc.static]), not an automatic one: the
                        // same "outlives the frame" answer, so every reader
                        // of the flag (the co_return implicit move, the
                        // dangling-local check, lambda capture) agrees.
                        if (mod_extern && current
                            && (current->kind == ScopeKind::Function
                                || current->kind == ScopeKind::Block)
                            && d->kind == DeclKind::Variable) {
                            d->is_static_local = true;
                        }
                        // #798: `static` at NAMESPACE scope means
                        // internal linkage — the name belongs to this
                        // TU alone. Under `--program` every TU's
                        // namespace-scope declarations share one scope,
                        // so without this tag two TUs' `static helper`
                        // collide (a bogus `redefinition`, and calls
                        // binding to the other TU's body). Block-scope
                        // `static` is storage duration, not linkage —
                        // it never reaches here (its scope is a
                        // Function / Block).
                        if (mod_static && !in_class && visit_target
                            && (visit_target->kind == ScopeKind::Global
                                || visit_target->kind
                                       == ScopeKind::Namespace)
                            && (d->kind == DeclKind::Function
                                || d->kind == DeclKind::Variable)) {
                            d->tu_local_index = inner.tu_index;
                            st.unnote_tu_declares(d);
                        }
                        if (mod_inline) d->is_inline = true;
                        if (mod_constexpr) d->is_constexpr = true;
                        if (mod_consteval) d->is_consteval = true;
                        if (mod_constinit) d->is_constinit = true;
                        if (mod_mutable) d->is_mutable_member = true;
                        for (const Node* a : mod_annotations) {
                            d->annotations.push_back(a);
                        }
                    }
                }
            }
            return;
        }
        case NodeKind::TypedefDecl:
        case NodeKind::UsingAliasDecl: {
            // Type alias: register the alias name as a Type
            // declaration in the current scope. For TypedefDecl the
            // name is the second child; for UsingAliasDecl it's the
            // first.
            const Node* name_node = nullptr;
            if (node.kind == NodeKind::TypedefDecl && node.children.size() >= 2) {
                name_node = node.children[1].get();
            } else if (node.kind == NodeKind::UsingAliasDecl
                       && !node.children.empty()) {
                name_node = node.children[0].get();
            }
            if (!name_node) return;
            const std::string_view nm = name_of(*name_node, st);
            if (nm.empty()) return;
            // #1024: redeclaring an alias with a structurally identical
            // target is legal C++ ([dcl.typedef]/2 — "in a given
            // non-class scope, a typedef-name can be used to redefine
            // the name of any type declared in that scope to refer to
            // the type to which it already refers") and happens for
            // real whenever two headers both define the same alias
            // (`NodePtr` in substitute.h:9 and parser/ast.h:271). A
            // second Declaration makes every unqualified lookup of the
            // name AMBIGUOUS, so the resolver refuses to pin
            // `resolved_decl`, the canonical engine's alias peel
            // (`peel_alias_target`, and with it C-5a's instance-member
            // leg) has no declaration to start from, and the instance
            // key of e.g. `std::vector<NP>` is spelled through the raw
            // alias — a DECOY instance next to the engine-spelled one,
            // which under `--program` hijacks other TUs' uses of the
            // same specialization (#1018 mechanism 2).
            // So: reuse the existing declaration instead of adding one.
            // An alias in a class template may be a template; a typedef is none.
            if ((g_template_wrapped_depth == 0 || node.kind == NodeKind::TypedefDecl) && current) {
                const Node* target = alias_target_of(node);
                const auto* hit = target ? current->find_direct(nm) : nullptr;
                if (hit) {
                    for (auto it = hit->rbegin(); it != hit->rend(); ++it) {
                        Declaration* prev = *it;
                        if (!prev || prev->kind != DeclKind::Type) continue;
                        if (prev->is_template) continue;
                        // #798: a same-named declaration in this bucket
                        // may belong to ANOTHER TU's unnamed namespace;
                        // coalescing across that boundary fuses two
                        // distinct entities.
                        if (!decl_visible_in_tu(prev, node.tu_index)) continue;
                        const Node* prev_target =
                            prev->ast_node ? alias_target_of(*prev->ast_node)
                                           : nullptr;
                        // `typedef enum E { a } E;`, `typedef struct S S;`
                        // (#2780): the class or enumeration keeps its name.
                        // Any other target makes the name mean two types
                        // (ill-formed) — a later validate pass reports it.
                        if (!prev_target && target->kind == NodeKind::NameRef && target->text == nm
                            && !target->is_global_qualified) {
                            if (scope_pred::is_class(current)) {
                                // The body of a class is searched by name as well: an empty declaration.
                                Node& mut = const_cast<Node&>(node);
                                mut.kind = NodeKind::TokenPunct;
                                mut.punct_id = PunctuatorId::Semicolon;
                                mut.children.clear();
                            } else st.note_tu_declares(current, nm, &node);
                            return;
                        }
                        if (!prev_target) break;
                        // D7 — the ONE predicate, shared with
                        // merge_program's cross-TU Opaque dedup.
                        if (alias_decls_equivalent(*prev->ast_node, node)
                            || alias_targets_equal_modulo_defaults(
                                   *prev_target, *target, current, st.target_info())) {
                            // #1779 — this TU declares the name too
                            // (a TU-local alias is already its own).
                            if (prev->tu_local_index == 0) {
                                st.note_tu_declares(current, nm, &node);
                            }
                            return;
                        }
                        // Same name, different target: ill-formed, but
                        // keep the second Declaration so the existing
                        // redefinition diagnostics still see it.
                        break;
                    }
                }
            }
            // `typedef struct S S;` in a block or a class, for the `S` around it: the name in the target is that
            // one ([basic.scope.pdecl]/1), and a block needs no second name for it.
            if (const Node* const target = alias_target_of(node);
                target && current && current->kind != ScopeKind::Namespace && current->kind != ScopeKind::Global
                && target->kind == NodeKind::NameRef && target->text == nm && !target->is_global_qualified
                && !current->find_direct(nm)) {
                const Scope* around = current->parent;
                while (around && !around->find_direct(nm)) around = around->parent;
                const auto* const hit = around ? around->find_direct(nm) : nullptr;
                if (hit && hit->size() == 1 && (*hit)[0] && (*hit)[0]->kind == DeclKind::Type && !(*hit)[0]->is_template
                    && decl_visible_in_tu((*hit)[0], node.tu_index)) {
                    if (!scope_pred::is_class(current)) return;
                    const_cast<Node*>(target)->resolved_decl = (*hit)[0];
                }
            }
            Declaration* decl = st.make_declaration(nm, DeclKind::Type,
                                                    current, &node);
            decl->location = node.start_loc;
            // A typedef-name has NO linkage ([basic.link]/2, /4 lists
            // no alias): under `--program` TU 1's `using T = int;` and
            // TU 2's `using T = long long;` are two names, each its own
            // TU's — not one ill-formed name both TUs see as ambiguous.
            // So an alias is visible to the TU that wrote it alone,
            // exactly like #1837's enumerators, unless the merger
            // folded other TUs' identical copies into this node (a
            // header's alias: `ns_name_tus` then names exactly the TUs
            // that held a copy). An alias TEMPLATE is a template and
            // keeps its program-wide name, and so does a typedef that
            // names an UNNAMED class or enumeration: it is that type's
            // name for linkage purposes ([dcl.typedef]/9), so the
            // type, an entity with linkage, is one in every TU that
            // writes it (#1838: a header's `typedef struct {…} CT;`
            // included under `extern "C" { }` in one TU only, which
            // the merger cannot fold, still names TU 2's `CT`).
            const Node* tgt = alias_target_of(node);
            const bool names_unnamed_type =
                tgt && tgt->kind == NodeKind::NameRef
                && (tgt->text.substr(0, 13) == "__anon_class_"
                    || is_minted_enum_name(tgt->text));
            if (decl->ns_name_tus && node.tu_index != 0
                && g_template_wrapped_depth == 0 && !names_unnamed_type
                && !st.tu_node_is_shared(&node)) {
                decl->tu_local_index = node.tu_index;
                st.unnote_tu_declares(decl);
            }
            return;
        }
        case NodeKind::UsingDirective:
        case NodeKind::UsingDecl: {
            // Body lives in `apply_using_directive` so the whole-tree
            // retry below can re-drive it. A false verdict means the
            // target is not registered YET — park the node instead of
            // dropping it (#848).
            if (!apply_using_directive(st, node, current)
                && g_pending_using) {
                g_pending_using->push_back(PendingUsing{&node, current});
            }
            return;
        }
        case NodeKind::EnumDecl: {
            // The enum type itself, if named, becomes a Type
            // declaration in the current scope. Enumerators live in
            // the enclosing scope for unscoped enums, and in a fresh
            // scope under the enum name for `enum class`.
            // The name slot through the one layout reader: `enum : u64
            // {…}` has a NameRef in slot 0 that is its BASE, not a name
            // (ast.h EnumDecl) — reading "children[0] NameRef = name"
            // registered that enum as a type named `u64`.
            const ast_helpers::EnumDeclParts parts =
                ast_helpers::enum_decl_parts(node);
            const Node* enum_name = (parts.name
                                     && parts.name->kind == NodeKind::NameRef)
                                        ? parts.name
                                        : nullptr;
            // #2239 — `enum class C::E : int { … };` defines the member
            // enum opaque-declared in `C`: it is filed in C's scope under
            // its leaf name, exactly like an in-class redeclaration.
            Scope* decl_scope = current;
            if (parts.name && parts.name->kind == NodeKind::QualifiedName) {
                Scope* owner = out_of_line_owner_scope(st, *parts.name, current);
                const Node* leaf = parts.name->children.empty()
                    ? nullptr : parts.name->children.back().get();
                if (!owner || !leaf || leaf->kind != NodeKind::NameRef) return;
                decl_scope = owner;
                enum_name = leaf;
            }
            const std::size_t first_enumerator = parts.first_enumerator;
            Scope* enumerator_scope = decl_scope;
            // Both flavours get an `introduced_scope` so that qualified
            // lookup has somewhere to descend for `E::A`; the C++11
            // spelling is legal for unscoped enums too. The difference
            // is only where the enumerators are *also* visible: scoped
            // enumerators live in that scope alone, unscoped ones are
            // registered in the enclosing scope as well (below).
            Scope* enum_scope = nullptr;
            Declaration* enum_type_decl = nullptr;
            if (enum_name) {
                const std::string_view nm = name_of(*enum_name, st);
                if (!nm.empty()) {
                    Declaration* decl = st.make_declaration(nm, DeclKind::Type,
                                                            decl_scope, &node);
                    decl->location = node.start_loc;
                    // #1837 — an UNNAMED enum's type, like each of its
                    // enumerators below, is declared only by its own
                    // definition: there is no name to redeclare it with.
                    // The parser-minted name (`__enum_<first
                    // enumerator>`) is the same in two TUs whose
                    // definitions differ (`static enum { RED = 1 } e1;`
                    // / `static enum { RED = 5, BLUE } e2;`), so unless
                    // the merger shared this definition the type is its
                    // own TU's alone — otherwise `e1`'s type names both.
                    if (decl->ns_name_tus && node.tu_index != 0
                        && is_minted_enum_name(nm)
                        && !st.tu_node_is_shared(&node)) {
                        decl->tu_local_index = node.tu_index;
                        st.unnote_tu_declares(decl);
                    }
                    enum_scope = st.make_scope(ScopeKind::Class, decl_scope, &node);
                    decl->introduced_scope = enum_scope;
                    // #1192 — the enum TYPE's Declaration, handed to
                    // every enumerator below. Deliberately NOT written
                    // to `enum_scope->owning_decl`: that field means
                    // "the CLASS this scope belongs to" to a dozen IR
                    // readers (lower_type.cpp, lower_collect.cpp), and
                    // an enum is not a class to them.
                    enum_type_decl = decl;
                    if (node.keyword_id == KeywordId::Class) {
                        enumerator_scope = enum_scope;
                        // [basic.scope.enum]/1: the list is written there.
                        st.bind_node_scope(&node, enum_scope);
                    }
                }
            }
            // Register the enumerators. Their VALUES are not computed
            // here: scope-build runs before substitution and before
            // names are pinned, so a fold here could only guess for
            // `sizeof(T)` / `A << 1` / `kBase + 1`. Every reader asks
            // `semantics::enumerator_value` (fold_constants.h) instead
            // (n1, #1607).
            for (std::size_t k = first_enumerator; k < node.children.size(); ++k) {
                const Node& e = *node.children[k];
                if (e.kind != NodeKind::Enumerator || e.children.empty()) continue;
                const std::string_view en = name_of(*e.children[0], st);
                if (en.empty()) continue;
                Declaration* d = st.make_declaration(en, DeclKind::Enumerator,
                                                     enumerator_scope, &e);
                d->location = e.start_loc;
                d->enum_decl_node = &node;
                d->enum_type_decl = enum_type_decl;
                if (enumerator_scope == decl_scope && decl_scope->kind == ScopeKind::Class) {
                    st.member_enumerator_names.insert(en);
                }
                // #1837 — under `--program` an enumerator is declared
                // only where its enum DEFINITION is: an enumerator
                // cannot be redeclared, so unless the merger folded
                // other TUs' identical copies of this enum into this
                // one (a header enum: its enumerators are shared
                // nodes), no other TU declares THIS enumerator. The
                // per-NAME TU set is too coarse for that — TU 1's
                // `static enum { RED = 1 } e1;` and TU 2's
                // `static enum { RED = 5, BLUE } e2;` both declare the
                // name `RED`, so each TU saw both and `RED` was
                // ambiguous. Tag it visible to its own TU alone, the
                // way a namespace-scope `static` is (`ns_name_tus` is
                // set only while the merged tree's scopes are tracked,
                // so a single-TU run never gets here).
                if (d->ns_name_tus && e.tu_index != 0
                    && !st.tu_node_is_shared(&e)) {
                    d->tu_local_index = e.tu_index;
                    st.unnote_tu_declares(d);
                }
                // Unscoped enum: the enumerator is *also* reachable as
                // `E::A`, so mirror it into the enum's own scope. Same
                // Enumerator node, same value — only the owning scope
                // differs, and `enum_decl_node` keeps both copies
                // pointing at the declaring EnumDecl.
                if (enum_scope && enum_scope != enumerator_scope) {
                    Declaration* qd = st.make_declaration(
                        en, DeclKind::Enumerator, enum_scope, &e);
                    qd->location = e.start_loc;
                    qd->enum_decl_node = &node;
                    qd->enum_type_decl = enum_type_decl;
                }
            }
            return;
        }
        case NodeKind::VarDecl:
        case NodeKind::BitFieldDecl:
            // BitFieldDecl has the same (Type, Name, …) head and shares
            // semantics with field/var registration here.
            register_var_decl(st, node, current);
            return;
        case NodeKind::StructuredBindingDecl:
            register_structured_binding(st, node, current);
            return;
        case NodeKind::Block: {
            // A free-standing block inside another block (e.g., compound
            // statement). Open a sub-scope for shadowing.
            Scope* sub = st.make_scope(ScopeKind::Block, current, &node);
            st.bind_node_scope(&node, sub);
            visit_children(st, node, sub);
            return;
        }
        case NodeKind::CatchClause: {
            // Children layout:
            //   typed handler  : (ParamDecl, Block)
            //   catch-all (...) : (Block)
            // The Block already gets its own scope when we recurse on
            // it via the Block case below — but the catch param must
            // live in that same scope, not the outer one. So we open
            // the scope here, bind the param, then walk the body's
            // children directly.
            Scope* catch_scope = st.make_scope(ScopeKind::Block, current, &node);
            st.bind_node_scope(&node, catch_scope);
            const Node* body = nullptr;
            for (const auto& c : node.children) {
                if (c->kind == NodeKind::ParamDecl) {
                    // ParamDecl children = (Type, [Name]). Anonymous
                    // handlers omit the name slot — nothing to bind.
                    if (c->children.size() >= 2) {
                        const std::string_view nm = name_of(*c->children[1], st);
                        if (!nm.empty()) {
                            Declaration* d = st.make_declaration(nm, DeclKind::Variable,
                                                                 catch_scope, c.get());
                            d->location = c->children[1]->start_loc;
                        }
                    }
                } else if (c->kind == NodeKind::Block) {
                    body = c.get();
                }
            }
            if (body) {
                st.bind_node_scope(body, catch_scope);
                visit_children(st, *body, catch_scope);
            }
            return;
        }
        case NodeKind::IfStmt: {
            // Per [stmt.pre]/2 a name declared in the if-statement's
            // HEADER — the C++17 init-statement (`if (T x = e; cond)`)
            // or the condition declaration (`if (T x = e)`) — is
            // scoped to the if-statement, not to the enclosing block.
            // `if_stmt.cpp` parks either form in slot 0 and shifts the
            // later slots along (#714), so a STATEMENT there is the
            // header declaration and an EXPRESSION there is a plain
            // condition. Only the first shape needs a scope; opening
            // one for every `if` in every std/ header would be pure
            // overhead.
            //
            // Without this the header's VarDecl is walked straight
            // into the enclosing block scope, so two SIBLING headers
            // reusing one name collide and the second use resolves to
            // the first declaration (#715) — exactly the collision the
            // ForStmt case below exists to avoid.
            if (!node.children.empty()
                && rules::is_header_stmt(node.children[0].get())) {
                Scope* if_scope = st.make_scope(ScopeKind::Block, current,
                                                 &node);
                st.bind_node_scope(&node, if_scope);
                reread_call_as_declaration(st, node, 0, if_scope);
                for (std::size_t j = 1; j < node.children.size(); ++j) {
                    wrap_declaring_substatement(st, node, j, if_scope);
                }
                for (std::size_t j = 0; j < node.children.size(); ++j) {
                    if (!node.children[j]) continue;
                    if (j == 0 && node.children[j]->kind == NodeKind::Block) {
                        st.bind_node_scope(node.children[j].get(), if_scope);
                        visit_children(st, *node.children[j], if_scope);
                    } else visit(st, *node.children[j], if_scope);
                }
                return;
            }
            for (std::size_t j = 0; j < node.children.size(); ++j) {
                wrap_declaring_substatement(st, node, j, current);
            }
            visit_children(st, node, current);
            return;
        }
        case NodeKind::WhileStmt:
        case NodeKind::SwitchStmt: {
            // Same contract as the IfStmt case above, for the other two
            // headers that can declare a name: the condition
            // declaration `while (T b = e)` / `switch (T w = e)`
            // ([stmt.while]/2, [stmt.switch]/2) and switch's C++17
            // init-statement `switch (T w = e; w)`. `while-stmt` /
            // `switch-stmt` park either form in slot 0, so a STATEMENT
            // there is a header declaration and an EXPRESSION is a
            // plain condition — only the former needs a scope.
            //
            // Without this the header's VarDecl is walked straight into
            // the enclosing block, so two sibling headers reusing one
            // name collide and the second use resolves to the first
            // declaration — the #715 shape, which the switch
            // init-statement form had too (#820).
            if (!node.children.empty()
                && rules::is_header_stmt(node.children[0].get())) {
                Scope* hdr_scope = st.make_scope(ScopeKind::Block, current,
                                                 &node);
                st.bind_node_scope(&node, hdr_scope);
                reread_call_as_declaration(st, node, 0, hdr_scope);
                for (std::size_t j = 1; j < node.children.size(); ++j) {
                    wrap_declaring_substatement(st, node, j, hdr_scope);
                }
                // A Block in slot 0 is the parser's wrapper of a
                // structured binding init-statement (#2720): its names
                // belong to the header scope, as in the IfStmt case.
                for (std::size_t j = 0; j < node.children.size(); ++j) {
                    if (!node.children[j]) continue;
                    if (j == 0 && node.children.size() >= 3
                        && node.children[j]->kind == NodeKind::Block) {
                        st.bind_node_scope(node.children[j].get(), hdr_scope);
                        visit_children(st, *node.children[j], hdr_scope);
                    } else visit(st, *node.children[j], hdr_scope);
                }
                return;
            }
            for (std::size_t j = 0; j < node.children.size(); ++j) {
                wrap_declaring_substatement(st, node, j, current);
            }
            visit_children(st, node, current);
            return;
        }
        case NodeKind::DoStmt:
            wrap_declaring_substatement(st, node, 0, current);
            visit_children(st, node, current);
            return;
        case NodeKind::ForStmt: {
            // Children = (init, cond, iter, body) per
            // [`src/parser/rules/for_stmt.cpp`]. Per [stmt.for]/1 the
            // for-init-statement and the controlling/iter expressions
            // share a scope that's enclosed in the enclosing scope.
            // The body is in a SUB-scope of that — but most code
            // walks the body as an inner Block anyway, which opens
            // its own sub-scope when it lands on the Block case.
            //
            // Without this case sibling `for (int i = 0; ...) {…}`
            // loops collide on `i`: their init VarDecls are walked
            // by `visit_children` directly into the enclosing
            // function scope, looking like two declarations of `i`
            // at the same level.
            if (node.children.size() < 4) return;
            Scope* for_scope = st.make_scope(ScopeKind::Block, current, &node);
            st.bind_node_scope(&node, for_scope);
            // init may be a single VarDecl, an ExprStmt, EmptyStmt,
            // or a Block wrapping multi-declarator inits.
            // For the multi-declarator wrap, walk the inner
            // VarDecls/ExprStmts DIRECTLY into `for_scope` — the
            // generic Block case would otherwise open a sub-scope
            // and the cond / iter / body NameRef lookups never
            // see the for-init locals (`int i = 0, j = 10;
            // for (; i < 3; ++i, ++j)`).
            reread_call_as_declaration(st, node, 0, for_scope);
            if (node.children[0]
                && node.children[0]->kind == NodeKind::Block) {
                st.bind_node_scope(node.children[0].get(), for_scope);
                visit_children(st, *node.children[0], for_scope);
            } else {
                visit(st, *node.children[0], for_scope);
            }
            visit(st, *node.children[1], for_scope);
            visit(st, *node.children[2], for_scope);
            wrap_declaring_substatement(st, node, 3, for_scope);
            visit(st, *node.children[3], for_scope);
            return;
        }
        case NodeKind::RangeForStmt: {
            // Children = (Type, NameRef, range-Expr, body). The loop
            // variable lives in a fresh scope alongside the body.
            if (node.children.size() < 4) return;
            Scope* for_scope = st.make_scope(ScopeKind::Block, current, &node);
            st.bind_node_scope(&node, for_scope);
            const std::string_view nm = name_of(*node.children[1], st);
            if (!nm.empty()) {
                Declaration* d = st.make_declaration(nm, DeclKind::Variable,
                                                     for_scope, &node);
                d->location = node.children[1]->start_loc;
            }
            wrap_declaring_substatement(st, node, 3, for_scope);
            visit(st, *node.children[3], for_scope);
            return;
        }
        default:
            // Expression-level / control-flow nodes don't introduce
            // scopes (for-init, if-init, range-based-for live in step
            // 7+). Just walk through.
            visit_children(st, node, current);
            return;
    }
}

// --- C-1a (#1067 / #991): dependent ALIAS declarations. -----------------
//
// `Declaration::is_dependent` used to be stamped at exactly three
// sites, all of them TEMPLATE PARAMETERS (`register_template_decl`
// above: the two parameter loops and the concept-constrained one).
// That made every OTHER declaration inside a template non-dependent,
// including a member alias whose target names a parameter:
//
//     template<class T, size_t N> struct array {
//         using iterator = T*;                       // <- was concrete
//         reverse_iterator<iterator> rbegin();       // <- request fired
//     };
//
// `iterator` got a phase-1 pin (resolver.cpp), so
// `args_are_concrete(reverse_iterator<iterator>)` answered TRUE and the
// request scan MATERIALISED `reverse_iterator<iterator>` out of the
// PRIMARY's body — a decoy instance keyed through the raw alias name
// whose body can never lower (`iterator_traits<iterator>::
// difference_type` has no answer). That is the #991 / #1067 family, and
// the #1024 / #1027 alias-spelled keys are the same gap seen from the
// registry side.
//
// The rule ([temp.dep.type]): an alias declared inside a template's own
// scope chain is dependent when its target mentions a dependent
// declaration — a template parameter of an ENCLOSING template, or
// another dependent alias, transitively. Its OWN parameters (an alias
// template's) do not count: they are bound by its own argument list,
// exactly as a class template's parameters do not make the class
// template's name dependent. That falls out of the lookup used here,
// which starts at the alias Declaration's OWNING scope: an alias
// template's parameter scope is a SIBLING of that scope, never an
// ancestor, so its own parameters are simply not found.
//
// Transitivity needs a fixpoint rather than one sweep because an alias
// may name one declared LATER in the same class:
//
//     using reverse_iterator = std::reverse_iterator<iterator>;
//     using iterator         = T*;
//
// An instance is no template: `register_declaration` puts it into a scope that
// is not inside a TemplateParams scope, so its aliases stay concrete and its own
// requests still fire. What stands in a member template of it is dependent, as in
// any other template.

// "Is this declaration part of a template?" now lives in scope.h as
// `scope_inside_template` — C-2 asks the SAME question in `substitute`
// to decide which pins may cross the template boundary, and the two
// answers must not drift.

// Unqualified type lookup for the target walk: the first scope up the
// chain that declares `nm` wins.
// Returns true when the name is found and EVERY candidate is dependent
// — the same rule the resolver applies to a NameRef (resolver.cpp), so
// the two cannot drift.
bool name_is_dependent_here(std::string_view nm, const Scope* from) {
    for (const Scope* s = from; s; s = s->parent) {
        const auto* hit = s->find_direct(nm);
        if (!hit || hit->empty()) continue;
        for (const Declaration* d : *hit) {
            if (!d->is_dependent) return false;
        }
        return true;
    }
    return false;
}

// Walk an alias TARGET looking for a dependent name. A QualifiedName
// contributes only its HEAD component: `typename Base::type`'s `type`
// is looked up in `Base`, not in the scope the alias was written in,
// and looking it up here would answer about an unrelated name.
bool target_mentions_dependent(const Node& n, const Scope* from) {
    if (n.kind == NodeKind::NameRef) {
        if (n.is_dependent) return true;
        if (n.resolved_decl && n.resolved_decl->is_dependent) return true;
        return name_is_dependent_here(n.text, from);
    }
    if (n.kind == NodeKind::QualifiedName) {
        return !n.children.empty()
               && target_mentions_dependent(*n.children[0], from);
    }
    for (const auto& c : n.children) {
        if (c && target_mentions_dependent(*c, from)) return true;
    }
    return false;
}

// A declaration whose dependence is DERIVED from other declarations:
// dependent as soon as ANY of `inputs` (declared-type sub-trees, looked
// up from `decl->owning_scope`) mentions a dependent name. Aliases
// (C-1a) and members (C-1b) are the two producers and ONE fixpoint
// drives them together — an alias may name a nested class or a member's
// type, and a member may be typed by an alias declared later.
struct DerivedDependence {
    Declaration* decl = nullptr;
    std::vector<const Node*> inputs;
};

// C-1a's collector. Called by `mark_dependent_declarations`, after
// every declaration of the TU (and, under `--program`, of every TU) is
// registered — an alias may name a class declared further down the
// file, and every template parameter is registered by the time its
// template's body has been walked.
void collect_dependent_aliases(SymbolTable& st, std::size_t from,
                               std::vector<DerivedDependence>& out) {
    for (std::size_t i = from; i < st.all_decls().size(); ++i) {
        Declaration* d = st.all_decls()[i].get();
        if (!d || d->is_dependent) continue;
        if (d->kind != DeclKind::Type && d->kind != DeclKind::TypeAlias) {
            continue;
        }
        if (!d->ast_node || !d->owning_scope) continue;
        if (d->ast_node->kind != NodeKind::TypedefDecl
            && d->ast_node->kind != NodeKind::UsingAliasDecl) {
            continue;
        }
        // ANY scope inside the template's own chain — C-2. C-1a had to
        // restrict this to CLASS scopes because a FUNCTION-template's
        // block-scope alias (`using D = iterator_traits<It>::
        // difference_type;` in `push_heap`, cb74) kept its pin across
        // the template boundary: `substitute`'s CB-75 rule dropped a pin
        // only when the owning scope WAS the primary's class body, so
        // every `Declaration::is_dependent` consumer went on reading the
        // PRIMARY's alias inside the instance and answered "dependent"
        // forever (`intrinsics.cpp`'s trait fold bailed outright —
        // tests/unit/tree_interp/intrinsic_trait_body_local_alias, and
        // tests/unit/multi_input/tri_distinct_std SEGVed). C-2 replaced
        // CB-75 with "no pin survives the template boundary", so a
        // block- / function- / nested-class-scope alias now re-resolves
        // to the instance's own grafted copy and the restriction is gone.
        // The recon puts the block-scope share at 750 of 40 118 hits,
        // all of them the cb74 `D` in make/push/pop_heap.
        if (!scope_inside_template(d->owning_scope)) continue;
        const Node* target = alias_target_of(*d->ast_node);
        if (!target) continue;
        out.push_back(DerivedDependence{d, {target}});
    }
}

// --- C-1b (#992): dependent NESTED TYPES and MEMBERS. ------------------
//
// C-1a closed the alias half of the invariant (§2 of
// docs/design/consolidation/instance-aliases.md). What stayed CONCRETE
// by declaration inside a primary was everything else a template's
// scope chain declares:
//
//     template<class T> struct list {
//         struct node { T v; };              // <- was concrete
//         enum E { a, b };                   // <- was concrete
//         static constexpr size_t n = sizeof(T);   // <- was concrete
//         node* head;                        // <- was concrete
//         iterator begin();                  // <- was concrete
//     };
//
// A NameRef to one of those inside the primary's body took a phase-1
// pin (resolver.cpp:349), `args_are_concrete` answered TRUE, and the
// request scan materialised a key out of the PRIMARY's body — the
// recon's 101 nested-class hits, and #992's shape (a function template
// called with an explicit argument gets a SECOND instance keyed on that
// argument alone, whose body still spells the unsubstituted pack).
//
// Two rules, both straight from the invariant:
//
//   1. A class / enum / enumerator declared inside a template's own
//      scope chain is dependent BY DECLARATION — no target to inspect.
//      `list<T>::node` is not `list<int>::node`; its identity is per
//      instance, so nothing about it can be decided in the primary.
//   2. A class-scope VarDecl (data member or static data member) or
//      FuncDef / FuncDecl (member function used as a value) is
//      dependent when its declared type mentions a dependent name —
//      transitively, through the shared fixpoint, so a member typed by
//      a dependent alias or by a nested class is caught too. For a
//      data member the INITIALISER counts as well: `static constexpr
//      size_t n = sizeof(T);` has a concrete type and a per-instance
//      VALUE, and it is that value a `Box<n>` argument would file a
//      key on.
//
// Deliberately NOT marked, to keep the widening to what the invariant
// needs: constructors and destructors (`CtorDef` / `DtorDef` are their
// own node kinds and are never used as values), and non-member
// declarations inside a template — a function template's local
// variables and its parameters. Their pins no longer cross the template
// boundary (C-2 drops them), so they are not a decoy source; marking
// them would widen "no decision in the primary's body" to every
// expression in every template body, which §5.2 of the design puts
// outside this step.
//
// Instances stay concrete for the same reason C-1a's aliases do: a grafted
// instance's nested class / members are registered into a scope that is NOT
// inside a TemplateParams scope, so
// `list<int>::node` and `list<int>::n` never reach either rule.
void mark_dependent_nested_types(SymbolTable& st, std::size_t from) {
    for (std::size_t i = from; i < st.all_decls().size(); ++i) {
        Declaration* d = st.all_decls()[i].get();
        if (!d || d->is_dependent) continue;
        if (!d->ast_node || !d->owning_scope) continue;
        if (!scope_inside_template(d->owning_scope)) continue;
        const bool nested_type =
            (d->kind == DeclKind::Type
             && (d->ast_node->kind == NodeKind::ClassDecl
                 || d->ast_node->kind == NodeKind::EnumDecl))
            || d->kind == DeclKind::Enumerator;
        if (nested_type) d->is_dependent = true;
    }
}

// Rule 2's collector: the declared-type sub-trees whose dependence
// decides a member's. VarDecl is (type, name, init…) and FuncDef /
// FuncDecl is (return-type, name, ParamList, body…) — the NAME slot is
// skipped on purpose, since looking a member's own name up from its own
// class scope finds the very Declaration being decided and the fixpoint
// would feed on itself.
void collect_dependent_members(SymbolTable& st, std::size_t from,
                               std::vector<DerivedDependence>& out) {
    for (std::size_t i = from; i < st.all_decls().size(); ++i) {
        Declaration* d = st.all_decls()[i].get();
        if (!d || d->is_dependent) continue;
        if (!d->ast_node || !d->owning_scope) continue;
        if (d->owning_scope->kind != ScopeKind::Class) continue;
        if (!scope_inside_template(d->owning_scope)) continue;
        std::vector<const Node*> inputs;
        if (d->kind == DeclKind::Variable
            && d->ast_node->kind == NodeKind::VarDecl) {
            for (std::size_t i = 0; i < d->ast_node->children.size(); ++i) {
                if (i == 1) continue;               // the declarator name
                if (d->ast_node->children[i]) {
                    inputs.push_back(d->ast_node->children[i].get());
                }
            }
        } else if (d->kind == DeclKind::Function
                   && (d->ast_node->kind == NodeKind::FuncDef
                       || d->ast_node->kind == NodeKind::FuncDecl)) {
            if (!d->ast_node->children.empty() && d->ast_node->children[0]) {
                inputs.push_back(d->ast_node->children[0].get());  // return
            }
            const Node* params = d->ast_node->children.size() > 2
                                     ? d->ast_node->children[2].get()
                                     : nullptr;
            if (params && params->kind == NodeKind::ParamList) {
                for (const auto& p : params->children) {
                    if (!p || p->kind != NodeKind::ParamDecl) continue;
                    if (!p->children.empty() && p->children[0]) {
                        inputs.push_back(p->children[0].get());
                    }
                }
            }
        }
        if (!inputs.empty()) {
            out.push_back(DerivedDependence{d, std::move(inputs)});
        }
    }
}

// The one pass. Rule 1 first (it needs no fixpoint and feeds the
// others), then ONE fixpoint over every derived declaration: an alias
// may name an alias — or a member's type — declared later in the same
// class, so one source-order sweep is not enough. Bounded by the
// candidate count (each round marks at least one more, or stops).
// Only the declarations from number `from` on are asked.
void mark_dependent_declarations(SymbolTable& st, std::size_t from) {
    mark_dependent_nested_types(st, from);
    std::vector<DerivedDependence> derived;
    collect_dependent_aliases(st, from, derived);
    collect_dependent_members(st, from, derived);
    for (std::size_t rounds = derived.size(); rounds > 0; --rounds) {
        bool changed = false;
        for (DerivedDependence& c : derived) {
            if (c.decl->is_dependent) continue;
            for (const Node* in : c.inputs) {
                if (in && target_mentions_dependent(*in, c.decl->owning_scope)) {
                    c.decl->is_dependent = true;
                    changed = true;
                    break;
                }
            }
        }
        if (!changed) break;
    }
}

}  // namespace

std::string_view declared_name_of(const Node& n, SymbolTable& st) {
    return name_of(n, st);
}

// Inject compiler-provided declarations into the global scope before
// walking the user AST. Currently:
//   * `__builtin_va_list` as a Type and `__builtin_va_start` / `va_end` /
//     `va_arg` / `va_copy` as functions: GCC's own names, which are not
//     implemented (a use is loud). `<cstdarg>` has a type of its own and
//     needs `__cpplet_va_area` alone.
// Synthesized nodes live in `SymbolTable::synth_nodes_` and outlive
// every Declaration that points at them.
void inject_compiler_builtins(SymbolTable& st) {
    Scope& root_scope = st.root();
    auto make_synth_node = [&](NodeKind k, std::string_view name) -> Node* {
        Node* n = st.adopt_synth_node(std::make_unique<Node>());
        n->kind = k;
        n->text = name;
        return n;
    };
    {
        Node* va_list_node = make_synth_node(NodeKind::TypedefDecl,
                                              "__builtin_va_list");
        Declaration* d = st.make_declaration(
            "__builtin_va_list", DeclKind::Type, &root_scope, va_list_node);
        d->location = {};
        d->is_compiler_builtin = true;
    }
    // GNU `__int128_t` and `__uint128_t`.
    if (st.target_info().int_rep(target::IntKind::Int128).size) {
        const auto inject_type = [&](std::string_view name, target::IntKind kind) {
            Node* const alias = make_synth_node(NodeKind::UsingAliasDecl, name);
            auto named = std::make_unique<Node>();
            named->kind = NodeKind::NameRef;
            named->text = name;
            alias->children.push_back(std::move(named));
            alias->children.push_back(semantics::int_kind_type_node(kind, *alias));
            Declaration* d = st.make_declaration(name, DeclKind::Type, &root_scope, alias);
            d->location = {};
            d->is_compiler_builtin = true;
        };
        inject_type("__int128_t", target::IntKind::Int128);
        inject_type("__uint128_t", target::IntKind::UInt128);
    }
    auto inject_fn = [&](std::string_view fn_name) {
        Node* fn_node = make_synth_node(NodeKind::FuncDecl, fn_name);
        Declaration* d = st.make_declaration(
            fn_name, DeclKind::Function, &root_scope, fn_node);
        d->is_compiler_builtin = true;
    };
    inject_fn("__builtin_va_start");
    inject_fn("__builtin_va_end");
    inject_fn("__builtin_va_arg");
    inject_fn("__builtin_va_copy");
    // #2561 — the address of the arguments the running function's `...` took
    // (`void*`): what std/cstdarg's `va_start` stores (ir/c_varargs.cpp).
    inject_fn("__cpplet_va_area");
    inject_fn("__builtin_coro_promise");
    // B3 Tier 2b/c cpplet-specific coroutine intrinsics. Each is
    // intercepted by the tree-interp's Call evaluator (matched by
    // Function name); the AST/lowering side just needs declarations
    // so user-side `<coroutine>` references resolve. Standard
    // `coroutine_handle::resume()` / `done()` / `from_promise()` /
    // `address()` route through these.
    inject_fn("__cpplet_coro_init");          // ramp: a new frame of this class
    inject_fn("__cpplet_coro_transfer");      // await_suspend → the next to resume
    inject_fn("__cpplet_coro_resume");        // handle.resume() dispatcher
    inject_fn("__cpplet_coro_done");          // handle.done() reader
    inject_fn("__cpplet_coro_destroy");       // handle.destroy(): force state=-1
    inject_fn("__cpplet_coro_promise");       // frame, alignof(P) → its promise
    inject_fn("__cpplet_coro_from_promise");  // promise, alignof(P) → its frame
    // T4 — Standard I/O. Single byte-write hatch per stream; the
    // stream protocol lives in std/iostream, std/ostream and
    // std/streambuf as ordinary C++ classes. Args: `(const char* bytes,
    // long count)`. The interp reads `count` cells starting at the
    // pointer payload and writes them to host stdout / stderr.
    inject_fn("__cpplet_write_stdout");
    inject_fn("__cpplet_write_stderr");
    // T4 (cin half). Single byte-read hatch from host stdin. Args:
    // none. Returns `int`: the next byte (0..255) or -1 on EOF /
    // read error. std/iostream's `__stdin_buf` buffers a peeked
    // byte on top of this so `operator>>` can do its own
    // whitespace-skipping + number parsing without exposing host
    // line buffering to user code.
    inject_fn("__cpplet_read_stdin_byte");
    // #2300 T7d-1 — P2741: `static_assert(c, M)` with a non-literal
    // message `M` is desugared to a message expression
    // `__cpplet_static_assert_message(M.data(), M.size())`
    // (desugar_static_assert.cpp); the interpreter copies the characters.
    inject_fn("__cpplet_static_assert_message");
    // GCC / clang builtins that end the program when reached:
    // `__builtin_unreachable()` (std::unreachable, [utility.unreachable]
    // — reaching it is UB, cpplet traps) and `__builtin_trap()`. Both
    // are intrinsics the interpreter executes (`try_intrinsic`),
    // which raises a loud trap naming the builtin and the call site.
    inject_fn("__builtin_unreachable");
    inject_fn("__builtin_trap");
}

void add_object_cv(NodePtr& t, bool add_const, bool add_volatile) {
    add_cv_to_object_type(t, add_const, add_volatile);
}

int type_structured_binding_names(const Node& sbd, SymbolTable& st,
                                   const Scope* scope,
                                   const InstanceRegistry* registry) {
    if (sbd.kind != NodeKind::StructuredBindingDecl) return 0;
    return type_structured_binding_names_impl(sbd, st, scope, registry);
}

bool structured_binding_declares_reference(const Declaration& d) {
    if (d.ast_node && d.ast_node->kind == NodeKind::VarDecl
        && d.ast_node->is_tuple_like_binding) {
        return true;
    }
    if (!d.ast_node || d.ast_node->kind != NodeKind::StructuredBindingDecl
        || d.ast_node->children.empty() || !d.ast_node->children[0]) {
        return false;
    }
    bool has_ref = false;
    bool has_const = false;
    PunctuatorId ref_punct = PunctuatorId::Invalid;
    inspect_binding_qualifiers(*d.ast_node->children[0], has_ref, has_const,
                               ref_punct);
    return has_ref;
}

NodePtr infer_structured_binding_type(const Declaration& d, SymbolTable& st,
                                      const InstanceRegistry* registry,
                                      bool (*source_ok)(const Node&)) {
    if (d.synthesized_type) return deep_copy(*d.synthesized_type);
    if (!d.ast_node || d.ast_node->kind != NodeKind::StructuredBindingDecl
        || !d.owning_scope) {
        return nullptr;
    }
    // `auto& [a, b] = a;` is ill-formed, but a malformed tree could hand
    // the initializer's inference back to this binding: cap the chain
    // depth, as `infer_through_auto_init` does for `auto x = x;`.
    static thread_local int depth = 0;
    if (depth >= 8) return nullptr;
    std::vector<const Node*> names;
    std::vector<Declaration*> decls;
    structured_binding_names_and_decls(*d.ast_node, *d.owning_scope, names,
                                       decls);
    std::size_t index = decls.size();
    for (std::size_t i = 0; i < decls.size(); ++i) {
        if (decls[i] == &d) { index = i; break; }
    }
    if (index == decls.size()) return nullptr;
    std::vector<NodePtr> types;
    ++depth;
    const bool ok = compute_structured_binding_types(
        *d.ast_node, names.size(), st, d.owning_scope, registry, types,
        source_ok);
    --depth;
    if (!ok) return nullptr;
    return std::move(types[index]);
}

// An expression too begins with the keyword, `typename T::type(x).f()` ([expr.type.conv]/1): then it
// goes, and its mark stays on the name. No declaration is left here to begin with one.
static void drop_typename_before_expression(Node& block) {
    for (std::size_t i = 0; i + 1 < block.children.size(); ++i) {
        const Node* const kw = block.children[i].get();
        if (!kw || kw->kind != NodeKind::TokenKw || kw->keyword_id != KeywordId::Typename) continue;
        for (Node* e = block.children[i + 1].get(); e && !e->children.empty() && e->children[0];
             e = e->children[0].get()) {
            Node& first = *e->children[0];
            if (e->kind != NodeKind::CallExpr
                || (first.kind != NodeKind::QualifiedName && first.kind != NodeKind::TemplateId)) continue;
            first.after_typename = true;
            block.children.erase(block.children.begin() + static_cast<std::ptrdiff_t>(i));
            break;
        }
    }
}

// #2240 — stamp each RequiresExpr and template-id with the nearest enclosing bound scope
// (`NodePayload::requires_definition_scope`). No scope binding changes.
static void bind_requires_expression_scopes(SymbolTable& st, const Node& n,
                                            Scope* current) {
    if (Scope* s = st.scope_for(&n)) current = s;
    // An out-of-line member definition (`const bool C::can = requires…;`,
    // `R C::f(…) …`) is in its CLASS's scope for access
    // ([class.access.general]/6) though written at namespace scope: its
    // declarator's qualifier names that scope.
    else if (n.kind == NodeKind::VarDecl || n.kind == NodeKind::FuncDef
             || n.kind == NodeKind::FuncDecl) {
        // The DECLARATOR-ID only — never the type (`C::B v = …;` is a
        // variable of a qualified type, not a member of `C`): a VarDecl's
        // slot 1, a function's name slot right before its ParamList.
        const Node* qn = nullptr;
        if (n.kind == NodeKind::VarDecl) {
            if (n.children.size() >= 2) qn = n.children[1].get();
        } else {
            for (std::size_t k = 1; k < n.children.size(); ++k) {
                if (n.children[k]
                    && n.children[k]->kind == NodeKind::ParamList) {
                    qn = n.children[k - 1].get();
                    break;
                }
            }
        }
        if (qn && qn->kind == NodeKind::TemplateId && !qn->children.empty()) {
            qn = qn->children[0].get();
        }
        if (qn && qn->kind == NodeKind::QualifiedName) {
            if (Scope* owner = out_of_line_owner_scope(st, *qn, current)) {
                current = owner;
            }
        }
    }
    // A template-id too: a concept's access checks belong to where the
    // concept-id is written.
    if ((n.kind == NodeKind::RequiresExpr || n.kind == NodeKind::TemplateId) && current) {
        const_cast<Node&>(n).requires_definition_scope = current;
    }
    if (n.kind == NodeKind::Block) drop_typename_before_expression(const_cast<Node&>(n));
    for (const auto& c : n.children) {
        if (c) bind_requires_expression_scopes(st, *c, current);
    }
}

// The innermost block around each lambda of the tree `n`, by the name of its closure. The body of a
// lambda is not looked into: its own closure has a copy of it.
static void note_blocks_of_lambdas(const Node& n, const Node* block,
                                   std::unordered_map<std::string_view, const Node*>& blocks) {
    const bool lambda = n.kind == NodeKind::LambdaExpr;
    if (lambda && block && !n.text.empty()) blocks.emplace(n.text, block);
    if (n.kind == NodeKind::Block) block = &n;
    for (const auto& c : n.children)
        if (c && !(lambda && c->kind == NodeKind::Block)) note_blocks_of_lambdas(*c, block, blocks);
}

// `[v = e]`: the member `v` of the class `closure`, whose scope is `members`, has a copy
// of `e`, which is written outside of the lambda (`lambda_enclosing`): in `[v = 1.5, w = v]`
// the second `v` is not the member.
static void place_init_captures(SymbolTable& st, const Node& closure, Scope& members) {
    Scope* const outside = members.lambda_enclosing;
    if (!outside || closure.children.size() < 2 || !closure.children[1]) return;
    const std::function<void(const Node&)> move = [&](const Node& n) {
        if (Scope* own = st.scope_for(&n)) {
            if (own->parent != &members) return;
            auto& in_class = members.children;
            in_class.erase(std::remove(in_class.begin(), in_class.end(), own), in_class.end());
            outside->children.push_back(own);
            own->parent = outside;
            return;
        }
        for (const auto& c : n.children)
            if (c) move(*c);
    };
    for (const auto& m : closure.children[1]->children) {
        if (!m || m->kind != NodeKind::VarDecl || m->children.size() < 3 || !m->children[2]) continue;
        move(*m->children[2]);
        st.bind_node_scope(m.get(), outside);
    }
}

// All declarations of a function give it one type ([dcl.fct]), so `decltype(r()) r();` after `int& r();`
// returns what the earlier declaration says. It is written out: the call in it would find the declaration
// it stands in, whose type it is.
namespace {

bool asks_for_the_type_of(const Node& n, std::string_view name, bool operand = false) {
    if (operand && n.kind == NodeKind::NameRef && n.text == name) return true;
    operand = operand || n.kind == NodeKind::DecltypeExpr;
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && asks_for_the_type_of(*c, name, operand); });
}

bool same_parameters(const Node& a, const Node& b) {
    if (a.children.size() < 3 || b.children.size() < 3 || !a.children[2] || !b.children[2]
        || a.children[2]->children.size() != b.children[2]->children.size()
        || a.keyword_id != b.keyword_id || a.punct_id != b.punct_id || a.is_volatile_method != b.is_volatile_method) return false;
    for (std::size_t i = 0; i < a.children[2]->children.size(); ++i) {
        const Node* const p = a.children[2]->children[i].get();
        const Node* const q = b.children[2]->children[i].get();
        if (!p || !q || p->kind != q->kind) return false;
        if (p->kind != NodeKind::ParamDecl) continue;
        if (p->children.empty() || q->children.empty() || !p->children[0] || !q->children[0]) return false;
        const Node& s = *ast_helpers::peel_cv(p->children[0].get());
        const Node& t = *ast_helpers::peel_cv(q->children[0].get());
        const bool pointer = (s.kind == NodeKind::ArrayType || s.kind == NodeKind::PointerType)
            && (t.kind == NodeKind::ArrayType || t.kind == NodeKind::PointerType)
            && !s.children.empty() && !t.children.empty() && s.children[0] && t.children[0];
        if (!(pointer ? types_equal(*s.children[0], *t.children[0]) : types_equal(s, t))) return false;
    }
    return true;
}

void write_type_of_earlier_declaration(const Node& fn, std::string_view name, const Scope& home) {
    const auto is_function = [](const Node& n) {
        return (n.kind == NodeKind::FuncDecl || n.kind == NodeKind::FuncDef) && !n.children.empty() && n.children[0];
    };
    const auto* const declared = home.find_direct(name);
    if (!declared || !is_function(fn) || !asks_for_the_type_of(*fn.children[0], name)) return;
    for (const Declaration* const d : *declared) {
        const Node* const earlier = d && d->kind == DeclKind::Function && !d->is_template && !d->template_decl_node
            ? d->ast_node : nullptr;
        if (!earlier || earlier == &fn || !is_function(*earlier) || !same_parameters(*earlier, fn)
            || (earlier->tu_index == fn.tu_index && earlier->tu_order > fn.tu_order)) continue;
        const_cast<Node&>(fn).children[0] = deep_copy(*earlier->children[0]);
        return;
    }
}

void write_types_of_redeclared_functions(const Scope& scope) {
    if (scope.kind != ScopeKind::Class)
        for (const auto& [name, declared] : scope.by_name) {
            if (declared.size() < 2) continue;
            for (const Declaration* const d : declared)
                if (d && d->kind == DeclKind::Function && !d->is_template && !d->template_decl_node && d->ast_node
                    && d->owning_scope == &scope) write_type_of_earlier_declaration(*d->ast_node, name, scope);
        }
    for (const Scope* const c : scope.children)
        if (c) write_types_of_redeclared_functions(*c);
}

}  // namespace

void build_scopes(SymbolTable& st, const Node& root) {
    std::vector<PendingBlockElaborated> pending_elaborated;
    std::vector<PendingBlockElaborated>* const saved_pending =
        g_pending_block_elaborated;
    g_pending_block_elaborated = &pending_elaborated;
    inject_compiler_builtins(st);
    st.set_tu_root(&root);
    st.bind_node_scope(&root, &st.root());
    std::vector<PendingUsing> pending;
    g_pending_using = &pending;
    std::vector<SpecializationAhead> specializations_ahead;
    g_specializations_ahead = &specializations_ahead;
    CallRereads rereads;
    CallRereads* const saved_rereads = g_call_rereads;
    g_call_rereads = &rereads;
    std::vector<ClassOfClosure> classes_of_closures;
    g_classes_of_closures = &classes_of_closures;
    visit_children(st, root, &st.root());
    g_classes_of_closures = nullptr;
    g_pending_using = nullptr;
    g_specializations_ahead = nullptr;
    for (const SpecializationAhead& ahead : specializations_ahead) {
        const std::string name(ahead.name->text);
        if (template_declared_for(*ahead.scope, *ahead.name, st))
            st.note_ill_formed_template(ahead.name->start_loc,
                                        "template '" + name + "' is specialized before it is declared");
        else {
            LookupRequest req;
            req.path = {ahead.name->text};
            req.from_scope = ahead.scope;
            req.tu = ahead.name->tu_index;
            if (!lookup(st, req).found_any())
                st.note_ill_formed_template(ahead.name->start_loc,
                                            "specialization of undeclared template '" + name + "'");
        }
    }
    // #848 — second chance for the using-directives / namespace
    // aliases whose target had not been walked yet. Every declaration
    // in the tree is registered by now, so a directive that was ahead
    // of its namespace in the (lambda-hoisted) node order resolves
    // here. Directives that DID apply in-order are untouched, so both
    // the set and the relative order of `using_directives` entries is
    // unchanged for every program that already worked.
    //
    // A fixpoint rather than one sweep because a directive's own path
    // can be reachable only through another one that is also pending
    // (`using namespace a;` then `using namespace b;` naming `a::b`).
    // Bounded by the initial count and stopped as soon as a round
    // applies nothing, so a genuinely undeclared target costs one
    // extra lookup and is then dropped exactly as before.
    for (std::size_t rounds = pending.size();
         rounds > 0 && !pending.empty(); --rounds) {
        std::vector<PendingUsing> still;
        for (const PendingUsing& p : pending) {
            if (!apply_using_directive(st, *p.node, p.scope)) {
                still.push_back(p);
            }
        }
        if (still.size() == pending.size()) break;   // no progress
        pending.swap(still);
    }
    // #1397 — re-attach every hoisted lambda closure to the BLOCK it was
    // written in. `lower_lambdas` parked the closure class at namespace
    // scope long before this walk, so its `parent` chain skips the
    // enclosing blocks entirely and a function-LOCAL declaration (an
    // enum and its enumerators, a local type, a `static`/`constexpr`
    // local) was invisible from the hoisted `operator()` body. Both
    // scopes exist now, so the pairs recorded during hoisting become the
    // `lambda_enclosing` edge unqualified lookup crosses (lookup.cpp).
    // For a lambda inside of a lambda that is the block in the closure of the outer one, where the
    // names have their second declarations: the constants, and the captures as members.
    std::unordered_map<std::string_view, const Node*> blocks_in_closures;
    for (const auto& [closure, block] : st.closure_blocks())
        note_blocks_of_lambdas(*closure, nullptr, blocks_in_closures);
    for (const auto& [closure, block] : st.closure_blocks()) {
        Scope* cs = st.scope_for(closure);
        Scope* bs = st.scope_for(block);
        if (bs && !closure->children.empty() && closure->children[0]) {
            const auto copy = blocks_in_closures.find(closure->children[0]->text);
            Scope* const own = copy == blocks_in_closures.end() ? nullptr : st.scope_for(copy->second);
            if (own && !scope_inside_template(own)) bs = own;
        }
        if (cs && bs && cs->kind == ScopeKind::Class) {
            cs->lambda_enclosing = bs;
            place_init_captures(st, *closure, *cs);
        }
    }
    for (const auto& [closure, site] : st.lambda_sites())
        for (const Scope* s = site; s; s = s->parent) {
            const auto* const found = s->find_direct(closure);
            if (!found) continue;
            for (const Declaration* const d : *found)
                if (d && d->kind == DeclKind::Type && d->introduced_scope && !d->introduced_scope->lambda_enclosing)
                    d->introduced_scope->lambda_site = site;
            break;
        }
    for (const ClassOfClosure& c : classes_of_closures) {
        auto& unnamed = st.classes_with_unnamed_base;
        unnamed.erase(std::remove(unnamed.begin(), unnamed.end(), c.decl), unnamed.end());
        c.decl->bases.clear();
        record_base_classes(st, *c.cls, c.decl, c.parent);
    }
    // #1825 round 2 — the deferred block-scope elaborated specifiers,
    // now that every class is complete and every closure reaches its
    // enclosing block (see PendingBlockElaborated).
    g_pending_block_elaborated = saved_pending;
    // In SOURCE order, not walk order: a hoisted closure is walked
    // before the function it was written in, but its `struct Z` must
    // find the block-local `Z` an earlier `struct Z* p;` of that
    // function declares ([basic.scope.pdecl]/7). `tu_order` is stamped
    // before lower_lambdas, so a closure body keeps its source position.
    std::stable_sort(pending_elaborated.begin(), pending_elaborated.end(),
                     [](const PendingBlockElaborated& a,
                        const PendingBlockElaborated& b) {
                         if (a.decl->tu_index != b.decl->tu_index) {
                             return a.decl->tu_index < b.decl->tu_index;
                         }
                         return a.decl->tu_order < b.decl->tu_order;
                     });
    for (const PendingBlockElaborated& pe : pending_elaborated) {
        std::size_t idx = 0;
        while (idx < pe.block->children.size()
               && pe.block->children[idx].get() != pe.decl) {
            ++idx;
        }
        if (idx == pe.block->children.size()) continue;
        synthesize_elaborated_classes(st, *pe.block, idx, pe.decl,
                                      pe.names, pe.current);
    }
    // #2747 — the `S(s);` statements in member bodies and closures, now that
    // every member is registered and every closure reaches its enclosing
    // block. In source order: a name one of them declares is in scope for
    // the next.
    rereads.complete = true;
    std::stable_sort(rereads.pending.begin(), rereads.pending.end(),
                     [](const CallRereads::Pending& a,
                        const CallRereads::Pending& b) {
                         if (a.stmt->tu_index != b.stmt->tu_index) {
                             return a.stmt->tu_index < b.stmt->tu_index;
                         }
                         return a.stmt->tu_order < b.stmt->tu_order;
                     });
    for (const CallRereads::Pending& pr : rereads.pending) {
        std::size_t idx = 0;
        while (idx < pr.block->children.size()
               && pr.block->children[idx].get() != pr.stmt) ++idx;
        if (idx == pr.block->children.size()) continue;
        if (pr.substatement) {
            // The statement was walked as an expression already. Wrapped
            // now, its Block gets the scope the Block case would open,
            // and only what the reread declares is walked into it.
            wrap_declaring_substatement(st, *pr.block, idx, pr.current);
            const Node& block = *pr.block->children[idx];
            if (block.kind != NodeKind::Block) continue;
            Scope* sub = st.make_scope(ScopeKind::Block, pr.current, &block);
            st.bind_node_scope(&block, sub);
            reread_call_as_declaration(st, block, 0, sub);
            if (block.children[0]->kind == NodeKind::ExprStmt) continue;
            for (const auto& d : block.children) visit(st, *d, sub);
            continue;
        }
        const std::size_t before = pr.block->children.size();
        reread_call_as_declaration(st, *pr.block, idx, pr.current);
        if (pr.block->children[idx]->kind == NodeKind::ExprStmt) continue;
        const std::size_t end = idx + 1 + (pr.block->children.size() - before);
        for (; idx < end; ++idx) visit(st, *pr.block->children[idx], pr.current);
    }
    g_call_rereads = saved_rereads;
    write_types_of_redeclared_functions(st.root());
    for (const auto& [name, functions] : st.out_of_line_functions())
        for (const auto& f : functions)
            if (f.fn && f.owner) write_type_of_earlier_declaration(*f.fn, name, *f.owner);
    // C-1a (#1067) / C-1b (#992) — an alias, nested type or member
    // declared inside a template's scope chain whose meaning depends on
    // a template parameter is itself dependent. Runs last: the fixpoint
    // reads the whole registered scope tree, and the using-directives
    // above can add the scope a target name is found through.
    mark_dependent_declarations(st, 0);
    // #2240 — every requires-expression remembers the scope it is WRITTEN
    // in (a concept's, a template's, a class's): its definition context,
    // which an access check during constraint evaluation needs — the
    // evaluator otherwise sees only the use site.
    bind_requires_expression_scopes(st, root, &st.root());
}

void register_declaration(SymbolTable& st, const Node& decl, Scope* parent) {
    const std::size_t before = st.all_decls().size();
    visit(st, decl, parent);
    // A member template of the instance of a class template is a pattern still:
    // `using U = Y<F>;` in it depends on its `F`.
    mark_dependent_declarations(st, before);
}

