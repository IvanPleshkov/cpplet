#include "ir/constexpr_eval.h"

#include "diagnostics/diagnostics.h"
#include "ir/constant_evaluator.h"
#include "ir/ir.h"
#include "parser/ast.h"

#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>

namespace ir {

namespace {

DiagnosticLocation loc_of(const StaticAssert& sa) {
    DiagnosticLocation loc;
    loc.line   = static_cast<std::uint32_t>(sa.loc.line);
    loc.column = static_cast<std::uint32_t>(sa.loc.column);
    return loc;
}

}  // namespace

void evaluate_static_asserts(Module& module, ConstantEvaluator& evaluator,
                              Diagnostics& diag,
                              const std::function<bool(const ::Node& instance)>& only_named) {
    for (const StaticAssert& sa : module.static_asserts) {
        if (!sa.cond) {
            diag.error(loc_of(sa),
                "static_assert: condition expression missing from IR");
            continue;
        }
        try {
            Value v = evaluator.evaluate_expr(*sa.cond);
            if (value_truth(v)) continue;   // the executor's rule (ir.h)
            if (sa.instance && only_named && only_named(*sa.instance)) continue;
            std::string msg = "static_assert failed";
            if (!sa.message.empty()) {
                msg += ": ";
                msg.append(sa.message.data(), sa.message.size());
            } else if (sa.message_expr) {
                // C14 / P2741 — the message expression is
                // `__cpplet_static_assert_message(M.data(), M.size())`
                // (#2300 T7d-1): the evaluator runs it and hands back
                // the characters it copied. An empty message adds nothing.
                // A message whose evaluation fails is not a constant
                // expression ([dcl.pre]/12): said, never dropped silently.
                std::string bad;
                std::optional<std::string> text;
                try {
                    text = evaluator.evaluate_to_string(*sa.message_expr);
                } catch (const std::exception& e) {
                    bad = e.what();
                }
                if (!bad.empty()) {
                    const std::string_view pfx = "cps-interp: ";
                    if (bad.compare(0, pfx.size(), pfx) == 0) bad.erase(0, pfx.size());
                    diag.error(loc_of(sa),
                               "the message of a static_assert must be produced by "
                               "a constant expression — " + bad);
                } else if (text && !text->empty()) {
                    msg += ": ";
                    msg += *text;
                }
            }
            diag.error(loc_of(sa), std::move(msg));
        } catch (const std::exception& e) {
            if (sa.instance && only_named && only_named(*sa.instance)) continue;
            // P2900R14: a contract violation during constant
            // evaluation makes the evaluation non-constant. The
            // interpreter raises the violation as a runtime_error
            // ("contract violation: …"); detect that shape and
            // reword the static_assert diagnostic so it reads as a
            // non-constant outcome rather than an internal evaluation
            // failure.
            std::string_view what = e.what();
            const std::string_view contract_pfx = "contract violation: ";
            std::string msg;
            // #2319 (#2300 T5) — the executor's constant evaluation
            // refuses undefined behaviour it would wrap at run time
            // (signed overflow); that too is a non-constant condition
            // ([expr.const]/5.8), not a failed evaluation.
            const std::string_view interp_pfx = "cps-interp: ";
            const bool not_constant =
                what.find("in a constant expression") != std::string_view::npos;
            if (what.size() >= contract_pfx.size()
                && what.substr(0, contract_pfx.size()) == contract_pfx) {
                msg = "static_assert: condition is not a constant "
                      "expression — ";
                msg.append(what.data() + contract_pfx.size(),
                           what.size() - contract_pfx.size());
            } else if (not_constant) {
                std::string_view rest = what;
                if (rest.substr(0, interp_pfx.size()) == interp_pfx)
                    rest.remove_prefix(interp_pfx.size());
                msg = "static_assert: condition is not a constant "
                      "expression — ";
                msg.append(rest.data(), rest.size());
            } else {
                msg = "static_assert could not be evaluated: ";
                msg.append(what.data(), what.size());
            }
            diag.error(loc_of(sa), std::move(msg));
        }
    }
}

namespace {

class ConstantExpressions {
public:
    ConstantExpressions(const Module& module, ConstantEvaluator& evaluator, Diagnostics& diag)
        : module_(module), evaluator_(evaluator), diag_(diag) {}

    void check() {
        for (const auto& g : module_.globals)
            if (g && g->init && g->is_constexpr && g->initialised_at_startup())
                expression(*g->init, g->start_loc, 0, "the initializer of the constexpr variable '" + std::string(g->name) + "'");
            else if (g && g->init)
                statements(*g->init);
        for (const StaticAssert& sa : module_.static_asserts)
            if (sa.message_expr && !sa.instance) expression(*sa.message_expr, sa.loc, 0, "the message of a static_assert");
        for (const auto& f : module_.functions)
            if (f && f->body) {
                immediate_ = f->is_consteval;
                statements(*f->body);
            }
    }

private:
    const Module& module_;
    ConstantEvaluator& evaluator_;
    Diagnostics& diag_;
    Doubtful doubtful_;
    bool immediate_ = false;   // in the body of a consteval function

    // Does `n` name no variable of the function around it?
    static bool stands_alone(const IrNode& n) {
        if (n.kind == IrKind::VarRef) return false;
        for (const auto& c : n.children)
            if (c && !stands_alone(*c)) return false;
        return true;
    }

    void statements(const IrNode& n) {
        // `f(PA{&global})`: the call of a consteval function is a constant expression by itself ([expr.const]/16).
        if (n.kind == IrKind::Call && n.callee && n.callee->is_consteval && !immediate_ && stands_alone(n))
            expression(n, n.start_loc, n.tu_index, "the call of the consteval function '" + std::string(n.callee->name) + "'");
        if (n.kind == IrKind::VarDecl && n.var_ref && n.var_ref->declared_constexpr && !n.children.empty() && n.children[0])
            expression(*n.children[0], n.start_loc, n.tu_index,
                       "the initializer of the constexpr variable '" + std::string(n.var_ref->name) + "'");
        // `constexpr S s(3);`: the constructor is called with the address of `s`.
        if (n.kind == IrKind::Call && n.callee && n.callee->is_constructor && !n.children.empty())
            if (const Variable* v = object_at(n.children[0].get()); v && v->declared_constexpr)
                expression(n, n.start_loc, n.tu_index, "the initializer of the constexpr variable '" + std::string(v->name) + "'");
        if (n.kind == IrKind::If && n.bool_value && !n.children.empty() && n.children[0])
            expression(*n.children[0], n.children[0]->start_loc, n.tu_index, "the condition of `if constexpr`");
        for (const auto& c : n.children)
            if (c) statements(*c);
    }

    // `&v`, `&v[0]`
    static const Variable* object_at(const IrNode* n) {
        if (!n || n->kind != IrKind::UnaryOp || n->un_op != UnOp::AddrOf) return nullptr;
        do n = n->children.empty() ? nullptr : n->children[0].get();
        while (n && n->kind == IrKind::Subscript);
        return n && n->kind == IrKind::VarRef ? n->var_ref : nullptr;
    }

    void expression(const IrNode& e, SourceLocation at, std::uint32_t tu_index, const std::string& what) {
        std::optional<std::string> reason = reason_in(e);
        if (!reason && doubtful_(e)) {
            try {
                evaluator_.evaluate_expr(e);
            } catch (const std::exception& error) {
                if (std::string why = not_a_constant(error.what()); !why.empty()) reason = std::move(why);
            }
        }
        if (!reason) return;
        DiagnosticLocation loc;
        loc.line = static_cast<std::uint32_t>(at.line);
        loc.column = static_cast<std::uint32_t>(at.column);
        loc.tu_index = tu_index;
        if (!diag_.has_error_at(loc)) diag_.error(loc, what + " is not a constant expression: " + *reason);
    }

    // What of `n` that is evaluated for certain cannot be in a constant expression.
    std::optional<std::string> reason_in(const IrNode& n) const {
        if ((n.kind == IrKind::Call || n.kind == IrKind::Construct) && n.callee && n.callee->never_constant)
            return "a call of `" + std::string(n.callee->name) + "`, which is not constexpr";
        if (n.kind == IrKind::LValueToRValue && n.children.size() == 1 && n.children[0]
            && n.children[0]->kind == IrKind::VarRef && n.children[0]->var_ref && changes(*n.children[0]->var_ref))
            return "`" + std::string(n.children[0]->var_ref->name) + "` is not constexpr";
        if (n.kind == IrKind::LValueToRValue && n.children.size() == 1 && n.children[0]
            && n.children[0]->kind == IrKind::GlobalRef && n.children[0]->global_ref
            && n.children[0]->global_ref->never_constant && n.type && n.type->kind != TypeKind::Struct)
            return "`" + std::string(n.children[0]->global_ref->name) + "` is not constexpr";
        const bool logical = n.kind == IrKind::BinaryOp
            && (n.bin_op == BinOp::LogicalAnd || n.bin_op == BinOp::LogicalOr);
        const std::size_t certain = logical || n.kind == IrKind::Ternary ? 1 : n.children.size();
        for (std::size_t i = 0; i < certain && i < n.children.size(); ++i)
            if (n.children[i])
                if (auto reason = reason_in(*n.children[i])) return reason;
        return std::nullopt;
    }

    // A variable of the function that is written without `const`: `int k = 3;`, a parameter `int k`.
    static bool changes(const Variable& v) {
        const ::Node* const d = v.ast_back;
        if (v.is_constexpr || v.is_temp || !d || (d->kind != NodeKind::VarDecl && d->kind != NodeKind::ParamDecl)
            || d->children.empty() || !d->children[0] || v.name.substr(0, 2) == "__") return false;   // `__frame`
        const NodeKind type = d->children[0]->kind;
        return type == NodeKind::BuiltinType || type == NodeKind::PointerType;
    }
};

}  // namespace

void check_constant_expressions(const Module& module, ConstantEvaluator& evaluator, Diagnostics& diag) {
    ConstantExpressions(module, evaluator, diag).check();
}

}  // namespace ir
