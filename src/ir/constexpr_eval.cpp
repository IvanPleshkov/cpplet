#include "ir/constexpr_eval.h"

#include "diagnostics/diagnostics.h"
#include "ir/ir.h"

#include <cstdint>
#include <exception>
#include <string>
#include <variant>

namespace ir {

namespace {

// Coerce any numeric / bool Value into a bool the same way the
// interpreter does — duplicated here to keep this module free of
// backend-internal symbols.
bool value_to_bool(const Value& v) {
    if (auto* b = std::get_if<bool>(&v.payload))         return *b;
    if (auto* i = std::get_if<Wide>(&v.payload))         return !i->is_zero();
    if (auto* f = std::get_if<double>(&v.payload))       return *f != 0.0;
    if (auto* f = std::get_if<float>(&v.payload))        return *f != 0.0f;
    if (auto* x = std::get_if<SoftFloat>(&v.payload))    return !soft_is_zero(*x);
    return false;
}

DiagnosticLocation loc_of(const StaticAssert& sa) {
    DiagnosticLocation loc;
    loc.line   = static_cast<std::uint32_t>(sa.loc.line);
    loc.column = static_cast<std::uint32_t>(sa.loc.column);
    return loc;
}

}  // namespace

void evaluate_static_asserts(Module& module, Backend& backend,
                              Diagnostics& diag) {
    for (const StaticAssert& sa : module.static_asserts) {
        if (!sa.cond) {
            diag.error(loc_of(sa),
                "static_assert: condition expression missing from IR");
            continue;
        }
        try {
            Value v = backend.evaluate_expr(*sa.cond);
            if (value_to_bool(v)) continue;
            std::string msg = "static_assert failed";
            if (!sa.message.empty()) {
                msg += ": ";
                msg.append(sa.message.data(), sa.message.size());
            } else if (sa.message_expr) {
                // C14 / P2741 — evaluate the message expression and
                // decode the resulting `std::string`-shaped Value. The
                // backend handles both within one Interpreter lifetime
                // so the buffer pointed-to by `basic_string::_data`
                // stays alive while we copy out the bytes.
                if (auto text = backend.evaluate_to_string(*sa.message_expr)) {
                    msg += ": ";
                    msg += *text;
                }
            }
            diag.error(loc_of(sa), std::move(msg));
        } catch (const std::exception& e) {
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
