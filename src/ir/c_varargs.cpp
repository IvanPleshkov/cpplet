// C variadic functions ([expr.call]/12, [cstdarg.syn]; docs/design/cstdio.md).
//
// The arguments an ellipsis takes travel in one block of memory of the
// caller, and the callee gets its address in one more parameter. The pass
// runs once at the end of lowering and leaves an ordinary module: neither
// backend knows of variadic functions, and no layout of a target's register
// save area is modelled.
//
//   - A function that reads its ellipsis (its body calls the builtin
//     `__cpplet_va_area()`, the one `va_start` of std/cstdarg makes), and one
//     with an ellipsis that a call may reach through a pointer or a vtable,
//     gets a last parameter `void* __va_area`; the builtin is a read of it.
//   - A call of such a function, and a call through a pointer to a variadic
//     function (`IrNode::field_index`, stamped by `lower_call_args`), stores
//     the arguments past the last parameter into a local array, one after the
//     other, and passes the array's address (null without such arguments).
//   - An argument takes a whole number of slots. The slot is 16 bytes where
//     `long double` is, else 8: std/cstdarg's `__va_slot` says the same.
//
// A call of a variadic function that never reads its ellipsis (the
// `test(...)` of a detection idiom) stays as it was.
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ir/arith_conv.h"
#include "ir/ir.h"
#include "ir/lower.h"
#include "parser/ast.h"
#include "target/target.h"

namespace ir {

namespace {

constexpr std::string_view kVaArea = "__cpplet_va_area";

bool has_c_ellipsis(const Function& f) {
    if (!f.ast_back) return false;
    for (const auto& c : f.ast_back->children) {
        if (!c || c->kind != NodeKind::ParamList) continue;
        for (const auto& p : c->children)
            if (p && p->kind == NodeKind::VariadicEllipsis) return true;
        return false;
    }
    return false;
}

class CVarargs {
public:
    explicit CVarargs(Module& m) : m_(m) {}

    void run() {
        each_root([&](IrNode& n) { survey(n); });
        if (readers_.empty()) return;
        std::unordered_set<Function*> takers = readers_;
        for (const auto& f : m_.functions)
            if (f && f->body && (f->is_virtual || address_taken_.count(f.get()) != 0) && has_c_ellipsis(*f))
                takers.insert(f.get());
        for (const auto& f : m_.functions) {
            if (!f || takers.count(f.get()) == 0) continue;
            auto v = std::make_unique<Variable>();
            v->name = "__va_area";
            v->type = area_type();
            v->ast_back = f->ast_back;
            fixed_.emplace(f.get(), f->params.size());
            f->params.push_back(std::move(v));
        }
        each_root([&](IrNode& n) { rewrite(n); });
    }

private:
    template <class F>
    void each_root(const F& visit) {
        for (std::size_t i = 0; i < m_.functions.size(); ++i) {
            fn_ = m_.functions[i].get();
            if (fn_ && fn_->body) walk(*fn_->body, visit);
        }
        fn_ = nullptr;
        for (const auto& c : m_.classes) {
            if (!c) continue;
            for (const auto& e : c->field_init_ir) if (e) walk(*e, visit);
            for (const auto& e : c->field_init_cleanup) if (e) walk(*e, visit);
        }
        for (const auto& g : m_.globals) {
            if (g && g->init) walk(*g->init, visit);
            if (g && g->init_cleanup) walk(*g->init_cleanup, visit);
        }
        for (const auto& d : m_.static_local_dtors) if (d.stmt) walk(*d.stmt, visit);
    }
    // The arguments of a call before the call: one may be such a call too.
    template <class F>
    void walk(IrNode& n, const F& visit) {
        for (const auto& c : n.children) if (c) walk(*c, visit);
        for (const auto& c : n.cleanup) if (c) walk(*c, visit);
        visit(n);
    }

    static bool reads_area(const IrNode& n) {
        return n.kind == IrKind::Call && n.callee && n.callee->is_intrinsic_stub && n.callee->name == kVaArea;
    }
    void survey(IrNode& n) {
        if (reads_area(n) && fn_) readers_.insert(fn_);
        if (n.kind == IrKind::FuncAddr && n.callee) address_taken_.insert(n.callee);
    }

    const ::target::TargetInfo& ti() const { return m_.target.info; }
    TypePtr area_type() { return m_.types.pointer_to(m_.types.void_t()); }
    TypePtr slot_type() {
        const TypePtr ld = m_.types.float_t(::target::FloatKind::LongDouble);
        return type_byte_size(m_.target, ld) == 16 ? ld : m_.types.float_t(::target::FloatKind::Double);
    }
    IrNodePtr node(IrKind k, const IrNode& at, TypePtr t = nullptr) {
        auto n = std::make_unique<IrNode>();
        n->kind = k;
        n->type = t;
        n->start_loc = at.start_loc;
        n->tu_index = at.tu_index;
        n->ast_back = at.ast_back;
        return n;
    }
    IrNodePtr variable(Variable* v, const IrNode& at) {
        auto n = node(IrKind::VarRef, at, v->type);
        n->var_ref = v;
        return n;
    }

    void rewrite(IrNode& n) {
        if (reads_area(n)) {
            const auto it = fixed_.find(fn_);
            if (it == fixed_.end()) return;
            const IrNode at = shell(n);
            Variable* const v = fn_->params[it->second].get();
            n.kind = IrKind::LValueToRValue;
            n.callee = nullptr;
            n.type = v->type;
            n.children.clear();
            n.children.push_back(variable(v, at));
            return;
        }
        switch (n.kind) {
            case IrKind::Call:
                if (!n.callee) {
                    if (n.field_index != 0) through_pointer(n);
                    return;
                }
                [[fallthrough]];
            case IrKind::VirtualCall:
                direct(n, 0);
                return;
            case IrKind::Construct:
                direct(n, 1);   // the object is no child
                return;
            case IrKind::New:
                if (n.int_value == 3) direct(n, 1);
                else if (n.int_value == 4) direct(n, 0);   // the address is one
                return;
            default:
                return;
        }
    }
    void direct(IrNode& n, std::size_t implicit) {
        const auto it = n.callee ? fixed_.find(n.callee) : fixed_.end();
        if (it == fixed_.end() || it->second < implicit) return;
        pass_area(n, it->second - implicit);
    }
    void through_pointer(IrNode& n) {
        const std::size_t fixed = n.field_index;
        n.field_index = 0;
        const TypePtr pt = n.children[0] ? n.children[0]->type : nullptr;
        if (!pt || pt->kind != TypeKind::Pointer || !pt->pointee || pt->pointee->kind != TypeKind::Function) return;
        pass_area(n, fixed);
        // The type of the function that is there.
        std::vector<TypePtr> params(pt->pointee->param_types.begin(), pt->pointee->param_types.end());
        params.push_back(area_type());
        const TypePtr ft = m_.types.function_of(pt->pointee->return_type, std::move(params), pt->pointee->fn_quals);
        const TypePtr to = pt->member_of ? m_.types.member_function_pointer_to(ft, pt->member_of)
                                         : m_.types.pointer_to(ft);
        auto as = node(IrKind::Convert, n, to);
        as->int_value = 5;
        as->children.push_back(std::move(n.children[0]));
        n.children[0] = std::move(as);
    }

    static IrNode shell(const IrNode& n) {
        IrNode at;
        at.start_loc = n.start_loc;
        at.tu_index = n.tu_index;
        at.ast_back = n.ast_back;
        return at;
    }

    // Children from the `fixed`-th on become one: the address of their block.
    void pass_area(IrNode& call, std::size_t fixed) {
        if (call.children.size() < fixed) return;   // it lacks an argument: said elsewhere
        const IrNode at = shell(call);
        if (call.children.size() == fixed) {
            call.children.push_back(node(IrKind::NullPtrConst, at, area_type()));
            return;
        }
        std::vector<IrNodePtr> args;
        for (std::size_t i = fixed; i < call.children.size(); ++i) args.push_back(std::move(call.children[i]));
        call.children.resize(fixed);
        const TypePtr slot = slot_type();
        const std::int64_t slot_size = type_byte_size(m_.target, slot);
        std::vector<std::int64_t> first;
        std::int64_t slots = 0;
        for (IrNodePtr& a : args) {
            promote(a);
            const std::int64_t size = a->kind == IrKind::Placeholder ? 0 : type_byte_size(m_.target, a->type);
            first.push_back(slots);
            slots += size <= 0 ? 1 : (size + slot_size - 1) / slot_size;
        }
        auto owned = std::make_unique<Variable>();
        Variable* const block = owned.get();
        block->name = "__va_args";
        block->type = m_.types.array_of(slot, static_cast<std::uint32_t>(slots));
        block->start_loc = at.start_loc;
        block->ast_back = at.ast_back;
        (fn_ ? fn_->locals : m_.init_temps).push_back(std::move(owned));

        auto value = node(IrKind::ExprBlock, at, area_type());
        auto declared = node(IrKind::VarDecl, at);
        declared->var_ref = block;
        value->children.push_back(std::move(declared));
        for (std::size_t i = 0; i < args.size(); ++i) {
            const TypePtr t = args[i]->type;
            if (args[i]->kind == IrKind::Placeholder) {   // said where the call runs
                auto stmt = node(IrKind::ExprStmt, at);
                stmt->children.push_back(std::move(args[i]));
                value->children.push_back(std::move(stmt));
                continue;
            }
            auto place = node(IrKind::UnaryOp, at, t);
            place->un_op = UnOp::Deref;
            place->children.push_back(slot_address(block, first[i], m_.types.pointer_to(t), at));
            auto store = node(IrKind::Assign, at, t);
            store->children.push_back(std::move(place));
            store->children.push_back(std::move(args[i]));
            auto stmt = node(IrKind::ExprStmt, at);
            stmt->children.push_back(std::move(store));
            value->children.push_back(std::move(stmt));
        }
        value->children.push_back(slot_address(block, 0, area_type(), at));
        call.children.push_back(std::move(value));
    }

    IrNodePtr slot_address(Variable* block, std::int64_t k, TypePtr as, const IrNode& at) {
        const TypePtr slot = block->type->array.elem;
        auto index = node(IrKind::IntConst, at, m_.types.int_t(ti().ptrdiff_type));
        index->int_value = k;
        auto element = node(IrKind::Subscript, at, slot);
        element->children.push_back(variable(block, at));
        element->children.push_back(std::move(index));
        auto address = node(IrKind::UnaryOp, at, m_.types.pointer_to(slot));
        address->un_op = UnOp::AddrOf;
        address->children.push_back(std::move(element));
        auto cast = node(IrKind::Convert, at, as);
        cast->int_value = 5;
        cast->children.push_back(std::move(address));
        return cast;
    }

    // [expr.call]/12: the default argument promotions. A null pointer
    // constant is a `void*`; an object whose class is not trivially copyable
    // has no value to pass (g++ and clang++ reject the call).
    void promote(IrNodePtr& a) {
        // The value of a reference still has the type of the reference (`Lowerer::rvalue_type`).
        if (a->kind == IrKind::LValueToRValue && a->type && a->type->kind == TypeKind::Reference && a->type->pointee)
            a->type = a->type->pointee;
        TypePtr t = a->type;
        if (a->kind == IrKind::Placeholder) return;
        if (t && t->kind == TypeKind::Struct && (!t->class_def || t->class_def->passed_by_address == 0)) return;
        if (!t || (t->kind != TypeKind::Bool && t->kind != TypeKind::Int && t->kind != TypeKind::Float
                   && t->kind != TypeKind::Pointer)) {
            auto refused = node(IrKind::Placeholder, *a, m_.types.int_t(::target::IntKind::Int));
            refused->placeholder_reason = "an argument of this type for the `...` of a function";
            a = std::move(refused);
            return;
        }
        TypePtr to = t;
        if (t->kind == TypeKind::Float && t->float_.kind == ::target::FloatKind::Float)
            to = m_.types.float_t(::target::FloatKind::Double);
        else if (t->kind == TypeKind::Bool || t->kind == TypeKind::Int)
            to = promoted_int_type(m_.types, ti(), t);
        if (to == t || t->member_of) return;
        auto c = node(IrKind::Convert, *a, to);
        c->children.push_back(std::move(a));
        a = std::move(c);
    }

    Module& m_;
    Function* fn_ = nullptr;
    std::unordered_set<Function*> readers_;         // their bodies call `__cpplet_va_area`
    std::unordered_set<Function*> address_taken_;
    std::unordered_map<Function*, std::size_t> fixed_;   // the parameters written
};

}  // namespace

void pass_c_varargs(Module& m) { CVarargs(m).run(); }

}  // namespace ir
