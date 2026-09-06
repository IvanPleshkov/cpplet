# Rule logic extraction (`*_logic::try_match`)

Most rules in this directory follow a uniform two-layer shape:

1. **Pure detection + builder** in a `<rule_name>_logic::try_match`
   namespace function.
2. **Rule subclass wrapper** that the dispatcher calls; it forwards
   to `try_match` and adapts the return.

This pattern is a deliberate architectural decision documented in
[`docs/parser/hybrid-parser.md`](../../../docs/parser/hybrid-parser.md).
Short version: extracted logic can be called from BOTH the
rule-engine dispatcher AND a future hand-written recursive-descent
skeleton parser, without code duplication.

---

## Contract

A rule's `*_logic::try_match(Node& p, std::size_t i)` returns
`std::optional<Match>` where `Match` carries at minimum:

```cpp
struct Match {
    NodePtr     node;     // the produced AST node
    std::size_t consumed; // raw children consumed (including
                          // tombstones in between alive positions)
};
```

Some rules extend `Match` with extra fields. Notable example:

- `template_param_list_logic::Match` adds `NodePtr trailing` — the
  outer `>` token produced when a closing `>>` digraph is split.
  The wrapper threads it into `RuleResult::trailing` for the
  dispatcher; a skeleton caller handles it directly.

### Mutation semantics

On a **successful** match (`Match` returned):
- Children at the matched range are **moved out** of
  `p.children[…]` into the result node's `children` (and any
  `trailing` field). The caller MUST treat them as consumed and
  not access them again.
- The dispatcher's firing path subsequently tombstones the slots
  via `erase_tomb_range(i + 1, i + consumed)`.
- Because that erase is BY INDEX, `consumed` is a RAW span while
  every matcher helper (`peek(p, i, k)`, `index_alive_offset`)
  counts ALIVE siblings. A rule that matched over N alive siblings
  must convert with `rules::raw_span(p, i, N)` (rule_helpers.h)
  before returning; a literal N erases a live neighbour and leaves
  one of the rule's own inputs alive with its children moved out
  (#1191's infinite hang, #1209).

On a **failed** match (`nullopt` returned):
- `p.children[…]` is left in its original state. The function is
  allowed to read but not move-from. Read-only operations are
  encouraged via `peek(p, i)` / `peek(p, i, +k)` / `is_kw(node, kw)`
  / `is_punct(node, pid)`.

### Allowed dependencies

`try_match` may only depend on:
- `Node` and `NodePtr` from [`parser/ast.h`](../ast.h).
- Static helpers from [`parser/rule_helpers.h`](../rule_helpers.h):
  `peek`, `peek_prev_alive`, `peek_next_alive`,
  `index_alive_offset`, `is_kw`, `is_punct`, `is_type_kind`,
  `is_expr_kind`, `is_stmt_kind`, `is_sequence_kind`,
  `is_decl_scope_kind`, `is_func_param_paren`,
  `at_member_decl_start`, `fresh`, `take_param_list_from`,
  `absorb_exception_spec`, `op_precedence`.
- Standard library: `<optional>`, `<vector>`, `<memory>` for
  internal staging.

It **must NOT** depend on:
- `TreeRewriter` / dispatcher state (`scan_pos`, `dirty_windows`,
  `restart_to`, `caring_pairs_`, `min_higher_prio_for_kind_`).
- The `Rule` virtual interface from [`parser/rule.h`](../rule.h).
  That layer belongs to the wrapper.

This separation is what enables external (non-dispatcher) callers
like a hand-written skeleton parser to invoke `try_match` directly.

---

## Wrapper template

The dispatcher-facing wrapper is a thin pass-through:

```cpp
class FooRule : public Rule {
public:
    std::string_view name() const override { return "foo"; }
    // accepts_*_kind / accepts_*_punct_id / accepts_*_keyword_id /
    // accepts_parent_kind / lookforward / produces_raw_container —
    // dispatcher-only filters, declared on the wrapper.
    bool accepts_first_kind(NodeKind k) const override { … }
    std::size_t lookforward() const override { return … ; }

    RuleResult apply(Node& p, std::size_t i) const override {
        if (auto m = foo_logic::try_match(p, i)) {
            RuleResult r;
            r.consumed    = m->consumed;
            r.replacement = std::move(m->node);
            // Extension fields (trailing, trailing_extra) propagate
            // here too when the logic uses them.
            return r;
        }
        return {};
    }
};
```

The wrapper carries the dispatcher's **filtering hints** (which
positions are eligible, how far to look-ahead). These stay on the
wrapper because they're consumed by the dispatcher's bitmap
pre-filter — they don't affect `try_match`'s correctness, only
which positions the dispatcher invokes it at. A skeleton parser
that uses `try_match` directly relies on its own dispatch logic
and ignores these hints.

---

## Rules currently extracted

12 rules across 10 files. See
[`docs/parser/hybrid-parser.md`](../../../docs/parser/hybrid-parser.md)
for the full table and per-rule line-count comparison.

- `func_def.cpp` → `func_def_logic`
- `func_decl.cpp` → `func_decl_logic`
- `class_decl.cpp` → `class_decl_logic`
- `ctor_def.cpp` → `ctor_def_logic`
- `ctor_decl.cpp` → `ctor_decl_logic`
- `namespace_decl.cpp` → `namespace_decl_logic`
- `enum_decl.cpp` → `enum_decl_logic`
- `requires_expr.cpp` → `requires_expr_logic`
- `template_decl.cpp` → `template_param_list_logic` + `template_decl_logic`
- `try_catch.cpp` → `catch_clause_logic` + `try_stmt_logic` + `throw_expr_logic`

Rules **not yet extracted** still follow the legacy single-class
pattern. They're functionally equivalent — extraction is purely an
opt-in refactoring per the cost/benefit analysis in
`hybrid-parser.md`.

---

## When to extract a new rule

Two triggers:

1. **The rule is large** (>50 lines of `apply` body). Extraction's
   contract-documentation overhead amortizes well at this size.

2. **You're touching it for another reason** anyway. Mechanical
   refactoring at the same time costs ~5-10 minutes per rule.

For trivial rules (single check + single replacement, ≤20 lines)
extraction is **not worth it**. The wrapper overhead dominates the
already-tiny body.

When in doubt: leave it. The pilot validated the pattern on the
hot cases; the remainder can be done lazily as needed.
