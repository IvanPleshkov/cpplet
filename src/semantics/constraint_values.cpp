// The values of the atoms that only the backend computes: see constraint_values.h.
#include "semantics/constraint_values.h"

#include "ir/constant_evaluator.h"
#include "ir/ir.h"
#include "parser/ast.h"
#include "semantics/apply_ctad.h"
#include "semantics/canonical_name.h"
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
#include <set>
#include <string>
#include <string_view>
#include <utility>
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
    bool of_a_constraint = false;              // and not only of a condition (`AskingForACondition`)
    const Node* function_template = nullptr;   // once it is asked for
    bool has_no_function = false;              // it was asked for, and none could be made
    bool has_waited = false;                   // one round for the instance of a class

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
using AtomValues = std::map<std::string, AtomValue>;
AtomValues& values_of_atoms() {   // what this run assumes
    static AtomValues values;
    return values;
}
std::vector<AtomValues>& assumed_before() {   // by the runs so far
    static std::vector<AtomValues> values;
    return values;
}
UnsettledAtom g_unsettled;
int g_functions_made = 0;
bool g_noting = false;
int g_not_noting = 0;   // `NotingNoAtoms`
const Node* g_condition = nullptr;   // `AskingForACondition`
bool g_only_asking = false;   // `request_functions_of_noted_atoms` asks itself

void append_place(const Node& n, std::string& out) {
    out += std::to_string(n.tu_index) + ':' + std::to_string(n.start_loc.line) + ':' + std::to_string(n.start_loc.column);
}

// The last part of the name of a function, `go<char>`: that of a member template is `Outer::go<char>` some time later.
std::string_view last_part(std::string_view name) {
    int depth = 0;
    std::size_t from = 0;
    for (std::size_t i = 0; i < name.size(); ++i) {
        if (depth == 0 && name.substr(i, 8) == "operator") return name.substr(i);
        if (name[i] == '<' || name[i] == '(') ++depth;
        if (name[i] == '>' || name[i] == ')') --depth;
        if (depth == 0 && name[i] == ':') from = i + 1;
    }
    return name.substr(from);
}

// A function by where it stands and by its name: the instances of a template, whose names have their arguments, stand
// in one place, and a class in the one is not the class in the other.
void append_function(const Scope& s, std::string& out) {
    if (!s.ast_node) return;
    append_place(*s.ast_node, out);
    const Node* name = canonical::name_slot_of_definition(*s.ast_node);
    if (name && name->kind == NodeKind::QualifiedName && !name->children.empty()) name = name->children.back().get();
    if (name) out += last_part(name->text);
}

// The scopes around, by the names of their classes, namespaces and functions: an instance has its arguments in its name.
void append_path(const Scope* scope, std::string& out) {
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->kind == ScopeKind::Function) append_function(*s, out);
        else if (s->owning_decl) out += s->owning_decl->name;
        else if (s->kind == ScopeKind::Namespace) out += s->name;
        else continue;
        out += '<';
    }
}

// `append_node_shape` (deduce.h) without an address: a declaration is named by where it stands. `argument`: the shape
// of a template argument. In the atom itself only the types are named, for a call in it is bound at some time in the run.
void append_lasting_shape(const Node& n, std::string& out, bool argument = false) {
    out += std::to_string(static_cast<int>(n.kind)) + ',' + std::to_string(static_cast<int>(n.keyword_id)) + ','
        + std::to_string(static_cast<int>(n.punct_id)) + ',' + std::to_string(static_cast<unsigned long long>(n.type_modifiers))
        + ',' + std::to_string(static_cast<long long>(n.int_value)) + ',' + std::to_string(static_cast<int>(n.int_literal_form)) + ',';
    if (n.kind == NodeKind::FloatLit) out += std::to_string(n.float_value) + ',';
    out += n.text;
    if (!n.ud_suffix.empty()) (out += '_') += n.ud_suffix;
    if (const Declaration* const d = n.resolved_decl;
        d && (argument ? d->kind != DeclKind::TemplateParam : d->kind == DeclKind::Type && n.kind == NodeKind::NameRef)) {
        out += '@';
        out += d->name;
        out += ':';
        if (d->ast_node) append_place(*d->ast_node, out);
        out += '<';
        append_path(d->owning_scope, out);
    }
    out += '(';
    for (const NodePtr& c : n.children) {
        if (c) append_lasting_shape(*c, out, argument);
        out += ';';
    }
    out += ')';
}

// Where the function of an atom written in `scope` stands: in its class or its namespace.
Scope* place_of_function(const Scope* scope) {
    const Scope* const written = current_substitution_scope() ? current_substitution_scope() : scope;
    const Scope* at = scope_in_instance(written, scope);
    while (at && at->kind != ScopeKind::Namespace && at->kind != ScopeKind::Global
           && !(at->kind == ScopeKind::Class && at->owning_decl && !at->owning_decl->is_template)) at = at->parent;
    return const_cast<Scope*>(at);
}

// Does `n` name a parameter of a template that has no argument in this question? `F` in `requires (small<F>)` where the
// function is only looked at; written into a function of its own the name would find a class `F` of the program.
bool names_a_parameter_without_argument(const Node& n, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                        const Scope* scope) {
    if (n.kind == NodeKind::NameRef && !mapping.count(n.text) && !packs.count(n.text)) {
        const Scope* const written = current_substitution_scope() ? current_substitution_scope() : scope;
        const Scope* const place = place_of_function(scope);
        for (const Scope* at = scope_in_instance(written, scope); at && at != place; at = at->parent)
            if (const auto* const found = at->kind == ScopeKind::TemplateParams ? at->find_direct(n.text) : nullptr)
                if (std::any_of(found->begin(), found->end(), [](const Declaration* d) { return d && d->kind == DeclKind::TemplateParam; }))
                    return true;
    }
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        return c && names_a_parameter_without_argument(*c, mapping, packs, scope); });
}

NodePtr node_at(NodeKind kind, const Node& at);
bool holds_decltype_or_lambda(const Node& n) {
    return n.kind == NodeKind::DecltypeExpr || n.kind == NodeKind::LambdaExpr
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_decltype_or_lambda(*c); });
}

// Does something in the lambda `n` have the name of a parameter of the requires-expressions around `scope`?
bool declares_one_of(const Node& n, const Scope* scope) {
    const bool declaration = n.kind == NodeKind::ParamDecl || n.kind == NodeKind::VarDecl || n.kind == NodeKind::Capture
        || n.kind == NodeKind::TemplateTypeParam || n.kind == NodeKind::TemplateNonTypeParam || n.kind == NodeKind::StructuredBindingDecl;
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) {
        if (!c) return false;
        if (declaration && c->kind == NodeKind::NameRef)
            for (const Scope* s = scope; s && s->ast_node && s->ast_node->kind == NodeKind::RequiresExpr; s = s->parent)
                if (s->find_direct(c->text)) return true;
        return declares_one_of(*c, scope);
    });
}

// The function of an atom has no `t` of the `requires (T t)` around it; its body would find a `t` of the namespace. Nothing
// reads the object, so `*static_cast<T*>(nullptr)` stands for it, not in a lambda with a `t` of its own. False when the type of one is not known.
bool replace_requirement_parameters(NodePtr& n, const Scope* scope) {
    const auto requires_scope = [](const Scope* s) { return s && s->ast_node && s->ast_node->kind == NodeKind::RequiresExpr; };
    if (!requires_scope(scope)) return true;
    const auto type_of = [&](const Node& name) -> std::pair<bool, NodePtr> {
        for (const Scope* s = scope; name.kind == NodeKind::NameRef && !name.text.empty() && requires_scope(s); s = s->parent)
            if (const auto* const found = s->find_direct(name.text)) {
                const Node* const type = found->size() == 1 ? found->front()->synthesized_type.get() : nullptr;
                return {true, type && !holds_decltype_or_lambda(*type) ? deep_copy(*type) : nullptr};
            }
        return {false, nullptr};
    };
    if (n->kind == NodeKind::LambdaExpr && declares_one_of(*n, scope)) return true;
    if (n->kind == NodeKind::DecltypeExpr && n->children.size() == 1 && n->children[0]) {
        auto [found, type] = type_of(*n->children[0]);
        if (found) {
            if (type) n = std::move(type);
            return n->kind != NodeKind::DecltypeExpr;
        }
    }
    if (auto [found, type] = type_of(*n); found) {
        if (!type) return false;
        if (type->kind == NodeKind::ReferenceType && type->children.size() == 1) type = std::move(type->children[0]);
        NodePtr pointer = node_at(NodeKind::PointerType, *n), null = node_at(NodeKind::NullPtrLit, *n),
                cast = node_at(NodeKind::NamedCast, *n), object = node_at(NodeKind::UnaryOp, *n), group = node_at(NodeKind::ParenExpr, *n);
        pointer->children.push_back(std::move(type));
        cast->keyword_id = KeywordId::StaticCast;
        cast->children.push_back(std::move(pointer));
        cast->children.push_back(std::move(null));
        object->punct_id = PunctuatorId::Star;
        object->children.push_back(std::move(cast));
        group->children.push_back(std::move(object));
        n = std::move(group);
        return true;
    }
    // The name behind a `.` or a `::`, and the one of `{.t = 1}`, is another.
    const bool first_only = n->kind == NodeKind::MemberAccess || n->kind == NodeKind::QualifiedName;
    for (std::size_t i = n->kind == NodeKind::DesignatedInit ? 1 : 0; i < (first_only ? std::min<std::size_t>(1, n->children.size()) : n->children.size()); ++i)
        if (n->children[i] && !replace_requirement_parameters(n->children[i], scope)) return false;
    return true;
}

std::string key_of(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, const Scope* scope) {
    std::string key;
    append_place(atom, key);
    append_lasting_shape(atom, key);
    append_path(scope, key);
    std::vector<std::string> arguments;
    for (const auto& [name, arg] : mapping) {
        std::string one = std::string(name) + '=';
        if (arg) append_lasting_shape(*arg, one, /*argument=*/true);
        arguments.push_back(std::move(one));
    }
    for (const auto& [name, args] : packs) {
        std::string one = std::string(name) + "...";
        for (const Node* const a : args) {
            if (a) append_lasting_shape(*a, one, /*argument=*/true);
            one += ',';
        }
        arguments.push_back(std::move(one));
    }
    std::sort(arguments.begin(), arguments.end());
    for (const std::string& a : arguments) key += '|' + a;
    return key;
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

// `decltype(vector(from_range, r))` was an argument before the class of `vector(from_range, r)` was known. It is by now.
void deduce_classes_of(NotedAtom& a, SymbolTable& st) {
    const auto deduce = [&](NodePtr& n) { if (n) deduce_classes_in(st, *n, a.scope); };
    deduce(a.atom);
    for (auto& [name, arg] : a.mapping) deduce(arg);
    for (auto& [name, args] : a.packs) for (NodePtr& arg : args) deduce(arg);
}

const Node* made_function(const NotedAtom& a, SymbolTable& st) {
    if (!a.function_template || !st.instance_registry()) return nullptr;
    const Declaration* const made = find_existing_instance(*a.function_template, a.single(), a.several(), nullptr, st,
                                                           *st.instance_registry());
    return made ? made->ast_node.get() : nullptr;
}

bool is_part_of(const Node& n, const Node& tree) {
    return &n == &tree || std::any_of(tree.children.begin(), tree.children.end(),
                                      [&](const NodePtr& c) { return c && is_part_of(n, *c); });
}

// Writes down that `atom` was asked in this run.
void write_down(std::string key, const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                SymbolTable& st, Scope* at, bool of_closures) {
    const bool of_a_constraint = !g_condition || !is_part_of(atom, *g_condition);
    if (const auto known = noted_atoms().find(key); known != noted_atoms().end()) {
        known->second.of_a_constraint |= of_a_constraint;
        return;
    }
    NotedAtom noted;
    noted.of_a_constraint = of_a_constraint;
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
}

AtomValue run_function_of(const NotedAtom& noted, SymbolTable& st, ir::Module& module, ir::ConstantEvaluator& backend) {
    const Node* const made = noted.has_no_function ? nullptr : made_function(noted, st);
    const auto function = std::find_if(module.functions.begin(), module.functions.end(),
                                       [&](const auto& f) { return made && f && f->ast_back == made; });
    if (function == module.functions.end() || (*function)->never_constant) return AtomValue::None;
    ir::IrNode run;
    run.kind = ir::IrKind::Call;
    run.callee = function->get();
    run.type = (*function)->return_type;
    try {
        return ir::value_truth(backend.evaluate_expr(run)) ? AtomValue::Satisfied : AtomValue::NotSatisfied;
    } catch (const std::exception&) {   // no constant expression
        return AtomValue::None;
    }
}

}  // namespace

void forget_noted_atoms(bool note) {
    noted_atoms().clear();
    g_noting = note;
    g_not_noting = 0;
    g_condition = nullptr;
    g_functions_made = 0;
}
void forget_values_of_atoms() {
    values_of_atoms().clear();
    assumed_before().clear();
}

NotingNoAtoms::NotingNoAtoms() { ++g_not_noting; }
NotingNoAtoms::~NotingNoAtoms() { --g_not_noting; }
AskingForACondition::AskingForACondition(const Node& condition) : outer_(std::exchange(g_condition, &condition)) {}
AskingForACondition::~AskingForACondition() { g_condition = outer_; }

bool has_noted_atoms() {
    return std::any_of(noted_atoms().begin(), noted_atoms().end(),
                       [](const auto& a) { return a.second.function_template != nullptr; });
}

std::optional<bool> known_value_of_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                        SymbolTable& st, const Scope* scope, bool of_closures) {
    if (values_of_atoms().empty()) return std::nullopt;
    Scope* const at = place_of_function(scope);
    if (!at) return std::nullopt;
    std::string key = key_of(atom, mapping, packs, at);
    const auto known = values_of_atoms().find(key);
    if (known == values_of_atoms().end() || known->second == AtomValue::None) return std::nullopt;
    const bool value = known->second == AtomValue::Satisfied;
    NodePtr own = g_noting ? deep_copy(atom) : nullptr;
    if (own && replace_requirement_parameters(own, scope)) write_down(std::move(key), *own, mapping, packs, st, at, of_closures);
    return value;
}

bool is_atom_without_value(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, const Scope* scope) {
    const Scope* const at = values_of_atoms().empty() ? nullptr : place_of_function(scope);
    const auto known = at ? values_of_atoms().find(key_of(atom, mapping, packs, at)) : values_of_atoms().end();
    return known != values_of_atoms().end() && known->second == AtomValue::None;
}

std::string key_of_question(const AtomQuestion& a) { return key_of(a.atom, a.mapping, a.packs, place_of_function(a.scope)); }

bool is_one_question(const AtomQuestion& a, const AtomQuestion& b) { return key_of_question(a) == key_of_question(b); }

bool note_atom(const Node& atom, const SubstitutionMap& mapping, const SubstitutionPackMap& packs, SymbolTable& st,
               const Scope* scope, bool of_closures) {
    if (!g_noting || g_not_noting || g_only_asking || request_key_is_dependent(mapping, packs)
        || names_a_parameter_without_argument(atom, mapping, packs, scope)) return false;
    Scope* const at = place_of_function(scope);
    if (!at) return false;
    NodePtr own = deep_copy(atom);
    if (!replace_requirement_parameters(own, scope)) return false;
    std::string key = key_of(atom, mapping, packs, at);
    const bool has_none = values_of_atoms().count(key) != 0;
    write_down(std::move(key), *own, mapping, packs, st, at, of_closures);
    return !has_none;
}

bool request_functions_of_noted_atoms(SymbolTable& st) {
    if (!g_noting) return false;
    bool any = false;
    std::set<std::string> seen;
    for (std::vector<std::string> asked;; asked.clear()) {   // to ask for one may show that another has been used
        for (const auto& [key, noted] : noted_atoms())
            if (!noted.function_template && seen.insert(key).second) asked.push_back(key);
        if (asked.empty()) return any;
        for (const std::string& key : asked) {
            NotedAtom& noted = noted_atoms().at(key);
            const auto assumed = values_of_atoms().find(key);
            const bool has_value = assumed != values_of_atoms().end() && assumed->second != AtomValue::None;
            // Most of them had no value because an instance was not made yet, or some of the arguments were not known.
            g_only_asking = true;
            deduce_classes_of(noted, st);
            bool waits = false;
            const auto undecided = [&] {
                const long waited_before = class_requests_waited_for();
                const bool none = evaluate_constraint(*noted.atom, noted.single(), noted.several(), st, noted.scope).undecided;
                waits = none && class_requests_waited_for() != waited_before && !std::exchange(noted.has_waited, true);
                return none;
            };
            const bool to_compute = can_be_computed(noted, st)
                && (noted.of_closures || has_value
                    || (undecided() && !waits
                        && (noted.of_a_constraint || !condition_with_all_templates(*noted.atom, st, noted.scope))));
            g_only_asking = false;
            if (waits) {   // for an instance that nothing else has asked for: one more round makes it
                any = true;
                continue;
            }
            if (!to_compute) {
                if (!has_value) noted_atoms().erase(key);
                continue;
            }
            const std::string_view name = st.intern("__constraint_" + std::to_string(++g_functions_made));
            const Node* const made = st.adopt_synth_node(function_returning(noted, name));
            register_declaration(st, *made, noted.scope);
            noted.function_template = made;
            any = true;
            noted.has_no_function = !defer_object_call_request(st, *made, noted.single(), noted.several(), nullptr);
        }
    }
}

bool compute_noted_atoms(SymbolTable& st, ir::Module& module, ir::ConstantEvaluator& backend, AtomModule which) {
    AtomValues& values = values_of_atoms();
    AtomValues found;
    bool other = false;
    for (const auto& [key, noted] : noted_atoms()) {
        const auto assumed = values.find(key);
        if (assumed == values.end() ? !noted.function_template : which == AtomModule::First) continue;
        const AtomValue value = run_function_of(noted, st, module, backend);
        tell(noted, value);
        if (which == AtomModule::OfRejected && value == AtomValue::None && assumed != values.end()) continue;
        // Without a value it counts as satisfied, as it did in this run, but for what is no expression with its arguments.
        if (assumed == values.end() && value == AtomValue::None) {
            g_only_asking = true;
            const bool refused = refused_as_a_requirement(*noted.atom, noted.single(), noted.several(), st, noted.scope);
            g_only_asking = false;
            if (!refused) continue;
        }
        if (assumed == values.end() ? which != AtomModule::First || value != AtomValue::None : value != assumed->second) {
            other = true;
            g_unsettled = {noted.atom->start_loc.line, noted.atom->start_loc.column, noted.atom->tu_index};
        }
        found[key] = value;
    }
    if (!other) return false;
    assumed_before().push_back(values);
    for (const auto& [key, value] : found) values[key] = value;
    return true;
}

std::vector<const Node*> functions_of_noted_atoms(SymbolTable& st) {
    std::vector<const Node*> out;
    for (const auto& [key, noted] : noted_atoms())
        if (const Node* const made = noted.has_no_function ? nullptr : made_function(noted, st)) out.push_back(made);
    return out;
}

bool is_function_of_an_atom(const Node& f) {
    return f.kind == NodeKind::FuncDef && f.children.size() > 1 && f.children[1]
        && f.children[1]->text.substr(0, 13) == "__constraint_";
}

static bool holds_a_placeholder(const ir::IrNode& n) {
    const auto in = [](const ir::IrNodePtr& c) { return c && holds_a_placeholder(*c); };
    return n.kind == ir::IrKind::Placeholder || std::any_of(n.children.begin(), n.children.end(), in);
}

bool waits_for_a_noted_atom(SymbolTable& st, const ir::Module& module) {
    return std::any_of(noted_atoms().begin(), noted_atoms().end(), [&](const auto& a) {
        const auto assumed = values_of_atoms().find(a.first);
        if (assumed == values_of_atoms().end() || assumed->second == AtomValue::None) return false;
        const Node* const made = a.second.has_no_function ? nullptr : made_function(a.second, st);
        return made && std::any_of(module.functions.begin(), module.functions.end(), [&](const auto& f) {
            return f && f->ast_back == made && f->body && holds_a_placeholder(*f->body); });
    });
}

std::optional<UnsettledAtom> atom_that_does_not_settle() {
    constexpr std::size_t kMaxRuns = 48;
    const std::vector<AtomValues>& before = assumed_before();
    if (before.size() < kMaxRuns && std::find(before.begin(), before.end(), values_of_atoms()) == before.end()) return std::nullopt;
    return g_unsettled;
}

}  // namespace semantics
