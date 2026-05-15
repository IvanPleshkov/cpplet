#include "backends/tree_interp/tree_interp.h"

#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>

namespace ir {

namespace {

// Per-call environment. Locals + parameters are keyed by their
// `ir::Variable*`; for Phase 4 this is a flat per-call map (no
// nested block scopes — IR keeps all of a function's locals in
// `Function::locals`).
struct Frame {
    std::unordered_map<const Variable*, Value> env;
};

enum class FlowStatus {
    Normal,    // statement completed; keep going
    Returned,  // a `return` fired; unwind to the call boundary
};

struct FlowResult {
    FlowStatus status = FlowStatus::Normal;
    Value      value;   // valid only when status == Returned
};

// Coerce any numeric / bool Value into a C++ bool. Used by if /
// while / for cond checks and by short-circuit logical ops.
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

// Builds a Value of the requested type filled with the canonical
// zero for that type (0 / false / 0.0 / empty). Used when a VarDecl
// has no initializer and when a non-void function falls off the end.
Value default_value(TypePtr t) {
    Value v;
    v.type = t;
    if (!t) return v;
    switch (t->kind) {
        case TypeKind::Int:   v.payload = std::int64_t{0}; break;
        case TypeKind::Bool:  v.payload = false; break;
        case TypeKind::Float: v.payload = 0.0; break;
        case TypeKind::Void:
        default:              break;   // monostate
    }
    return v;
}

class Interpreter {
public:
    explicit Interpreter(const Module& m) : module_(m) {}

    Value call(const Function& fn, const std::vector<Value>& args);

private:
    const Module& module_;
    std::vector<Frame> frames_;

    Frame& cur() { return frames_.back(); }

    Value          rvalue(const IrNode& n);
    const Variable* lvalue(const IrNode& n);
    FlowResult     run_stmt(const IrNode& n);

    Value eval_bin_op(BinOp op, const IrNode& n);
    Value eval_unary_op(const IrNode& n);
    Value eval_call(const IrNode& n);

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
                                 + std::string(fn.name)
                                 + "' has no body");
    }
    Frame frame;
    // Bind parameters. Missing args fall back to default values —
    // happens when an entry like `main(int argc, char**)` is called
    // with no argv plumbing yet.
    for (std::size_t i = 0; i < fn.params.size(); ++i) {
        const Variable* v = fn.params[i].get();
        Value val = (i < args.size()) ? args[i] : default_value(v->type);
        frame.env[v] = std::move(val);
    }
    frames_.push_back(std::move(frame));
    FlowResult r = run_stmt(*fn.body);
    frames_.pop_back();
    if (r.status == FlowStatus::Returned) return r.value;
    // Fell off end without returning: default-init the return slot.
    return default_value(fn.return_type);
}

const Variable* Interpreter::lvalue(const IrNode& n) {
    switch (n.kind) {
        case IrKind::VarRef:
            if (!n.var_ref) fail(n, "VarRef with null var_ref");
            return n.var_ref;
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit: ") + std::string(n.placeholder_reason));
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
        case IrKind::VarRef: {
            const Variable* var = lvalue(n);
            auto it = cur().env.find(var);
            if (it == cur().env.end()) {
                fail(n, "read from uninitialised variable '"
                          + std::string(var->name) + "'");
            }
            return it->second;
        }
        case IrKind::LValueToRValue:
            if (n.children.empty()) fail(n, "LValueToRValue with no child");
            return rvalue(*n.children[0]);
        case IrKind::Assign: {
            if (n.children.size() < 2) fail(n, "Assign with missing children");
            const Variable* dest = lvalue(*n.children[0]);
            Value v = rvalue(*n.children[1]);
            cur().env[dest] = v;
            return v;
        }
        case IrKind::BinaryOp:
            return eval_bin_op(n.bin_op, n);
        case IrKind::UnaryOp:
            return eval_unary_op(n);
        case IrKind::Call:
            return eval_call(n);
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit: ") + std::string(n.placeholder_reason));
        default:
            fail(n, "unsupported expression kind in evaluator");
    }
}

Value Interpreter::eval_bin_op(BinOp op, const IrNode& n) {
    if (n.children.size() < 2) fail(n, "binary-op missing operand");
    // Short-circuit logicals: don't evaluate rhs unless needed.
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
            const Variable* var = lvalue(*n.children[0]);
            auto it = cur().env.find(var);
            if (it == cur().env.end()) {
                fail(n, "inc/dec on uninitialised variable '"
                          + std::string(var->name) + "'");
            }
            std::int64_t prev = to_int(it->second);
            const std::int64_t delta =
                (n.un_op == UnOp::PreInc || n.un_op == UnOp::PostInc) ? 1 : -1;
            Value updated; updated.type = it->second.type;
            updated.payload = prev + delta;
            it->second = updated;
            // Pre forms return the new value; post forms return the
            // pre-update snapshot.
            const bool is_pre = (n.un_op == UnOp::PreInc
                                  || n.un_op == UnOp::PreDec);
            Value out; out.type = n.type;
            out.payload = is_pre ? (prev + delta) : prev;
            return out;
        }
        case UnOp::AddrOf:
        case UnOp::Deref:
            fail(n, "pointer ops not yet supported by tree-interp");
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
            // Init: usually VarDecl or ExprStmt; an empty Block is
            // the lowering's no-op placeholder.
            FlowResult r = run_stmt(*n.children[0]);
            if (r.status != FlowStatus::Normal) return r;
            while (to_bool(rvalue(*n.children[1]))) {
                r = run_stmt(*n.children[3]);
                if (r.status != FlowStatus::Normal) return r;
                rvalue(*n.children[2]);   // step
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

}  // namespace ir
