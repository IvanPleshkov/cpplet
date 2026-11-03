#include "parser/angle_disambig.h"

#include "parser/rule_helpers.h"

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
    for (std::size_t k = lt_idx + 1; k < p.children.size(); ++k) {
        const Node* x = peek(p, k);
        if (!x) continue;  // tombstone from a prior firing
        if (is_punct(x, PunctuatorId::Less)) {
            ++depth;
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
    if (!in_expression_paren(p)) return false;
    const Node* after = peek_next_alive(p, close_idx + 1);
    return after
        && (after->kind == NodeKind::NameRef
             || after->kind == NodeKind::QualifiedName);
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
    if (is_punct(left, PunctuatorId::Comma)) return true;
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
    if (!rules::is_punct(prev, PunctuatorId::Less)
        && !rules::is_punct(prev, PunctuatorId::Comma)) return false;
    const auto enclosing = find_enclosing_angle(p, i, kBackTypenameArgument);
    return enclosing.found && head_matches(enclosing.head, kHeadTemplateHead);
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
