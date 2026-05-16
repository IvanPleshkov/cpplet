#include "backends/tree_interp/tree_interp.h"

#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>

namespace ir {

namespace {

// Per-call environment. Local + parameter storage cells, keyed by
// their ir::Variable*. Each cell is a Value owned by the frame.
struct Frame {
    std::unordered_map<const Variable*, Value> env;
};

enum class FlowStatus { Normal, Returned };
struct FlowResult { FlowStatus status = FlowStatus::Normal; Value value; };

bool to_bool(const Value& v) {
    if (auto* b = std::get_if<bool>(&v.payload))         return *b;
    if (auto* i = std::get_if<std::int64_t>(&v.payload)) return *i != 0;
    if (auto* f = std::get_if<double>(&v.payload))       return *f != 0.0;
    return false;
}

std::int64_t to_int(const Value& v) {
    if (auto* i = std::get_if<std::int64_t>(&v.payload)) return *i;
    if (auto* b = std::get_if<bool>(&v.payload))         return *b ? 1 : 0;
    if (auto* f = std::get_if<double>(&v.payload))       return static_cast<std::int64_t>(*f);
    return 0;
}

// Recursively build the canonical "zero" Value for a type. Structs
// recurse into their flattened field list so default-constructing
// `Foo p;` materialises a ValueList of the right shape with
// zero-initialised cells.
Value default_value(TypePtr t) {
    Value v;
    v.type = t;
    if (!t) return v;
    switch (t->kind) {
        case TypeKind::Int:       v.payload = std::int64_t{0}; break;
        case TypeKind::Bool:      v.payload = false; break;
        case TypeKind::Float:     v.payload = 0.0; break;
        case TypeKind::Pointer:
        case TypeKind::Reference: v.payload = static_cast<Value*>(nullptr); break;
        case TypeKind::Struct: {
            ValueList fields;
            if (t->class_def) {
                fields.reserve(t->class_def->fields.size());
                for (const auto& f : t->class_def->fields) {
                    fields.push_back(default_value(f.type));
                }
            }
            v.payload = std::move(fields);
            break;
        }
        case TypeKind::Void:
        default:                  break;
    }
    return v;
}

class Interpreter {
public:
    explicit Interpreter(const Module& m) : module_(m) {}

    Value call(const Function& fn, const std::vector<Value>& args);

    // Evaluate a standalone expression in an empty function frame.
    // Used by the constexpr engine (static_assert et al.) so callers
    // don't need to synthesise a wrapper Function per expression.
    Value eval_standalone(const IrNode& expr) {
        frames_.push_back({});
        try {
            Value v = rvalue(expr);
            frames_.pop_back();
            return v;
        } catch (...) {
            frames_.pop_back();
            throw;
        }
    }

private:
    const Module& module_;
    std::vector<Frame> frames_;

    Frame& cur() { return frames_.back(); }

    // Place — a stable pointer to a Value storage cell. Returned by
    // `place_of` for any C++ lvalue: VarRef into env, FieldAccess into
    // a struct's flat ValueList, Deref through a stored pointer. Used
    // by Assign / inc-dec / AddrOf / FieldAccess base / method-call
    // receiver. Stable as long as no env entry is rehashed-out
    // (unordered_map is pointer-stable per [container.requirements])
    // and no ValueList is resized (structs are built at full size).
    struct Place { Value* slot = nullptr; };

    Place      place_of(const IrNode& n);
    Value      rvalue(const IrNode& n);
    FlowResult run_stmt(const IrNode& n);

    Value eval_bin_op(BinOp op, const IrNode& n);
    Value eval_unary_op(const IrNode& n);
    Value eval_call(const IrNode& n);
    Value eval_virtual_call(const IrNode& n);

    [[noreturn]] void fail(const IrNode& n, const std::string& msg);
};

void Interpreter::fail(const IrNode& n, const std::string& msg) {
    std::ostringstream os;
    os << "tree-interp: " << msg
       << " (at " << n.start_loc.line << ':' << n.start_loc.column << ')';
    throw std::runtime_error(os.str());
}

Value Interpreter::call(const Function& fn, const std::vector<Value>& args) {
    if (!fn.body) {
        throw std::runtime_error("tree-interp: function '"
                                 + std::string(fn.name) + "' has no body");
    }
    Frame frame;
    for (std::size_t i = 0; i < fn.params.size(); ++i) {
        const Variable* v = fn.params[i].get();
        Value val = (i < args.size()) ? args[i] : default_value(v->type);
        frame.env[v] = std::move(val);
    }
    frames_.push_back(std::move(frame));
    FlowResult r = run_stmt(*fn.body);
    frames_.pop_back();
    if (r.status == FlowStatus::Returned) return r.value;
    return default_value(fn.return_type);
}

Interpreter::Place Interpreter::place_of(const IrNode& n) {
    switch (n.kind) {
        case IrKind::VarRef: {
            if (!n.var_ref) fail(n, "VarRef with null var_ref");
            auto& env = cur().env;
            auto it = env.find(n.var_ref);
            if (it == env.end()) {
                fail(n, "access to uninitialised variable '"
                          + std::string(n.var_ref->name) + "'");
            }
            Value* slot = &it->second;
            // Reference variables hold a `Value*` aimed at the
            // referent's storage. Auto-deref so every lvalue use of
            // the reference flows through to the bound object —
            // assignment writes there, reads load from there, AddrOf
            // yields the referent's address.
            if (n.var_ref->type
                && n.var_ref->type->kind == TypeKind::Reference) {
                auto* target = std::get_if<Value*>(&slot->payload);
                if (!target || !*target) {
                    fail(n, "use of uninitialised reference '"
                              + std::string(n.var_ref->name) + "'");
                }
                return Place{*target};
            }
            return Place{slot};
        }
        case IrKind::FieldAccess: {
            if (n.children.empty()) fail(n, "FieldAccess missing object");
            Place parent = place_of(*n.children[0]);
            if (!parent.slot) fail(n, "FieldAccess on null place");
            auto* fields = std::get_if<ValueList>(&parent.slot->payload);
            if (!fields) fail(n, "FieldAccess parent is not a struct value");
            if (n.field_index >= fields->size()) {
                fail(n, "FieldAccess index out of range");
            }
            return Place{&(*fields)[n.field_index]};
        }
        case IrKind::UnaryOp:
            if (n.un_op == UnOp::Deref) {
                if (n.children.empty()) fail(n, "Deref missing operand");
                Value ptr = rvalue(*n.children[0]);
                auto* target = std::get_if<Value*>(&ptr.payload);
                if (!target || !*target) fail(n, "null pointer deref");
                return Place{*target};
            }
            fail(n, "unary op not lvalue");
        case IrKind::Call:
        case IrKind::VirtualCall: {
            // Calls returning `T&` produce a `Value*` payload pointing
            // at the bound storage. Treat them as lvalues so writing
            // `f(x) = v;` (or binding `T& r = f(x);`) flows through.
            if (!n.type || n.type->kind != TypeKind::Reference) {
                fail(n, "non-reference call used as lvalue");
            }
            Value v = rvalue(n);
            auto* target = std::get_if<Value*>(&v.payload);
            if (!target || !*target) {
                fail(n, "reference-returning call yielded null");
            }
            return Place{*target};
        }
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit in lvalue: ")
                      + std::string(n.placeholder_reason));
        default:
            fail(n, "expression is not an lvalue in this evaluator");
    }
}

Value Interpreter::rvalue(const IrNode& n) {
    switch (n.kind) {
        case IrKind::IntConst: {
            Value v; v.type = n.type; v.payload = n.int_value; return v;
        }
        case IrKind::BoolConst: {
            Value v; v.type = n.type; v.payload = n.bool_value; return v;
        }
        case IrKind::FloatConst: {
            Value v; v.type = n.type; v.payload = n.float_value; return v;
        }
        case IrKind::VarRef:
        case IrKind::FieldAccess:
            // Bare lvalue used in rvalue position (rare — usually
            // LValueToRValue wraps these). Same effect: read the cell.
            return *place_of(n).slot;
        case IrKind::LValueToRValue:
            if (n.children.empty()) fail(n, "LValueToRValue with no child");
            return *place_of(*n.children[0]).slot;
        case IrKind::Assign: {
            if (n.children.size() < 2) fail(n, "Assign missing children");
            Place dest = place_of(*n.children[0]);
            Value v = rvalue(*n.children[1]);
            *dest.slot = v;
            return v;
        }
        case IrKind::BinaryOp:
            return eval_bin_op(n.bin_op, n);
        case IrKind::UnaryOp:
            return eval_unary_op(n);
        case IrKind::Call:
            return eval_call(n);
        case IrKind::VirtualCall:
            return eval_virtual_call(n);
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit: ")
                      + std::string(n.placeholder_reason));
        default:
            fail(n, "unsupported expression kind in evaluator");
    }
}

Value Interpreter::eval_bin_op(BinOp op, const IrNode& n) {
    if (n.children.size() < 2) fail(n, "binary-op missing operand");
    if (op == BinOp::LogicalAnd) {
        Value lhs = rvalue(*n.children[0]);
        Value out; out.type = n.type;
        if (!to_bool(lhs)) { out.payload = false; return out; }
        out.payload = to_bool(rvalue(*n.children[1]));
        return out;
    }
    if (op == BinOp::LogicalOr) {
        Value lhs = rvalue(*n.children[0]);
        Value out; out.type = n.type;
        if (to_bool(lhs)) { out.payload = true; return out; }
        out.payload = to_bool(rvalue(*n.children[1]));
        return out;
    }
    Value l = rvalue(*n.children[0]);
    Value r = rvalue(*n.children[1]);
    Value out; out.type = n.type;
    const std::int64_t li = to_int(l);
    const std::int64_t ri = to_int(r);
    switch (op) {
        case BinOp::Add: out.payload = li + ri; return out;
        case BinOp::Sub: out.payload = li - ri; return out;
        case BinOp::Mul: out.payload = li * ri; return out;
        case BinOp::Div:
            if (ri == 0) fail(n, "division by zero");
            out.payload = li / ri; return out;
        case BinOp::Mod:
            if (ri == 0) fail(n, "modulo by zero");
            out.payload = li % ri; return out;
        case BinOp::Lt: out.payload = (li <  ri); return out;
        case BinOp::Le: out.payload = (li <= ri); return out;
        case BinOp::Gt: out.payload = (li >  ri); return out;
        case BinOp::Ge: out.payload = (li >= ri); return out;
        case BinOp::Eq: out.payload = (li == ri); return out;
        case BinOp::Ne: out.payload = (li != ri); return out;
        case BinOp::BitAnd: out.payload = li & ri; return out;
        case BinOp::BitOr:  out.payload = li | ri; return out;
        case BinOp::BitXor: out.payload = li ^ ri; return out;
        case BinOp::BitShl: out.payload = li << ri; return out;
        case BinOp::BitShr: out.payload = li >> ri; return out;
        default: fail(n, "unhandled binary op");
    }
}

Value Interpreter::eval_unary_op(const IrNode& n) {
    if (n.children.empty()) fail(n, "unary-op missing operand");
    switch (n.un_op) {
        case UnOp::Neg: {
            Value v; v.type = n.type;
            v.payload = -to_int(rvalue(*n.children[0]));
            return v;
        }
        case UnOp::BitNot: {
            Value v; v.type = n.type;
            v.payload = ~to_int(rvalue(*n.children[0]));
            return v;
        }
        case UnOp::LogicalNot: {
            Value v; v.type = n.type;
            v.payload = !to_bool(rvalue(*n.children[0]));
            return v;
        }
        case UnOp::PreInc:
        case UnOp::PreDec:
        case UnOp::PostInc:
        case UnOp::PostDec: {
            Place p = place_of(*n.children[0]);
            std::int64_t prev = to_int(*p.slot);
            const std::int64_t delta =
                (n.un_op == UnOp::PreInc || n.un_op == UnOp::PostInc) ? 1 : -1;
            Value updated; updated.type = p.slot->type;
            updated.payload = prev + delta;
            *p.slot = updated;
            const bool is_pre = (n.un_op == UnOp::PreInc
                                  || n.un_op == UnOp::PreDec);
            Value out; out.type = n.type;
            out.payload = is_pre ? (prev + delta) : prev;
            return out;
        }
        case UnOp::AddrOf: {
            Place p = place_of(*n.children[0]);
            Value v; v.type = n.type; v.payload = p.slot; return v;
        }
        case UnOp::Deref: {
            // Rvalue read through the pointer. Lvalue route goes
            // through place_of directly.
            return *place_of(n).slot;
        }
    }
    fail(n, "unhandled unary op");
}

Value Interpreter::eval_call(const IrNode& n) {
    if (!n.callee) fail(n, "call with null callee");
    std::vector<Value> args;
    args.reserve(n.children.size());
    for (const auto& c : n.children) {
        if (c) args.push_back(rvalue(*c));
    }
    return call(*n.callee, args);
}

// Locate a method by name in `cls`'s flat method list. Prefers own
// methods (so derived overrides win); falls back to inherited.
// Mirrors the lowerer's find_method but using only ir::Class state
// (no AST access at runtime).
static Function* dynamic_method_lookup(Class* cls, std::string_view name) {
    if (!cls) return nullptr;
    for (Function* m : cls->methods) {
        if (m && m->owning_class == cls && m->name == name) return m;
    }
    for (Function* m : cls->methods) {
        if (m && m->name == name) return m;
    }
    return nullptr;
}

Value Interpreter::eval_virtual_call(const IrNode& n) {
    if (!n.callee) fail(n, "virtual-call with null static callee");
    if (n.children.empty()) fail(n, "virtual-call missing this");
    Value this_val = rvalue(*n.children[0]);
    Value* recv = std::get_if<Value*>(&this_val.payload)
                   ? *std::get_if<Value*>(&this_val.payload)
                   : nullptr;
    if (!recv) fail(n, "virtual-call: null receiver pointer");
    if (!recv->type || recv->type->kind != TypeKind::Struct) {
        fail(n, "virtual-call: receiver value isn't a struct");
    }
    Class* dyn_class = recv->type->class_def;

    // Slot-based dispatch — lowering stored the vtable slot in
    // `field_index` against the receiver's static class. Single-
    // inheritance chains preserve slot positions base ↔ derived, so
    // the dynamic class's vtable[slot] is the most-derived override.
    // The sanity guard against the slot's entry name catches the
    // multi-inheritance edge case where slot positions diverge — we
    // then fall back to a per-class name lookup. Phase 5e (virtual
    // inheritance) will fold these into a single uniform path.
    Function* actual = nullptr;
    const std::uint32_t slot = n.field_index;
    if (dyn_class && slot < dyn_class->vtable.size()
        && dyn_class->vtable[slot]) {
        Function* via_slot = dyn_class->vtable[slot];
        if (via_slot->name == n.callee->name) actual = via_slot;
    }
    if (!actual) {
        actual = dynamic_method_lookup(dyn_class, n.callee->name);
    }
    if (!actual) {
        fail(n, "virtual-call: method '"
                  + std::string(n.callee->name)
                  + "' not found in dynamic class");
    }
    if (!actual->body) {
        // Pure-virtual (declaration only) hit at runtime — match
        // C++'s "pure virtual called" behaviour as a hard error.
        fail(n, "pure virtual function '"
                  + std::string(actual->name) + "' called");
    }

    std::vector<Value> args;
    args.reserve(n.children.size());
    args.push_back(std::move(this_val));   // `this` first
    for (std::size_t i = 1; i < n.children.size(); ++i) {
        if (n.children[i]) args.push_back(rvalue(*n.children[i]));
    }
    return call(*actual, args);
}

FlowResult Interpreter::run_stmt(const IrNode& n) {
    switch (n.kind) {
        case IrKind::Block:
            for (const auto& c : n.children) {
                if (!c) continue;
                FlowResult r = run_stmt(*c);
                if (r.status != FlowStatus::Normal) return r;
            }
            return {};
        case IrKind::ExprStmt:
            if (!n.children.empty() && n.children[0]) rvalue(*n.children[0]);
            return {};
        case IrKind::Return: {
            FlowResult r;
            r.status = FlowStatus::Returned;
            if (!n.children.empty() && n.children[0]) {
                r.value = rvalue(*n.children[0]);
            }
            return r;
        }
        case IrKind::VarDecl: {
            if (!n.var_ref) fail(n, "VarDecl with null var_ref");
            Value v = (!n.children.empty() && n.children[0])
                ? rvalue(*n.children[0])
                : default_value(n.var_ref->type);
            cur().env[n.var_ref] = std::move(v);
            return {};
        }
        case IrKind::If: {
            if (n.children.size() < 2) fail(n, "if missing parts");
            bool cond = to_bool(rvalue(*n.children[0]));
            if (cond) return run_stmt(*n.children[1]);
            if (n.children.size() >= 3 && n.children[2]) {
                return run_stmt(*n.children[2]);
            }
            return {};
        }
        case IrKind::While: {
            if (n.children.size() < 2) fail(n, "while missing parts");
            while (to_bool(rvalue(*n.children[0]))) {
                FlowResult r = run_stmt(*n.children[1]);
                if (r.status != FlowStatus::Normal) return r;
            }
            return {};
        }
        case IrKind::For: {
            if (n.children.size() < 4) fail(n, "for missing parts");
            FlowResult r = run_stmt(*n.children[0]);
            if (r.status != FlowStatus::Normal) return r;
            while (to_bool(rvalue(*n.children[1]))) {
                r = run_stmt(*n.children[3]);
                if (r.status != FlowStatus::Normal) return r;
                rvalue(*n.children[2]);
            }
            return {};
        }
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit in statement: ")
                      + std::string(n.placeholder_reason));
        default:
            fail(n, "unsupported statement kind in evaluator");
    }
}

}  // namespace

void TreeInterpBackend::compile_module(const Module& m) {
    module_ = &m;
}

Value TreeInterpBackend::evaluate(const Function& fn,
                                   const std::vector<Value>& args) {
    if (!module_) {
        throw std::runtime_error("tree-interp: compile_module not called");
    }
    Interpreter interp(*module_);
    return interp.call(fn, args);
}

Value TreeInterpBackend::evaluate_expr(const IrNode& expr) {
    if (!module_) {
        throw std::runtime_error("tree-interp: compile_module not called");
    }
    Interpreter interp(*module_);
    return interp.eval_standalone(expr);
}

}  // namespace ir
