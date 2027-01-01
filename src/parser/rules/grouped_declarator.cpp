#include "parser/rules/all.h"
#include "parser/angle_disambig.h"
#include "parser/rule_helpers.h"
#include "parser/skeleton_internal.h"

#include "small_vector.h"

#include <vector>

using namespace rules;

namespace {

// Decode [dcl.decl] before expression rewriting consumes (*name) as
// a call operand. A derivation is replayed from the base type towards
// the name: suffixes right-to-left, then the parenthesised declarator.
// The plan borrows nodes and never mutates the input on a failed match.
struct Step {
    NodeKind kind;
    const Node* source;
    const Node* owner = nullptr;
    bool is_const = false;
    bool is_volatile = false;
    bool is_noexcept = false;
    // #3004 — `noexcept ( … )`: the group (or the `NoexceptExpr` the
    // noexcept-operator rule folded it to), kept as the function type's
    // condition. Composed only for an alias-declaration's type-id.
    const Node* noexcept_cond = nullptr;
    PunctuatorId ref = PunctuatorId::Invalid;
    const Node* trailing_return = nullptr;
};

struct Declarator {
    std::vector<Step> steps;
    const Node* name = nullptr;
    bool grouped = false;
    const Node* ellipsis = nullptr;     // `(&...a)`: a parameter pack
};

// Scratch windows over a parent's children. The rule builds and drops
// them at every candidate position, so up to 16 entries stay on the
// stack.
using Nodes = SmallVec<const Node*, 16>;

Nodes live_children(const Node& n) {
    Nodes r;
    for (const auto& c : n.children) if (c) r.push_back(c.get());
    return r;
}

bool ptr_op(const Node* n) {
    return is_punct(n, PunctuatorId::Star)
        || is_punct(n, PunctuatorId::Amp)
        || is_punct(n, PunctuatorId::LogicalAnd);
}

bool decode(const Nodes& ns, std::size_t& at, Declarator& out, int depth,
            bool conditional_noexcept) {
    if (depth > 32) return false;
    SmallVec<Step, 4> prefix;
    while (at < ns.size()) {
        const Node* op = ns[at];
        const Node* owner = nullptr;
        if (at + 2 < ns.size() && is_type_kind(op->kind)
            && is_punct(ns[at + 1], PunctuatorId::ScopeResolution)
            && is_punct(ns[at + 2], PunctuatorId::Star)) {
            owner = op;
            at += 2;
            op = ns[at];
        }
        if (!ptr_op(op)) break;
        Step step{owner ? NodeKind::MemberPointerType
                        : is_punct(op, PunctuatorId::Star)
                            ? NodeKind::PointerType : NodeKind::ReferenceType, op};
        step.owner = owner;
        ++at;
        while (at < ns.size() && (is_kw(ns[at], KeywordId::Const)
                                  || is_kw(ns[at], KeywordId::Volatile))) {
            if (is_kw(ns[at], KeywordId::Const)) step.is_const = true;
            else step.is_volatile = true;
            ++at;
        }
        prefix.push_back(step);
    }
    Declarator inner;
    if (depth > 0 && !prefix.empty() && at < ns.size() && is_punct(ns[at], PunctuatorId::Ellipsis))
        inner.ellipsis = ns[at++];
    if (at < ns.size() && (ns[at]->kind == NodeKind::NameRef
                           || ns[at]->kind == NodeKind::QualifiedName
                           || ns[at]->kind == NodeKind::TemplateId)) {
        inner.name = ns[at++];
    } else if (at < ns.size() && ns[at]->kind == NodeKind::ParenGroup) {
        const Nodes children = live_children(*ns[at]);
        // A grouping paren starts with ptr-operators (or another
        // grouping paren), never a parameter's decl-specifiers.
        const bool group = !children.empty()
            && (ptr_op(children[0]) || children[0]->kind == NodeKind::ParenGroup
                || (children.size() >= 3 && is_type_kind(children[0]->kind)
                    && is_punct(children[1], PunctuatorId::ScopeResolution)
                    && is_punct(children[2], PunctuatorId::Star)));
        if (group) {
            std::size_t sub = 0;
            if (!decode(children, sub, inner, depth + 1, conditional_noexcept)
                || sub != children.size()) return false;
            inner.grouped = true;
            ++at;
        }
    }
    SmallVec<Step, 4> suffix;
    while (at < ns.size()) {
        const Node* n = ns[at];
        if (n->kind == NodeKind::BracketGroup) {
            suffix.push_back(Step{NodeKind::ArrayType, n});
            ++at;
        } else if (n->kind == NodeKind::ParenGroup && !suffix.empty()) {
            break;   // `int (*p)(int)(&f)`: no function returns a function and no array has one, so this is the initializer
        } else if (n->kind == NodeKind::ParenGroup) {
            Step step{NodeKind::FunctionType, n};
            ++at;
            while (at < ns.size()) {
                const Node* q = ns[at];
                if (is_kw(q, KeywordId::Const)) step.is_const = true;
                else if (is_kw(q, KeywordId::Volatile)) step.is_volatile = true;
                else if (is_punct(q, PunctuatorId::Amp)
                         || is_punct(q, PunctuatorId::LogicalAnd)) step.ref = q->punct_id;
                else if (is_kw(q, KeywordId::Noexcept)) {
                    // A conditional exception specification is kept as
                    // the step's condition when the caller asks for it
                    // (#3004: an alias-declaration's type-id); otherwise
                    // it is left to the existing exception-spec parsers
                    // until folded.
                    if (at + 1 < ns.size()
                        && (ns[at + 1]->kind == NodeKind::ParenGroup
                            || ns[at + 1]->kind == NodeKind::ParenExpr)) {
                        if (!conditional_noexcept) return false;
                        step.noexcept_cond = ns[++at];
                    } else {
                        step.is_noexcept = true;
                    }
                } else if (conditional_noexcept && q->kind == NodeKind::NoexceptExpr) {
                    step.noexcept_cond = q;
                } else break;
                ++at;
            }
            if (at + 1 < ns.size() && is_punct(ns[at], PunctuatorId::Arrow)
                && is_type_kind(ns[at + 1]->kind)) {
                step.trailing_return = ns[at + 1];
                at += 2;
            }
            suffix.push_back(step);
        } else break;
    }
    if (prefix.empty() && suffix.empty() && !inner.name && !inner.grouped) return false;
    out.name = inner.name;
    out.grouped = inner.grouped;
    out.ellipsis = inner.ellipsis;
    out.steps.insert(out.steps.end(), prefix.begin(), prefix.end());
    out.steps.insert(out.steps.end(), suffix.rbegin(), suffix.rend());
    out.steps.insert(out.steps.end(), inner.steps.begin(), inner.steps.end());
    return true;
}

NodePtr derive(const Node& base, const Declarator& d, bool type_id_only = false);

// The element `[from, to)` of a clause in which nothing but parameters can stand. The composers leave `K* p`, `K[2]`,
// `K (p)` and `K (T)` alone, which might be an expression elsewhere (#2925, #3081).
NodePtr parameter_in_type(const Node& clause, std::size_t from, std::size_t to) {
    if (to - from < 2 || !is_type_kind(clause.children[from]->kind)) return nullptr;
    const Node& base = *clause.children[from];
    Nodes ns;
    for (std::size_t k = from + 1; k < to; ++k) ns.push_back(clause.children[k].get());
    std::size_t at = 0;
    Declarator d;
    if (!decode(ns, at, d, 0, /*conditional_noexcept=*/false) || at != ns.size() || d.steps.empty()) return nullptr;
    // No function returns an array, so `K (p)[2]` declares `p`.
    for (std::size_t k = 1; k < d.steps.size(); ++k) {
        const Step& fn = d.steps[k];
        if (fn.kind != NodeKind::FunctionType || d.steps[k - 1].kind != NodeKind::ArrayType) continue;
        if (d.name || k + 1 != d.steps.size() || fn.source->children.size() != 1 || !fn.source->children[0]
            || fn.source->children[0]->kind != NodeKind::NameRef) return nullptr;
        d.name = fn.source->children[0].get();
        d.steps.pop_back();
    }
    NodePtr type = derive(base, d, /*type_id_only=*/true);
    if (!type) return nullptr;
    if (type->kind == NodeKind::FunctionType) {
        auto pointer = fresh(NodeKind::PointerType, *type, *type);
        pointer->children.push_back(std::move(type));
        type = std::move(pointer);
    }
    auto parameter = fresh(NodeKind::ParamDecl, base, *ns[ns.size() - 1]);
    parameter->children.push_back(std::move(type));
    if (d.name) parameter->children.push_back(deep_copy(*d.name));
    return parameter;
}

NodePtr parameters(const Node& source, bool only_types) {
    auto pg = deep_copy(source);
    pg->is_pack = true;
    // The enclosing declarator supplies the parameter context which
    // prefold cannot infer from a name inside (*C::f(...)). Reuse the
    // actual type composers and parameter rule, including T*& and packs.
    skel::compose_types_at_scope(*pg);
    pg->children.compact();
    if (pg->children.empty()) return fresh(NodeKind::ParamList, *pg, *pg);
    if (pg->children.size() == 1 && pg->children[0]->kind == NodeKind::ParamList)
        return take_param_list_from(*pg);
    if (only_types) {
        auto read = fresh(NodeKind::ParenGroup, *pg, *pg);
        read->is_pack = true;
        for (std::size_t k = 0; k < pg->children.size();) {
            std::size_t end = k;
            while (end < pg->children.size() && !is_punct(pg->children[end].get(), PunctuatorId::Comma)) ++end;
            if (NodePtr one = parameter_in_type(*pg, k, end)) {
                read->children.push_back(std::move(one));
                k = end;
            }
            for (; k < pg->children.size() && k <= end; ++k) read->children.push_back(std::move(pg->children[k]));
        }
        pg = std::move(read);
    }
    static const RulePtr rule = make_param_list_rule();
    auto result = rule->apply(*pg, 0);
    if (!result.replacement || result.consumed != pg->children.size()) return nullptr;
    pg->children.clear();
    pg->children.push_back(std::move(result.replacement));
    return take_param_list_from(*pg);
}

// #3004 — the `NoexceptSpec` of a written `noexcept ( … )`, as
// `absorb_exception_spec` (rule_helpers.h) keeps one: the condition when
// the group (or the folded `NoexceptExpr`) already holds one expression,
// else the whole group, which `noexcept-spec-condition` lifts once its
// contents fold.
NodePtr noexcept_spec_of(const Node& group) {
    const Node* only = nullptr;
    std::size_t live = 0;
    for (const auto& c : group.children) {
        if (!c) continue;
        ++live;
        only = c.get();
    }
    auto spec = std::make_unique<Node>();
    spec->kind = NodeKind::NoexceptSpec;
    spec->start_loc = group.start_loc;
    spec->end_loc = group.end_loc;
    if (live == 1 && is_expr_kind(only->kind)) {
        spec->children.push_back(deep_copy(*only));
    } else {
        spec->children.push_back(deep_copy(group));
    }
    return spec;
}

NodePtr derive(const Node& base, const Declarator& d, bool type_id_only) {
    NodePtr type = deep_copy(base);
    for (std::size_t at = 0; at < d.steps.size(); ++at) {
        const Step& s = d.steps[at];
        auto next = fresh(s.kind, *type, *s.source);
        if (s.kind == NodeKind::FunctionType) {
            // #3081 — a function step is a parameter clause, never a
            // call's arguments, when a ptr-operator applies to the
            // function it builds (`int (*const cf)(N* p)`, `int
            // (*H::sf)(N* p)`), or when it is the NAMED function of a
            // grouped declarator (`int (*get(N* p))(int)`): the caller
            // has already proved the declaration. A lone `N* p` there
            // is the parameter, as in an alias's type-id (#2925).
            const bool wrapped = at + 1 < d.steps.size()
                && (d.steps[at + 1].kind == NodeKind::PointerType
                    || d.steps[at + 1].kind == NodeKind::ReferenceType
                    || d.steps[at + 1].kind == NodeKind::MemberPointerType);
            const bool named_grouped = at + 1 == d.steps.size() && d.name
                && d.grouped;
            auto params = parameters(*s.source,
                                     type_id_only || wrapped || named_grouped);
            if (!params) return nullptr;
            next->children.push_back(s.trailing_return ? deep_copy(*s.trailing_return)
                                                       : std::move(type));
            next->children.push_back(std::move(params));
            if (s.is_const) next->keyword_id = KeywordId::Const;
            next->is_volatile_method = s.is_volatile;
            next->is_noexcept = s.is_noexcept;
            next->punct_id = s.ref;
            if (s.noexcept_cond)
                attach_exception_condition(*next, noexcept_spec_of(*s.noexcept_cond));
        } else {
            next->children.push_back(std::move(type));
            if (s.kind == NodeKind::ReferenceType) next->punct_id = s.source->punct_id;
            if (s.owner) next->children.push_back(deep_copy(*s.owner));
            if (s.kind == NodeKind::ArrayType) {
                auto bound = deep_copy(*s.source);
                bound->children.compact();
                if (bound->children.size() == 1) {
                    next->children.push_back(std::move(bound->children[0]));
                } else if (!bound->children.empty()) {
                    // Keep the complete expression for the normal
                    // fixpoint; never discard all but the first token.
                    bound->kind = NodeKind::ParenExpr;
                    next->children.push_back(std::move(bound));
                }
            }
            for (KeywordId cv : {KeywordId::Const, KeywordId::Volatile}) {
                if ((cv == KeywordId::Const && !s.is_const)
                    || (cv == KeywordId::Volatile && !s.is_volatile)) continue;
                auto qualified = fresh(NodeKind::QualifiedType, *next, *next);
                qualified->keyword_id = cv;
                qualified->children.push_back(std::move(next));
                next = std::move(qualified);
            }
        }
        type = std::move(next);
    }
    return type;
}

// #2925 — is the type at `i` the WHOLE defining-type-id of an
// alias-declaration, `using identifier attribute-specifier-seq(opt) =
// type-id ;` ([dcl.pre]/1), and does it derive a function type? The
// left context is `using Name [attrs] =` and the declarator runs to the
// `;`; a type-id has no declarator-id.
bool is_alias_function_type_id(const Node& p, std::size_t i,
                               const Node* term, const Declarator& d) {
    if (d.steps.empty() || d.steps.back().kind != NodeKind::FunctionType) return false;
    if (!is_punct(term, PunctuatorId::Semicolon)) return false;
    // A compiler intrinsic takes its TYPE argument in a call silhouette
    // and yields a type: `using type = __underlying_type(T);` (std/'s
    // traits). That is the intrinsic's result, not a function type.
    const Node* base = peek(p, i);
    if (base && base->kind == NodeKind::NameRef && base->text.size() > 1
        && base->text[0] == '_' && base->text[1] == '_') return false;
    long back = -1;
    if (!is_punct(peek(p, i, back), PunctuatorId::Assign)) return false;
    --back;
    while (peek(p, i, back) && peek(p, i, back)->kind == NodeKind::AttributeList) --back;
    const Node* name = peek(p, i, back);
    if (!name || name->kind != NodeKind::NameRef) return false;
    return is_kw(peek(p, i, back - 1), KeywordId::Using);
}

// Does every element of the parameter clause `p` start like a parameter? `S x(int(*p), 5);` is
// initialized from two values. A name in front may be a type or an object, unless a name follows.
bool only_parameters(const Node& p) {
    bool at_begin = true;
    for (std::size_t k = 0; k < p.children.size(); ++k) {
        const Node* const n = p.children[k].get();
        if (!n) continue;
        if (at_begin) {
            const Node* const next = peek(p, k, 1);
            const bool named = (n->kind == NodeKind::NameRef || n->kind == NodeKind::QualifiedName
                                || n->kind == NodeKind::TemplateId)
                && next && next->kind == NodeKind::NameRef;
            const bool type = n->kind == NodeKind::ParamDecl || n->kind == NodeKind::BuiltinType
                || n->kind == NodeKind::QualifiedType || n->kind == NodeKind::PointerType
                || n->kind == NodeKind::ReferenceType || n->kind == NodeKind::AttributeList
                || is_kw(n, KeywordId::Const) || is_kw(n, KeywordId::Volatile)
                || is_punct(n, PunctuatorId::Ellipsis);
            if (!named && !type) return false;
        }
        at_begin = is_punct(n, PunctuatorId::Comma);
    }
    return true;
}

bool names_a_type_or_value(const Node& n) {
    return n.kind == NodeKind::NameRef || n.kind == NodeKind::QualifiedName || n.kind == NodeKind::TemplateId;
}

// Is an element of the clause `p` certainly a parameter? `S x(a & (b), int(c));` may be a variable.
bool has_certain_parameter(const Node& p) {
    if (p.int_value == 1) return true;   // the clause of a definition (`close_frame`)
    bool at_begin = true;
    for (std::size_t k = 0; k < p.children.size(); ++k) {
        const Node* n = p.children[k].get();
        if (!n) continue;
        const Node* const next = peek(p, k, 1);
        if (at_begin && n->kind == NodeKind::ParamDecl) {
            if (n->children.size() > 1) return true;
            n = n->children.empty() ? nullptr : n->children[0].get();
            if (n && n->kind == NodeKind::PointerType && !n->children.empty() && n->children[0]
                && n->children[0]->kind == NodeKind::FunctionType) n = n->children[0]->children[0].get();
            if (n && n->kind != NodeKind::BuiltinType) return is_type_kind(n->kind);
        } else if (at_begin && (n->kind == NodeKind::QualifiedType || n->kind == NodeKind::PointerType
                                || n->kind == NodeKind::ReferenceType || n->kind == NodeKind::FunctionType
                                || is_kw(n, KeywordId::Const) || is_kw(n, KeywordId::Volatile)
                                || (n->kind == NodeKind::BuiltinType
                                    && (!next || next->kind == NodeKind::NameRef || ptr_op(next)
                                        || is_punct(next, PunctuatorId::Comma)))
                                || (names_a_type_or_value(*n) && next && next->kind == NodeKind::NameRef)
                                || ((names_a_type_or_value(*n) || n->kind == NodeKind::BuiltinType) && next
                                    && next->kind == NodeKind::ParenGroup && has_certain_parameter(*next))))
            return true;
        at_begin = is_punct(n, PunctuatorId::Comma);
    }
    return false;
}

// `int* (p)`, `const S& (p)`, `int (k) = 42`, `int (x[3])` as an element of a parameter clause (#3391): the
// parentheses are around the declarator-id, or around the parameter of a function type when the name is
// a type's ([dcl.ambig.res]/3). `rescue_parenthesized_param_name` asks lookup which one it is.
RuleResult parenthesized_name_parameter(const Node& p, std::size_t i) {
    const Node* const prev = peek_prev_alive(p, i);
    if (prev && !is_punct(prev, PunctuatorId::Comma)) return {};
    const Node& base = *peek(p, i);
    int at = 1;
    Declarator d;
    for (const Node* op = peek(p, i, at); ptr_op(op); op = peek(p, i, at)) {
        Step step{is_punct(op, PunctuatorId::Star) ? NodeKind::PointerType : NodeKind::ReferenceType, op};
        for (++at; is_kw(peek(p, i, at), KeywordId::Const) || is_kw(peek(p, i, at), KeywordId::Volatile); ++at)
            (is_kw(peek(p, i, at), KeywordId::Const) ? step.is_const : step.is_volatile) = true;
        d.steps.push_back(step);
    }
    const bool type_only = base.kind == NodeKind::BuiltinType || base.kind == NodeKind::QualifiedType
        || base.kind == NodeKind::PointerType || base.kind == NodeKind::ReferenceType;
    const bool certain = has_certain_parameter(p);
    if (!type_only && !certain) return {};
    const Node* const group = peek(p, i, at);
    if (!group || (group->kind != NodeKind::ParenGroup && group->kind != NodeKind::ParenExpr)
        || group->children.size() != 1 || !group->children[0]) return {};
    const Node& name = *group->children[0];
    const Node* named = &name;
    while (named->kind == NodeKind::SubscriptExpr && named->children.size() == 2) named = named->children[0].get();   // `int (x[3])`
    if (named->kind != NodeKind::NameRef || (named != &name && peek(p, i, at + 1) && peek(p, i, at + 1)->kind == NodeKind::BracketGroup))
        return {};
    const std::size_t operators = d.steps.size();
    for (; peek(p, i, at + 1) && peek(p, i, at + 1)->kind == NodeKind::BracketGroup; ++at)
        d.steps.insert(d.steps.begin() + static_cast<std::ptrdiff_t>(operators),
                       Step{NodeKind::ArrayType, peek(p, i, at + 1)});
    const Node* const after = peek(p, i, at + 1);
    if (after && !is_punct(after, PunctuatorId::Comma) && !is_punct(after, PunctuatorId::Assign)) return {};
    // `S x(int(k), y);` may be initialized by two values. No value is assigned to `int(k)`.
    if (base.kind == NodeKind::BuiltinType && d.steps.empty() && !is_punct(after, PunctuatorId::Assign) && !certain)
        return {};
    NodePtr type = derive(base, d);
    if (!type) return {};
    RuleResult r;
    r.consumed = index_alive_offset(p, i, at) + 1 - i;
    if (d.steps.size() == operators) {
        r.replacement = make_function_param_decl(*type, name);
        return r;
    }
    // No function returns an array, so what `const char* (p)[2]` declares is `p`.
    r.replacement = fresh(NodeKind::ParamDecl, base, *peek(p, i, at));
    r.replacement->children.push_back(std::move(type));
    r.replacement->children.push_back(deep_copy(name));
    return r;
}

// Is the type at `i` the one of a `typedef`? A decl-specifier in front of it may have no part in it: `typedef typename`.
bool follows_typedef(const Node& p, std::size_t i) {
    long back = -1;
    while (is_kw(peek(p, i, back), KeywordId::Typename)) --back;
    return is_kw(peek(p, i, back), KeywordId::Typedef);
}

// `typedef int F(K), (*P)(K), *Q;` is `typedef int F(K); typedef int (*P)(K); typedef int *Q;`. Behind a comma the
// expression rules read `F(K)` as a call, and as the initializer of a variable then. `i`: the type of a typedef.
RuleResult split_typedef(Node& p, std::size_t i) {
    std::size_t comma = 0;
    bool has_group = false;
    for (std::size_t k = i + 1;; ++k) {
        if (k >= p.children.size()) return {};
        const Node* const n = p.children[k].get();
        if (is_punct(n, PunctuatorId::Semicolon)) break;
        if (n && (n->kind == NodeKind::Block || is_punct(n, PunctuatorId::Less) || is_punct(n, PunctuatorId::Assign))) return {};
        if (!comma && is_punct(n, PunctuatorId::Comma)) comma = k;
        has_group = has_group || (n && n->kind == NodeKind::ParenGroup);
    }
    const Node* const first = peek(p, i, 1);
    if (!comma || !has_group || !(first->kind == NodeKind::NameRef || first->kind == NodeKind::ParenGroup || ptr_op(first))) return {};
    const Node& base = *peel_declarator_layers(p.children[i].get());
    std::size_t before = i;
    while (!is_kw(p.children[before].get(), KeywordId::Typedef)) --before;
    NodePtr semicolon = fresh(NodeKind::TokenPunct, *p.children[comma], *p.children[comma]);
    semicolon->punct_id = PunctuatorId::Semicolon;
    semicolon->text = ";";
    RuleResult r;
    r.consumed = comma + 1 - i;
    r.trailing_extra.push_back(std::move(semicolon));
    r.trailing_extra.push_back(deep_copy(*p.children[before]));
    r.trailing_extra.push_back(deep_copy(base));
    std::vector<NodePtr> own;
    for (std::size_t k = i + 1; k < comma; ++k)
        if (p.children[k]) own.push_back(std::move(p.children[k]));
    r.replacement = std::move(p.children[i]);
    r.trailing = std::move(own.front());
    r.trailing_extra.insert(r.trailing_extra.begin(), std::make_move_iterator(own.begin() + 1),
                            std::make_move_iterator(own.end()));
    return r;
}

class GroupedDeclaratorRule : public Rule {
public:
    std::string_view name() const override { return "grouped-declarator"; }
    bool accepts_first_kind(NodeKind k) const override { return is_type_kind(k); }
    bool accepts_parent_kind(NodeKind k) const override {
        return k == NodeKind::Root || k == NodeKind::NamespaceBody
            || k == NodeKind::ClassBody || k == NodeKind::Block
            || k == NodeKind::ParenGroup;
    }
    RuleResult apply(Node& p, std::size_t i) const override {
        const Node* base = peek(p, i);
        if (!base || !is_type_kind(base->kind)) return {};
        // #2968 — `typename id<int>::type (&)[N]`: a name right after
        // `::` is the LAST component of a nested-name-specifier that
        // has not folded yet (a template-id qualifier folds after this
        // composer reaches its tail). Deriving from `type` alone split
        // the qualified name from its declarator and left the whole
        // declaration unfolded; `qualified-name` folds first, and the
        // declarator is composed on the QualifiedName.
        if (is_punct(peek_prev_alive(p, i), PunctuatorId::ScopeResolution)) {
            return {};
        }
        const Node* second = peek(p, i, 1);
        if (!second) return {};
        if (p.kind == NodeKind::ParenGroup && p.is_pack)
            if (RuleResult slot = parenthesized_name_parameter(p, i); slot.replacement) return slot;
        const bool of_typedef = p.kind != NodeKind::ParenGroup && follows_typedef(p, i);
        if (of_typedef)
            if (RuleResult split = split_typedef(p, i); split.replacement) return split;
        // `typedef int (F)(K);`
        if (of_typedef && second->kind == NodeKind::ParenGroup && second->children.size() == 1 && second->children[0]
            && second->children[0]->kind == NodeKind::NameRef && peek(p, i, 2) && peek(p, i, 2)->kind == NodeKind::ParenGroup) {
            const std::size_t at = index_alive_offset(p, i, 1);
            NodePtr name = std::move(p.children[at]->children[0]);
            return {at + 1 - i, std::move(p.children[i]), std::move(name), {}};
        }
        int group_offset = 1;
        while (ptr_op(peek(p, i, group_offset))) ++group_offset;
        // `template <int V(int)>`: the parameter is a pointer to such a function ([temp.param]/10).
        const Node* named = peek(p, i, group_offset);
        const bool function_parameter = named && named->kind == NodeKind::NameRef
            && peek(p, i, group_offset + 1) && peek(p, i, group_offset + 1)->kind == NodeKind::ParenGroup
            && angle::starts_template_parameter(p, i);
        // `typedef int F(K (k), K);`: no typedef has an initializer.
        const bool typedef_function = of_typedef && named && named->kind == NodeKind::NameRef
            && peek(p, i, group_offset + 1) && peek(p, i, group_offset + 1)->kind == NodeKind::ParenGroup;
        if (function_parameter || typedef_function) ++group_offset;
        else if (!ptr_op(second) && second->kind != NodeKind::ParenGroup) return {};
        const Node* group = peek(p, i, group_offset);
        if (!group || group->kind != NodeKind::ParenGroup) return {};
        Nodes ns;
        SmallVec<std::size_t, 16> indices;
        for (std::size_t k = i + 1; k < p.children.size(); ++k) {
            const Node* n = p.children[k].get();
            if (!n) continue;
            ns.push_back(n);
            indices.push_back(k);
            if (is_punct(n, PunctuatorId::Semicolon) || is_punct(n, PunctuatorId::Assign)
                || is_punct(n, PunctuatorId::Comma) || is_punct(n, PunctuatorId::Greater)
                || is_punct(n, PunctuatorId::RightShift) || n->kind == NodeKind::Block
                || n->kind == NodeKind::TryStmt) break;
        }
        Declarator d;
        std::size_t count = 0;
        if (!decode(ns, count, d, 0, /*conditional_noexcept=*/true) || d.steps.empty())
            return {};
        // #3004 — a conditional exception specification is composed only
        // for a bare function type: an alias-declaration's type-id (`using F =
        // int(int) noexcept(true);`) or a template argument, which the proofs
        // below tell apart from the rest. Every
        // other declarator is decoded as before, leaving `noexcept ( … )`
        // to the existing exception-spec parsers.
        bool has_condition = false;
        for (const Step& step : d.steps)
            if (step.noexcept_cond) has_condition = true;
        if (has_condition && (d.grouped || (d.name && !typedef_function))) {
            d = Declarator{};
            count = 0;
            if (!decode(ns, count, d, 0, /*conditional_noexcept=*/false) || d.steps.empty())
                return {};
        }
        bool has_suffix = false, has_pointer = false;
        for (const Step& step : d.steps)
            if (step.kind == NodeKind::FunctionType || step.kind == NodeKind::ArrayType)
                has_suffix = true;
            else has_pointer = true;
        // `int (&p)`, `int* (*p)` as an element of a parameter clause (#3391).
        const bool grouped_parameter = !has_suffix && d.grouped && d.name && has_pointer
            && p.kind == NodeKind::ParenGroup && p.is_pack
            && base->kind != NodeKind::NameRef && base->kind != NodeKind::QualifiedName
            && base->kind != NodeKind::TemplateId && only_parameters(p);
        // A nameless (*) / (&) is unambiguously an abstract declarator
        // even without a suffix, e.g. the cast `(int (*))(p)`.
        if (!has_suffix && (d.name || !d.grouped) && !grouped_parameter) return {};
        if (d.grouped && !has_pointer) return {}; // T value((a, b)).
        if (d.grouped && (d.name || has_suffix) && !grouped_parameter) {
            const Node* after_group = peek(p, i, group_offset + 1);
            if (!after_group || (after_group->kind != NodeKind::ParenGroup
                                && after_group->kind != NodeKind::BracketGroup))
                return {}; // f(&a[n]) has no declarator suffix outside its group.
        }
        const Node* term = count < ns.size() ? ns[count] : nullptr;
        const Node* prev = peek_prev_alive(p, i);
        const bool alias_type_id =
            !d.grouped && !d.name && is_alias_function_type_id(p, i, term, d);
        bool only_a_type = alias_type_id;
        if (alias_type_id) {
            // #2925 — the defining-type-id of an alias-declaration,
            // `using F = int(int);` / `using Fn = void();` /
            // `template<class T> using G = T(T);`. Nothing to prove
            // here: [dcl.pre]/1 makes the whole run between `=` and
            // `;` a type-id, so `T(T)` cannot be a call and `void()`
            // cannot be a value-initialisation. Left to the fixpoint,
            // `func-call` took `T(T)` as a call, the other spellings
            // stayed raw, and the alias was never declared.
        } else if (!d.grouped && !function_parameter && !typedef_function) {
            // A bare function type is only claimed in a template type
            // argument, with parameter evidence beyond a call's names.
            if (d.name || (!is_punct(prev, PunctuatorId::Less)
                           && !is_punct(prev, PunctuatorId::Comma))) return {};
            const auto enclosing = angle::find_enclosing_angle(
                p, i, angle::kBackBinaryOpPrecedence);
            if (!enclosing.found || !angle::head_matches(
                    enclosing.head, angle::kHeadNameQualifiedOrTemplateId)) return {};
            if (!term || (!is_punct(term, PunctuatorId::Greater)
                          && !is_punct(term, PunctuatorId::RightShift)
                          && !is_punct(term, PunctuatorId::Comma))) return {};
            const Step& fn = d.steps.back();
            if (fn.kind != NodeKind::FunctionType) return {};
            const Nodes args = live_children(*fn.source);
            if (base->kind == NodeKind::NameRef
                && base->text.size() > 1 && base->text[0] == '_'
                && base->text[1] == '_') return {};
            // An EMPTY `()` is a call's argument list only after a
            // name. After a ptr-operator (`S*()`, `S&()`: `x * ()` is
            // no expression) or after a head that is itself a type no
            // expression can spell as a callee (`int`, `const S`) it
            // is a niladic parameter list, so `W<int*()>` and
            // `W<const S*()>& r` fold here (wave d08).
            const bool head_is_unambiguous_type =
                base->kind == NodeKind::BuiltinType
                || base->kind == NodeKind::QualifiedType
                || base->kind == NodeKind::PointerType
                || base->kind == NodeKind::ReferenceType
                || base->kind == NodeKind::MemberPointerType;
            // Whatever the names in the list are, a ptr-operator behind such a
            // type, a compound type and a qualifier behind the list leave no
            // expression: `F<const char*(A, B)>`, `F<const A(B)>`,
            // `F<R(A...) const>`, `F<R(A) &&>`, `F<auto(A) -> R>`. (`int(a)` is a cast.)
            only_a_type = (head_is_unambiguous_type
                           && (has_pointer || base->kind != NodeKind::BuiltinType))
                || fn.is_const || fn.is_volatile || fn.is_noexcept || fn.noexcept_cond
                || fn.ref != PunctuatorId::Invalid
                || (fn.trailing_return && base->kind == NodeKind::BuiltinType
                    && base->keyword_id == KeywordId::Auto);
            // `int` is made of one value, so `int(K, L)` is a function type; and `int(int (p))` is one that takes `p`
            // ([temp.arg]/2).
            if (base->kind == NodeKind::BuiltinType && base->keyword_id != KeywordId::Auto) {
                for (const Node* arg : args) only_a_type = only_a_type || is_punct(arg, PunctuatorId::Comma);
                only_a_type = only_a_type
                    || (args.size() == 2 && args[0]->kind == NodeKind::BuiltinType && args[0]->keyword_id != KeywordId::Auto
                        && args[1]->kind == NodeKind::ParenGroup && args[1]->children.size() == 1 && args[1]->children[0]
                        && args[1]->children[0]->kind == NodeKind::NameRef);
            }
            bool type_evidence = only_a_type
                || (args.empty() && (has_pointer || head_is_unambiguous_type));
            // `K* && (L)` and `K* const (L)` are no operands of `*`, and no operand has a name behind it: `K*(L l)`.
            for (std::size_t k = 1; k < d.steps.size(); ++k)
                if (is_punct(d.steps[k].source, PunctuatorId::LogicalAnd))
                    type_evidence = true;
            for (const Step& step : d.steps)
                if (step.kind != NodeKind::FunctionType && (step.is_const || step.is_volatile)) type_evidence = true;
            for (std::size_t k = 0; k + 1 < args.size(); ++k)
                if (names_a_type_or_value(*args[k]) && args[k + 1]->kind == NodeKind::NameRef) type_evidence = true;
            for (const Node* arg : args)
                if ((is_type_kind(arg->kind) && !is_expr_kind(arg->kind))
                    || arg->kind == NodeKind::ParamList
                    || arg->kind == NodeKind::ParamDecl
                    || is_kw(arg, KeywordId::Const)
                    || is_kw(arg, KeywordId::Volatile)) type_evidence = true;
            // #1056 — a ptr-operator before an EMPTY parameter list is
            // a declarator by itself: `a * ()` / `a & ()` / `a && ()`
            // is no expression (`()` is not an operand), so
            // `std::function<const char*()>` / `F<int&()>` is the
            // pointer- / reference-returning function type. Without it
            // the whole member declaration stayed loose tokens.
            if (!type_evidence && has_pointer && args.empty()) type_evidence = true;
            // `F<R(A, ...)>`: a fold has parentheses of its own, `f((a, ...))`.
            if (args.size() > 1 && is_punct(args.back(), PunctuatorId::Ellipsis)
                && is_punct(args[args.size() - 2], PunctuatorId::Comma)) type_evidence = true;
            if (!type_evidence) return {}; // g(M, K) is also an NTTP call.
        }
        const bool template_parameter = angle::starts_template_parameter(p, i);
        const bool param_context = (p.kind == NodeKind::ParenGroup && p.is_pack)
            || template_parameter;
        // #1349 — `T (&...a)[N]` declares a function parameter pack, and nothing else.
        if (d.ellipsis && (template_parameter || !param_context)) return {};
        if (d.name) {
            // `template <> int (*v<int>)(int) = f;`: a specialization, which no function has inside.
            if (d.name->kind == NodeKind::TemplateId
                && (param_context || p.kind == NodeKind::Block || p.kind == NodeKind::ParenGroup))
                return {};
            // Decl-specifier boundary AND declaration continuation.
            // A call such as consume(T(*p)(x)) must remain an expression.
            bool boundary = left_is_declaration_boundary(prev)
                || is_kw(prev, KeywordId::Typedef) || (prev && prev->kind == NodeKind::AccessSpec);
            if (param_context) boundary = template_parameter || !prev
                || is_punct(prev, PunctuatorId::Comma);
            // #3055 — the init-statement of `for` / `if` / `switch` is a
            // simple-declaration ([stmt.pre]/1), so a header group (a
            // top-level `;`) declares too: `for (int (&r)[2] = arr; …)`.
            // Any other paren group is an argument list, where `T(*p)` /
            // `T(&r)` is an expression. In a header only a head no
            // expression can spell declares — a builtin or cv-qualified
            // type, or one after a decl-specifier keyword: a name may be
            // a function or a callable object, and `h(&x)[1] = 3` /
            // `N::h(*p)[1] = 3` there is then an assignment, which the
            // parser cannot tell from a declaration without lookup.
            const bool header = p.kind == NodeKind::ParenGroup && !param_context
                && is_statement_header(p);
            if (!boundary || (p.kind == NodeKind::ParenGroup && !param_context && !header))
                return {};
            if (header && base->kind != NodeKind::BuiltinType
                && base->kind != NodeKind::QualifiedType
                && !(prev && prev->kind == NodeKind::TokenKw))
                return {};
            // `int (*p)(int)(&f);`, `int (&r)[3](a), i;`
            const bool initialized = d.grouped && !of_typedef && !param_context && term
                && (term->kind == NodeKind::ParenGroup || term->kind == NodeKind::ParenExpr)
                && count + 1 < ns.size()
                && (is_punct(ns[count + 1], PunctuatorId::Semicolon) || is_punct(ns[count + 1], PunctuatorId::Comma));
            if (!of_typedef && p.kind == NodeKind::Block && (is_punct(term, PunctuatorId::Semicolon) || initialized)
                && (base->kind == NodeKind::NameRef || base->kind == NodeKind::QualifiedName)) {
                bool type_evidence = false;
                for (const Step& step : d.steps) {
                    if (step.kind != NodeKind::FunctionType) continue;
                    for (const auto& a : step.source->children)
                        if (a && ((is_type_kind(a->kind) && !is_expr_kind(a->kind))
                                  || a->kind == NodeKind::ParamList
                                  || a->kind == NodeKind::ParamDecl)) type_evidence = true;
                }
                if (!type_evidence) return {}; // h(&x)(y); / h(*x)[n];
            }
            if (!term && !param_context) return {};
            if (term && !(is_punct(term, PunctuatorId::Assign)
                           || is_punct(term, PunctuatorId::Semicolon) || initialized
                           || (param_context && is_punct(term, PunctuatorId::Comma))
                           || (template_parameter && is_punct(term, PunctuatorId::Greater))
                           || term->kind == NodeKind::Block
                           || term->kind == NodeKind::AttributeList
                           || term->kind == NodeKind::TryStmt)) return {};
        }
        auto type = derive(*base, d, only_a_type || function_parameter || typedef_function);
        if (!type) return {};
        if (function_parameter && type->kind == NodeKind::FunctionType) {
            auto pointer = fresh(NodeKind::PointerType, *type, *type);
            pointer->children.push_back(std::move(type));
            type = std::move(pointer);
        }
        RuleResult r;
        r.consumed = indices[count - 1] + 1 - i;
        if (d.ellipsis) {
            auto pack = fresh(NodeKind::ParamDecl, *base, *ns[count - 1]);
            pack->is_pack = true;
            pack->children.push_back(std::move(type));
            if (d.name) pack->children.push_back(deep_copy(*d.name));
            r.replacement = std::move(pack);
            return r;
        }
        if (d.name && !typedef_function && type->kind == NodeKind::FunctionType) {
            const bool body = term && (term->kind == NodeKind::Block || term->kind == NodeKind::TryStmt);
            if (!body && !is_punct(term, PunctuatorId::Semicolon)) return {};
            auto fn = fresh(body ? NodeKind::FuncDef : NodeKind::FuncDecl, *base, *term);
            fn->keyword_id = type->keyword_id;
            fn->punct_id = type->punct_id;
            fn->is_volatile_method = type->is_volatile_method;
            fn->is_noexcept = type->is_noexcept;
            fn->children.push_back(std::move(type->children[0]));
            fn->children.push_back(deep_copy(*d.name));
            fn->children.push_back(std::move(type->children[1]));
            if (body) fn->children.push_back(deep_copy(*term));
            r.consumed = indices[count] + 1 - i;
            r.replacement = std::move(fn);
        } else {
            r.replacement = std::move(type);
            if (d.name) r.trailing = deep_copy(*d.name);
        }
        return r;
    }
};

} // namespace

RulePtr make_grouped_declarator_rule() {
    return std::make_unique<GroupedDeclaratorRule>();
}
