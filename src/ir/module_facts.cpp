#include "ir/lower.h"

#include "ir/callable_select.h"
#include "ir/coroutine_frame_layout.h"
#include "ir/intrinsics.h"
#include "ir/ir.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <unordered_map>

// The facts a consumer of the finished module needs and could otherwise get
// only from the AST or by comparing names (docs/design/codegen.md §4.1: one
// answer per question).

namespace ir {

namespace {

using namespace detail::callable_select;

void stamp_function(Function& f) {
    f.intrinsic = classify_intrinsic(f);
    f.is_deleted = is_deleted_function(&f);
    f.is_explicitly_defaulted = is_explicitly_defaulted(&f);
    f.is_compiler_defined =
        f.implicitly_declared || f.is_explicitly_defaulted
        || (f.ast_back && f.owning_class && f.ast_back == f.owning_class->ast_back);
    if (ctor_is_declared_only(&f))
        f.undefined_ctor_reason = declared_only_ctor_reason(f.owning_class, &f);
}

void stamp_class(Class& c) {
    c.lacks_default_ctor = class_lacks_default_ctor(&c);
    c.field_init_empty.assign(c.fields.size(), false);
    for (std::size_t i = 0; i < c.fields.size(); ++i) {
        const bool in_union = i < c.field_union_rep.size() && c.field_union_rep[i] >= 0;
        // An uninitialised `std::nullptr_t` reads as a null pointer (#2515).
        c.field_init_empty[i] = i < c.field_init_ast.size() && c.field_init_ast[i]
            ? !(i < c.field_init_ir.size() && c.field_init_ir[i])
            : !in_union && stores_nullptr_t(c.fields[i].type, c.fields[i].type_ast);
    }
}

// The member function `name` of class `c`: its own, else the one its
// bases have ([class.member.lookup]); null when two bases each have one.
const Function* member_or_inherited(const Class* c, std::string_view name) {
    for (const Function* m : c->methods)
        if (m && m->name == name && m->owning_class == c) return m;
    const Function* found = nullptr;
    for (const Class* b : c->bases) {
        const Function* m = b ? member_or_inherited(b, name) : nullptr;
        if (!m || m == found) continue;
        if (found) return nullptr;
        found = m;
    }
    return found;
}

// A coroutine frame class `__CoroFrame_<key>` is run by `__<key>_resume`
// (lower_coroutines.cpp names both). The key is the class's LEAF: a member
// coroutine's frame class lives inside the owner while its resume function
// keeps the flat key (#1037).
constexpr std::string_view kFramePrefix = "__CoroFrame_";

bool is_coroutine_frame(const Class& c) {
    return c.leaf.size() >= kFramePrefix.size()
           && c.leaf.substr(0, kFramePrefix.size()) == kFramePrefix;
}

void link_coroutine_frames(Module& m) {
    std::unordered_map<std::string_view, const Function*> by_name;
    for (const auto& c : m.classes) {
        if (!c || !is_coroutine_frame(*c)) continue;
        if (by_name.empty())
            for (const auto& f : m.functions)
                if (f) by_name.emplace(f->name, f.get());   // the first one
        std::string resume = "__";
        resume.append(c->leaf.substr(kFramePrefix.size()));
        resume.append("_resume");
        if (const auto it = by_name.find(resume);
            it != by_name.end() && it->second->body)
            c->coro_resume = it->second;
        if (coroutine_frame::kPromise >= c->fields.size()) continue;
        const TypePtr pt = c->fields[coroutine_frame::kPromise].type;
        if (pt && pt->kind == TypeKind::Struct && pt->class_def)
            c->coro_unhandled_exception =
                member_or_inherited(pt->class_def, "unhandled_exception");
    }
}

// The hooks std/ defines for the implementation to call.
void link_std_hooks(Module& m) {
    for (const auto& f : m.functions) {
        if (f && f->name == "__cpp_contracts_invoke") {
            m.contract_violation_handler = f.get();
            break;
        }
    }
    for (const auto& g : m.globals) {
        if (g && g->name == "__terminate_handler" && !g->is_thread_local && g->type
            && g->type->kind == TypeKind::Pointer && g->type->pointee
            && g->type->pointee->kind == TypeKind::Function) {
            m.terminate_handler = g.get();
            break;
        }
    }
}

}  // namespace

void stamp_module_facts(Module& m) {
    for (const auto& f : m.functions)
        if (f) stamp_function(*f);
    for (const auto& c : m.classes)
        if (c) stamp_class(*c);
    link_coroutine_frames(m);
    link_std_hooks(m);
}

}  // namespace ir
