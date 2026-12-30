#include "parser/angle_disambig.h"

#include "parser/rule_helpers.h"

#include <algorithm>

namespace angle {

namespace {

using rules::is_punct;
using rules::peek;
using rules::peek_next_alive;
using rules::peek_prev_alive;

// Punctuators after which a `(` can only open a parenthesised OPERAND —
// never a call's argument list, because a callee is an expression and
// none of these can end one. Deliberately an allowlist: `>` / `>>` are
// left out (they close an unfolded template-id, and `f<int>(1, 2)` IS a
// call), as are the member-access and postfix tokens.
bool operand_follows(PunctuatorId id) {
    switch (id) {
        case PunctuatorId::Question:
        case PunctuatorId::Colon:
        case PunctuatorId::Plus:
        case PunctuatorId::Minus:
        case PunctuatorId::Star:
        case PunctuatorId::Slash:
        case PunctuatorId::Percent:
        case PunctuatorId::Assign:
        case PunctuatorId::PlusAssign:
        case PunctuatorId::MinusAssign:
        case PunctuatorId::StarAssign:
        case PunctuatorId::SlashAssign:
        case PunctuatorId::PercentAssign:
        case PunctuatorId::AmpAssign:
        case PunctuatorId::PipeAssign:
        case PunctuatorId::CaretAssign:
        case PunctuatorId::LeftShiftAssign:
        case PunctuatorId::RightShiftAssign:
        case PunctuatorId::Amp:
        case PunctuatorId::Pipe:
        case PunctuatorId::Caret:
        case PunctuatorId::Tilde:
        case PunctuatorId::LeftShift:
        case PunctuatorId::Equal:
        case PunctuatorId::NotEqual:
        case PunctuatorId::Less:
        case PunctuatorId::LessEqual:
        case PunctuatorId::GreaterEqual:
        case PunctuatorId::Spaceship:
        case PunctuatorId::LogicalNot:
        case PunctuatorId::LogicalAnd:
        case PunctuatorId::LogicalOr:
        case PunctuatorId::LessOperator:
        case PunctuatorId::GreaterOperator:
        case PunctuatorId::RightShiftOperator:
            return true;
        default:
            return false;
    }
}

bool is_literal_operand(const Node& n) {
    switch (n.kind) {
        case NodeKind::IntegerLit: case NodeKind::FloatLit:
        case NodeKind::CharLit: case NodeKind::StringLit:
        case NodeKind::BoolLit: case NodeKind::NullPtrLit:
        case NodeKind::ThisExpr:
            return true;
        default:
            return false;
    }
}

bool at_boundary(const Node* x, Boundary b) {
    if (b == Boundary::None) return false;
    if (is_punct(x, PunctuatorId::Semicolon)) return true;
    if (is_punct(x, PunctuatorId::LeftBrace)) return true;
    return b == Boundary::FullStmt
        && is_punct(x, PunctuatorId::RightBrace);
}

}  // namespace

Match match_forward(const Node& p, std::size_t lt_idx,
                    const FwdPolicy& pol) {
    Match m;
    if (lt_idx == static_cast<std::size_t>(-1)) return m;
    int depth = 1;
    // `?` still without their `:`. A `>` there is an operator of the middle
    // operand: in `i < 8 ? a > (b) : c` nothing closes the `<`.
    int conditionals = 0;
    for (std::size_t k = lt_idx + 1; k < p.children.size(); ++k) {
        const Node* x = peek(p, k);
        if (!x) continue;  // tombstone from a prior firing
        if (depth == 1 && is_punct(x, PunctuatorId::Question)) ++conditionals;
        else if (depth == 1 && conditionals > 0 && is_punct(x, PunctuatorId::Colon)) --conditionals;
        if (is_punct(x, PunctuatorId::Less)) {
            ++depth;
        } else if (depth == 1 && conditionals > 0 && !rules::closes_list(x)
                   && (is_punct(x, PunctuatorId::Greater) || is_punct(x, PunctuatorId::RightShift))) {
            return m;
        } else if (is_punct(x, PunctuatorId::Greater)) {
            if (--depth == 0) {
                m.matched = true;
                m.close_idx = k;
                return m;
            }
        } else if (is_punct(x, PunctuatorId::RightShift)) {
            depth -= 2;
            if (depth <= 0) {
                switch (pol.shift) {
                    case Shift::Split:
                        m.matched = true;
                        m.close_idx = k;
                        m.split_close = (depth < 0);
                        return m;
                    case Shift::Close:
                        m.matched = true;
                        m.close_idx = k;
                        return m;
                    default:  // Shift::Abandon
                        return m;
                }
            }
        } else if (is_punct(x, PunctuatorId::Comma)) {
            if (depth == 1) m.saw_top_comma = true;
        } else if (at_boundary(x, pol.boundary)) {
            return m;
        }
    }
    return m;
}

Enclosing find_enclosing_angle(const Node& p, std::size_t from,
                               const BackPolicy& pol) {
    Enclosing r;
    int depth = pol.start_depth;
    // start_depth > 0 means we walked left off a `>` and are hunting
    // ITS partner, so reaching depth 0 IS the hit. start_depth == 0
    // means we want a `<` that nothing matched, i.e. one seen while
    // the pending-`>` count is already 0.
    const bool stop_on_match = pol.start_depth > 0;

    auto record = [&](std::size_t k, const Node* head_raw_prev,
                      const Node* head_alive_prev) {
        r.found = true;
        r.lt_idx = k;
        switch (pol.head) {
            case HeadLookup::None:  r.head = nullptr; break;
            case HeadLookup::Raw:   r.head = head_raw_prev; break;
            case HeadLookup::Alive: r.head = head_alive_prev; break;
        }
    };

    if (pol.step == Step::Raw) {
        for (long k = static_cast<long>(from) - 1; k >= 0; --k) {
            const std::size_t idx = static_cast<std::size_t>(k);
            const Node* x = peek(p, idx);
            if (!x) continue;
            if (at_boundary(x, pol.boundary)) break;
            if (is_punct(x, PunctuatorId::Greater)) {
                ++depth;
                continue;
            }
            if (is_punct(x, PunctuatorId::RightShift)) {
                if (pol.shift == Shift::Count) depth += 2;
                continue;  // Shift::Ignore — see POLICY note, table B
            }
            if (is_punct(x, PunctuatorId::Less)) {
                if (depth > 0) {
                    --depth;
                    if (!(stop_on_match && depth == 0)) continue;
                }
                record(idx, idx > 0 ? peek(p, idx - 1) : nullptr,
                       peek_prev_alive(p, idx));
                return r;
            }
        }
        return r;
    }

    // Step::PrevAlive — binary-op's closer walk. The counter is a raw
    // index but every read goes through the alive-relative peek, so a
    // tombstone makes the same node show up twice.
    for (std::size_t k = from; k > 0; --k) {
        const Node* x = peek(p, k, -1);
        if (!x) continue;
        if (at_boundary(x, pol.boundary)) break;
        if (is_punct(x, PunctuatorId::Greater)) {
            ++depth;
            continue;
        }
        if (is_punct(x, PunctuatorId::RightShift)) {
            if (pol.shift == Shift::Count) depth += 2;
            continue;
        }
        if (is_punct(x, PunctuatorId::Less)) {
            if (depth > 0) {
                --depth;
                if (!(stop_on_match && depth == 0)) continue;
            }
            const Node* prev = (k >= 2) ? peek(p, k - 1, -1) : nullptr;
            record(k, prev, prev);
            return r;
        }
    }
    return r;
}

bool head_matches(const Node* head, const HeadMask& mask) {
    if (!head) return false;
    switch (head->kind) {
        case NodeKind::NameRef:       return mask.name_ref;
        case NodeKind::QualifiedName: return mask.qualified_name;
        case NodeKind::TemplateId:    return mask.template_id;
        case NodeKind::SpliceExpr:    return mask.splice_expr;
        case NodeKind::TokenKw:
            if (mask.template_kw
                && head->keyword_id == KeywordId::Template) {
                return true;
            }
            if (mask.named_cast_kw
                && (head->keyword_id == KeywordId::StaticCast
                     || head->keyword_id == KeywordId::DynamicCast
                     || head->keyword_id == KeywordId::ConstCast
                     || head->keyword_id == KeywordId::ReinterpretCast)) {
                return true;
            }
            return false;
        default:                      return false;
    }
}

bool in_expression_paren(const Node& p) {
    return p.kind == NodeKind::ParenGroup && !p.is_pack;
}

bool comma_is_call_separator(const Node& p, std::size_t close_idx) {
    if (rules::closes_list(p.children[close_idx].get())) return false;
    const Node* after = peek_next_alive(p, close_idx + 1);
    // #3215 — `(a < b, a > 0)`: no declarator is a literal, so the `>`
    // compares in any container.
    if (after && is_literal_operand(*after)
        && is_punct(p.children[close_idx].get(), PunctuatorId::Greater)) {
        return true;
    }
    // The braces of an initializer-list hold no declaration either (#918).
    if (!in_expression_paren(p) && !rules::block_proves_no_declaration(p)) return false;
    return after
        && (after->kind == NodeKind::NameRef
             || after->kind == NodeKind::QualifiedName);
}

namespace {

// Can every slot of the group be a parameter? Not one with a literal, a
// parenthesised or computed operand, or an arithmetic operator outside a
// template-argument list and a default argument: `int x(a < b | c > d, 5)`,
// `(a < b | c > d + 1)`, `(a < b | c > d == e)`.
bool slots_may_be_parameters(const Node& p) {
    bool in_default = false;
    for (std::size_t k = 0; k < p.children.size(); ++k) {
        const Node* n = p.children[k].get();
        if (!n) continue;
        if (is_punct(n, PunctuatorId::Comma)) {
            in_default = false;
            continue;
        }
        if (in_default) continue;
        if (is_punct(n, PunctuatorId::Assign)) {
            in_default = true;
            continue;
        }
        if (is_punct(n, PunctuatorId::Less)) {
            const Match m = match_forward(p, k, kFwdExpressionAngle);
            if (!m.matched) return false;
            k = m.close_idx;
            continue;
        }
        if (is_literal_operand(*n)) return false;
        switch (n->kind) {
            case NodeKind::BinaryOp: case NodeKind::TernaryExpr:
            case NodeKind::ParenExpr:
                return false;
            case NodeKind::TokenPunct:
                switch (n->punct_id) {
                    case PunctuatorId::Star: case PunctuatorId::Amp:
                    case PunctuatorId::LogicalAnd:
                    case PunctuatorId::Ellipsis:
                    case PunctuatorId::ScopeResolution:
                        break;
                    default:
                        return false;
                }
                break;
            default:
                break;
        }
    }
    return true;
}

// `closes_two`: the list ends with the second half of a `>>`.
bool argument_list_proof(const Node& p, std::size_t lt_idx, bool closes_two) {
    const Node* lt = lt_idx < p.children.size() ? p.children[lt_idx].get() : nullptr;
    if (!is_punct(lt, PunctuatorId::Less)) return false;
    if (rules::opens_list(lt)) return true;   // angle_roles.h
    const Node* head = peek_prev_alive(p, lt_idx);
    if (!head_matches(head, kHeadNameOrQualified)) return false;
    const Match m = match_forward(p, lt_idx, kFwdExpressionAngle);
    if (!m.matched) return false;
    // A pack pattern (`tuple<Types&...>`) is not ours to order.
    for (std::size_t k = lt_idx + 1; k < m.close_idx; ++k)
        if (is_punct(p.children[k].get(), PunctuatorId::Ellipsis)) return false;
    // An outer `<` left without a `>` of its own competes for ours:
    // `B<x < 3 | 1>` with a variable `x`.
    Enclosing outer = find_enclosing_angle(p, lt_idx, kBackTypenameArgument);
    while (outer.found && !head_matches(outer.head, kHeadTemplateIdLeading))
        outer = find_enclosing_angle(p, outer.lt_idx, kBackTypenameArgument);
    if (outer.found) {
        const Match om = match_forward(p, outer.lt_idx, kFwdExpressionAngle);
        if (!om.matched) return false;
        // Our `>` is the first half of a `>>` the outer list closes with.
        // A template-parameter-list ends at its first `>` that no list inside
        // it takes: `template<class T = B<1 | 2>> struct Q`.
        if (m.split_close) return rules::is_kw(outer.head, KeywordId::Template)
                               || argument_list_proof(p, outer.lt_idx, true);
    } else if (m.split_close) {
        return false;   // `a < b | c >> d`
    }
    // `new B<1 | 2>[2]`: a new-type-id.
    if (rules::is_kw(peek_prev_alive(p, rules::index_alive_offset(p, lt_idx, -1)),
                     KeywordId::New)) return true;
    const Node* after = peek_next_alive(p, m.close_idx + 1);
    // `&&` begins no operand (the GNU label address aside), and a `*` / `&`
    // needs one of its own: `using P = B<1 | 2>*;`.
    if (is_punct(after, PunctuatorId::LogicalAnd)) return true;
    for (long off = 1; is_punct(after, PunctuatorId::Star)
                       || is_punct(after, PunctuatorId::Amp);) {
        after = peek(p, m.close_idx, ++off);
    }
    if (!after) return p.kind == NodeKind::ParenGroup
                    || p.kind == NodeKind::BracketGroup
                    || p.kind == NodeKind::Block;
    switch (after->kind) {
        case NodeKind::Block: case NodeKind::InitList: case NodeKind::ClassBody:
            return true;
        case NodeKind::ParenGroup:   // `f<N - 1>() * N`: `()` is no operand
            return std::none_of(after->children.begin(), after->children.end(),
                                [](const NodePtr& c) { return c != nullptr; });
        case NodeKind::TokenPunct:
            switch (after->punct_id) {
                case PunctuatorId::Semicolon: case PunctuatorId::Comma:
                case PunctuatorId::Colon: case PunctuatorId::Question:
                case PunctuatorId::Dot: case PunctuatorId::Arrow:
                case PunctuatorId::Slash: case PunctuatorId::Percent:
                case PunctuatorId::Pipe: case PunctuatorId::Caret:
                case PunctuatorId::LogicalOr:
                case PunctuatorId::Equal: case PunctuatorId::NotEqual:
                case PunctuatorId::LessOperator:
                case PunctuatorId::GreaterOperator:
                case PunctuatorId::LeftShift:
                case PunctuatorId::Less: case PunctuatorId::LessEqual:
                case PunctuatorId::Greater: case PunctuatorId::GreaterEqual:
                case PunctuatorId::Assign: case PunctuatorId::Ellipsis:
                    return true;
                default:
                    return false;
            }
            break;
        case NodeKind::NameRef: case NodeKind::QualifiedName:
        case NodeKind::OperatorName:
            break;
        default:
            return false;
    }
    // A declarator follows: is this where a declaration's type stands?
    if (p.kind == NodeKind::ParenGroup && p.is_pack) {
        // `is_pack` says `Type Name (` in a declaration scope, which is also
        // `int x(a < b | c > d);`. As the only reading left for each slot is
        // a parameter's, that one folds as a function, and the scope builder
        // asks lookup (`reread_value_paren_declarator`).
        // A parameter's name is unqualified: `int x(a < b | c > N::d);`.
        long name = 1;
        while (is_punct(peek(p, m.close_idx, name), PunctuatorId::Star)
               || is_punct(peek(p, m.close_idx, name), PunctuatorId::Amp)) ++name;
        if (after->kind == NodeKind::QualifiedName
            || is_punct(peek(p, m.close_idx, name + 1),
                        PunctuatorId::ScopeResolution)) return false;
        // No rule folds a conditional argument of a parameter's type.
        for (std::size_t k = lt_idx + 1; k < m.close_idx; ++k)
            if (is_punct(p.children[k].get(), PunctuatorId::Question)) return false;
        const Node* before = peek_prev_alive(p, rules::index_alive_offset(p, lt_idx, -1));
        return (!before || is_punct(before, PunctuatorId::Comma)
                || rules::is_kw(before, KeywordId::Const))
            && slots_may_be_parameters(p);
    }
    const std::size_t at = rules::index_alive_offset(p, lt_idx, -1);
    const Node* before = peek_prev_alive(p, at);
    // A header's first declaration, `for (B<1 | 2>& e : c)`, `if (B<1 | 2> b
    // = f())`: no comparison is assigned to or stands before that `:`.
    if (in_expression_paren(p)) {
        if (before && !rules::is_declarator_specifier_kw(before)) return false;
        long off = 1;
        while (is_punct(peek(p, m.close_idx, off), PunctuatorId::Star)
               || is_punct(peek(p, m.close_idx, off), PunctuatorId::Amp)
               || is_punct(peek(p, m.close_idx, off), PunctuatorId::LogicalAnd)) ++off;
        const Node* name = peek(p, m.close_idx, off);
        const Node* tail = peek(p, m.close_idx, off + 1);
        return name && name->kind == NodeKind::NameRef
            && (is_punct(tail, PunctuatorId::Assign)
                || is_punct(tail, PunctuatorId::Colon));
    }
    // In a block `B<1 | 2> b;` can be an expression too, which lookup
    // re-reads (scope_builder, #2747) — unless a specifier stands in front.
    // `X<B<1 | 2>> x;` is read as the declaration, as `X<B<1 + 2>> x;` is.
    if (p.kind == NodeKind::Block) {
        return rules::is_declarator_specifier_kw(before)
            || rules::is_kw(before, KeywordId::Typedef)
            || (closes_two && !rules::block_proves_no_declaration(p)
                && rules::type_starts_statement(p, at));
    }
    if (p.kind != NodeKind::ClassBody && !rules::is_decl_scope_kind(p.kind)) return false;
    return rules::type_starts_statement(p, at)
        || (is_punct(before, PunctuatorId::Greater)
            && closes_template_head(p, rules::index_alive_offset(p, at, -1)));
}

}  // namespace

bool proven_argument_list(const Node& p, std::size_t lt_idx) {
    return argument_list_proof(p, lt_idx, false);
}

bool prefix_operand_is_template_id(const Node& p, std::size_t lt_idx) {
    if (rules::opens_list(p.children[lt_idx].get())) return true;
    const Match m = match_forward(p, lt_idx, kFwdExpressionAngle);
    if (!m.matched) return false;
    return !is_punct(p.children[m.close_idx].get(), PunctuatorId::Greater)
        || !rules::is_bare_operand(peek_next_alive(p, m.close_idx + 1));
}

bool in_argument_slot(const Node& p, std::size_t i) {
    const Node* left = i > 0 ? peek(p, i, -1) : nullptr;
    // The FIRST slot of an expression paren has no callee in front of
    // it at this level, whatever follows: `((a, b), 3)`, `((a, b) != 2)`
    // (#1722), `((c, ga).m)` (#1689), `((a, b)[0])` — the group is an
    // operand in every one. It used to require a `,` on the right,
    // which left the comparison / member-access operand forms as a
    // `ParenGroup{ArgList}` nothing else can fold, and took the
    // enclosing `if` / declaration / declarator down with it.
    if (!left) return true;
    // The start of the condition or of the third expression of a header:
    // `if (int v = 1; (a, v) > 0)`, `for (; i < n; (a, ++i))`.
    if (is_punct(left, PunctuatorId::Comma) || rules::ends_header_part(left)) return true;
    // `s->*(a, b)`; `sizeof (a, b)`, `throw (a, b)`.
    if (left->kind == NodeKind::TokenKw)
        return left->keyword_id == KeywordId::Sizeof || left->keyword_id == KeywordId::Throw
            || left->keyword_id == KeywordId::CoAwait || left->keyword_id == KeywordId::CoYield;
    if (is_punct(left, PunctuatorId::DotStar) || is_punct(left, PunctuatorId::ArrowStar)
        || is_punct(left, PunctuatorId::PlusPlus) || is_punct(left, PunctuatorId::MinusMinus))
        return true;
    return left->kind == NodeKind::TokenPunct && operand_follows(left->punct_id);
}

std::size_t skip_angle_span_back(const std::vector<NodePtr>& sibs,
                                 std::size_t at) {
    const Node* opener = at < sibs.size() ? sibs[at].get() : nullptr;
    if (!opener || opener->kind != NodeKind::TokenPunct) {
        return static_cast<std::size_t>(-1);
    }
    int depth;
    if (opener->punct_id == PunctuatorId::RightShift) {
        depth = 2;
    } else if (opener->punct_id == PunctuatorId::Greater) {
        depth = 1;
    } else {
        return static_cast<std::size_t>(-1);
    }
    std::size_t back = at;
    while (back > 0 && depth > 0) {
        --back;
        const Node* y = sibs[back].get();
        if (!y || y->kind != NodeKind::TokenPunct) continue;
        const PunctuatorId yp = y->punct_id;
        if (yp == PunctuatorId::Greater) ++depth;
        else if (yp == PunctuatorId::RightShift) depth += 2;
        else if (yp == PunctuatorId::Less) --depth;
    }
    return depth == 0 ? back : static_cast<std::size_t>(-1);
}

bool starts_template_parameter(const Node& p, std::size_t i) {
    const Node* prev = rules::peek_prev_alive(p, i);
    // `typename T::type* p`; `typename T` alone is a type parameter.
    if (rules::is_kw(prev, KeywordId::Typename) && p.children[i] && p.children[i]->kind != NodeKind::NameRef)
        prev = rules::peek_prev_alive(p, rules::index_alive_offset(p, i, -1));
    if (!rules::is_punct(prev, PunctuatorId::Less)
        && !rules::is_punct(prev, PunctuatorId::Comma)) return false;
    const auto enclosing = find_enclosing_angle(p, i, kBackTypenameArgument);
    if (!enclosing.found) return false;
    if (head_matches(enclosing.head, kHeadTemplateHead)) return true;
    // `[x]<class T, …>(T) { … }`: a bracket behind an operand is a subscript.
    if (!enclosing.head || enclosing.head->kind != NodeKind::BracketGroup) return false;
    const Node* const before = peek(p, enclosing.lt_idx, -2);
    return !before || before->kind == NodeKind::TokenPunct || before->kind == NodeKind::TokenKw;
}

bool ptr_operator_in_template_argument(const Node& p, std::size_t i) {
    const Node* const before = peek(p, i, -1);
    const Node* const group = peek(p, i, 2);
    if ((!is_punct(before, PunctuatorId::Less) && !is_punct(before, PunctuatorId::Comma))
        || !group || (group->kind != NodeKind::ParenGroup && group->kind != NodeKind::ParenExpr))
        return false;
    const std::size_t behind = rules::index_alive_offset(p, i, 3);
    if (behind >= p.children.size()) return false;
    const Node* const after = p.children[behind].get();
    if (!rules::function_qualifiers_end_slot(p, behind)
        && !(rules::is_no_value_type(*peek(p, i))
             && (is_punct(after, PunctuatorId::Greater) || is_punct(after, PunctuatorId::RightShift)
                 || is_punct(after, PunctuatorId::Comma)))) return false;
    const Enclosing e = find_enclosing_angle(p, i, kBackBinaryOpPrecedence);
    return e.found && head_matches(e.head, kHeadNameQualifiedOrTemplateId);
}

bool closes_template_head(const Node& p, std::size_t gt_idx) {
    if (p.kind != NodeKind::Root && p.kind != NodeKind::NamespaceBody
        && p.kind != NodeKind::ClassBody) {
        return false;
    }
    if (gt_idx >= p.children.size()) return false;
    const Node* gt = p.children[gt_idx].get();
    if (!gt || gt->kind != NodeKind::TokenPunct
        || gt->punct_id != PunctuatorId::Greater) {
        return false;
    }
    const Enclosing e = find_enclosing_angle(p, gt_idx, kBackFuncCallDeclarator);
    if (!(e.found && head_matches(e.head, kHeadTemplateHead))) return false;
    // A head whose default still carries a raw `typename` disambiguator
    // (`class = typename X::type`) is not closed YET: typename-prefix's
    // #1496 context strips it — after a name, and since #2138 for an
    // UNNAMED parameter too — and only then can the head fold. Treating
    // the `>` as a head close before that would let the declaration fold
    // ahead of its head (a non-template ctor with an untyped `U&&`,
    // corpus row 1128rv-enableif); the fixpoint retries once the keyword
    // is gone. The downstream gap this used to wait for — a default
    // naming a member only a full / partial specialisation supplies
    // (`class = typename Tr<T>::type`, corpus rows w124 def / w89r2rv-u)
    // — is pruned by `qualified_member_provably_missing` since #2138.
    for (std::size_t k = e.lt_idx + 1; k < gt_idx; ++k) {
        const Node* intro = p.children[k].get();
        if (!intro || intro->kind != NodeKind::TokenKw
            || (intro->keyword_id != KeywordId::Class
                && intro->keyword_id != KeywordId::Typename)) {
            continue;
        }
        std::size_t a = k + 1;
        while (a < gt_idx && !p.children[a]) ++a;
        if (a >= gt_idx) break;
        const Node* as = p.children[a].get();
        if (as->kind != NodeKind::TokenPunct
            || as->punct_id != PunctuatorId::Assign) {
            continue;
        }
        std::size_t t = a + 1;
        while (t < gt_idx && !p.children[t]) ++t;
        if (t >= gt_idx) break;
        const Node* tk = p.children[t].get();
        if (tk->kind == NodeKind::TokenKw
            && tk->keyword_id == KeywordId::Typename) {
            return false;
        }
    }
    return true;
}

}  // namespace angle
