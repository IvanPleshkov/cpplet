// The values of the atoms that only the backend computes: see constraint_values.h.
#include "semantics/constraint_values.h"

#include "ir/constant_evaluator.h"
#include "ir/ir.h"
#include "parser/ast.h"
#include "semantics/constraint.h"
#include "semantics/declaration.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/symbol_table.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace semantics {

namespace {

// An atom that something asked about, and the function that returns it.
struct NotedAtom {
    NodePtr atom;
    std::vector<std::pair<std::string_view, NodePtr>> mapping;
    std::vector<std::pair<std::string_view, std::vector<NodePtr>>> packs;
    Scope* scope = nullptr;
    bool of_closures = false;
    const Node* function_template = nullptr;   // once it is asked for

    SubstitutionMap single() const {
        SubstitutionMap out;
        for (const auto& [name, arg] : mapping) out[name] = arg.get();
        return out;
    }
    SubstitutionPackMap several() const {
        SubstitutionPackMap out;
        for (const auto& [name, args] : packs) {
            auto& elements = out[name];
            for (const NodePtr& a : args) elements.push_back(a.get());
        }
        return out;
    }
};
enum class AtomValue { Satisfied, NotSatisfied, None };   // None: not for the backend either

std::map<std::string, NotedAtom>& noted_atoms() {   // in one order in each run
    static std::map<std::string, NotedAtom> atoms;
    return atoms;
}
std::map<std::string, AtomValue>& values_of_atoms() {
    static std::map<std::string, AtomValue> values;
    return values;
}
int g_functions_made = 0;
int g_not_noting = 0;   // no run follows, or `request_functions_of_noted_atoms` asks itself

void append_place(const Node& n, std::string& out) {
    out += std::to_string(n.tu_index) + ':' + std::to_string(n.start_loc.line) + ':' + std::to_string(n.start_loc.column);
}

// The scopes around, by the names of their classes and namespaces: an instance has its arguments in its name.
void append_path(const Scope* scope, std::string& out) {
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->owning_decl) out += s->owning_decl->name;
        else if (s->kind == ScopeKind::Namespace) out += s->name;
        else if (s->ast_node && s->kind == ScopeKind::Function) append_place(*s->ast_node, out);
        else continue;
        out += '<';
    }
}

// `append_node_shape` (deduce.h) without an address: a type is named by where it stands. What a call was bound to is
// left out, for it is bound at some time in the run.
void append_lasting_shape(const Node& n, std::string& out) {
    out += std::to_string(static_cast<int>(n.kind)) + ',' + std::to_string(static_cast<int>(n.keyword_id)) + ','
        + std::to_string(static_cast<int>(n.punct_id)) + ',' + std::to_string(static_cast<unsigned long long>(n.type_modifiers))
        + ',' + std::to_string(static_cast<long long>(n.int_value)) + ',' + std::to_string(static_cast<int>(n.int_literal_form)) + ',';
    if (n.kind == NodeKind::FloatLit) out += std::to_string(n.float_value) + ',';
    out += n.text;
    if (!n.ud_suffix.empty()) (out += '_') += n.ud_suffix;
    if (const Declaration* const d = n.resolved_decl; d && d->kind == DeclKind::Type && n.kind == NodeKind::NameRef) {
        out += '@';
        out += d->name;
        out += ':';
        if (d->ast_node) append_place(*d->ast_node, out);
        out += '<';
        append_path(d->owning_scope, out);
    }
    out += '(';
    for (const NodePtr& c : n.children) {
        if (c) append_lasting_shape(*c, out);
        out += ';';
    }
    out += ')';
}

std::string key_of(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, const Scope* scope) {
    std::string key;
    append_place(atom, key);
    append_lasting_shape(atom, key);
    append_path(scope, key);
    std::vector<std::string> arguments;
    for (const auto& [name, arg] : mapping) {
        std::string one = std::string(name) + '=';
        if (arg) append_lasting_shape(*arg, one);
        arguments.push_back(std::move(one));
    }
    for (const auto& [name, args] : packs) {
        std::string one = std::string(name) + "...";
        for (const Node* const a : args) {
            if (a) append_lasting_shape(*a, one);
            one += ',';
        }
        arguments.push_back(std::move(one));
    }
    std::sort(arguments.begin(), arguments.end());
    for (const std::string& a : arguments) key += '|' + a;
    return key;
}

// Where the function of an atom written in `scope` stands: in its class or its namespace.
Scope* place_of_function(const Scope* scope) {
    const Scope* at = scope_in_instance(scope, current_substitution_scope());
    while (at && at->kind != ScopeKind::Namespace && at->kind != ScopeKind::Global
           && !(at->kind == ScopeKind::Class && at->owning_decl && !at->owning_decl->is_template)) at = at->parent;
    return const_cast<Scope*>(at);
}

NodePtr node_at(NodeKind kind, const Node& at) {
    auto n = std::make_unique<Node>();
    n->kind = kind;
    n->start_loc = at.start_loc;
    n->end_loc = at.end_loc;
    n->tu_index = at.tu_index;
    n->tu_order = at.tu_order;
    return n;
}
template <class... Children>
NodePtr node_of(NodeKind kind, const Node& at, Children... children) {
    NodePtr n = node_at(kind, at);
    (n->children.push_back(std::move(children)), ...);
    return n;
}
NodePtr word_at(NodeKind kind, KeywordId word, const Node& at) {
    NodePtr n = node_at(kind, at);
    n->keyword_id = word;
    return n;
}
NodePtr name_at(std::string_view name, const Node& at) {
    NodePtr n = node_at(NodeKind::NameRef, at);
    n->text = name;
    return n;
}

bool is_type_or_literal(const Node& n) {
    switch (n.kind) {
        case NodeKind::BuiltinType:
        case NodeKind::PointerType:
        case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::FunctionType:
        case NodeKind::DecltypeExpr:
        case NodeKind::IntegerLit:
        case NodeKind::CharLit:
        case NodeKind::BoolLit:
        case NodeKind::StringLit:
            return true;
        case NodeKind::NameRef:
            return n.resolved_decl && n.resolved_decl->kind != DeclKind::Variable;
        case NodeKind::QualifiedName:
            if (n.resolved_decl) return n.resolved_decl->kind != DeclKind::Variable;
            return n.children.empty() || !n.children.back() || is_type_or_literal(*n.children.back());
        case NodeKind::TemplateId:
            return n.children.empty() || !n.children[0] || is_type_or_literal(*n.children[0]);
        default:
            return false;
    }
}

// Is something in `n` still written for every argument: `decltype(x)` of a parameter without a type, a member type of
// a template? `heads`: the name before a `<` is one.
bool is_open(const Node& n, bool head = false) {
    if (n.is_dependent) return true;
    if (const Declaration* const d = n.kind == NodeKind::NameRef && !head ? n.resolved_decl : nullptr)
        if (d->kind == DeclKind::TemplateParam || (d->kind == DeclKind::Type && (d->is_template || scope_inside_template(d->owning_scope))))
            return true;
    for (std::size_t i = 0; i < n.children.size(); ++i)
        if (n.children[i] && is_open(*n.children[i], i == 0 && n.kind == NodeKind::TemplateId)) return true;
    return false;
}

bool can_be_computed(const NotedAtom& a, SymbolTable& st) {
    const SubstitutionResult replaced = substitute(*a.atom, a.single(), a.several(), st.target_info());
    return replaced.ok && replaced.tree && (a.of_closures || !is_type_or_literal(*replaced.tree)) && !is_open(*replaced.tree);
}

// `template <class T, class... A> constexpr bool __constraint_1() { return (atom) ? true : false; }`
NodePtr function_returning(const NotedAtom& a, std::string_view name) {
    const Node& at = *a.atom;
    NodePtr params = node_at(NodeKind::TemplateParamList, at);
    const auto parameter = [&](std::string_view of, bool pack) {
        NodePtr p = node_of(NodeKind::TemplateTypeParam, at, name_at(of, at));
        p->keyword_id = KeywordId::Class;
        p->is_pack = pack;
        params->children.push_back(std::move(p));
    };
    for (const auto& [of, arg] : a.mapping) parameter(of, false);
    for (const auto& [of, args] : a.packs) parameter(of, true);
    NodePtr value = node_of(NodeKind::TernaryExpr, at, node_of(NodeKind::ParenExpr, at, deep_copy(at)),
                            word_at(NodeKind::BoolLit, KeywordId::True, at), word_at(NodeKind::BoolLit, KeywordId::False, at));
    NodePtr function = node_of(NodeKind::FuncDef, at, word_at(NodeKind::BuiltinType, KeywordId::Bool, at), name_at(name, at),
                               node_at(NodeKind::ParamList, at),
                               node_of(NodeKind::Block, at, node_of(NodeKind::ReturnStmt, at, std::move(value))));
    NodePtr modifiers = node_of(NodeKind::DeclModifierList, at, word_at(NodeKind::TokenKw, KeywordId::Constexpr, at));
    if (a.scope->kind == ScopeKind::Class) modifiers->children.push_back(word_at(NodeKind::TokenKw, KeywordId::Static, at));
    modifiers->children.push_back(std::move(function));
    return node_of(NodeKind::TemplateDecl, at, std::move(params), std::move(modifiers));
}

// `CPPLET_DBG_CONSTRAINT=1`: what the backend was asked for, and its answer.
void tell(const NotedAtom& a, AtomValue value) {
    if (!std::getenv("CPPLET_DBG_CONSTRAINT")) return;
    std::fprintf(stderr, "[constraint] atom at %u:%u by the backend: %s\n", a.atom->start_loc.line, a.atom->start_loc.column,
                 value == AtomValue::None ? "no value" : value == AtomValue::Satisfied ? "true" : "false");
}

const Node* made_function(const NotedAtom& a, SymbolTable& st) {
    if (!a.function_template || !st.instance_registry()) return nullptr;
    const Declaration* const made = find_existing_instance(*a.function_template, a.single(), a.several(), nullptr, st,
                                                           *st.instance_registry());
    return made ? made->ast_node : nullptr;
}

}  // namespace

void forget_noted_atoms(bool note) {
    noted_atoms().clear();
    g_not_noting = note ? 0 : 1;
    g_functions_made = 0;
}
void forget_values_of_atoms() { values_of_atoms().clear(); }

NotingNoAtoms::NotingNoAtoms() { ++g_not_noting; }
NotingNoAtoms::~NotingNoAtoms() { --g_not_noting; }

bool has_noted_atoms() {
    return std::any_of(noted_atoms().begin(), noted_atoms().end(),
                       [](const auto& a) { return a.second.function_template != nullptr; });
}

std::optional<bool> known_value_of_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                        const Scope* scope) {
    if (values_of_atoms().empty()) return std::nullopt;
    const Scope* const at = place_of_function(scope);
    const auto known = at ? values_of_atoms().find(key_of(atom, mapping, packs, at)) : values_of_atoms().end();
    if (known == values_of_atoms().end() || known->second == AtomValue::None) return std::nullopt;
    return known->second == AtomValue::Satisfied;
}

bool is_atom_without_value(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, const Scope* scope) {
    const Scope* const at = values_of_atoms().empty() ? nullptr : place_of_function(scope);
    const auto known = at ? values_of_atoms().find(key_of(atom, mapping, packs, at)) : values_of_atoms().end();
    return known != values_of_atoms().end() && known->second == AtomValue::None;
}

bool is_one_question(const AtomQuestion& a, const AtomQuestion& b) {
    return key_of(a.atom, a.mapping, a.packs, place_of_function(a.scope)) == key_of(b.atom, b.mapping, b.packs, place_of_function(b.scope));
}

bool note_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, SymbolTable& st,
               const Scope* scope, bool of_closures) {
    if (g_not_noting || request_key_is_dependent(mapping, packs)) return false;
    Scope* const at = place_of_function(scope);
    if (!at) return false;
    std::string key = key_of(atom, mapping, packs, at);
    if (values_of_atoms().count(key)) return false;
    if (noted_atoms().count(key)) return true;
    NotedAtom noted;
    noted.atom = deep_copy(atom);
    for (const auto& [name, arg] : mapping)
        if (arg) noted.mapping.emplace_back(st.intern(name), deep_copy(*arg));
    for (const auto& [name, args] : packs) {
        noted.packs.emplace_back(st.intern(name), std::vector<NodePtr>{});
        for (const Node* const a : args)
            if (a) noted.packs.back().second.push_back(deep_copy(*a));
    }
    const auto by_name = [](const auto& a, const auto& b) { return a.first < b.first; };
    std::sort(noted.mapping.begin(), noted.mapping.end(), by_name);
    std::sort(noted.packs.begin(), noted.packs.end(), by_name);
    if (noted.mapping.empty() && noted.packs.empty())   // a template all the same
        noted.mapping.emplace_back("__none", word_at(NodeKind::BuiltinType, KeywordId::Bool, atom));
    noted.scope = at;
    noted.of_closures = of_closures;
    noted_atoms().emplace(std::move(key), std::move(noted));
    return true;
}

bool request_functions_of_noted_atoms(SymbolTable& st) {
    if (g_not_noting) return false;
    const NotingNoAtoms only_ask;
    bool any = false;
    auto& atoms = noted_atoms();
    for (auto a = atoms.begin(); a != atoms.end();) {
        NotedAtom& noted = a->second;
        if (noted.function_template) { ++a; continue; }
        // Most of them had no value because an instance was not made yet, or some of the arguments were not known.
        if (!can_be_computed(noted, st)
            || !(noted.of_closures
                 || evaluate_constraint(*noted.atom, noted.single(), noted.several(), st, noted.scope).undecided)) {
            a = atoms.erase(a);
            continue;
        }
        const std::string_view name = st.intern("__constraint_" + std::to_string(++g_functions_made));
        const Node* const made = st.adopt_synth_node(function_returning(noted, name));
        register_declaration(st, *made, noted.scope);
        noted.function_template = made;
        any = true;
        if (!defer_object_call_request(st, *made, noted.single(), noted.several(), nullptr))
            values_of_atoms().emplace(a->first, AtomValue::None);
        ++a;
    }
    return any;
}

bool compute_noted_atoms(SymbolTable& st, ir::Module& module, ir::ConstantEvaluator& backend) {
    bool any = false;
    for (auto& [key, noted] : noted_atoms()) {
        if (!noted.function_template) continue;
        any = true;
        const auto [at, is_new] = values_of_atoms().emplace(key, AtomValue::None);
        const Node* const made = is_new ? made_function(noted, st) : nullptr;
        const auto function = std::find_if(module.functions.begin(), module.functions.end(),
                                           [&](const auto& f) { return made && f && f->ast_back == made; });
        if (function == module.functions.end() || (*function)->never_constant) {
            tell(noted, at->second);
            continue;
        }
        ir::IrNode run;
        run.kind = ir::IrKind::Call;
        run.callee = function->get();
        run.type = (*function)->return_type;
        try {
            at->second = ir::value_truth(backend.evaluate_expr(run)) ? AtomValue::Satisfied : AtomValue::NotSatisfied;
        } catch (const std::exception&) {   // no constant expression
        }
        tell(noted, at->second);
    }
    return any;
}

}  // namespace semantics
