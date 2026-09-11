#include "parser/rules/all.h"
#include "parser/rule_helpers.h"

using namespace rules;

namespace {

// The spellings a typedef-name cast type can take. The `*` / `&` arms
// below keep the bare NameRef they have always accepted; the SIGN arm
// (#1472) takes all three, because
// `(char_traits<char16_t>::int_type)-1` — std/string:191's `eof()` —
// is the shape that brought it.
//
// It is not enough that the node LOOKS like a type name: the Ambiguous
// this file builds is collapsed by `try_resolve_cast_ambig`
// (resolver.cpp) through `path_of`, and an Ambiguous `path_of` cannot
// spell is never collapsed at all — it reaches the lowerer as
// `Placeholder "unsupported expression kind: Ambiguous"`. So the gate
// is `path_of`'s own shape, mirrored: a NameRef, a QualifiedName of
// NameRefs, or a TemplateId over either. `(W<int>::A)-1` — a qualified
// name whose QUALIFIER is a template-id — is deliberately left to the
// pre-existing (also broken) path rather than turned into an
// unresolvable Ambiguous; naming a type through an instance's scope is
// a lookup gap of its own.
bool is_named_type_spelling(const Node& n) {
    if (n.kind == NodeKind::NameRef) return true;
    if (n.kind == NodeKind::QualifiedName) {
        if (n.children.empty()) return false;
        for (const auto& c : n.children) {
            if (!c || c->kind != NodeKind::NameRef) return false;
        }
        return true;
    }
    if (n.kind == NodeKind::TemplateId) {
        return !n.children.empty() && n.children[0]
            && is_named_type_spelling(*n.children[0]);
    }
    return false;
}

// `-` / `+`: the two prefix operators that ALSO have a binary reading,
// exactly like `*` and `&` — so `(N) - x` is the same real ambiguity
// and gets the same two-alternative treatment.
bool is_sign_punct(PunctuatorId pid) {
    return pid == PunctuatorId::Minus || pid == PunctuatorId::Plus;
}

// `~` / `!` / `++` / `--`: prefix operators with NO binary reading. The
// operator is not ambiguous, only the name inside the parens is, so
// these do NOT belong here — `cast-named-primary-ambig` folds
// `( Name ) UnaryOp` into its Ambiguous{cast, paren} once
// `unary-logical-sign` has built the UnaryOp. All this file does for
// them is tell `paren-expr` to hold the group for that one pass (see
// `cast_named_type_defers_to_pending_prefix_operand`).
bool is_unary_only_punct(PunctuatorId pid) {
    return pid == PunctuatorId::Tilde
        || pid == PunctuatorId::LogicalNot
        || pid == PunctuatorId::PlusPlus
        || pid == PunctuatorId::MinusMinus;
}

// The cast operand of `(N) - X` is a cast-expression ([expr.cast]/4),
// so everything binding TIGHTER than the sign belongs INSIDE it. Both
// of our alternatives fold `X` alone and then stand as one Expr, so
// firing while such a tail is still unfolded would mis-associate the
// BINARY reading: `(a)-1*2` would come out `((a)-1)*2`. Defer instead
// — the tail folds in this same pass (binary-op, func-call,
// member-access, subscript all run later) and the rule fires on the
// next one with the whole operand in `rhs`. Same postfix-binds-tighter
// guard `cast-builtin` and `cast-named-primary-ambig` already run,
// widened by the five multiplicative / pointer-to-member operators
// that outrank a sign.
bool sign_operand_tail_pending(const Node& p, std::size_t i) {
    const Node* after = peek(p, i, 3);
    if (!after) return false;
    if (after->kind == NodeKind::ParenGroup
        || after->kind == NodeKind::ParenExpr
        || after->kind == NodeKind::BracketGroup) {
        return true;
    }
    if (after->kind != NodeKind::TokenPunct) return false;
    switch (after->punct_id) {
        case PunctuatorId::Dot:
        case PunctuatorId::Arrow:
        case PunctuatorId::PlusPlus:
        case PunctuatorId::MinusMinus:
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::DotStar:
        case PunctuatorId::ArrowStar:
            return true;
        default:
            return false;
    }
}

// May a `( Name )` group sitting immediately after `before` be a cast
// prefix? The shared `paren_group_may_start_cast` table, plus the ONE
// keyword this arm adds to it.
//
// `case (T)-1:` — after `case` a ParenGroup can be nothing BUT a
// parenthesised constant or a cast type, which is exactly the two
// readings this rule builds, so the Ambiguous decides it. The BUILTIN
// spelling (`case (unsigned char)-1:`) already works — `cast-builtin`
// skips the table for a pure builtin — so this only closes the NAMED
// half of the same position. The widening is kept LOCAL to the sign arm
// rather than put in the shared table, which `cast-builtin`,
// `cast-named-primary-ambig` and `brace-construct-expr` also read.
bool sign_group_left_context_ok(const Node* before) {
    if (before && before->kind == NodeKind::TokenKw
        && before->keyword_id == KeywordId::Case) {
        return true;
    }
    return paren_group_may_start_cast(before);
}

// The shape both new arms share: a `( Name )` ParenGroup sitting in a
// cast POSITION, followed by a prefix operator and an expression. The
// left-context gate is `sign_group_left_context_ok` — the shared
// `paren_group_may_start_cast` table, which already refuses a condition's
// parens (`while (x) -y;`, `if (p) ++n;`), a `sizeof` / `alignof`
// operand, a named cast's `>` and any already-folded type node to our
// left. The `*` / `&` arms are deliberately NOT routed through it:
// they keep the hand-rolled guards they were landed with.
//
// `allow_pending_operand` is the paren-expr-only widening: in
// `(T)-(x)` the operand is a ParenGroup that only BECOMES an
// expression when paren-expr lifts it — at a DIFFERENT position, so
// the deferral of OUR group still clears on the next pass. The rule
// itself never takes that form (it would fold a half-built operand).
bool named_type_group_before_prefix(const Node& p, std::size_t i,
                                    bool (*op_ok)(PunctuatorId),
                                    bool allow_pending_operand = false) {
    const Node* lhs = peek(p, i);
    if (!lhs || lhs->kind != NodeKind::ParenGroup) return false;
    if (lhs->children.size() != 1 || !lhs->children[0]) return false;
    if (!is_named_type_spelling(*lhs->children[0])) return false;
    const Node* op = peek(p, i, 1);
    if (!op || op->kind != NodeKind::TokenPunct) return false;
    if (!op_ok(op->punct_id)) return false;
    const Node* rhs = peek(p, i, 2);
    if (!rhs) return false;
    if (!is_expr_kind(rhs->kind)) {
        if (!allow_pending_operand) return false;
        if (rhs->kind != NodeKind::ParenGroup) return false;
        if (rhs->children.size() != 1 || !rhs->children[0]) return false;
        const Node& inner = *rhs->children[0];
        // Only the shapes that are GUARANTEED to fold into an
        // expression next pass — a parenthesised value (paren-expr) or
        // a nested cast type (cast-builtin /
        // cast-named-primary-ambig). Anything else keeps today's
        // behaviour rather than stalling the group forever.
        if (!is_expr_kind(inner.kind) && !is_type_kind(inner.kind)
            && !is_named_type_spelling(inner)) {
            return false;
        }
    }
    if (i > 0) {
        const Node* before = peek(p, i, -1);
        if (!sign_group_left_context_ok(before)) return false;
        // `paren_group_may_start_cast`'s ONE permissive arm is a
        // ParenGroup to the left — #1282's nested `(u64)(uint)x`, where
        // the outer group really is a cast type. It is too permissive
        // HERE, because the same silhouette is also every already-folded
        // call / functional cast and every braceless control-flow body:
        //   decltype(a)(a) + a   — our group is the functional cast's
        //                          ARGUMENT LIST (#697)
        //   if (a) (x) + 1;      — our group is the BODY statement's own
        //                          operand, the condition is to the left
        //                          (#1015 / #1055)
        // Both parse correctly today and neither is a cast, so refuse
        // the arm outright. The cost is a double named cast
        // (`(A)(B)-1`), which keeps its pre-existing behaviour.
        if (before && before->kind == NodeKind::ParenGroup) return false;
    }
    return true;
}

// The LEFT-context refusal, and the one real limit of the sign arm.
//
// Both alternatives are built as ONE node starting at our ParenGroup,
// so whatever precedes it binds to that node AS A WHOLE. That is right
// only while the operator to our left binds LOOSER than the sign we
// claim (`x == (T)-1`, `x << (T)-1`, `x & (T)-1`, `x = (T)-1`,
// `return (T)-1`, `f(a, (T)-1)`): then folding ours first is correct
// under BOTH readings. Two families make it wrong, and both must be
// refused:
//
//  (1) a BINARY operator at least as tight as a sign, with a live left
//      operand. The value reading is left-associative and its left
//      operand is not ours to fold: `(a)-(b)-1` is `((a)-(b))-1`, and
//      claiming `(b)-1` as a unit made it `(a)-((b)-1)` (3, not 1).
//  (2) a PREFIX operator. It binds TIGHTER than our sign, so the paren
//      is ITS operand ALONE: `-(a)+n` is `(-a)+n`, `~(a)-1` is
//      `(~a)-1`, `*(p)-1` is `(*p)-1`, `&(a)-1` is `(&a)-1`. Round 1
//      had this BACKWARDS — it read "no live operand to the left of
//      that operator" as "no association to preserve" and FIRED, which
//      silently turned `-(a)+n` from -4 into -14 and `*(p)-1` from 7
//      into 100 on programs the base parses CORRECTLY. `~` and `!`
//      were not even in the switch.
//
// So the two families collapse into one table. `- + * / % .* ->*` are
// refused unconditionally: with a live operand to their left they are
// family (1), without one they are family (2) (or, for `/ % .* ->*`,
// a malformed program either way). `& ++ --` are refused only in their
// PREFIX use, because binary `&` is looser than additive and a postfix
// `++` has already folded by then.
//
// The cost is the mirror sub-case — `x - (T)-1` with `T` a real type —
// which keeps the pre-existing parse (a subtraction of an unresolved
// name) rather than gaining a wrong one; it is the same trade the `*` /
// `&` arms never had to make, because `*` and `&` are associative and
// the mis-association is invisible there.
//
// `group_delta` is the offset from `base` to the ParenGroup, so the
// operator-anchored predicate below can ask the same question.
//
// #1494 — the `*` / `&` arm asks the SAME question with
// `prefix_use_only = true`, and that flag is the ONE datum the two arms
// differ in. Family (1) — a BINARY operator to the left — is a real
// mis-association only when it binds TIGHTER than the operator the arm
// claims. For the sign arm that is `- + * / % .* ->*` (all of them),
// which is why the table refuses them outright. For the `*` / `&` arm
// the claimed operator is already at the multiplicative tier or below:
// `x*(a)*n` and `x&(a)*n` re-associate to the SAME value, `x-(a)*n` and
// `x+(a)*n` are what the arm builds anyway, and — decisively —
// `x*(T)*p` / `x-(T)*p` are VALID CASTS the arm has folded correctly
// since it landed. Refusing them would trade three silently wrong
// values for a broken cast, so the binary use stays claimable and only
// the PREFIX use — family (2), the F1 inversion #1494 is about — is
// refused. `/ % .* ->*` have no prefix form, so with the flag set they
// always find a live operand and never refuse: `x/(a)*n` keeps its
// pre-existing (mis-associated) parse rather than gaining a new defect.
bool sign_left_context_refuses(const Node& p, std::size_t base,
                               long group_delta,
                               bool prefix_use_only = false) {
    const Node* before = peek(p, base, group_delta - 1);
    if (!before || before->kind != NodeKind::TokenPunct) return false;
    switch (before->punct_id) {
        // Always prefix — nothing to the left can make them binary.
        case PunctuatorId::Tilde:
        case PunctuatorId::LogicalNot:
            return true;
        // Binary-at-least-as-tight-as-a-sign when a live operand sits
        // to their left, prefix (tighter still) when none does.
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::DotStar:
        case PunctuatorId::ArrowStar:
            if (!prefix_use_only) return true;
            break;
        // Binary `&` binds LOOSER than additive and a `++` / `--` with
        // an operand to its left is POSTFIX, so those uses are safe;
        // the prefix use is family (2).
        case PunctuatorId::Amp:
        case PunctuatorId::PlusPlus:
        case PunctuatorId::MinusMinus:
            break;
        default:
            return false;
    }
    const Node* left = peek(p, base, group_delta - 2);
    if (!left) return true;
    return !(is_expr_kind(left->kind) || left->kind == NodeKind::ParenGroup
             || left->kind == NodeKind::ParenExpr);
}

// The operators that bind TIGHTER than a cast-expression but LOOSER
// than the postfix ones — the multiplicative tier plus the two
// pointer-to-member ones. They are exactly the tails
// `sign_operand_tail_pending` waits for that come back as a BinaryOp
// ROOT sitting ABOVE our cast operand, and the reason the two readings
// need DIFFERENT operand extents ([expr.cast]/4: a cast operand is a
// cast-expression, so `(T)-x*y` is `((T)(-x))*y`, while the value
// reading `(a)-x*y` is `a-(x*y)`).
bool binds_tighter_than_sign(PunctuatorId pid) {
    switch (pid) {
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::DotStar:
        case PunctuatorId::ArrowStar:
            return true;
        default:
            return false;
    }
}

// The one operand shape neither reading could be built from: a
// deferred tail that came back as a BinaryOp whose ROOT binds LOOSER
// than a sign. The cast reading would need the chain's leftmost leaf
// and the value reading would need the chain RE-ASSOCIATED around our
// own operator — `(a)-f(x)+y` is `((a)-f(x))+y`, not `(a)-(f(x)+y)` —
// and the second is not something a 3-slot rewrite can express.
//
// It is a GUARD, not a fix: I could not construct an input that reaches
// it, and the reason is `binary-op`'s own precedence guard — while our
// `-` sits unfolded to the left, it folds only tails TIGHTER than a
// sign (`--dump-ast` of `(a)-id(b)+c` shows `id(b)` folded and the `+`
// still loose, so the rule fires on `id(b)` alone and the `+` closes
// outside). The guard exists because if that ever changes the failure
// is a SILENTLY mis-associated value, the exact defect round 1 was
// rejected for; refusing instead reverts the group to the base's own
// parse (a paren-expr lift) — loud, never wrong.
bool sign_operand_unusable(const Node* rhs) {
    return rhs && rhs->kind == NodeKind::BinaryOp
        && !binds_tighter_than_sign(rhs->punct_id);
}

// `[ParenGroup{single NameRef}, * | & | - | +, Expr]` → `Ambiguous
// { cast, binop }`. The ambiguity is real: without name lookup we
// can't tell whether the NameRef inside the parens is a type (→ cast
// of a unary expression) or a value (→ a parenthesised left operand of
// a binary `*` / `&` / `-` / `+`). Both interpretations survive as
// fully-formed subtrees, each owning a deep-copy of the shared inputs.
//
// The two arms are gated differently: the original `*` / `&` arm keeps
// its hand-rolled left-context guards and takes a bare NameRef only;
// the `-` / `+` arm (#1472) takes all three named spellings and runs
// the four shared gates above (`named_type_group_before_prefix`,
// `sign_left_context_refuses`, `sign_operand_tail_pending`,
// `sign_operand_unusable`).
//
// Priority: must fire BEFORE `paren-expr` (which would lift the
// ParenGroup{NameRef} into a ParenExpr and commit to the binop
// reading) and BEFORE `unary-prefix` (which would fold `* Expr` into
// a UnaryOp and commit to the cast reading).
class CastUnaryAmbigRule : public Rule {
public:
    std::string_view name() const override { return "cast-unary-ambig"; }
    bool accepts_first_kind(NodeKind k) const override { return k == NodeKind::ParenGroup; }
    bool accepts_second_kind(NodeKind k) const override { return k == NodeKind::TokenPunct; }
    bool accepts_second_punct_id(PunctuatorId pid) const override {
        return pid == PunctuatorId::Star || pid == PunctuatorId::Amp
            || is_sign_punct(pid);
    }
    bool accepts_third_kind(NodeKind k) const override { return is_expr_kind(k); }
    std::size_t lookforward() const override { return 3; }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* lhs = peek(p, i);
        const Node* op = peek(p, i, 1);
        const Node* rhs = peek(p, i, 2);
        if (!lhs || lhs->kind != NodeKind::ParenGroup) return {};
        if (lhs->children.size() != 1) return {};
        if (!lhs->children[0]) return {};
        if (!op || op->kind != NodeKind::TokenPunct) return {};
        if (!rhs || !is_expr_kind(rhs->kind)) return {};

        // #1472 — the SIGN arm (`(N) - x` / `(N) + x`). It reuses the
        // two-alternative body below verbatim (the construction is
        // operator-agnostic) but carries its own gates: the shared
        // `paren_group_may_start_cast` left-context table and the
        // tighter-tail deferral. Before it, a NAMED cast type in front
        // of a signed operand had no rule at all — `paren-expr` lifted
        // `(int_type)` to a value and `binary-op` read `(int_type) - 1`
        // as a subtraction of an unresolved name, which lowered to
        // `Placeholder "ambiguous or unresolved name"` and TRAPPED at
        // run time. `(int)-1` was immune only because a ParenGroup
        // holding a BuiltinType is not an expression, so paren-expr
        // never touched it and `unary-logical-sign` + `cast-builtin`
        // did the job.
        if (is_sign_punct(op->punct_id)) {
            if (!named_type_group_before_prefix(p, i, is_sign_punct)) {
                return {};
            }
            if (sign_left_context_refuses(p, i, 0)) return {};
            if (sign_operand_tail_pending(p, i)) return {};
            if (sign_operand_unusable(rhs)) return {};
            return build(p, i, *lhs, *op, *rhs);
        }

        if (op->punct_id != PunctuatorId::Star
            && op->punct_id != PunctuatorId::Amp) return {};
        if (lhs->children[0]->kind != NodeKind::NameRef) return {};
        // #1494 — the F1 inversion, unfixed here until now: a PREFIX
        // operator immediately LEFT of the group binds tighter than the
        // `*` / `&` this arm would claim, so `(p)` is ITS operand alone
        // and there is nothing here to fold. The arm fired anyway and
        // produced SILENTLY WRONG VALUES on programs the base parses
        // correctly — `~(a)*n` −19 for clang's −20, `~(a)&n` 255 for 2,
        // `-(a)&n` 0 for 2, `!(a)*n` — and a TRAP on `*(q)*n` (a
        // prefix deref left of the group: `Ambiguous` swallowed `(q)*n`
        // and the deref got a non-pointer), `++(a)*n`, `--(a)*n`.
        // Refusing reverts the group to the base's own parse: paren-expr
        // lifts it on this same pass and `unary-prefix` / `binary-op`
        // fold the correct association. Same table as the #1472 sign
        // arm, one function, prefix use only — see the comment there.
        //
        // ROUND 2 ([expr.cast]/4): the refusal kills only ONE
        // ALTERNATIVE, not the rule. A prefix operator invalidates the
        // VALUE reading as this rule can build it, but the CAST
        // reading is untouched — `~(T)*q` IS `~((T)(*q))`, and a
        // blanket refusal here lifted `(T)` to a ParenExpr and trapped
        // with `ambiguous or unresolved name: T`. So both alternatives
        // are still built and the node is STAMPED
        // `ambig_prefix_left`; resolver.cpp's walk rotates the prefix
        // INTO the binary node when the name turns out to be a value
        // (`UnaryOp(~, BinaryOp(*, (a), n))` → `BinaryOp(*,
        // UnaryOp(~, (a)), n)`), which is the association the rule's
        // own 3-slot window cannot express.
        const bool prefix_left =
            sign_left_context_refuses(p, i, 0, /*prefix_use_only=*/true);
        // `name (args) * x` — the leading `(args)` is a call's arg
        // list, not a cast-of-unary parens. Defer so func-call folds
        // first; the resulting CallExpr then participates as the
        // left operand of a regular `BinaryOp *` chain. Surfaces in
        // `<cmath>`-style bodies via `(int)(f(n) * 100)` — without
        // this defer, the inner `(n) * 100` got eaten as an
        // Ambiguous {CastExpr | BinaryOp} chain and `f` stranded.
        //
        // The same holds for every other already-folded type shape to
        // our left, not just a bare NameRef: in `int(y) * 10` and
        // `W<int>(k) * 4` the parens are the argument list of a
        // functional cast / ctor call, so `(y)` is already spoken for.
        // Claiming it here stranded the type and left the whole
        // statement unfolded — the trailing-`*` half of #701, where a
        // cast whose LEFT context the functional-cast gate already
        // accepts still died on what followed it.
        // (The `decltype(a)(y) * 10` spelling is NOT covered: at the
        // time this rule runs the decltype is still `TokenKw` +
        // `ParenGroup`, so our look-behind sees a ParenGroup, not a
        // type. That is a rule-ordering gap of its own.)
        if (i > 0) {
            const Node* before = peek(p, i, -1);
            if (before && is_type_kind(before->kind)) {
                return {};
            }
            // `if (p) *p = 1;` — the leading `(p)` is a control-flow
            // statement's CONDITION, not an operand, so nothing to its
            // right can be a cast/multiply partner of it. Claiming it
            // here left `TokenKw(if)` stranded next to an `Ambiguous`,
            // the if-statement rule never saw `if ( cond ) stmt`, and
            // the unfolded keyword lowered to a Placeholder that
            // trapped at run time (#1015; blocked the `scopes` rung,
            // #1014). Only the keywords whose parens introduce a
            // condition qualify: `return (a) * b` and `case (a) * b:`
            // ARE multiplies and must keep folding.
            //
            // The walk-back lives in `condition_keyword_before`
            // (rule_helpers.h) — the SAME table and the same skip set
            // expr-stmt and unary-prefix use (#1017): `if constexpr
            // (p) *p = 1;` and an attribute-carrying `[[likely]] if
            // (p) …` put nodes between the keyword and our ParenGroup.
            if (condition_keyword_before(p, i, -1)) return {};
            // `static_cast<T> (f) & x` — the leading `(f)` is the
            // named-cast's arg wrapper, not a cast-of-unary parens.
            // The trailing `>` (slot i-1) belongs to the named-cast's
            // bracket pair; deferring lets named-cast claim the
            // ParenGroup as its arg and the `& x` then participates
            // as the right operand of a regular `BinaryOp &` chain
            // (or `*`). CB-133.
            if (is_punct(before, PunctuatorId::Greater)) {
                // Walk back over a balanced `< … >` looking for a
                // named-cast keyword (`static_cast` / `dynamic_cast`
                // / `const_cast` / `reinterpret_cast`). Only those
                // four exist with this exact `kw < T > (arg)` shape.
                //
                // #660 — the walk MUST use the tombstone-skipping
                // 3-arg `peek`. A multi-word cast target folds N type
                // keywords into ONE `BuiltinType` and leaves N-1
                // tombstones behind until end-of-step compaction; with
                // raw-index peeks the walk hit a null, bailed, and the
                // guard silently stopped applying — so
                // `static_cast<unsigned long long>(sv) & m` ate the
                // named-cast's arg wrapper while the single-word
                // `static_cast<unsigned>(sv) & m` (no tombstones)
                // folded fine.
                std::size_t depth = 1;
                long back = 1;  // slot i-1 is the `>` already counted
                while (depth > 0) {
                    ++back;
                    const Node* tk = peek(p, i, -back);
                    if (!tk) break;
                    if (is_punct(tk, PunctuatorId::Greater)) {
                        ++depth;
                    } else if (is_punct(tk, PunctuatorId::Less)) {
                        --depth;
                    }
                }
                if (depth == 0) {
                    const Node* kw = peek(p, i, -(back + 1));
                    if (kw && kw->kind == NodeKind::TokenKw
                        && (kw->keyword_id == KeywordId::StaticCast
                            || kw->keyword_id == KeywordId::DynamicCast
                            || kw->keyword_id == KeywordId::ConstCast
                            || kw->keyword_id
                                == KeywordId::ReinterpretCast)) {
                        return {};
                    }
                }
            }
        }

        return build(p, i, *lhs, *op, *rhs, prefix_left);
    }

private:
    // The CAST alternative, with the operand extent [expr.cast]/4 gives
    // it: a cast-expression, i.e. the sign and ONE unary-expression.
    //
    // When `sign_operand_tail_pending` deferred for a multiplicative /
    // pointer-to-member tail, `rhs` comes back as the WHOLE folded
    // chain, which is the extent the VALUE reading needs — `(a)-x*y` is
    // `a-(x*y)`. The cast reading needs the other one: the chain closes
    // OVER the cast, `(T)-x*y` is `((T)(-x))*y`. So the chain is
    // deep-copied and its LEFTMOST leaf — the only part that is a
    // unary-expression — is what the CastExpr wraps; everything above
    // it stays where the parser put it. `sign_operand_unusable` has
    // already refused any chain whose ROOT binds looser than the sign,
    // so the descent below can only ever walk tighter-than-sign nodes
    // and the two alternatives always cover the same token span.
    //
    // With no tail (`(T)-1`, and every `*` / `&` firing) the loop makes
    // no hop and this is the original one-node construction verbatim.
    // resolver.cpp's `cast_ambig_inner_name` follows the same left
    // spine to find the CastExpr it reads the name from.
    static NodePtr build_cast_alt(const Node& lhs, const Node& inner,
                                  const Node& op, const Node& rhs) {
        NodePtr chain = deep_copy(rhs);
        NodePtr* slot = &chain;
        while ((*slot)->kind == NodeKind::BinaryOp
               && binds_tighter_than_sign((*slot)->punct_id)
               && (*slot)->children.size() == 2 && (*slot)->children[0]) {
            slot = &(*slot)->children[0];
        }
        auto cast = fresh(NodeKind::CastExpr, lhs, **slot);
        cast->children.push_back(deep_copy(inner));
        auto unary = fresh(NodeKind::UnaryOp, op, **slot);
        unary->punct_id = op.punct_id;
        unary->children.push_back(std::move(*slot));
        cast->children.push_back(std::move(unary));
        *slot = std::move(cast);
        return chain;
    }

    // The two readings, as one Ambiguous. Operator-agnostic: the `*` /
    // `&` arm and the #1472 sign arm build the identical shape, and
    // `try_resolve_cast_ambig` (resolver.cpp) collapses it by looking
    // the inner name up — type → the cast, value → the binary op.
    static RuleResult build(Node& p, std::size_t i, const Node& lhs,
                            const Node& op, const Node& rhs,
                            bool prefix_left = false) {
        const Node& inner = *lhs.children[0];

        // Alt 1 — cast: CastExpr(NameRef, UnaryOp(op, Expr)), with the
        // cast owning only a CAST-EXPRESSION's worth of operand.
        auto cast = build_cast_alt(lhs, inner, op, rhs);

        // Alt 2 — binary: BinaryOp(op, ParenExpr(NameRef), Expr).
        auto bin = fresh(NodeKind::BinaryOp, lhs, rhs);
        bin->punct_id = op.punct_id;
        auto paren = fresh(NodeKind::ParenExpr, lhs, lhs);
        paren->children.push_back(deep_copy(inner));
        bin->children.push_back(std::move(paren));
        bin->children.push_back(deep_copy(rhs));

        auto rep = fresh(NodeKind::Ambiguous, lhs, rhs);
        // #1494 — "the VALUE alternative is mis-associated as built";
        // see the stamp's comment in ast.h and the rotation in
        // resolver.cpp's `walk`.
        rep->ambig_prefix_left = prefix_left;
        rep->children.push_back(std::move(cast));
        rep->children.push_back(std::move(bin));
        return {index_alive_offset(p, i, 2) + 1 - i, std::move(rep)};
    }
};

}  // namespace

RulePtr make_cast_unary_ambig_rule() { return std::make_unique<CastUnaryAmbigRule>(); }

// #1472 — the cross-rule query `paren-expr` asks before lifting.
//
// `paren-expr` (295) outranks EVERY rule that can fold a prefix
// operator: `unary-logical-sign` is 314 and `binary-op` 424. So for a
// `( Name )` cast type in front of a prefix operator the lift always
// won the race, and it is TERMINAL — a ParenExpr is an Expr, the cast
// rules only ever match an unlifted ParenGroup, and the cast reading
// is gone for good. Two families died that way:
//
//   (T)-1 / (T)+1   — `binary-op` then read a SUBTRACTION of the
//                     lifted name, so `T` lowered as a value:
//                     `Placeholder "ambiguous or unresolved name: T"`,
//                     a run-time trap. std/string:191's
//                     `char_traits<char8_t>::eof() { return
//                     (int_type)-1; }` is the shape that surfaced it.
//   (T)~x / (T)!x   — `unary-logical-sign` then DECLINED (its "no Expr
//   (T)++x / (T)--x   to the left" test saw the fresh ParenExpr), so
//                     the operator never folded at all and the whole
//                     STATEMENT reached the lowerer as loose tokens
//                     (`unsupported statement kind: TokenKw`).
//
// The deferral is one pass and always clears: for a sign the rule
// above fires on the very next scan; for the unary-only four,
// `unary-logical-sign` folds the operand in THIS pass (its left
// neighbour is still a ParenGroup, not an Expr) and
// `cast-named-primary-ambig` claims `( Name ) UnaryOp` on the next.
// Neither can start until the group is still there to claim.
//
// Every refusal the SIGN arm makes on the left context or on the
// operand SHAPE is mirrored here: what that rule will never claim, this
// must never hold back, or the group stalls unlifted forever.
// `sign_operand_tail_pending` is deliberately NOT mirrored — that one
// is a "not YET", and holding through it is the whole point.
bool cast_named_type_defers_to_pending_prefix_operand(const Node& p,
                                                      std::size_t i) {
    if (named_type_group_before_prefix(p, i, is_sign_punct, true)
        && !sign_left_context_refuses(p, i, 0)
        && !sign_operand_unusable(peek(p, i, 2))) {
        return true;
    }
    return named_type_group_before_prefix(p, i, is_unary_only_punct, true);
}

// #1472 — the cross-rule query `unary-logical-sign` asks before folding
// a prefix `-` / `+`.
//
// Holding the ParenGroup (above) opens a window that did not exist
// before: with no ParenExpr to its left, `unary-logical-sign` now sees
// a foldable `- 1` and takes it — and a UnaryOp is TERMINAL for the
// binary reading, so `(a)-1*2` came out as
// `Ambiguous{(a)(-1), (a)} * 2` and the value reading lost its
// association (9-1*2 = 7 evaluated as (9-1)*2 = 16).
//
// So while the ParenGroup is ours, the sign is ours: decline here and
// `cast-unary-ambig` claims operator and operand TOGETHER on the next
// pass, once the tighter tail it defers on has folded. The two
// predicates are the same test anchored one slot apart, so whatever
// this holds back, that rule takes — and if the group ever stops being
// a cast prefix (`paren-expr` lifts it), this stops holding.
//
// The unary-ONLY four (`~` `!` `++` `--`) are deliberately absent: they
// bind tighter than every binary operator, so there is no association
// to lose, and folding them is exactly how THEIR deferral clears.
bool prefix_sign_defers_to_pending_named_cast(const Node& p,
                                              std::size_t i) {
    const Node* op = peek(p, i);
    if (!op || op->kind != NodeKind::TokenPunct) return false;
    if (!is_sign_punct(op->punct_id)) return false;
    const Node* lhs = peek(p, i, -1);
    if (!lhs || lhs->kind != NodeKind::ParenGroup) return false;
    if (lhs->children.size() != 1 || !lhs->children[0]) return false;
    if (!is_named_type_spelling(*lhs->children[0])) return false;
    const Node* rhs = peek(p, i, 1);
    if (!rhs || !is_expr_kind(rhs->kind)) return false;
    const Node* before = peek(p, i, -2);
    // The same refusals the rule applies, one slot further back —
    // whatever it will not claim, this must not hold back.
    if (before && before->kind == NodeKind::ParenGroup) return false;
    if (sign_left_context_refuses(p, i, -1)) return false;
    if (sign_operand_unusable(rhs)) return false;
    return sign_group_left_context_ok(before);
}
