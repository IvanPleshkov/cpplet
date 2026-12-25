#include "ir/constexpr_eval.h"

#include "diagnostics/diagnostics.h"
#include "ir/constant_evaluator.h"
#include "ir/ir.h"

#include <cstdint>
#include <exception>
#include <optional>
#include <string>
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

}  // namespace ir
