#include "semantics/validate_fallthrough.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"

#include <cstddef>
#include <cstdint>

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// `[[fallthrough]];` — an attribute-only statement naming the attribute.
// The parser wraps it as ExprStmt(AttributeList(NameRef fallthrough)); the
// bare AttributeList spelling is accepted too so a future parser change
// cannot silently disable the pass.
bool is_fallthrough_stmt(const Node& n) {
    const Node* attrs = nullptr;
    if (n.kind == NodeKind::AttributeList) {
        attrs = &n;
    } else if (n.kind == NodeKind::ExprStmt && n.children.size() == 1
               && n.children[0]
               && n.children[0]->kind == NodeKind::AttributeList) {
        attrs = n.children[0].get();
    }
    if (!attrs) return false;
    for (const auto& a : attrs->children) {
        if (a && a->kind == NodeKind::NameRef && a->text == "fallthrough") {
            return true;
        }
    }
    return false;
}

// A case/default label OF THE SWITCH whose body block `n` belongs to.
// Labels nested in an inner switch bind to that switch, so its subtree is
// not searched; every other nesting (a `for`, an `if`, a plain block —
// Duff's-device shapes) can still hold one, and finding one there keeps
// the caller quiet.
bool has_own_case_label(const Node& n) {
    if (n.kind == NodeKind::CaseLabel || n.kind == NodeKind::DefaultLabel) {
        return true;
    }
    if (n.kind == NodeKind::SwitchStmt) return false;
    for (const auto& c : n.children) {
        if (c && has_own_case_label(*c)) return true;
    }
    return false;
}

// Does this subtree mention a switch in any form — a folded SwitchStmt or
// unfolded `switch` token debris left by a misparse? The "no enclosing
// switch" diagnostic fires only where the answer is no, so neither a
// reparented statement nor an unparsed switch body can be read as an
// absent switch.
bool mentions_switch(const Node& n) {
    if (n.kind == NodeKind::SwitchStmt || n.text == "switch") return true;
    for (const auto& c : n.children) {
        if (c && mentions_switch(*c)) return true;
    }
    return false;
}

bool is_function_body_owner(NodeKind k) {
    switch (k) {
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
        case NodeKind::OutOfLineDtorDef:
        case NodeKind::LambdaExpr:
            return true;
        default:
            return false;
    }
}

struct Checker {
    Diagnostics& diag;

    // `enclosing_fn` is the nearest function-definition ancestor (or the
    // TU root), used as the search scope of the misparse guard above.
    // `switch_body` says this very node is the body block of a switch —
    // Node carries no parent pointer, so the relation is threaded down.
    void walk(Node& n, bool in_switch, const Node* enclosing_fn,
              bool switch_body) {
        if (is_function_body_owner(n.kind)) enclosing_fn = &n;

        if (n.kind == NodeKind::Block) {
            check_block(n, in_switch, enclosing_fn, switch_body);
        }

        const bool inner_in_switch = in_switch
                                     || n.kind == NodeKind::SwitchStmt;
        for (auto& c : n.children) {
            if (!c) continue;
            const bool child_is_body = n.kind == NodeKind::SwitchStmt
                                       && c->kind == NodeKind::Block;
            walk(*c, inner_in_switch, enclosing_fn, child_is_body);
        }
    }

    // The statements of one block. A switch body owns the
    // subsequent-label rule; every other block only sees the
    // no-enclosing-switch one.
    void check_block(Node& block, bool in_switch, const Node* enclosing_fn,
                     bool switch_body) {
        for (std::size_t i = 0; i < block.children.size(); ++i) {
            Node* stmt = block.children[i].get();
            if (!stmt || !is_fallthrough_stmt(*stmt)) continue;

            if (!in_switch) {
                if (enclosing_fn && !mentions_switch(*enclosing_fn)) {
                    diag.error(loc_of(*stmt),
                        "'[[fallthrough]]' outside a switch statement");
                }
                continue;
            }
            if (!switch_body) continue;

            bool label_follows = false;
            for (std::size_t j = i + 1; j < block.children.size(); ++j) {
                if (block.children[j] && has_own_case_label(*block.children[j])) {
                    label_follows = true;
                    break;
                }
            }
            if (!label_follows) {
                diag.error(loc_of(*stmt),
                    "'[[fallthrough]]' is not followed by a case or default "
                    "label of the enclosing switch");
            }
        }
    }
};

}  // namespace

void validate_fallthrough(SymbolTable&, Diagnostics& diag, Node& root) {
    Checker ck{diag};
    ck.walk(root, /*in_switch=*/false, &root, /*switch_body=*/false);
}
