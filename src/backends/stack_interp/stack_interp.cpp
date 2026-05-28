#include "backends/stack_interp/stack_interp.h"

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "backends/interp_ops.h"

namespace ir {
namespace {

[[noreturn]] void boom(const std::string& m) {
    throw std::runtime_error("stack-interp: " + m);
}

// Lvalue = a pointer to a live Value cell (env slot, etc.).
struct Place { Value* slot = nullptr; };

struct SFrame {
    std::unordered_map<const Variable*, Value> env;
};

enum class Flow { Normal, Returned, Broke, Continued };

Value zero_value(TypePtr t) {
    Value v;
    v.type = t;
    if (t && t->kind == TypeKind::Bool)        v.payload = false;
    else if (t && t->kind == TypeKind::Float)  v.payload = 0.0;
    else if (t && (t->kind == TypeKind::Pointer
                    || t->kind == TypeKind::Reference))
        v.payload = static_cast<Value*>(nullptr);
    else                                       v.payload = std::int64_t{0};
    return v;
}

// One entry on the explicit control stack: either descend into a node
// (EvalRV / EvalPlace) or a reified continuation that consumes the
// value/place register. SLICE 1 covers expressions only.
struct Step {
    enum Kind {
        EvalRV, EvalPlace,
        KConvert, KLToR, KBinRhs, KBinCombine, KAndRhs, KAndFin, KOrRhs,
        KOrFin, KUnaryVal, KIncDec, KAssignDest, KAssignStore, KTernary,
        KCallArg,
    } kind;
    const IrNode* node = nullptr;   // EvalRV/EvalPlace target, or kont's pending node
    Value held;                     // held value (binop lhs, etc.)
    Place place;                    // held place (assign dest)
    TypePtr type;                   // KConvert target / result type
    BinOp binop{};
    UnOp unop{};
    std::size_t idx = 0;            // call arg index
    std::vector<Value> args;        // call arg accumulator
    const Function* callee = nullptr;
    const IrNode* else_node = nullptr;  // KTernary else branch

    static Step ev(const IrNode* n) { Step s; s.kind = EvalRV; s.node = n; return s; }
    static Step evp(const IrNode* n) { Step s; s.kind = EvalPlace; s.node = n; return s; }
};

class Machine {
public:
    Machine(const Module* m, const SymbolTable* st) : module_(m), symbols_(st) {
        (void)module_; (void)symbols_;
    }

    Value run_function(const Function& fn, const std::vector<Value>& args) {
        if (!fn.body) boom("function '" + std::string(fn.name) + "' has no body");
        frames_.push_back({});
        SFrame& f = frames_.back();
        for (std::size_t i = 0; i < fn.params.size(); ++i) {
            const Variable* p = fn.params[i].get();
            Value val = (i < args.size()) ? args[i] : zero_value(p->type);
            if (p->type) val.type = p->type;
            f.env[p] = std::move(val);
        }
        Value ret;
        exec(*fn.body, ret);
        frames_.pop_back();
        return ret;
    }

private:
    std::vector<SFrame> frames_;

    Value* var_slot(const Variable* v) {
        auto& env = frames_.back().env;
        auto it = env.find(v);
        if (it == env.end()) boom("use of unbound variable");
        return &it->second;
    }

    // ---- recursive statement executor (slice 1) ----
    Flow exec(const IrNode& n, Value& ret) {
        switch (n.kind) {
            case IrKind::Block: {
                for (auto& c : n.children) {
                    if (!c) continue;
                    Flow fl = exec(*c, ret);
                    if (fl != Flow::Normal) return fl;
                }
                return Flow::Normal;
            }
            case IrKind::ExprStmt:
                if (!n.children.empty() && n.children[0]) eval(*n.children[0]);
                return Flow::Normal;
            case IrKind::Return:
                if (!n.children.empty() && n.children[0])
                    ret = eval(*n.children[0]);
                return Flow::Returned;
            case IrKind::VarDecl: {
                const Variable* v = n.var_ref;
                Value val = (!n.children.empty() && n.children[0])
                    ? eval(*n.children[0]) : zero_value(v ? v->type : nullptr);
                if (v && v->type) val.type = v->type;
                frames_.back().env[v] = std::move(val);
                return Flow::Normal;
            }
            case IrKind::If: {
                bool c = to_bool(eval(*n.children[0]));
                if (c) return exec(*n.children[1], ret);
                if (n.children.size() >= 3 && n.children[2])
                    return exec(*n.children[2], ret);
                return Flow::Normal;
            }
            case IrKind::While: {
                while (to_bool(eval(*n.children[0]))) {
                    Flow fl = exec(*n.children[1], ret);
                    if (fl == Flow::Returned) return fl;
                    if (fl == Flow::Broke) break;
                    // Continued / Normal: keep looping.
                }
                return Flow::Normal;
            }
            case IrKind::For: {
                Flow fl = exec(*n.children[0], ret);   // init
                if (fl == Flow::Returned) return fl;
                while (to_bool(eval(*n.children[1]))) {  // cond
                    fl = exec(*n.children[3], ret);      // body
                    if (fl == Flow::Returned) return fl;
                    if (fl == Flow::Broke) break;
                    if (n.children[2]) eval(*n.children[2]);  // step
                }
                return Flow::Normal;
            }
            case IrKind::Break:    return Flow::Broke;
            case IrKind::Continue: return Flow::Continued;
            default:
                boom("statement kind not yet supported in slice 1");
        }
    }

    // ---- explicit-stack EXPRESSION trampoline (the CEK core) ----
    Value eval(const IrNode& root) {
        std::vector<Step> ctrl;
        Value reg;            // value register
        Place reg_place;      // place register
        ctrl.push_back(Step::ev(&root));

        auto fail = [](const std::string& m) { boom(m); };

        while (!ctrl.empty()) {
            Step s = std::move(ctrl.back());
            ctrl.pop_back();
            switch (s.kind) {
                case Step::EvalRV: eval_rv(*s.node, ctrl, reg, reg_place); break;
                case Step::EvalPlace: eval_place(*s.node, reg_place); break;

                case Step::KConvert: reg = convert(reg, s.type); break;
                case Step::KLToR: reg = *reg_place.slot; break;

                case Step::KBinRhs:
                    // reg = lhs; now eval rhs, then combine.
                    ctrl.push_back(combine_step(s.binop, reg, s.type));
                    ctrl.push_back(Step::ev(s.node));   // rhs node
                    break;
                case Step::KBinCombine:
                    reg = apply_bin_op(s.binop, s.held, reg, s.type, fail);
                    break;

                case Step::KAndRhs:
                    if (!to_bool(reg)) { reg = bool_val(false, s.type); }
                    else { ctrl.push_back(fin_step(Step::KAndFin, s.type));
                           ctrl.push_back(Step::ev(s.node)); }
                    break;
                case Step::KAndFin: reg = bool_val(to_bool(reg), s.type); break;
                case Step::KOrRhs:
                    if (to_bool(reg)) { reg = bool_val(true, s.type); }
                    else { ctrl.push_back(fin_step(Step::KOrFin, s.type));
                           ctrl.push_back(Step::ev(s.node)); }
                    break;
                case Step::KOrFin: reg = bool_val(to_bool(reg), s.type); break;

                case Step::KUnaryVal:
                    reg = apply_unary_op(s.unop, reg, s.type, fail);
                    break;
                case Step::KIncDec:
                    reg = inc_dec(s.unop, reg_place, s.type);
                    break;

                case Step::KAssignDest:
                    // reg_place = dest; now eval rhs, then store.
                    {
                        Step store; store.kind = Step::KAssignStore;
                        store.place = reg_place;
                        ctrl.push_back(store);
                        ctrl.push_back(Step::ev(s.node));   // rhs node
                    }
                    break;
                case Step::KAssignStore:
                    *s.place.slot = reg;   // reg is the assigned value (also the result)
                    break;

                case Step::KTernary:
                    ctrl.push_back(Step::ev(to_bool(reg) ? s.node : s.else_node));
                    break;

                case Step::KCallArg:
                    s.args.push_back(reg);
                    if (s.idx + 1 < arg_count(*s.node)) {
                        std::size_t next = s.idx + 1;
                        const IrNode* call = s.node;
                        const Function* callee = s.callee;
                        std::vector<Value> acc = std::move(s.args);
                        Step k; k.kind = Step::KCallArg; k.node = call;
                        k.callee = callee; k.idx = next; k.args = std::move(acc);
                        ctrl.push_back(std::move(k));
                        ctrl.push_back(Step::ev(arg_node(*call, next)));
                    } else {
                        reg = run_function(*s.callee, s.args);
                    }
                    break;
            }
        }
        return reg;
    }

    // --- trampoline helpers ---
    static Step combine_step(BinOp op, Value lhs, TypePtr t) {
        Step s; s.kind = Step::KBinCombine; s.binop = op; s.held = std::move(lhs);
        s.type = t; return s;
    }
    static Step fin_step(Step::Kind k, TypePtr t) {
        Step s; s.kind = k; s.type = t; return s;
    }
    static Value bool_val(bool b, TypePtr t) {
        Value v; v.type = t; v.payload = b; return v;
    }
    static std::size_t arg_count(const IrNode& call) {
        std::size_t n = 0;
        const std::size_t start = (call.callee == nullptr) ? 1 : 0;
        for (std::size_t i = start; i < call.children.size(); ++i)
            if (call.children[i]) ++n;
        return n;
    }
    static const IrNode* arg_node(const IrNode& call, std::size_t k) {
        const std::size_t start = (call.callee == nullptr) ? 1 : 0;
        std::size_t seen = 0;
        for (std::size_t i = start; i < call.children.size(); ++i) {
            if (!call.children[i]) continue;
            if (seen == k) return call.children[i].get();
            ++seen;
        }
        return nullptr;
    }

    Value convert(const Value& v, TypePtr t) {
        Value out; out.type = t;
        if (!t) { out = v; out.type = t; return out; }
        if (t->kind == TypeKind::Bool) { out.payload = to_bool(v); return out; }
        if (t->kind == TypeKind::Float) {
            if (auto* d = std::get_if<double>(&v.payload)) out.payload = *d;
            else out.payload = static_cast<double>(to_int(v));
            return out;
        }
        if (t->kind == TypeKind::Int) {
            out.payload = to_int(v);   // host int64; width masking deferred
            return out;
        }
        out.payload = v.payload;   // pointer / other: keep payload, restamp
        return out;
    }

    Value inc_dec(UnOp op, Place p, TypePtr resultType) {
        const std::int64_t delta =
            (op == UnOp::PreInc || op == UnOp::PostInc) ? 1 : -1;
        const bool is_pre = (op == UnOp::PreInc || op == UnOp::PreDec);
        std::int64_t prev = to_int(*p.slot);
        Value updated; updated.type = p.slot->type; updated.payload = prev + delta;
        *p.slot = updated;
        Value out; out.type = resultType;
        out.payload = is_pre ? (prev + delta) : prev;
        return out;
    }

    // --- expression dispatch (descend) ---
    void eval_rv(const IrNode& n, std::vector<Step>& ctrl,
                 Value& reg, Place& reg_place) {
        switch (n.kind) {
            case IrKind::IntConst:  reg.type = n.type; reg.payload = n.int_value; return;
            case IrKind::BoolConst: reg.type = n.type; reg.payload = n.bool_value; return;
            case IrKind::FloatConst: reg.type = n.type; reg.payload = n.float_value; return;
            case IrKind::NullPtrConst:
                reg.type = n.type; reg.payload = static_cast<Value*>(nullptr); return;
            case IrKind::VarRef:
                reg = *var_slot(n.var_ref); return;
            case IrKind::LValueToRValue: {
                Step k; k.kind = Step::KLToR;
                ctrl.push_back(k);
                ctrl.push_back(Step::evp(n.children[0].get()));
                return;
            }
            case IrKind::Convert: {
                Step k; k.kind = Step::KConvert; k.type = n.type;
                ctrl.push_back(k);
                ctrl.push_back(Step::ev(n.children[0].get()));
                return;
            }
            case IrKind::BinaryOp: {
                if (n.bin_op == BinOp::LogicalAnd || n.bin_op == BinOp::LogicalOr) {
                    Step k; k.type = n.type; k.node = n.children[1].get();
                    k.kind = (n.bin_op == BinOp::LogicalAnd) ? Step::KAndRhs
                                                             : Step::KOrRhs;
                    ctrl.push_back(k);
                    ctrl.push_back(Step::ev(n.children[0].get()));
                    return;
                }
                Step k; k.kind = Step::KBinRhs; k.binop = n.bin_op;
                k.type = n.type; k.node = n.children[1].get();
                ctrl.push_back(k);
                ctrl.push_back(Step::ev(n.children[0].get()));
                return;
            }
            case IrKind::UnaryOp: {
                switch (n.un_op) {
                    case UnOp::Neg: case UnOp::BitNot: case UnOp::LogicalNot: {
                        Step k; k.kind = Step::KUnaryVal; k.unop = n.un_op;
                        k.type = n.type;
                        ctrl.push_back(k);
                        ctrl.push_back(Step::ev(n.children[0].get()));
                        return;
                    }
                    case UnOp::PreInc: case UnOp::PreDec:
                    case UnOp::PostInc: case UnOp::PostDec: {
                        Step k; k.kind = Step::KIncDec; k.unop = n.un_op;
                        k.type = n.type;
                        ctrl.push_back(k);
                        ctrl.push_back(Step::evp(n.children[0].get()));
                        return;
                    }
                    default:
                        boom("unary op not yet supported in slice 1");
                }
            }
            case IrKind::Assign: {
                Step k; k.kind = Step::KAssignDest; k.node = n.children[1].get();
                ctrl.push_back(k);
                ctrl.push_back(Step::evp(n.children[0].get()));
                return;
            }
            case IrKind::Ternary: {
                // Eval cond, then descend into the chosen branch.
                ctrl.push_back(make_ternary_kont(n.children[1].get(),
                                                  n.children[2].get()));
                ctrl.push_back(Step::ev(n.children[0].get()));
                return;
            }
            case IrKind::Call: {
                if (n.callee == nullptr)
                    boom("indirect call not yet supported in slice 1");
                if (arg_count(n) == 0) {
                    reg = run_function(*n.callee, {});
                    return;
                }
                Step k; k.kind = Step::KCallArg; k.node = &n;
                k.callee = n.callee; k.idx = 0;
                ctrl.push_back(std::move(k));
                ctrl.push_back(Step::ev(arg_node(n, 0)));
                return;
            }
            default:
                boom("expression kind not yet supported in slice 1");
        }
    }

    // Ternary needs to carry both branch nodes; encode via `node` (then)
    // and `callee`-repurposed pointer won't typecheck — use a small
    // struct field instead. We store else-node in `args[0]`'s... no:
    // dedicate `place.slot` is a Value*, also wrong type. So thread the
    // else node through a side field added to Step below.
    Step make_ternary_kont(const IrNode* then_n, const IrNode* else_n) {
        Step s; s.kind = Step::KTernary; s.node = then_n;
        s.else_node = else_n; return s;
    }

    void eval_place(const IrNode& n, Place& reg_place) {
        switch (n.kind) {
            case IrKind::VarRef:
                reg_place.slot = var_slot(n.var_ref); return;
            case IrKind::UnaryOp:
                if (n.un_op == UnOp::Deref) {
                    Value p = eval(*n.children[0]);
                    auto* slot = std::get_if<Value*>(&p.payload);
                    if (!slot || !*slot) boom("null pointer deref");
                    reg_place.slot = *slot; return;
                }
                boom("lvalue unary op not supported in slice 1");
            default:
                boom("lvalue kind not yet supported in slice 1");
        }
    }

    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;
};

}  // namespace

void StackInterpBackend::compile_module(const Module& m) { module_ = &m; }

Value StackInterpBackend::evaluate(const Function& fn,
                                   const std::vector<Value>& args) {
    Machine machine(module_, symbols_);
    return machine.run_function(fn, args);
}

Value StackInterpBackend::evaluate_expr(const IrNode& expr) {
    // Standalone expression eval in an empty frame.
    Machine machine(module_, symbols_);
    // Wrap in a throwaway frame via a synthetic function-less run is
    // overkill; slice 1 only needs --execute, so route through a fresh
    // frame: not supported standalone yet.
    (void)machine; (void)expr;
    boom("evaluate_expr not yet supported by stack backend (slice 1)");
}

std::optional<std::string>
StackInterpBackend::evaluate_to_string(const IrNode&) {
    return std::nullopt;
}

}  // namespace ir
