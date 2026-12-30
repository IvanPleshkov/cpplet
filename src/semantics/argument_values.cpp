// The values of the template arguments of class type that only the backend computes: see argument_values.h.
#include "semantics/argument_values.h"

#include "diagnostics/diagnostics.h"
#include "ir/constant_evaluator.h"
#include "ir/ir.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <utility>

namespace semantics {

namespace {

using Values = std::vector<std::optional<std::string>>;   // of the arguments in their order; null: none

std::vector<NotedArgument>& noted() {
    static std::vector<NotedArgument> arguments;
    return arguments;
}
Values& values() {
    static Values known;
    return known;
}
std::vector<std::vector<std::size_t>>& tried() {   // `stands_for` of the runs so far
    static std::vector<std::vector<std::size_t>> names;
    return names;
}
bool g_noting = false;
std::size_t g_unsettled = 0;

// One step from an object to a part of it: a member, or an element of an array.
struct Step {
    ir::Class* cls = nullptr;
    std::size_t index = 0;
    ir::TypePtr type = nullptr;
};

ir::IrNodePtr part_of(const ir::GlobalVar& object, const std::vector<Step>& path, ir::TypePtr index_type) {
    auto at = std::make_unique<ir::IrNode>();
    at->kind = ir::IrKind::GlobalRef;
    at->global_ref = const_cast<ir::GlobalVar*>(&object);
    at->type = object.type;
    for (const Step& s : path) {
        auto part = std::make_unique<ir::IrNode>();
        part->kind = s.cls ? ir::IrKind::FieldAccess : ir::IrKind::Subscript;
        part->type = s.type;
        part->children.push_back(std::move(at));
        if (s.cls) {
            part->class_ref = s.cls;
            part->field_index = s.index;
        } else {
            auto i = std::make_unique<ir::IrNode>();
            i->kind = ir::IrKind::IntConst;
            i->type = index_type;
            i->int_value = static_cast<std::int64_t>(s.index);
            part->children.push_back(std::move(i));
        }
        at = std::move(part);
    }
    return at;
}

template <class T>
std::string bits_of(const T& x) {
    static_assert(sizeof(T) <= sizeof(std::uint64_t));
    std::uint64_t bits = 0;
    std::memcpy(&bits, &x, sizeof x);
    return std::to_string(bits);
}

// Adds a number, a truth value or a null pointer. A floating value by its bits: `0.0` and `-0.0` are two arguments.
bool append_scalar(const ir::Value& v, std::string& out) {
    if (v.is_indeterminate()) return false;
    ir::SoftFloat soft;
    if (const auto* const i = ir::get_if<ir::Wide>(&v.payload)) out += std::to_string(i->hi) + ':' + std::to_string(i->lo);
    else if (const auto* const b = ir::get_if<bool>(&v.payload)) out += *b ? "1" : "0";
    else if (const auto* const d = ir::get_if<double>(&v.payload)) out += bits_of(*d);
    else if (const auto* const f = ir::get_if<float>(&v.payload)) out += bits_of(*f);
    else if (ir::payload_soft(v.payload, soft)) out += std::to_string(soft.se) + ':' + std::to_string(soft.sig.hi) + ':' + std::to_string(soft.sig.lo);
    else if (const auto* const p = ir::get_if<ir::GuestAddr>(&v.payload); p && p->is_null()) out += "null";
    else if (const auto* const m = ir::get_if<ir::MemberPtr>(&v.payload); m && m->is_null()) out += "null";
    else return false;   // the address of an object
    out += ',';
    return true;
}

// Adds the values of all the members of the part of `object` at `path`; false when one is not to be told by a number.
bool append_value(const ir::GlobalVar& object, std::vector<Step>& path, ir::TypePtr type, ir::TypePtr index_type,
                  ir::ConstantEvaluator& backend, std::string& out) {
    if (!type || type->kind == ir::TypeKind::Reference) return false;
    if (type->kind == ir::TypeKind::Struct) {
        ir::Class* const cls = type->class_def;
        if (!cls || cls->incomplete) return false;
        (out += cls->name) += '{';
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            if (i < cls->field_union_rep.size() && cls->field_union_rep[i] >= 0) return false;   // a member of a union: which one is active?
            if (cls->is_element_gap(i)) continue;
            path.push_back({cls, i, cls->fields[i].type});
            if (!append_value(object, path, cls->fields[i].type, index_type, backend, out)) return false;
            path.pop_back();
        }
        out += '}';
        return true;
    }
    if (type->kind == ir::TypeKind::Array) {
        out += '[';
        for (std::int64_t i = 0; i < static_cast<std::int64_t>(type->array.size); ++i) {
            path.push_back({nullptr, static_cast<std::size_t>(i), type->array.elem});
            if (!append_value(object, path, type->array.elem, index_type, backend, out)) return false;
            path.pop_back();
        }
        out += ']';
        return true;
    }
    ir::IrNode read;
    read.kind = ir::IrKind::LValueToRValue;
    read.type = type;
    read.children.push_back(part_of(object, path, index_type));
    return append_scalar(backend.evaluate_expr(read), out);
}

std::string_view name_of(const Node& variable) {
    return variable.children.size() > 1 && variable.children[1] ? variable.children[1]->text : std::string_view{};
}

// `error`: why it is no constant expression.
std::optional<std::string> value_of(const NotedArgument& a, ir::Module& module, ir::ConstantEvaluator& backend, std::string& error) {
    const auto object = std::find_if(module.globals.begin(), module.globals.end(), [&](const auto& g) {
        return g && g->ast_back && g->init && g->ast_back->kind == NodeKind::VarDecl && name_of(*g->ast_back) == a.variable; });
    if (object == module.globals.end()) return std::nullopt;
    std::string out;
    std::vector<Step> path;
    try {
        if ((*object)->never_constant) error = "this template argument is no constant expression";
        else if (append_value(**object, path, (*object)->type, module.types.int_t(target::IntKind::Int), backend, out)) return out;
    } catch (const std::exception& e) {
        const std::string why = ir::not_a_constant(e.what());
        error = "this template argument is no constant expression" + (why.empty() ? why : ": " + why);
    }
    return std::nullopt;
}

}  // namespace

void forget_noted_arguments(bool note) {
    noted().clear();
    g_noting = note;
}
void forget_values_of_arguments() {
    values().clear();
    tried().clear();
}
bool notes_arguments() { return g_noting; }

const NotedArgument* note_argument(NotedArgument a) {
    const std::size_t i = noted().size();
    const bool known = i < values().size() && values()[i];
    a.stands_for = i;
    for (std::size_t k = 0; k < i && a.stands_for == i; ++k) {
        const NotedArgument& before = noted()[k];
        if (before.of_class == a.of_class && (known && values()[k] ? values()[k] == values()[i] : before.look == a.look)) a.stands_for = before.stands_for;
    }
    noted().push_back(std::move(a));
    return &noted()[noted().back().stands_for];
}

std::vector<const Node*> functions_of_noted_arguments() {
    std::vector<const Node*> out;
    for (const NotedArgument& a : noted()) out.push_back(a.user);
    return out;
}

bool compute_noted_arguments(ir::Module& module, ir::ConstantEvaluator& backend, Diagnostics* last) {
    const auto tell = [&](const NotedArgument& a, const std::string& what) {
        DiagnosticLocation loc;
        loc.line = a.at.line;
        loc.column = a.at.column;
        loc.tu_index = a.tu_index;
        if (!last->has_error_at(loc)) last->error(loc, what);
    };
    Values found;
    for (const NotedArgument& a : noted()) {
        std::string error;
        found.push_back(value_of(a, module, backend, error));
        if (std::getenv("CPPLET_DBG_CONSTRAINT"))
            std::fprintf(stderr, "[argument] %u:%u by the backend: %s\n", a.at.line, a.at.column, found.back() ? found.back()->c_str() : "no value");
        if (last && !error.empty()) tell(a, error);
    }
    bool other = false;
    for (std::size_t i = 0; i < found.size(); ++i)
        for (std::size_t k = 0; k < i; ++k) {
            const NotedArgument &a = noted()[i], &b = noted()[k];
            if (a.of_class != b.of_class) continue;
            if (found[i] && found[k] ? (*found[i] == *found[k]) != (a.stands_for == b.stands_for)
                                     : last && a.stands_for == b.stands_for && a.look != b.look) {   // it was equal in the run before
                other = true;
                g_unsettled = i;
            } else if (last && !(found[i] && found[k]) && (a.is_expression || b.is_expression) && a.look != b.look) {
                const NotedArgument& equal = found[i] ? a : b;
                tell(found[i] ? b : a, "the value of this template argument is not known: it may or may not be equal to the one at "
                                           + std::to_string(equal.at.line) + ":" + std::to_string(equal.at.column));
            }
        }
    if (!other) return false;
    tried().emplace_back();
    for (const NotedArgument& a : noted()) tried().back().push_back(a.stands_for);
    values() = std::move(found);
    return true;
}

std::optional<NotedArgument> argument_that_does_not_settle() {
    constexpr std::size_t kMaxRuns = 16;
    if (tried().size() < kMaxRuns) return std::nullopt;
    return noted().at(g_unsettled);
}

}  // namespace semantics
