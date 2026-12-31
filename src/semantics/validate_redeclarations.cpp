#include "semantics/validate_redeclarations.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/declaration_identity.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

enum class What { Class, Enum, Alias, Object, Function, Constructor, Destructor, Conversion, Template, Namespace };

struct Declared {
    What what = What::Object;
    WrittenDeclaration at;
    const Node* type = nullptr;   // of an alias or an object
    bool defines = false;
    bool is_static = false;
};

using Names = std::unordered_map<std::string_view, std::vector<Declared>>;

const Node* child(const Node& n, std::size_t i) { return i < n.children.size() ? n.children[i].get() : nullptr; }

std::string_view plain_name(const Node* n) {
    return n && n->kind == NodeKind::NameRef ? n->text : std::string_view{};
}

bool is_class_kind(What w) { return w == What::Class || w == What::Enum; }

bool is_function_kind(What w) {
    return w == What::Function || w == What::Constructor || w == What::Destructor || w == What::Conversion;
}

// The parser leaves tokens where it did not understand the text.
bool parsed(const Node& region) {
    return std::none_of(region.children.begin(), region.children.end(), [](const NodePtr& c) {
        if (!c) return false;
        switch (c->kind) {
            case NodeKind::TokenKw:
            case NodeKind::TokenId:
            case NodeKind::TokenIntLit:
            case NodeKind::TokenFloatLit:
            case NodeKind::TokenStringLit:
            case NodeKind::TokenCharLit:
            case NodeKind::TokenPunct: return true;
            default: return false;
        }
    });
}

struct Checker {
    SymbolTable& st;
    Diagnostics& diag;
    std::unordered_map<const Scope*, Names> namespaces;
    std::vector<const Scope*> order;   // of `namespaces`
    // The definitions of the members of a class that stand outside of it.
    std::unordered_map<const Declaration*, Names> defined_outside;
    std::vector<const Declaration*> classes;   // of `defined_outside`

    Names& names_of(const Scope* scope) {
        const auto [at, fresh] = namespaces.try_emplace(scope);
        if (fresh) order.push_back(scope);
        return at->second;
    }

    void error(const Node& at, std::string what) const {
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(at.start_loc.line);
        loc.column = static_cast<std::uint32_t>(at.start_loc.column);
        if (!diag.has_error_at(loc)) diag.error(loc, std::move(what));
    }

    // ---- what a region declares ---------------------------------------

    static void add(Names& names, std::string_view name, const Declared& d) {
        // `_` is a placeholder ([basic.scope.scope]/5), and names with two underscores are the compiler's.
        if (!name.empty() && name != "_" && !ast_helpers::is_synthesised_name(name)) names[name].push_back(d);
    }

    // Fills in `d` for the function `fn` with the name `written`, and gives the name to file it under.
    std::string_view name_function(const Node& fn, const Node* written, Declared& d) const {
        if (!written) return {};
        d.defines = fn.kind == NodeKind::FuncDef || fn.kind == NodeKind::CtorDef || fn.kind == NodeKind::DtorDef
            || fn.kind == NodeKind::OutOfLineDtorDef;
        switch (fn.kind) {
            case NodeKind::CtorDef:
            case NodeKind::CtorDecl:
                d.what = What::Constructor;
                return plain_name(written).empty() ? std::string_view{} : "(constructor)";
            case NodeKind::DtorDef:
            case NodeKind::DtorDecl:
            case NodeKind::OutOfLineDtorDef:
                d.what = What::Destructor;
                return plain_name(written).empty() ? std::string_view{} : "~";
            default: break;
        }
        d.what = What::Function;
        if (written->kind == NodeKind::OperatorName && conv_target_of_operator_name(*written)) {
            d.what = What::Conversion;
            return "operator";
        }
        return written->kind == NodeKind::NameRef || written->kind == NodeKind::OperatorName
            ? declared_name_of(*written, st) : std::string_view{};
    }

    // `int n::f() { … }`, `template <class T> int S<T>::f() { … }`, `int S::x = 1;` in a namespace: a definition of
    // the function `f` of `n` or of a member of the class `S`.
    void collect_outside(const Node& written, const Scope* scope) {
        const Node* n = &written;
        std::vector<const Node*> heads;
        while (n && (n->kind == NodeKind::TemplateDecl || n->kind == NodeKind::DeclModifierList)) {
            if (n->kind == NodeKind::TemplateDecl) {
                heads.push_back(n);
                n = template_wrapped_decl(*n);
            } else {
                for (std::size_t i = 0; i + 1 < n->children.size(); ++i)
                    if (n->children[i] && n->children[i]->keyword_id == KeywordId::Friend) return;
                n = n->children.empty() ? nullptr : n->children.back().get();
            }
        }
        if (!n || (n->kind != NodeKind::FuncDef && n->kind != NodeKind::CtorDef && n->kind != NodeKind::VarDecl
                   && n->kind != NodeKind::OutOfLineDtorDef)) return;
        const bool of_type = n->kind == NodeKind::FuncDef || n->kind == NodeKind::VarDecl;
        const Node* const path = child(*n, of_type ? 1 : 0);
        std::vector<const Node*> owner;
        const Node* leaf = nullptr;
        if (n->kind == NodeKind::OutOfLineDtorDef) {
            leaf = child(*n, 1);
            if (path && path->kind != NodeKind::QualifiedName) owner.push_back(path);
        }
        if (path && path->kind == NodeKind::QualifiedName)
            for (const auto& c : path->children) owner.push_back(c.get());
        if (n->kind != NodeKind::OutOfLineDtorDef && !owner.empty()) {
            leaf = owner.back();
            owner.pop_back();
        }
        if (owner.empty() || !leaf || (path && path->is_global_qualified)) return;
        // The names before the last, of which only the last one may have arguments.
        LookupRequest req;
        req.from_scope = const_cast<Scope*>(scope);
        req.kind = LookupKind::Ordinary;
        req.tu = n->tu_index;
        const Node* const of_template = owner.back() && owner.back()->kind == NodeKind::TemplateId ? owner.back() : nullptr;
        for (const Node* const part : owner) {
            const Node* const written = part && part == of_template ? child(*part, 0) : part;
            // `n::S<T>::f` is the member `f` of the template-id `n::S<T>`.
            if (written && written->kind == NodeKind::QualifiedName) {
                for (const auto& c : written->children) req.path.push_back(plain_name(c.get()));
            } else {
                req.path.push_back(plain_name(written));
            }
        }
        if (std::any_of(req.path.begin(), req.path.end(), [](std::string_view text) { return text.empty(); })) return;
        const LookupResult hit = lookup(st, req);
        const Declaration* const d = !hit.is_ambiguous && hit.candidates.size() == 1 ? hit.candidates[0] : nullptr;
        if (!d) return;
        Declared def;
        def.at = {n, nullptr, scope};
        std::string_view name;
        if (n->kind == NodeKind::VarDecl) {
            name = plain_name(leaf);
            def.defines = true;
        } else {
            name = name_function(*n, leaf, def);
        }
        if (d->kind == DeclKind::Namespace) {
            if (of_template || heads.size() > 1 || !d->introduced_scope) return;
            def.at.head = heads.empty() ? nullptr : heads.front();
            if (n->kind == NodeKind::FuncDef) add(names_of(d->introduced_scope), name, def);
            return;
        }
        if (d->kind != DeclKind::Type || !d->introduced_scope || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl
            || !class_body(*d->ast_node) || d->is_template != (of_template != nullptr) || d->is_specialization) return;
        const Scope* const members = scope_of_class(*d);
        if (!members) return;
        if (of_template) {
            // `S<A, B>::` of `template <class A, class B>`, and no specialization.
            const Node* const list = heads.empty() ? nullptr : child(*heads.front(), 0);
            const Node* const args = child(*of_template, 1);
            if (!list || !args || list->children.empty() || list->children.size() != args->children.size()
                || !d->template_decl_node || !child(*d->template_decl_node, 0)
                || child(*d->template_decl_node, 0)->children.size() != list->children.size()) return;
            for (std::size_t i = 0; i < list->children.size(); ++i) {
                const Node* arg = args->children[i].get();
                if (arg && arg->kind == NodeKind::PackExpansion && !arg->children.empty()) arg = arg->children[0].get();
                const std::string_view own = list->children[i] ? ast_helpers::template_param_name(*list->children[i]) : std::string_view{};
                if (own.empty() || plain_name(arg) != own || members->find_direct(own)) return;
            }
            def.at.class_head = heads.front();
            heads.erase(heads.begin());
        }
        if (heads.size() > 1) return;
        def.at.head = heads.empty() ? nullptr : heads.front();
        def.at.scope = members;
        const auto [at, fresh] = defined_outside.try_emplace(d);
        if (fresh) classes.push_back(d);
        add(at->second, name, def);
    }

    // `introduced_scope` of a class template is that of its parameters.
    const Scope* scope_of_class(const Declaration& cls) const {
        const Scope* const own = st.scope_for(cls.ast_node);
        return own ? own : cls.introduced_scope;
    }

    static const Node* class_body(const Node& cls) {
        for (const auto& c : cls.children)
            if (c && c->kind == NodeKind::ClassBody) return c.get();
        return nullptr;
    }

    void collect(const Node& written, const Scope* scope, Names& names) const {
        const Node* n = &written;
        const Node* head = nullptr;
        bool is_static = false, is_extern = false;
        while (n->kind == NodeKind::TemplateDecl || n->kind == NodeKind::DeclModifierList) {
            if (n->kind == NodeKind::TemplateDecl) {
                if (head) return;   // a member of another template
                head = n;
                n = template_wrapped_decl(*n);
            } else {
                for (std::size_t i = 0; i + 1 < n->children.size(); ++i) {
                    const KeywordId word = n->children[i] ? n->children[i]->keyword_id : KeywordId::Invalid;
                    if (word == KeywordId::Friend) return;
                    is_static |= word == KeywordId::Static;
                    is_extern |= word == KeywordId::Extern;
                }
                n = n->children.empty() ? nullptr : n->children.back().get();
            }
            if (!n) return;
        }
        Declared d;
        d.at = {n, head, scope};
        d.is_static = is_static;
        std::string_view name;
        switch (n->kind) {
            case NodeKind::ClassDecl:
                d.what = head ? What::Template : What::Class;
                name = plain_name(child(*n, 0));
                d.defines = std::any_of(n->children.begin(), n->children.end(), [](const NodePtr& c) {
                    return c && c->kind == NodeKind::ClassBody; });
                break;
            case NodeKind::EnumDecl:
                d.what = What::Enum;
                name = plain_name(child(*n, 0));
                for (const auto& e : n->children) {
                    if (!e || e->kind != NodeKind::Enumerator) continue;
                    d.defines = true;
                    if (n->keyword_id == KeywordId::Class || n->keyword_id == KeywordId::Struct) continue;
                    Declared value;
                    value.what = What::Object;
                    value.at = {e.get(), nullptr, scope};
                    value.defines = true;
                    add(names, plain_name(child(*e, 0)), value);
                }
                break;
            case NodeKind::UsingAliasDecl:
                d.what = head ? What::Template : What::Alias;
                name = plain_name(child(*n, 0));
                d.type = child(*n, 1);
                break;
            case NodeKind::TypedefDecl:
                d.what = What::Alias;
                name = plain_name(child(*n, 1));
                d.type = child(*n, 0);
                break;
            case NodeKind::ConceptDecl:
                d.what = What::Template;
                name = plain_name(child(*n, 0));
                break;
            case NodeKind::VarDecl:
                d.what = head ? What::Template : What::Object;
                name = plain_name(child(*n, 1));
                d.type = child(*n, 0);
                d.defines = !is_extern;
                break;
            case NodeKind::BitFieldDecl:
                // `int : width;` has no name.
                if (n->children.size() < 3) return;
                d.what = What::Object;
                name = plain_name(child(*n, 1));
                d.type = child(*n, 0);
                d.defines = true;
                break;
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
                name = name_function(*n, child(*n, 1), d);
                break;
            case NodeKind::CtorDef:
            case NodeKind::CtorDecl:
            case NodeKind::DtorDef:
            case NodeKind::DtorDecl:
                name = name_function(*n, child(*n, 0), d);
                break;
            case NodeKind::NamespaceDecl:
                d.what = What::Namespace;
                name = plain_name(child(*n, 0));
                break;
            default: return;
        }
        add(names, name, d);
    }

    // ---- two declarations of one name ---------------------------------

    static std::string spelled(std::string_view name, const Declared& d, std::string_view cls = {}) {
        if (cls.empty()) cls = plain_name(child(*d.at.node, 0));
        switch (d.what) {
            case What::Constructor: return std::string(cls);
            case What::Destructor: return "~" + std::string(cls);
            case What::Conversion: return "operator";
            default: return std::string(name);
        }
    }

    // [over.load]/2: the qualifiers of two members with one signature tell them apart if neither is static.
    static bool told_apart_by_qualifiers(const Declared& a, const Declared& b) {
        if (a.is_static || b.is_static) return false;
        const Node& x = *a.at.node;
        const Node& y = *b.at.node;
        const bool same_cv = (x.keyword_id == KeywordId::Const) == (y.keyword_id == KeywordId::Const)
            && x.is_volatile_method == y.is_volatile_method;
        const bool x_ref = x.punct_id == PunctuatorId::Amp || x.punct_id == PunctuatorId::LogicalAnd;
        const bool y_ref = y.punct_id == PunctuatorId::Amp || y.punct_id == PunctuatorId::LogicalAnd;
        return !same_cv || (x_ref && y_ref && x.punct_id != y.punct_id);
    }

    bool same_function(const Declared& a, const Declared& b, bool in_class) const {
        if (a.what != b.what) return false;
        const Node& x = *a.at.node;
        const Node& y = *b.at.node;
        if (in_class && told_apart_by_qualifiers(a, b)) return false;
        if (a.what == What::Conversion) {
            static const std::vector<std::string_view> none;
            // A template's type is compared as the type that the function returns.
            const auto target = [](const Node& fn) {
                const Node* const name = fn.children[1]->kind == NodeKind::QualifiedName ? fn.children[1]->children.back().get()
                                                                                          : fn.children[1].get();
                return conv_target_of_operator_name(*name); };
            if (!a.at.head && !b.at.head && !spec_trees_equivalent(target(x), target(y), none, none)) return false;
        }
        return functions_have_one_signature(a.at, b.at, st);
    }

    // Tells what is wrong with `b` beside the earlier `a`, or nothing.
    std::string conflict(std::string_view name, const Declared& a, const Declared& b, bool in_class) const {
        const auto quoted = [&] { return "'" + spelled(name, b) + "'"; };
        if (is_function_kind(a.what) && is_function_kind(b.what)) {
            if (!in_class && !(a.defines && b.defines)) return {};
            if (!same_function(a, b, in_class)) return {};
            return in_class ? "class member " + quoted() + " cannot be redeclared" : "redefinition of " + quoted();
        }
        const bool same_kind = a.what == b.what && !a.at.head == !b.at.head
            && (a.what != What::Template || a.at.node->kind == b.at.node->kind);
        if (same_kind) {
            switch (a.what) {
                case What::Class:
                case What::Enum: return a.defines && b.defines ? "redefinition of " + quoted() : std::string{};
                case What::Object:
                    if (in_class) return "duplicate member " + quoted();
                    return a.defines && b.defines ? "redefinition of " + quoted() : std::string{};
                case What::Alias:
                    if (in_class) return "class member " + quoted() + " cannot be redeclared";
                    [[fallthrough]];
                case What::Template:
                    if (a.type && b.type && a.at.node->kind != NodeKind::VarDecl
                        && types_certainly_differ(*a.type, a.at, *b.type, b.at, st))
                        return "redefinition of " + quoted() + " as another type";
                    return {};
                default: return {};
            }
        }
        // `struct stat` beside `int stat(…)` ([basic.scope.hiding]).
        const auto hides = [](What w) { return w == What::Object || w == What::Function; };
        if ((is_class_kind(a.what) && hides(b.what)) || (is_class_kind(b.what) && hides(a.what))) return {};
        // `typedef struct S S;`
        if ((is_class_kind(a.what) && b.what == What::Alias) || (is_class_kind(b.what) && a.what == What::Alias)) {
            const Declared& alias = a.what == What::Alias ? a : b;
            const Declared& cls = a.what == What::Alias ? b : a;
            const Node* const own_name = child(*cls.at.node, 0);
            return alias.type && own_name && types_certainly_differ(*alias.type, alias.at, *own_name, cls.at, st)
                ? "redefinition of " + quoted() + " as another type" : std::string{};
        }
        // `typedef int F(int); F f;` declares a function.
        for (const Declared* const d : {&a, &b})
            if (d->what == What::Object && d->type
                && (is_function_kind(a.what) || is_function_kind(b.what)) && !certainly_type_of_object(*d->type, d->at, st))
                return {};
        return "redefinition of " + quoted() + " as different kind of symbol";
    }

    struct Found {
        const Node* at;
        std::string what;
    };

    void tell(std::vector<Found>& found) const {
        std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
            return std::pair(a.at->start_loc.line, a.at->start_loc.column)
                < std::pair(b.at->start_loc.line, b.at->start_loc.column); });
        for (const Found& f : found) error(*f.at, f.what);
    }

    // The definitions in `outside` of members of the class `cls`: one a member, and each of a member.
    void check_outside(const Declaration& cls, const Names& outside) const {
        const Node* const body = class_body(*cls.ast_node);
        if (!body || !parsed(*body)) return;
        Names members;
        for (const auto& c : body->children)
            if (c) collect(*c, scope_of_class(cls), members);
        for (auto& [name, declared] : members)
            for (Declared& m : declared)
                if (cls.is_template) m.at.class_head = cls.template_decl_node;
        std::vector<Found> found;
        for (const auto& [name, definitions] : outside) {
            const auto declared = members.find(name);
            for (std::size_t i = 0; i < definitions.size(); ++i) {
                const Declared& def = definitions[i];
                const std::string quoted = "'" + std::string(cls.name) + "::" + spelled(name, def, cls.name) + "'";
                bool twice = false, may_be_a_member = false;
                for (std::size_t j = 0; j < i && !twice; ++j) twice = same_definition(definitions[j], def, false);
                if (declared != members.end())
                    for (const Declared& m : declared->second) {
                        if (m.at.node->tu_index != def.at.node->tu_index) return;
                        twice |= is_function_kind(m.what) ? m.defines && same_definition(m, def, m.is_static)
                            : m.what == What::Object && def.what == What::Object && has_initializer(m) && has_initializer(def);
                        may_be_a_member |= !is_function_kind(m.what) || !is_function_kind(def.what)
                            || (m.what == def.what && !certainly_another(m, def));
                    }
                if (twice) found.push_back({def.at.node, "redefinition of " + quoted});
                else if (may_be_a_member || !is_function_kind(def.what)) continue;
                else if (declared != members.end())
                    found.push_back({def.at.node, "out-of-line definition of " + quoted + " does not match any declaration in '"
                                                      + std::string(cls.name) + "'"});
                // A class that is no template is asked by `validate_out_of_line_defs`.
                else if (cls.is_template)
                    found.push_back({def.at.node, "out-of-line definition of " + quoted + " does not name a member of '"
                                                      + std::string(cls.name) + "'"});
            }
        }
        tell(found);
    }

    // `const int S::x;` beside `static const int x = 3;` defines what is initialized in the class.
    static bool has_initializer(const Declared& d) { return d.at.node->kind == NodeKind::VarDecl && d.at.node->children.size() > 2; }

    // `a` stands in the class or before `b`; `is_static` when it says so, which a definition outside does not.
    bool same_definition(const Declared& a, const Declared& b, bool is_static) const {
        if (a.what != b.what || a.at.node->tu_index != b.at.node->tu_index) return false;
        if (a.what == What::Object) return true;
        Declared x = a, y = b;
        x.is_static = y.is_static = false;
        return (is_static || !told_apart_by_qualifiers(x, y)) && same_ref_qualifier(x, y)
            && same_function(x, y, /*in_class=*/false);
    }

    static bool same_ref_qualifier(const Declared& a, const Declared& b) {
        const auto of = [](const Declared& d) {
            const PunctuatorId p = d.at.node->punct_id;
            return p == PunctuatorId::Amp || p == PunctuatorId::LogicalAnd ? p : PunctuatorId::Invalid; };
        return of(a) == of(b);
    }

    // Is `def` certainly no definition of the member `m`?
    bool certainly_another(const Declared& m, const Declared& def) const {
        if (def.what == What::Conversion || def.what == What::Destructor) return false;
        if (!m.is_static && (told_apart_by_qualifiers(m, def) || !same_ref_qualifier(m, def))) return true;
        return parameters_certainly_differ(m.at, def.at, st);
    }

    void check(const Names& names, bool in_class) const {
        std::vector<Found> found;
        for (const auto& [name, declared] : names) {
            for (std::size_t i = 1; i < declared.size(); ++i) {
                for (std::size_t j = 0; j < i; ++j) {
                    // One rule a translation unit: another one has its own `static int helper()`.
                    if (declared[i].at.node->tu_index != declared[j].at.node->tu_index) continue;
                    std::string what = conflict(name, declared[j], declared[i], in_class);
                    if (what.empty()) continue;
                    found.push_back({declared[i].at.node, std::move(what)});
                    break;
                }
            }
        }
        tell(found);
    }

    // ---- lists of names -----------------------------------------------

    void check_enumerators(const Node& n) const {
        // Those of an unscoped enumeration are names of the region.
        if (n.keyword_id != KeywordId::Class && n.keyword_id != KeywordId::Struct) return;
        std::unordered_set<std::string_view> seen;
        for (const auto& e : n.children) {
            const std::string_view name = e && e->kind == NodeKind::Enumerator ? plain_name(child(*e, 0)) : std::string_view{};
            if (!name.empty() && !seen.insert(name).second) error(*e, "redefinition of enumerator '" + std::string(name) + "'");
        }
    }

    void check_template_parameters(const Node& list) const {
        std::unordered_set<std::string_view> seen;
        for (const auto& p : list.children) {
            const std::string_view name = p ? ast_helpers::template_param_name(*p) : std::string_view{};
            if (!name.empty() && !ast_helpers::is_synthesised_name(name) && !seen.insert(name).second)
                error(*p, "redefinition of template parameter '" + std::string(name) + "'");
        }
    }

    // [expr.prim.lambda.capture]/2 and /5: a name is captured once, and no parameter has it.
    void check_captures(const Node& lambda) const {
        std::unordered_set<std::string_view> captured;
        for (const auto& list : lambda.children) {
            if (!list || list->kind != NodeKind::CaptureList) continue;
            for (const auto& c : list->children) {
                const Node* const what = c && c->kind == NodeKind::Capture ? child(*c, 0) : nullptr;
                const std::string_view name = c && c->kind == NodeKind::Capture && c->keyword_id == KeywordId::This
                    ? "this" : plain_name(what);
                if (!name.empty() && name != "_" && !captured.insert(name).second)
                    error(*c, "'" + std::string(name) + "' can appear only once in a capture list");
            }
        }
        const Node* const parameters = captured.empty() ? nullptr : parameter_list_of(lambda);
        if (!parameters) return;
        for (const auto& p : parameters->children) {
            const std::string_view name = p && p->kind == NodeKind::ParamDecl ? plain_name(child(*p, 1)) : std::string_view{};
            if (!name.empty() && captured.count(name)) error(*p, "the parameter '" + std::string(name) + "' has the name of a capture");
        }
    }

    void check_parameters(const Node& fn) const {
        const Node* const list = parameter_list_of(fn);
        if (!list) return;
        std::unordered_set<std::string_view> seen;
        for (const auto& p : list->children) {
            const std::string_view name = p && p->kind == NodeKind::ParamDecl ? plain_name(child(*p, 1)) : std::string_view{};
            if (name.empty() || name == "_" || ast_helpers::is_synthesised_name(name)) continue;
            if (!seen.insert(name).second) error(*p, "redefinition of parameter '" + std::string(name) + "'");
        }
        const Node* const body = fn.children.empty() ? nullptr : fn.children.back().get();
        if (seen.empty() || !body || body->kind != NodeKind::Block) return;
        // [basic.scope.param]/2: nor in the outermost block of the function.
        for (const auto& written : body->children) {
            const Node* d = written.get();
            while (d && d->kind == NodeKind::DeclModifierList && !d->children.empty()) d = d->children.back().get();
            if (d && d->kind == NodeKind::VarDecl && seen.count(plain_name(child(*d, 1))))
                error(*d, "redefinition of parameter '" + std::string(plain_name(child(*d, 1))) + "'");
        }
    }

    // ---- the walk -----------------------------------------------------

    void walk(const Node& n, const Scope* outer) {
        const Scope* const own = st.scope_for(&n);
        const Scope* const scope = own ? own : outer;
        switch (n.kind) {
            case NodeKind::Root:
            case NodeKind::NamespaceBody:
                if (parsed(n)) {
                    Names& names = names_of(scope);
                    for (const auto& c : n.children) {
                        if (!c) continue;
                        collect(*c, scope, names);
                        collect_outside(*c, scope);
                    }
                }
                break;
            case NodeKind::LambdaExpr: check_captures(n); break;
            case NodeKind::ClassBody:
                // The closure of a lambda: its captures are checked where they are written.
                if (parsed(n) && !(scope && scope->owning_decl && scope->owning_decl->name.substr(0, 9) == "__lambda_")) {
                    Names names;
                    for (const auto& c : n.children)
                        if (c) collect(*c, scope, names);
                    check(names, /*in_class=*/true);
                }
                break;
            case NodeKind::EnumDecl: check_enumerators(n); break;
            case NodeKind::TemplateParamList: check_template_parameters(n); break;
            case NodeKind::FuncDef:
            case NodeKind::FuncDecl:
            case NodeKind::CtorDef:
            case NodeKind::CtorDecl: check_parameters(n); break;
            default: break;
        }
        for (const auto& c : n.children)
            if (c) walk(*c, scope);
    }
};

}  // namespace

void validate_redeclarations(SymbolTable& st, Diagnostics& diag, Node& root) {
    Checker checker{st, diag, {}, {}, {}, {}};
    checker.walk(root, &st.root());
    for (const Scope* const scope : checker.order) checker.check(checker.namespaces[scope], /*in_class=*/false);
    for (const Declaration* const cls : checker.classes) checker.check_outside(*cls, checker.defined_outside[cls]);
}
