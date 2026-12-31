#include "semantics/declaration_identity.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/canonical_name.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/scope_predicates.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <string>
#include <utility>

namespace {

// The type under the qualifiers of `type`, and those: 1 for `const`, 2 for `volatile`.
std::pair<const Node*, int> without_cv(const Node* type) {
    int cv = 0;
    while (type && type->kind == NodeKind::QualifiedType && !type->children.empty()) {
        cv |= type->keyword_id == KeywordId::Const ? 1 : type->keyword_id == KeywordId::Volatile ? 2 : 4;
        type = type->children[0].get();
    }
    return {type, cv};
}

}  // namespace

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
    // `volatile const T` is `const volatile T`.
    if (a->kind == NodeKind::QualifiedType && b->kind == NodeKind::QualifiedType) {
        const auto [a_type, a_cv] = without_cv(a);
        const auto [b_type, b_cv] = without_cv(b);
        return a_cv == b_cv && spec_trees_equivalent(a_type, b_type, a_names, b_names);
    }
    if (a->kind != b->kind || a->keyword_id != b->keyword_id
        || a->punct_id != b->punct_id || a->is_pack != b->is_pack
        || a->int_value != b->int_value
        || a->is_noexcept != b->is_noexcept
        || a->is_volatile_method != b->is_volatile_method
        || (a->kind == NodeKind::BuiltinType
                ? builtin_identity_modifiers(a->keyword_id, a->type_modifiers)
                      != builtin_identity_modifiers(b->keyword_id, b->type_modifiers)
                : a->type_modifiers != b->type_modifiers)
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

namespace {

// What the name `n` of a type, written in `scope`, was declared as. Several aliases of one name are one type.
const Declaration* named_by(const Node& n, const Scope* scope, SymbolTable& st) {
    if (n.resolved_decl) return n.resolved_decl;
    LookupRequest req;
    req.from_scope = const_cast<Scope*>(scope);
    req.tu = n.tu_index;
    if (n.kind == NodeKind::NameRef) req.path.push_back(n.text);
    else for (const auto& c : n.children) {
        if (!c || c->kind != NodeKind::NameRef) return nullptr;
        req.path.push_back(c->text);
    }
    if (req.path.empty() || !scope) return nullptr;
    apply_global_qualifier(st, n, req);
    const LookupResult hit = lookup_visible_at(st, req, n.tu_order);
    if (hit.is_ambiguous || hit.candidates.empty()) return nullptr;
    if (hit.candidates.size() == 1) return hit.candidates[0];
    const Declaration* out = nullptr;
    for (const Declaration* const d : hit.candidates) {
        if (!d || d->kind != DeclKind::Type || d->is_template) return nullptr;
        if (!out || (d->ast_node && d->ast_node->kind == NodeKind::ClassDecl)) out = d;
    }
    return out;
}

// `const` on a reference or a function is nothing ([dcl.ref]/1, [dcl.fct]/9), on an array it is one of the elements
// ([basic.type.qualifier]/3), and a reference to a reference is one ([dcl.ref]/6): what an alias under `n` can bring.
void join_with_inner(NodePtr& n) {
    if (n->children.empty() || !n->children[0]) return;
    Node& inner = *n->children[0];
    if (n->kind == NodeKind::QualifiedType) {
        if (inner.kind == NodeKind::ReferenceType || inner.kind == NodeKind::FunctionType) n = std::move(n->children[0]);
        else if (inner.kind == NodeKind::ArrayType && !inner.children.empty() && inner.children[0]) {
            NodePtr array = std::move(n->children[0]);
            n->children[0] = std::move(array->children[0]);
            array->children[0] = std::move(n);
            n = std::move(array);
            join_with_inner(n->children[0]);
        }
    } else if (n->kind == NodeKind::ReferenceType && inner.kind == NodeKind::ReferenceType) {
        if (n->punct_id != PunctuatorId::LogicalAnd) inner.punct_id = n->punct_id;
        n = std::move(n->children[0]);
    }
}

void put_arguments(NodePtr& n, const std::vector<std::string_view>& names, const Node& arguments) {
    if (!n) return;
    if (n->kind == NodeKind::NameRef) {
        const auto at = std::find(names.begin(), names.end(), n->text);
        if (at != names.end()) n = deep_copy(*arguments.children[static_cast<std::size_t>(at - names.begin())]);
        return;
    }
    const std::size_t count = n->kind == NodeKind::QualifiedName ? std::min<std::size_t>(n->children.size(), 1) : n->children.size();
    for (std::size_t i = 0; i < count; ++i) put_arguments(n->children[i], names, arguments);
}

// `T*` with `int` for `T`, for `P<int>` with `template <class T> using P = T*;`. Null if `d` is no such template, and for
// one with a pack or with an argument that is not written: the id stands for itself then.
NodePtr target_with_arguments(const Declaration& d, const Node& id) {
    const Node* const target = d.is_template && d.ast_node && d.owning_scope ? ast_helpers::alias_target_of(*d.ast_node) : nullptr;
    const Node* const head = d.template_decl_node && !d.template_decl_node->children.empty()
        ? d.template_decl_node->children[0].get() : nullptr;
    if (!target || !head || id.children.size() != 2 || !id.children[1]
        || id.children[1]->children.size() != head->children.size()) return nullptr;
    std::vector<std::string_view> names;
    for (std::size_t i = 0; i < head->children.size(); ++i) {
        const Node* const p = head->children[i].get();
        const Node* const a = id.children[1]->children[i].get();
        if (!p || !a || p->is_pack || a->is_pack || a->kind == NodeKind::PackExpansion || p->kind == NodeKind::TemplateTemplateParam) return nullptr;
        names.push_back(ast_helpers::template_param_name(*p));
    }
    NodePtr out = deep_copy(*target);
    put_arguments(out, names, *id.children[1]);
    return out;
}

// Writes the type that `n` means for `n`, whose names are written in `scope`: each alias is read, with its own names
// looked up where it is declared, and a name of a class or an enumeration is a pinned one without its qualifiers.
void read_type(NodePtr& n, const Scope* scope, SymbolTable& st, int depth = 0) {
    if (!n || depth > 32) return;
    for (int hop = 0; hop < 32 && (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName); ++hop) {
        const Declaration* const d = named_by(*n, scope, st);
        if (!d) break;
        n->resolved_decl = const_cast<Declaration*>(d);
        const Node* const target = d->kind == DeclKind::Type && !d->is_template && d->ast_node && d->owning_scope
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!target || target->kind == NodeKind::ClassDecl || target->kind == NodeKind::EnumDecl) {
            if (n->kind == NodeKind::QualifiedName && scope_pred::is_class_or_enum(d)
                && n->children.back()->kind == NodeKind::NameRef) {
                NodePtr last = std::move(n->children.back());
                last->resolved_decl = n->resolved_decl;
                n = std::move(last);
            }
            return;
        }
        n = deep_copy(*target);
        scope = d->owning_scope;
    }
    if (n->kind == NodeKind::QualifiedName) {   // the names behind the first are looked up in it
        if (!n->children.empty()) read_type(n->children[0], scope, st, depth + 1);
        for (std::size_t i = 1; i < n->children.size(); ++i)
            if (n->children[i] && n->children[i]->kind == NodeKind::TemplateId && n->children[i]->children.size() > 1)
                read_type(n->children[i]->children[1], scope, st, depth + 1);
        return;
    }
    if (n->kind == NodeKind::TemplateId && !n->children.empty() && n->children[0]) {
        Node& head = *n->children[0];
        const Declaration* const d = head.kind == NodeKind::NameRef || head.kind == NodeKind::QualifiedName
            ? named_by(head, scope, st) : nullptr;
        head.resolved_decl = const_cast<Declaration*>(d);
        for (std::size_t i = 1; i < n->children.size(); ++i) read_type(n->children[i], scope, st, depth + 1);
        // The arguments are read: what has no declaration is written in the alias.
        if (NodePtr target = d ? target_with_arguments(*d, *n) : nullptr) {
            n = std::move(target);
            read_type(n, d->owning_scope, st, depth + 1);
        }
        return;
    }
    for (NodePtr& c : n->children) read_type(c, scope, st, depth + 1);
    join_with_inner(n);
}

}  // namespace

// Do two trees with the same spelling name different entities: the `A` of one namespace and the `A` of another,
// `::A` beside `A`? Each name is looked up where it stands, and an alias is read through, so `n::B` and `m::B` differ
// if they are aliases of different classes, and not if both are `int`. What lookup does not find is no difference.
bool names_differ(const Node* a, const Scope* a_scope, const Node* b, const Scope* b_scope, SymbolTable& st,
                  const std::vector<std::string_view>& parameters, int depth) {
    struct Named {
        SmallVec<const Declaration*, 4> found;
        const Node* type = nullptr;
        const Scope* scope = nullptr;
    };
    const auto read = [&](const Node* n, const Scope* scope) {
        Named out{{}, n, scope};
        for (int hop = 0; hop < 32 && n && scope; ++hop) {
            if (n->kind != NodeKind::NameRef && n->kind != NodeKind::QualifiedName) return out;
            const Declaration* d = n->resolved_decl;   // `read_type` has read it where it stood
            out.found.clear();
            if (d) out.found.push_back(d);
            else {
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
                for (const Declaration* const c : hit.candidates) out.found.push_back(c);
                if (hit.candidates.size() == 1) d = hit.candidates[0];
            }
            const Node* const made = d && d->kind == DeclKind::Type && !d->is_template ? d->ast_node.get() : nullptr;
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

// #2363: names/defaults may change between declarations; parameter
// kinds, pack positions and the types of value parameters may not.
bool template_parameter_lists_match(const Node& old, const Node& fresh,
        SymbolTable& st, const Scope* old_scope, const Scope* new_scope,
        std::unordered_map<std::string_view, std::string_view> renamed) {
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

namespace {

// `f(void)` has no parameter.
std::vector<const Node*> parameters_in(const Node& list) {
    std::vector<const Node*> out;
    for (const auto& p : list.children)
        if (p) out.push_back(p.get());
    if (out.size() == 1 && out[0]->kind == NodeKind::ParamDecl && !out[0]->is_pack && !out[0]->children.empty()
        && out[0]->children[0] && out[0]->children[0]->kind == NodeKind::BuiltinType
        && out[0]->children[0]->keyword_id == KeywordId::Void) out.clear();
    return out;
}

std::string_view name_of_parameter(const Node& p) {
    return p.kind == NodeKind::ParamDecl && p.children.size() > 1 && p.children[1]
        && p.children[1]->kind == NodeKind::NameRef ? p.children[1]->text : std::string_view{};
}

// A parameter's type as it counts in the type of the function ([dcl.fct]/5), and without the names and default
// arguments of the parameters in the function types in it.
void adjust_parameter_type(NodePtr& type);

void drop_names_in_function_types(Node& n) {
    if (n.kind == NodeKind::FunctionType)
        for (const auto& c : n.children) {
            if (!c || c->kind != NodeKind::ParamList) continue;
            for (const auto& p : c->children) {
                if (!p || p->kind != NodeKind::ParamDecl || p->children.empty() || !p->children[0]) continue;
                while (p->children.size() > 1) p->children.pop_back();
                adjust_parameter_type(p->children[0]);
            }
        }
    for (const auto& c : n.children)
        if (c) drop_names_in_function_types(*c);
}

void adjust_parameter_type(NodePtr& type) {
    std::vector<NodePtr> written;   // the `const` and `volatile` around the type
    while (type && type->kind == NodeKind::QualifiedType && !type->children.empty() && type->children[0]) {
        NodePtr inner = std::move(type->children[0]);
        written.push_back(std::move(type));
        type = std::move(inner);
    }
    if (!type) return;
    NodePtr pointee;
    if (type->kind == NodeKind::ArrayType && !type->children.empty() && type->children[0]) {
        // They are those of the elements (`const A` with `using A = int[2];`).
        pointee = std::move(type->children[0]);
        for (auto q = written.rbegin(); q != written.rend(); ++q) {
            (*q)->children[0] = std::move(pointee);
            pointee = std::move(*q);
        }
    } else if (type->kind == NodeKind::FunctionType) pointee = std::move(type);
    if (!pointee) return;
    type = std::make_unique<Node>();
    type->kind = NodeKind::PointerType;
    type->children.push_back(std::move(pointee));
}

const Node* requires_clause_in(const Node* n) {
    if (!n) return nullptr;
    for (const auto& c : n->children)
        if (c && c->kind == NodeKind::RequiresClause && !c->children.empty()) return c.get();
    return nullptr;
}

// The same tree and the same entities by its names?
bool same_part(const Node* a, const Scope* a_scope, const Node* b, const Scope* b_scope,
               const std::vector<std::string_view>& a_names, const std::vector<std::string_view>& b_names,
               SymbolTable& st) {
    return spec_trees_equivalent(a, b, a_names, b_names) && !names_differ(a, a_scope, b, b_scope, st, a_names);
}

bool same_type_written(const Node& a, const Scope* a_scope, const Node& b, const Scope* b_scope,
                       const std::vector<std::string_view>& a_names, const std::vector<std::string_view>& b_names,
                       SymbolTable& st, bool of_parameter) {
    NodePtr x = deep_copy(a), y = deep_copy(b);
    read_type(x, a_scope, st);
    read_type(y, b_scope, st);
    for (NodePtr* const t : {&x, &y}) {
        if (of_parameter) adjust_parameter_type(*t);
        if (*t) drop_names_in_function_types(**t);
    }
    return x && y && same_part(x.get(), a_scope, y.get(), b_scope, a_names, b_names, st);
}

bool same_template_parameters(const Node& a, const Scope* a_scope, const Node& b, const Scope* b_scope,
                              std::vector<std::string_view>& a_names, std::vector<std::string_view>& b_names,
                              SymbolTable& st) {
    if (a.children.size() != b.children.size()) return false;
    for (std::size_t i = 0; i < a.children.size(); ++i) {
        const Node* const x = a.children[i].get();
        const Node* const y = b.children[i].get();
        if (!x || !y || x->kind != y->kind || x->is_pack != y->is_pack) return false;
        if (x->kind == NodeKind::TemplateTemplateParam) {
            std::vector<std::string_view> x_names = a_names, y_names = b_names;
            if (x->children.empty() || y->children.empty() || !x->children[0] || !y->children[0]
                || !same_template_parameters(*x->children[0], a_scope, *y->children[0], b_scope, x_names, y_names, st))
                return false;
        } else if (x->kind == NodeKind::TemplateNonTypeParam) {
            if (x->children.empty() || y->children.empty() || !x->children[0] || !y->children[0]
                || !same_type_written(*x->children[0], a_scope, *y->children[0], b_scope, a_names, b_names, st,
                                      /*of_parameter=*/true)) return false;
        }
        a_names.push_back(ast_helpers::template_param_name(*x));
        b_names.push_back(ast_helpers::template_param_name(*y));
    }
    return true;
}

const Scope* scope_of(const WrittenDeclaration& d, const SymbolTable& st) {
    const Scope* const own = d.head ? st.scope_for(d.head) : nullptr;
    return own ? own : d.scope;
}

void add_parameter_names(const Node* head, std::vector<std::string_view>& names) {
    if (!head || head->children.empty() || !head->children[0]) return;
    for (const auto& p : head->children[0]->children)
        if (p) names.push_back(ast_helpers::template_param_name(*p));
}

// The names of the template parameters of the class and of the template around `d`.
std::vector<std::string_view> parameter_names(const WrittenDeclaration& d) {
    std::vector<std::string_view> names;
    add_parameter_names(d.class_head, names);
    add_parameter_names(d.head, names);
    return names;
}

// Is `type`, with its aliases read, made of built-in types, of names of classes and enumerations and of `parameters`?
bool is_plain_type(const Node& type, const std::vector<std::string_view>& parameters) {
    switch (type.kind) {
        case NodeKind::BuiltinType: return type.keyword_id != KeywordId::Auto;
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
            return !type.children.empty() && type.children[0] && is_plain_type(*type.children[0], parameters);
        case NodeKind::NameRef: {
            if (std::find(parameters.begin(), parameters.end(), type.text) != parameters.end()) return true;
            const Node* const d = type.resolved_decl ? type.resolved_decl->ast_node.get() : nullptr;
            return d && !type.resolved_decl->is_template
                && (d->kind == NodeKind::ClassDecl || d->kind == NodeKind::EnumDecl);
        }
        case NodeKind::ArrayType:
            return !type.children.empty() && type.children[0] && is_plain_type(*type.children[0], parameters)
                && type.children.size() == 2 && type.children[1] && type.children[1]->kind == NodeKind::IntegerLit;
        case NodeKind::FunctionType:   // (as `drop_names_in_function_types` leaves it)
            return type.children.size() == 2 && type.children[0] && is_plain_type(*type.children[0], parameters)
                && type.children[1] && type.children[1]->kind == NodeKind::ParamList
                && std::all_of(type.children[1]->children.begin(), type.children[1]->children.end(), [&](const NodePtr& p) {
                       return p && p->kind == NodeKind::ParamDecl && !p->is_pack && p->children.size() == 1 && p->children[0]
                           && is_plain_type(*p->children[0], parameters); });
        case NodeKind::TemplateId: {
            const Declaration* const d = type.children.size() == 2 && type.children[0] && type.children[1]
                ? type.children[0]->resolved_decl : nullptr;
            return d && d->is_template && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
                && std::all_of(type.children[1]->children.begin(), type.children[1]->children.end(),
                               [&](const NodePtr& a) { return a && !a->is_pack && is_plain_type(*a, parameters); });
        }
        default: return false;
    }
}

bool plain_types_differ(const Node& a, const Node& b, const std::vector<std::string_view>& a_names,
                        const std::vector<std::string_view>& b_names) {
    const auto [x, x_cv] = without_cv(&a);
    const auto [y, y_cv] = without_cv(&b);
    if (!x || !y) return false;
    if (x_cv != y_cv || x->kind != y->kind) return true;
    if (x->kind == NodeKind::NameRef) {
        const auto place = [](const std::vector<std::string_view>& names, std::string_view text) {
            return std::find(names.begin(), names.end(), text) - names.begin(); };
        const auto i = place(a_names, x->text), j = place(b_names, y->text);
        const bool a_parameter = i < static_cast<std::ptrdiff_t>(a_names.size());
        const bool b_parameter = j < static_cast<std::ptrdiff_t>(b_names.size());
        if (a_parameter || b_parameter) return a_parameter != b_parameter || i != j;
        return x->resolved_decl != y->resolved_decl;
    }
    if (x->kind == NodeKind::BuiltinType) return !spec_trees_equivalent(x, y, {}, {});
    if (x->kind == NodeKind::ReferenceType && x->punct_id != y->punct_id) return true;
    if (x->kind == NodeKind::ArrayType && x->children[1]->int_value != y->children[1]->int_value) return true;
    if (x->kind == NodeKind::FunctionType || x->kind == NodeKind::TemplateId) {
        const bool function = x->kind == NodeKind::FunctionType;
        if (function ? plain_types_differ(*x->children[0], *y->children[0], a_names, b_names)
                     : x->children[0]->resolved_decl != y->children[0]->resolved_decl) return true;
        const auto& s = x->children[1]->children;
        const auto& t = y->children[1]->children;
        if (s.size() != t.size()) return function;   // (an argument may be the default one)
        for (std::size_t i = 0; i < s.size(); ++i)
            if (plain_types_differ(function ? *s[i]->children[0] : *s[i], function ? *t[i]->children[0] : *t[i],
                                   a_names, b_names)) return true;
        return false;
    }
    return plain_types_differ(*x->children[0], *y->children[0], a_names, b_names);
}

}  // namespace

const Node* parameter_list_of(const Node& fn) {
    for (const auto& c : fn.children)
        if (c && c->kind == NodeKind::ParamList) return c.get();
    return nullptr;
}

bool functions_have_one_signature(const WrittenDeclaration& a, const WrittenDeclaration& b, SymbolTable& st) {
    if (!a.node || !b.node || !a.head != !b.head) return false;
    const Node* const a_list = parameter_list_of(*a.node);
    const Node* const b_list = parameter_list_of(*b.node);
    if (!a_list != !b_list) return false;
    std::vector<const Node*> x, y;
    if (a_list) {
        x = parameters_in(*a_list);
        y = parameters_in(*b_list);
    }
    if (x.size() != y.size()) return false;
    for (std::size_t i = 0; i < x.size(); ++i)
        if (x[i]->kind != y[i]->kind || x[i]->is_pack != y[i]->is_pack || x[i]->keyword_id != y[i]->keyword_id)
            return false;
    const Scope* const a_scope = scope_of(a, st);
    const Scope* const b_scope = scope_of(b, st);
    if (!a_scope || !b_scope) return false;
    std::vector<std::string_view> a_names, b_names;
    add_parameter_names(a.class_head, a_names);
    add_parameter_names(b.class_head, b_names);
    if (a_names.size() != b_names.size()) return false;
    if (a.head) {
        if (a.head->children.empty() || b.head->children.empty() || !a.head->children[0] || !b.head->children[0]
            || !same_template_parameters(*a.head->children[0], a_scope, *b.head->children[0], b_scope, a_names, b_names,
                                         st)
            || !same_part(requires_clause_in(a.head), a_scope, requires_clause_in(b.head), b_scope, a_names, b_names, st))
            return false;
    }
    // `decltype(a)` names a parameter by its place, too.
    for (std::size_t i = 0; i < x.size(); ++i) {
        a_names.push_back(name_of_parameter(*x[i]));
        b_names.push_back(name_of_parameter(*y[i]));
    }
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (x[i]->kind != NodeKind::ParamDecl) continue;
        if (x[i]->children.empty() || y[i]->children.empty() || !x[i]->children[0] || !y[i]->children[0]
            || !same_type_written(*x[i]->children[0], a_scope, *y[i]->children[0], b_scope, a_names, b_names, st,
                                  /*of_parameter=*/true)) return false;
    }
    if (!same_part(requires_clause_in(a.node), a_scope, requires_clause_in(b.node), b_scope, a_names, b_names, st))
        return false;
    if (!a.head || (a.node->kind != NodeKind::FuncDecl && a.node->kind != NodeKind::FuncDef)) return true;
    return !a.node->children.empty() && !b.node->children.empty() && a.node->children[0] && b.node->children[0]
        && same_type_written(*a.node->children[0], a_scope, *b.node->children[0], b_scope, a_names, b_names, st,
                             /*of_parameter=*/false);
}

bool parameters_certainly_differ(const WrittenDeclaration& a, const WrittenDeclaration& b, SymbolTable& st) {
    if (!a.node || !b.node) return false;
    if (!a.head != !b.head) return true;
    const Node* const a_list = parameter_list_of(*a.node);
    const Node* const b_list = parameter_list_of(*b.node);
    if (!a_list || !b_list) return false;
    const std::vector<const Node*> x = parameters_in(*a_list), y = parameters_in(*b_list);
    if (x.size() != y.size()) return true;
    const std::vector<std::string_view> a_names = parameter_names(a), b_names = parameter_names(b);
    if (a_names.size() != b_names.size()) return false;
    for (std::size_t i = 0; i < x.size(); ++i) {
        if (x[i]->kind != y[i]->kind || x[i]->is_pack != y[i]->is_pack) return true;
        if (x[i]->kind != NodeKind::ParamDecl || x[i]->children.empty() || y[i]->children.empty() || !x[i]->children[0]
            || !y[i]->children[0]) continue;
        NodePtr s = deep_copy(*x[i]->children[0]), t = deep_copy(*y[i]->children[0]);
        read_type(s, scope_of(a, st), st);
        read_type(t, scope_of(b, st), st);
        for (NodePtr* const type : {&s, &t}) {
            adjust_parameter_type(*type);
            if (*type) drop_names_in_function_types(**type);
        }
        if (s && t && is_plain_type(*s, a_names) && is_plain_type(*t, b_names)
            && plain_types_differ(*s, *t, a_names, b_names)) return true;
    }
    return false;
}

bool types_certainly_differ(const Node& a, const WrittenDeclaration& at_a, const Node& b,
                            const WrittenDeclaration& at_b, SymbolTable& st) {
    NodePtr x = deep_copy(a), y = deep_copy(b);
    read_type(x, scope_of(at_a, st), st);
    read_type(y, scope_of(at_b, st), st);
    const std::vector<std::string_view> a_names = parameter_names(at_a), b_names = parameter_names(at_b);
    return x && y && is_plain_type(*x, a_names) && is_plain_type(*y, b_names)
        && plain_types_differ(*x, *y, a_names, b_names);
}

bool certainly_type_of_object(const Node& type, const WrittenDeclaration& at, SymbolTable& st) {
    NodePtr t = deep_copy(type);
    read_type(t, scope_of(at, st), st);
    return t && is_plain_type(*t, {});
}
