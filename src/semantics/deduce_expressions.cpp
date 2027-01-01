// Types of expressions and deduction: the type of an expression (`infer_type`), and the state and memos of the
// question.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/deduce_internal.h"
#include "semantics/operand_validity.h"

namespace deduce_internal {

// #2031 — the ArgList of the member call whose callee `infer_type`'s
// MemberAccess arm is typing RIGHT NOW (set by the CallExpr arm for the
// duration of that one nested call, cleared for everything it reaches
// deeper). The arm has only the callee; without the arguments its
// by-cv pick answered the FIRST same-cv overload (`o.h("x")` with
// `S1 h(int); S2 h(S2);` typed as S1). With them, a set of several
// same-cv candidates is ranked by the one ranker instead.
thread_local const Node* t_member_call_args = nullptr;

// w118 (#2136) — the innermost open `UnevaluatedOperandScope`
// (deduce.h): the `decltype` operand `infer_type` is typing, if any.
thread_local const UnevaluatedOperandScope* t_unevaluated_operand = nullptr;

// w118 r4 (#2136) — set by `unevaluated_member_operator_type` for the
// member call it synthesises (`(a).operator@(b)`): the MemberAccess arm
// then ranks even a LONE member and answers nothing when no member is
// viable, instead of its single-candidate guess — the operator's
// candidate set is decided, not guessed ([over.match.oper]/3).
thread_local const Node* t_operator_member_call = nullptr;

// #2076 — the out-slot `member_access_field_decl` hands the MemberAccess
// arm of `infer_type` for ONE access: the arm writes the DATA MEMBER its
// class lookup found, so the receiver readers of overload_calls.cpp
// (`expr_object_cv`, `receiver_value_category`) learn the cv / reference
// / `mutable` facts of an access whose member NameRef the resolver never
// pinned (`n.children` — a data member is not a call, nothing pins it)
// from the SAME lookup the access's type comes from, not a second one.
// Consumed on entry like `t_member_call_args`, so nothing nested sees it.
thread_local const Declaration** t_member_field_out = nullptr;
thread_local const DecltypeInProgress* t_decltype_in_progress = nullptr;

}  // namespace deduce_internal

// c6f4b r2 — cost of the call-through-object arm of `infer_type`.
// The arm (collector + `pick_best` + the registry probe + a re-infer)
// is asked the SAME question thousands of times per TU: the key hook
// and the IR type lowerer re-expand one alias-template type-id
// (`iterator_t<V>`) into a fresh transient copy at every spelling,
// 265 distinct call sites answered ~8900 times on
// tests/std/ranges/take_drop_view. Two cuts, neither of which may
// change an answer:
//   * a TYPE-DEPENDENT argument makes the call type-dependent
//     ([temp.dep.expr]/3) — no `operator()` can be selected, so the
//     arm answers nothing before collecting;
//   * a POSITIVE answer is memoised on the exact inputs the picker
//     reads: the object (Variable), the callee as written, and per
//     argument its inferred type (structurally, pins included) and
//     the value category deduction reads — plus the scope, the symbol
//     table, the registry and the registry's SIZE (a later instance
//     can only turn "no answer" into an answer, so negative answers
//     are never stored). An argument with no inferred type is not
//     memoised at all.
bool c6f4b_any_dependent(const Node& t) {
    if (t.is_dependent) return true;
    for (const auto& c : t.children) {
        if (c && c6f4b_any_dependent(*c)) return true;
    }
    return false;
}

void append_node_shape(const Node& t, std::string& out) {
    out += std::to_string(static_cast<int>(t.kind));
    out += ',';
    out += std::to_string(static_cast<int>(t.keyword_id));
    out += ',';
    out += std::to_string(static_cast<int>(t.punct_id));
    out += ',';
    out += std::to_string(static_cast<unsigned long long>(t.type_modifiers));
    out += ',';
    out += std::to_string(static_cast<long long>(t.int_value));
    out += ',';
    out += std::to_string(reinterpret_cast<std::uintptr_t>(t.resolved_decl));
    out += ',';
    if (t.kind == NodeKind::FloatLit) {   // by its bits: `0.0` and `-0.0` are two arguments
        std::uint64_t bits = 0;
        static_assert(sizeof bits == sizeof t.float_value);
        std::memcpy(&bits, &t.float_value, sizeof bits);
        out += std::to_string(bits);
        if (t.float_ext()) {
            out += '/' + std::to_string(t.float_ext_sig_hi()) + '/' + std::to_string(t.float_ext_sig()) + '/'
                + std::to_string(t.float_ext_se());
        }
        out += ',';
    }
    if (t.int_literal_form) {   // `char16_t(1)` and `short(1)` differ in the type that is stamped on them
        out += '#' + std::to_string(static_cast<int>(t.int_literal_form)) + ',';
    }
    ast_helpers::append_function_type_flags(t, out);
    out += t.text;
    if (!t.ud_suffix.empty()) (out += '_') += t.ud_suffix;
    out += '(';
    for (const auto& c : t.children) {
        if (c) append_node_shape(*c, out);
        else out += '-';
        out += ';';
    }
    out += ')';
}

struct C6f4bObjectCallMemo {
    const SymbolTable* st = nullptr;
    std::unordered_map<std::string, NodePtr> answers;
};

// See `UntypedObjectCalls`.
struct UntypedObjectCallMemo {
    const int* pins = nullptr;
    int pins_seen = 0;
    std::size_t entries_seen = 0;
    std::unordered_set<std::string> calls;
};
static UntypedObjectCallMemo& untyped_object_call_memo() {
    static thread_local UntypedObjectCallMemo memo;
    return memo;
}
// The calls that are known to have no type as things stand; null when nobody keeps them.
static std::unordered_set<std::string>* untyped_object_calls(const SymbolTable& st) {
    UntypedObjectCallMemo& memo = untyped_object_call_memo();
    if (!memo.pins || !st.instance_registry()) return nullptr;
    const std::size_t entries = st.instance_registry()->entries().size();
    if (memo.pins_seen != *memo.pins || memo.entries_seen != entries) {
        memo.calls.clear();
        memo.pins_seen = *memo.pins;
        memo.entries_seen = entries;
    }
    return &memo.calls;
}

static C6f4bObjectCallMemo& c6f4b_object_call_memo_storage() {
    static thread_local C6f4bObjectCallMemo memo;
    return memo;
}

static C6f4bObjectCallMemo& c6f4b_object_call_memo(const SymbolTable& st) {
    C6f4bObjectCallMemo& memo = c6f4b_object_call_memo_storage();
    if (memo.st != &st) {
        memo.answers.clear();
        memo.st = &st;
    }
    return memo;
}

// See deduce.h. The address test above stays as the in-run guard; this
// is the per-Compiler one (#291: N inputs behave as N processes).
UntypedObjectCalls::UntypedObjectCalls(const int& pins) : before_(untyped_object_call_memo().pins) {
    untyped_object_call_memo().pins = &pins;
    untyped_object_call_memo().calls.clear();
}
UntypedObjectCalls::~UntypedObjectCalls() {
    untyped_object_call_memo().pins = before_;
    untyped_object_call_memo().calls.clear();
}

void reset_deduce_process_state() {
    C6f4bObjectCallMemo& memo = c6f4b_object_call_memo_storage();
    memo.answers.clear();
    memo.st = nullptr;
    nonmember_operator_memos().clear();
    clear_satisfaction_cache();
}

// w118 (#2136) — see deduce.h.
UnevaluatedOperandScope::UnevaluatedOperandScope(const Scope* scope)
    : scope_(scope), saved_(t_unevaluated_operand) {
    t_unevaluated_operand = this;
}

UnevaluatedOperandScope::~UnevaluatedOperandScope() {
    t_unevaluated_operand = saved_;
}

NodePtr infer_unevaluated_type(const Node& expr, SymbolTable& st,
                               const Scope* scope) {
    UnevaluatedOperandScope unevaluated(scope);
    semantics::NttpArgEvaluationForeignQuestion foreign_question;   // gc
    return infer_type(expr, st, scope);
}

// Do two functions of the set return types that are spelled differently? A template beside
// another function: its specialization may.
static bool member_types_differ(const std::vector<Declaration*>& set) {
    const Node* first = nullptr;
    for (const Declaration* d : set) {
        if (d && d->is_template && set.size() > 1) return true;
        if (!d || !d->ast_node || d->ast_node->children.empty() || !d->ast_node->children[0]
            || (d->ast_node->kind != NodeKind::FuncDef && d->ast_node->kind != NodeKind::FuncDecl)) continue;
        const Node* const type = d->ast_node->children[0].get();
        if (first && !types_equal(*first, *type)) return true;
        first = type;
    }
    return false;
}
std::vector<KnownOperand>& known_operands() {
    static thread_local std::vector<KnownOperand> operands;
    return operands;
}
// The entry of the outermost operator that has the operand `node`, the number of entries where none has it.
static std::size_t known_operand(const Node& node) {
    const std::vector<KnownOperand>& operands = known_operands();
    const auto entry_of = [&](const Node* n) {
        return static_cast<std::size_t>(std::find_if(operands.begin(), operands.end(), [&](const KnownOperand& o) {
            return o.node == n; }) - operands.begin());
    };
    const std::size_t at = operands.empty() ? 0 : entry_of(&node);
    return at < operands.size() && operands[at].same_as != &node ? entry_of(operands[at].same_as) : at;
}
// See deduce.h.
OperandCopies::OperandCopies() : before_(known_operands().size()) {}
OperandCopies::OperandCopies(const Node& expr) : before_(known_operands().size()) { add_operands(expr); }
void OperandCopies::add_operands(const Node& expr) {
    for (const NodePtr& c : expr.children) {
        const Node* const bare = c ? ast_helpers::peel_parens(c.get()) : nullptr;
        if (!bare || known_operand(*c) < known_operands().size()) continue;
        known_operands().push_back({c.get(), c.get(), {}, {}});
        if (bare != c.get()) known_operands().push_back({bare, bare, {}, {}});
        if (bare->kind == NodeKind::TernaryExpr) add_operands(*bare);
    }
}
OperandCopies::~OperandCopies() { known_operands().resize(before_); }
void OperandCopies::add(const Node& copy, const Node& of) {
    std::vector<KnownOperand>& operands = known_operands();
    const auto known = std::find_if(operands.begin(), operands.end(), [&](const KnownOperand& o) { return o.node == &of; });
    if (known == operands.end()) return;
    const Node* const operand = known->same_as;
    operands.push_back({&copy, operand, {}, {}});
}
// What a part of the evaluation left open, counted.
static long open_questions() {
    return cut_evaluation_count() + undecided_alias_pick_count() + class_requests_waited_for();
}

// How something is asked for now.
static KnownOperand::Question question_now(SymbolTable& st, const Scope* scope, const InstanceRegistry* registry) {
    const InstanceRegistry* const all = st.instance_registry();
    std::vector<const Node*> answering;
    for (const DecltypeInProgress* d = t_decltype_in_progress; d; d = d->outer) answering.push_back(d->node);
    return {scope, registry, t_unevaluated_operand != nullptr,
            t_unevaluated_operand ? t_unevaluated_operand->scope() : nullptr,
            std::move(answering), t_read_through_captures, all ? all->entries().size() : 0};
}

// See deduce.h.
ArmConversions arm_conversions_once(const Node& e, SymbolTable& st, const Scope* scope,
                                    const std::function<ArmConversions()>& ask) {
    const auto copy = [](const ArmConversions& of) {
        ArmConversions out;
        for (std::size_t i = 0; i < 2; ++i) out.to[i] = of.to[i] ? deep_copy(*of.to[i]) : nullptr;
        return out;
    };
    const std::size_t at = known_operand(e);
    const bool is_operand = at < known_operands().size();
    if (is_operand) {
        const KnownOperand::Question asked = question_now(st, scope, st.instance_registry());
        for (const auto& [question, answer] : known_operands()[at].arms)
            if (question == asked) return copy(answer);
    }
    const long open = open_questions();
    ArmConversions answer;
    {
        const OperandCopies arms(e);
        answer = ask();
    }
    if (is_operand && !answer.waits && open == open_questions())
        known_operands()[at].arms.emplace_back(question_now(st, scope, st.instance_registry()), copy(answer));
    return answer;
}

// See deduce.h.
NodePtr nested_commas(const Node& comma) {
    if (comma.kind != NodeKind::CommaExpr || comma.children.size() < 3) return nullptr;
    NodePtr left = deep_copy(*comma.children[0]);
    for (std::size_t i = 1; i < comma.children.size(); ++i) {
        auto pair = std::make_unique<Node>();
        pair->kind = NodeKind::CommaExpr;
        pair->start_loc = left->start_loc;
        pair->end_loc = comma.children[i]->end_loc;
        pair->tu_index = comma.tu_index;
        pair->tu_order = comma.tu_order;
        pair->in_instance = comma.in_instance;
        pair->children.push_back(std::move(left));
        pair->children.push_back(deep_copy(*comma.children[i]));
        left = std::move(pair);
    }
    return left;
}

static NodePtr infer_type_as_spelled(const Node& expr, SymbolTable& st,
                                     const Scope* scope,
                                     const InstanceRegistry* registry);

namespace deduce_internal {
namespace {

// CPPLET_INFER_MEMO_VERIFY=1: the type of `expr` is `known`.
void check_known_operand(const Node& expr, SymbolTable& st, const Scope* scope,
                         const InstanceRegistry* registry, const Node* known) {
    std::vector<KnownOperand> kept;
    kept.swap(known_operands());
    const NodePtr again = infer_type(expr, st, scope, registry);
    kept.swap(known_operands());
    if (same_inferred_type(again.get(), known)) return;
    std::fprintf(stderr, "internal error: the known type of an operand differs at %zu:%zu\n",
                 static_cast<std::size_t>(expr.start_loc.line), static_cast<std::size_t>(expr.start_loc.column));
    std::abort();
}

}  // namespace
}  // namespace deduce_internal

NodePtr infer_type(const Node& expr,
                    SymbolTable& st,
                    const Scope* scope,
                    const InstanceRegistry* registry) {
    const std::vector<KnownOperand>& operands = known_operands();
    const std::size_t at = known_operand(expr);
    // Not where more is asked for than the type: the member that an access names, the function
    // that the arguments of a call pick.
    const bool is_operand = at < operands.size() && !t_member_field_out && !t_member_call_args;
    const auto question = [&] { return question_now(st, scope, registry); };
    if (is_operand) {
        const auto& types = operands[at].types;
        KnownOperand::Question asked = question();
        const auto answer = [&] {
            return std::find_if(types.begin(), types.end(), [&](const auto& t) { return t.first == asked; });
        };
        auto known = answer();
        if (known == types.end() && !registry) {   // what is known with the instances does without them
            asked.registry = st.instance_registry();
            known = answer();
        }
        if (known != types.end()) {
            NodePtr ty = known->second ? deep_copy(*known->second) : nullptr;
            if (operand_type_memo_verify()) check_known_operand(expr, st, scope, registry, ty.get());
            return ty;
        }
    }
    const long open = is_operand ? open_questions() : 0;
    NodePtr ty = infer_type_as_spelled(expr, st, scope, registry);
    drop_cv_over_reference_in(ty, st, scope, registry);
    if (ty) {
        NodePtr& object = ty->kind == NodeKind::ReferenceType && !ty->children.empty()
            ? ty->children[0] : ty;
        if (object) {
            if (NodePtr array = array_with_element_cv(*object, st, scope, registry))
                object = std::move(array);
        }
    }
    if (is_operand && open == open_questions())
        known_operands()[at].types.emplace_back(question(), ty ? deep_copy(*ty) : nullptr);
    return ty;
}

bool names_variable_of_its_definition(const Node& n, const Declaration& found,
                                      const Scope* scope) {
    const Declaration* pin = n.resolved_decl;
    if (!pin || pin == &found || pin->kind != DeclKind::Variable || pin->is_dependent
        || found.kind == DeclKind::TemplateParam || !pin->owning_scope || !found.owning_scope
        || pin->owning_scope == found.owning_scope) return false;
    auto is_namespace = [](const Scope* s) {
        return s->kind == ScopeKind::Namespace || s->kind == ScopeKind::Global;
    };
    if (!is_namespace(pin->owning_scope)) return false;
    if (is_namespace(found.owning_scope)) return true;
    // A member of a base class that was not known yet hides the variable.
    for (const Scope* s = scope; s; s = s->parent)
        if (s == pin->owning_scope) return false;
    return scope != nullptr;
}

// The type of the operand that a conditional or a comma hands on. `infer_type` leaves the
// cv of the object off a member of it (`cs.m`), as an unparenthesised `decltype` wants.
static NodePtr type_with_object_cv(const Node& expr, SymbolTable& st, const Scope* scope,
                                   const InstanceRegistry* registry) {
    return qualify_member_expression_type(infer_type(expr, st, scope, registry), expr,
                                          DecltypeCategoryContext{&st, scope, registry});
}

static NodePtr infer_type_as_spelled(const Node& expr,
                                     SymbolTable& st,
                                     const Scope* scope,
                                     const InstanceRegistry* registry) {
    // A literal carrying a `ud_suffix` IS a call to the matching
    // literal operator ([lex.ext]/2), so its value type is that
    // operator's RETURN type, not the constant's own. `resolve_udl`
    // (overload_operators.cpp) pins the operator on the literal node. Without
    // this, `13d` reported `int`, `resolve_operator` found no class
    // `operator==` for `day{13} == 13d`, and the comparison silently
    // fell back to a builtin `==` between a struct and an int (#498).
    if (!expr.ud_suffix.empty()
        && (expr.kind == NodeKind::IntegerLit
            || expr.kind == NodeKind::FloatLit
            || expr.kind == NodeKind::CharLit
            || expr.kind == NodeKind::StringLit)) {
        // #2207: auto inference also runs before resolve_udl. The raw
        // literal type is not an approximation of the operator's result:
        // committing it would permanently replace the auto anchor. Wait
        // for the operator pin; resolve_udl ranks its suffix-free clone.
        if (!expr.resolved_decl || !expr.resolved_decl->ast_node)
            return nullptr;
        const Node& fn = *expr.resolved_decl->ast_node;
        if ((fn.kind == NodeKind::FuncDef
             || fn.kind == NodeKind::FuncDecl)
            && !fn.children.empty() && fn.children[0]) {
            if (NodePtr ret =
                    resolved_return_type(*expr.resolved_decl, fn)) {
                return ret;
            }
        }
        return nullptr;
    }
    switch (expr.kind) {
        case NodeKind::ThisExpr:
            // #2300 T7d-4 review r2 — a lambda's `this` reads its capture
            // (bind_capture_types): the captured pointer, or the address
            // of the captured copy (`[*this]`, `int_value` 1).
            if (!expr.children.empty() && expr.children[0]) {
                NodePtr ct = infer_type(*expr.children[0], st, scope, registry);
                // Scope-less (a `decltype` keyed outside its body): the
                // capture member's declared type, through its pin.
                if (!ct) {
                    const Node& ma = *expr.children[0];
                    const Declaration* fd = ma.children.size() == 2 && ma.children[1]
                                                ? ma.children[1]->resolved_decl : nullptr;
                    const Node* dn = fd ? fd->ast_node.get() : nullptr;
                    if (dn && (dn->kind == NodeKind::VarDecl || dn->kind == NodeKind::FieldDecl)
                        && !dn->children.empty() && dn->children[0])
                        ct = deep_copy(*dn->children[0]);
                }
                if (!ct) return nullptr;
                if (expr.int_value != 1) {
                    // A prvalue pointer: the member read through the
                    // (const) closure is `S* const`; `this` is `S*`
                    // ([expr.type]/2 drops a prvalue's top-level cv).
                    const Node* pt = ast_helpers::peel_cv(ct.get());
                    if (pt && pt->kind == NodeKind::ReferenceType && !pt->children.empty())
                        pt = ast_helpers::peel_cv(pt->children[0].get());
                    return pt ? deep_copy(*pt) : nullptr;
                }
                // #2300 T7d-4 — `[*this]`: the address of the captured
                // copy, a member of the closure's own object, so `const T*`
                // in a non-mutable lambda ([expr.prim.lambda.closure]/12).
                const Node* cc = ast_helpers::peel_cv(ct.get());
                const bool already_const =
                    ct->kind == NodeKind::QualifiedType && ct->keyword_id == KeywordId::Const;
                if (cc && cc->kind != NodeKind::ReferenceType && !already_const
                    && closure_object_is_const(scope)) {
                    auto q = std::make_unique<Node>();
                    q->kind = NodeKind::QualifiedType;
                    q->keyword_id = KeywordId::Const;
                    q->start_loc = expr.start_loc;
                    q->end_loc = expr.end_loc;
                    q->children.push_back(std::move(ct));
                    ct = std::move(q);
                }
                auto p = std::make_unique<Node>();
                p->kind = NodeKind::PointerType;
                p->start_loc = expr.start_loc;
                p->end_loc = expr.end_loc;
                p->children.push_back(std::move(ct));
                return p;
            }
            return infer_this_type(expr, scope);
        case NodeKind::IntegerLit: {
            // [lex.icon]/3 — the ONE literal-typing rule
            // (builtin_kinds.h): the suffix, the base and the value on
            // the compilation's target, so `0u`, `0ul`, `0ull` round-
            // trip as their declared types, `5000000000u` is unsigned
            // LONG on LP64 (`unsigned long long` on ILP32) and
            // `0x80000000` is `unsigned int` (#2299). Template deduction
            // reads this back to bind `T` — without the suffix
            // `rotl(0x80000000u, 1)` deduced `T = int`.
            const std::optional<target::IntKind> k =
                semantics::integer_literal_kind_of(
                    expr, st.target_info());
            if (!k) return nullptr;
            return semantics::int_kind_type_node(*k, expr);
        }
        case NodeKind::BoolLit:
        case NodeKind::NoexceptExpr:   // [expr.unary.noexcept]/1, before it has its value
            return make_builtin(KeywordId::Bool, expr);
        case NodeKind::NullPtrLit:
            // `nullptr` is of type `std::nullptr_t` ([lex.nullptr]).
            // cpplet uses a `BuiltinType(Nullptr)` sentinel so the
            // overload picker can spot it without dragging in
            // <cstddef>. Conversion to any pointer / pointer-to-
            // member ranks as a standard conversion.
            return make_builtin(KeywordId::Nullptr, expr);
        case NodeKind::CharLit:
            // #2203 — the encoding prefix is part of the literal's type,
            // not only its representation in IR ([lex.ccon]).
            switch (expr.keyword_id) {
                case KeywordId::Char8T:
                case KeywordId::Char16T:
                case KeywordId::Char32T:
                case KeywordId::WCharT:
                    return make_builtin(expr.keyword_id, expr);
                default:
                    // An ordinary multicharacter literal (`'ab'`) is
                    // an `int` ([lex.ccon]/3) — the one mapping.
                    return make_builtin(
                        semantics::character_literal_kind_of(expr)
                                == target::IntKind::Int
                            ? KeywordId::Int : KeywordId::Char,
                        expr);
            }
        case NodeKind::RequiresExpr:   // [expr.prim.req]/1
            return make_builtin(KeywordId::Bool, expr);
        case NodeKind::SizeofExpr:
        case NodeKind::SizeofType:
        case NodeKind::SizeofPack:
            // #952 — `sizeof e`, `sizeof(T)` and `sizeof...(pack)` are
            // all prvalues of type `std::size_t`
            // ([expr.sizeof]/1,6, [expr.prim.fold]) whatever the
            // operand is, dependent operands included. Without this
            // case `infer_type` answered NULL for every one of them,
            // and the null propagated three ways:
            //   * `f(sizeof(int))` could not deduce its argument at
            //     all and lowered to `Placeholder "call target
            //     unresolved"`;
            //   * the intrinsics' `decltype` fold (intrinsics.cpp)
            //     asks `infer_type` for the operand's type, so
            //     `using size_t = decltype(sizeof(0));` — how
            //     <cstddef> spells it — never folded, leaving the
            //     bare `DecltypeExpr` for the traits to classify.
            //     `__is_integral` wants a `BuiltinType` and answered
            //     a silent `false` for `is_integral_v<std::size_t>`;
            //   * that wrong `false` made `vector::assign`'s
            //     `requires (!is_integral_v<InputIt>)` TRUE for an
            //     integral `InputIt`, so `v.assign(other.size(),
            //     0xFF)` picked the iterator-pair template that the
            //     constraint exists to exclude — the parser rung's
            //     blocker.
            // `SizeofPack` is listed for completeness and is
            // currently UNREACHABLE: the pack size folds to a plain
            // `int` literal before this switch sees it, which is its
            // own defect (#953). It will start answering here the
            // moment that fold stops pre-empting it.
            //
            // The verdict matches what every other layer already
            // gives this shape: `peel_arith_operand_type` above,
            // overload_types.cpp's `alias_target_type`, lower_type.cpp's
            // `decltype(sizeof …)` leg and specialize.cpp all answer
            // `unsigned long`.
            return make_size_t_builtin(expr, st.target_info());
        case NodeKind::TypeidExpr: {
            // #2886 — [expr.typeid]/1: an lvalue of type `const
            // std::type_info`, whatever the operand. Without this case
            // the operand type was NULL, `resolve_operator` found no
            // `type_info::operator==` for `typeid(S) == ti()`, and the
            // comparison fell to a built-in `==` between the TypeId
            // cell's address and the bytes of the object `ti()` refers
            // to — always false. (`typeid(a) == typeid(b)` compared two
            // addresses, right only by luck.) Null without <typeinfo>:
            // [expr.typeid] makes that program ill-formed.
            NodePtr ti = std_class_type(st, "type_info", expr);
            if (!ti) return nullptr;
            auto cv = std::make_unique<Node>();
            cv->kind = NodeKind::QualifiedType;
            cv->keyword_id = KeywordId::Const;
            cv->start_loc = expr.start_loc;
            cv->end_loc = expr.end_loc;
            cv->children.push_back(std::move(ti));
            return cv;
        }
        case NodeKind::FloatLit: {
            // [lex.fcon]/1 — the ONE floating-literal rule
            // (`floating_literal_kind_of`): `3.14` double, `3.14f`
            // float, `3.14L` long double.
            const std::optional<target::FloatKind> k =
                semantics::floating_literal_kind_of(expr, st.target_info());
            if (!k) return nullptr;
            // The literal's TYPE is its suffix's keyword (`1.0f32` is a
            // `_Float32`, not the `float` of its format — #2300 T6 S4
            // review B1): an extended keyword is spelled as such; the
            // standard three through their kind.
            if (expr.keyword_id != KeywordId::Float && expr.keyword_id != KeywordId::Double
                && semantics::is_floating_type_keyword(expr.keyword_id)) {
                auto t = std::make_unique<Node>();
                t->kind = NodeKind::BuiltinType;
                t->keyword_id = expr.keyword_id;
                t->start_loc = expr.start_loc;
                t->end_loc = expr.end_loc;
                return t;
            }
            return semantics::float_kind_type_node(*k, expr);
        }
        case NodeKind::TemplateId: {
            if (NodePtr vt = variable_template_specialization_type(expr, st, scope, registry))
                return vt;
            // w73 — a template-id pinned to a FUNCTION template
            // specialisation (overload_candidates.cpp `pin_single_specialization`
            // / `select_function_by_target`, [temp.arg.explicit]/4 and
            // [over.over]) is an lvalue of that function's type, not a
            // type-id.
            if (const Declaration* d = expr.resolved_decl) {
                if (d->kind == DeclKind::Function && !d->template_decl_node) {
                    if (NodePtr fnt = synth_function_type(*d, expr, &st)) {
                        return fnt;
                    }
                }
            }
            // Wave d13 residue — a concept-id is an expression, a
            // prvalue of type `bool` ([expr.prim.id]/4, [temp.names]/8),
            // not a type: read as the type `Yes<int>` it deduced
            // `T = Yes<int>` for a user `template <class T> bool
            // operator!(T)` and `!Yes<int>` called it, where no operand
            // of class or enumeration type means the built-in `!`
            // ([over.match.oper]/1).
            if (!expr.children.empty() && expr.children[0]) {
                const Node& head = *expr.children[0];
                const Declaration* hd = head.resolved_decl;
                if (!hd && head.kind == NodeKind::QualifiedName
                    && !head.children.empty() && head.children.back()) {
                    hd = head.children.back()->resolved_decl;
                }
                if (hd && hd->kind == DeclKind::Concept) {
                    return make_builtin(KeywordId::Bool, expr);
                }
                // A function template-id no pass has identified yet has no
                // type: read as the type `f<int>` it gave `auto p = &f<int>;`
                // a pointer to it, for good (#2005).
                const auto function_template = [](const Declaration* t) {
                    if (!t || !t->template_decl_node) return false;
                    const Node* w = template_wrapped_decl(*t->template_decl_node);
                    return w && (w->kind == NodeKind::FuncDef || w->kind == NodeKind::FuncDecl);
                };
                // Its arguments may say it all the same: `decltype(f<int>)`.
                if (function_template(hd)) return type_of_named_specialization(expr, hd, st);
                // `Tm<int>::tg<int>` where nothing names the member yet: an
                // expression all the same, for a type wears `typename` or is
                // resolved.
                if (!hd && head.kind == NodeKind::QualifiedName && !expr.is_dependent
                    && std::any_of(head.children.begin(), head.children.end(),
                                   [](const NodePtr& c) {
                                       return c && c->kind == NodeKind::TemplateId;
                                   }))
                    return nullptr;
                if (!hd && head.kind == NodeKind::QualifiedName && !head.children.empty()
                    && head.children.back()
                    && st.member_variable_template_names.count(head.children.back()->text))
                    return nullptr;
                // An overload set is left unpinned on the head.
                if (!hd && scope && !head.is_dependent
                    && (head.kind == NodeKind::NameRef || head.kind == NodeKind::QualifiedName)) {
                    LookupRequest req;
                    if (head.kind == NodeKind::NameRef) req.path = {head.text};
                    else for (const auto& c : head.children) if (c) req.path.push_back(c->text);
                    req.from_scope = const_cast<Scope*>(scope);
                    req.kind = LookupKind::Ordinary;
                    req.tu = head.tu_index;
                    // (The instances made already are found beside the template.)
                    // The declarations of one template agree.
                    NodePtr type;
                    std::string shape;
                    int templates = 0;
                    for (const Declaration* c : lookup_declared_before(st, req, head.tu_order).candidates) {
                        if (!function_template(c)) continue;
                        NodePtr of_this = type_of_named_specialization(expr, c, st);
                        std::string its_shape;
                        if (of_this) append_node_shape(*of_this, its_shape);
                        if (!of_this || (templates++ && its_shape != shape)) return nullptr;
                        type = std::move(of_this);
                        shape = std::move(its_shape);
                    }
                    if (type) return type;
                }
            }
            // A TemplateId is already a type-shape node; deep-copy
            // so the caller's `owned_storage` retains lifetime.
            return deep_copy(expr);
        }
        case NodeKind::ReflectionExpr: {
            // `^^operand` always evaluates to a `std::meta::info`
            // prvalue per [expr.reflect]/4. Synthesise the
            // qualified name `std::meta::info`; the rest of the
            // pipeline resolves it through ordinary lookup.
            auto qn = std::make_unique<Node>();
            qn->kind = NodeKind::QualifiedName;
            qn->start_loc = expr.start_loc;
            qn->end_loc = expr.end_loc;
            auto add_part = [&](std::string_view text) {
                auto nr = std::make_unique<Node>();
                nr->kind = NodeKind::NameRef;
                nr->text = text;
                nr->start_loc = expr.start_loc;
                nr->end_loc = expr.end_loc;
                qn->children.push_back(std::move(nr));
            };
            add_part("std");
            add_part("meta");
            add_part("info");
            return qn;
        }
        case NodeKind::LambdaExpr: {
            // The lower-lambdas pass stashed the synth'd closure
            // class name on `expr.text`. Return it as a NameRef so
            // the lambda's value-type is the closure class — that
            // gives `auto f = lambda;` its proper type and lets the
            // picker dispatch `f(args)` through the class's
            // `operator()`.
            if (expr.text.empty()) return nullptr;
            auto nr = std::make_unique<Node>();
            nr->kind = NodeKind::NameRef;
            nr->text = expr.text;
            nr->start_loc = expr.start_loc;
            nr->end_loc = expr.end_loc;
            // #1192 — PIN the closure class. This node is BORN here,
            // long after `mark_dependent_names` walked the tree, so
            // the resolver's phase-1 binding never sees it and the
            // pin stayed null on a type that is as concrete as any
            // other class. Deduction then copies the unpinned leaf
            // into the mapping, and every key holding a closure type
            // (`isort<int, 4, __lambda_0>`) reads "unresolved name" to
            // any consumer that asks about the pin — which is exactly
            // what C-4 rule (a) of docs/design/consolidation/
            // instance-aliases.md wants to be able to refuse. The
            // closure class is hoisted to the front of its innermost
            // enclosing namespace by `lower_lambdas`, so ordinary
            // lookup from the lambda's own scope reaches it; the name
            // is `__lambda_N`, unique by construction, so the
            // single-candidate rule `lookup_name_decl` enforces is
            // never in doubt.
            nr->resolved_decl =
                lookup_name_decl(*nr, st, scope ? scope : &st.root());
            return nr;
        }
        case NodeKind::NameRef: {
            const Declaration* d = lookup_name_decl(expr, st, scope);
            // #1203 — `lookup_name_decl` needs a live scope handle, and
            // several callers run SCOPE-LESS: `try_reduce_decltype_arg`
            // (instantiate_aliases.cpp) spells a registry key with `scope ==
            // nullptr`, and the IR lowerer walks off-tree instance
            // bodies the same way. Those callers each grew their OWN
            // one-shot fallback to the `resolved_decl` that
            // `mark_dependent_names` pinned — but only for a BARE
            // top-level NameRef, so the moment the operand was compound
            // (`s.m`, `*p`, `a + b`, `p[0]`, `f()`) this arm was reached
            // by RECURSION, answered null, and the whole inference
            // failed. Ask the pin here, at the one place that knows the
            // name, so every recursive caller gets the same answer.
            // Deliberately confined to the SCOPE-LESS callers. With a
            // live scope, `lookup_name_decl` is authoritative and a
            // miss is an answer — widening the arm there changed which
            // `operator=` the picker chose for `c = d = e = 7`
            // (tests/unit/tree_interp/chained_user_assignment_uses_
            // implicit_copy), because an argument that used to reach
            // `rank_args_vec` untyped (and skip its conversion check)
            // suddenly ranked. Scope-less there is no lookup at all, so
            // the pin is strictly more information than the null the
            // old code returned.
            if (!d && !scope) d = expr.resolved_decl;
            // Of several functions the one that was selected ([over.over]/1).
            if (!d && expr.resolved_decl && expr.resolved_decl->kind == DeclKind::Function
                && !expr.resolved_decl->is_template) d = expr.resolved_decl;
            // A name of an alias template's or default argument's type-id was
            // looked up where that is written: `f` of `namespace v { long f;
            // template<class X> using t = decltype(f); }` is no other `f`
            // visible from the use.
            if (d && names_variable_of_its_definition(expr, *d, scope)) d = expr.resolved_decl;
            if (d) {
                if (const Node* t = type_slot_of(*d)) {
                    // The slot may still be an unresolved `auto`
                    // placeholder when we run ahead of
                    // `resolve_auto_types` (#667).
                    NodePtr ty = infer_through_auto_init(*d, st, scope);
                    if (!ty) {
                        ty = deep_copy(*t);
                        name_types_of_decltypes(ty, *d, st, scope, registry);
                    }
                    drop_cv_over_reference(ty, *d, st, scope, registry);
                    // `subrange words(b, e);` whose guide waits for a round: no type yet.
                    // (Nor has its capture, a member of the closure.)
                    if (d->ast_node && d->ast_node->kind == NodeKind::VarDecl && d->owning_scope
                        && (d->owning_scope->kind != ScopeKind::Class || (d->owning_scope->owning_decl
                            && d->owning_scope->owning_decl->name.rfind("__lambda_", 0) == 0))
                        && semantics::is_undeduced_class(*ty, d->owning_scope)) return nullptr;
                    // [dcl.fct]/5: a PARAMETER declared `T a[N]` /
                    // `T a[]` (directly or through an alias, `A10 a`)
                    // has type `T*`, and one declared with a function
                    // type a pointer to it — `decltype(a)`, `sizeof(a)`
                    // and deduction from `a` see the adjusted type,
                    // which is the one its slot has.
                    if (adjust_array_parameter_type(ty, *d, st, scope,
                                                    registry)) {
                        return ty;
                    }
                    // #3031 — a constexpr variable is const.
                    qualify_constexpr_object(ty, *d, st, scope, registry);
                    return ty;
                }
                if (NodePtr ty = captured_name_type(*d, st, registry)) return ty;
                // #2586 — a structured binding `resolve_auto_types` has
                // not typed yet: its type is known as soon as its
                // initializer's is, exactly like the `auto&` variable
                // above, so answer it the same way — computed, not
                // stored (resolve_auto stores it, with the registry
                // that reaches substituted instance members). A
                // dependent source has no answer yet.
                if (d->ast_node
                    && d->ast_node->kind == NodeKind::StructuredBindingDecl) {
                    return infer_structured_binding_type(
                        *d, st, registry, [](const Node& src) {
                            return !type_mentions_dependent(src);
                        });
                }
                if (const Node* et = type_slot_of_enumerator(
                        *const_cast<Declaration*>(d))) {
                    return deep_copy(*et);
                }
                // A NameRef that resolves to a free function (no
                // type slot per `type_slot_of`) has a synthesisable
                // type: `FunctionType(ret_type, params)`. This makes
                // `auto fp = freefunc;` deduce `void(*)()` once the
                // standard array/function decay applies in
                // resolve_auto.
                if (NodePtr fnt = synth_function_type(*d, expr, &st)) return fnt;
            }
            return nullptr;
        }
        case NodeKind::QualifiedName: {
            // `ns::name` — route through the resolved Declaration
            // pinned by `mark_dependent_names` (the same path that
            // `lower_qualified_name` consumes downstream). Falls
            // back to the leaf NameRef's `resolved_decl` if the
            // QualifiedName itself doesn't carry one. This unlocks
            // ADL on globals reached via a qualified name —
            // `std::cout << x` needs `infer_type(std::cout)` to
            // return the `basic_ostream<char>` class type so the picker can
            // associate the std namespace.
            const Declaration* d = expr.resolved_decl;
            if (!d && !expr.children.empty() && expr.children.back()) {
                d = expr.children.back()->resolved_decl;
            }
            // `using M = decltype(m);` then `M::name`: a static member, which nothing has bound. A member of the
            // object is left without a type: under `&` it would make a plain pointer of `&T::m`.
            if (!d && expr.children.size() == 2 && expr.children[0] && expr.children[1]
                && expr.children[0]->kind == NodeKind::NameRef && expr.children[1]->kind == NodeKind::NameRef) {
                const Declaration* const alias = expr.children[0]->resolved_decl;
                const Declaration* const cls = alias && alias->kind == DeclKind::Type && !alias->is_template
                    ? class_of_named_type(*expr.children[0], *alias, st, scope, registry) : nullptr;
                const Scope* const in = cls ? class_scope_of(*cls) : nullptr;
                const auto* const found = in ? in->find_direct(expr.children[1]->text) : nullptr;
                if (found && found->size() == 1 && found->front()->kind == DeclKind::Variable
                    && found->front()->is_static_member) d = found->front();
            }
            // `V<int>::e`, named before there was `V<int>`: its pin is the enumerator of the
            // template, and the enumeration of the instance is another type.
            if (d && d->kind == DeclKind::Enumerator && declared_in_template(*d) && !tree_has_dependent_name_ref(expr))
                if (const Declaration* const own = member_in_instance(expr, st, scope); own && own->kind == DeclKind::Enumerator)
                    d = own;
            if (d) {
                if (const Node* t = type_slot_of(*d)) {
                    NodePtr ty = deep_copy(*t);
                    drop_cv_over_reference(ty, *d, st, scope, registry);
                    // #3031 — a constexpr variable is const.
                    qualify_constexpr_object(ty, *d, st, scope, registry);
                    return ty;
                }
                if (const Node* et = type_slot_of_enumerator(
                        *const_cast<Declaration*>(d))) {
                    return deep_copy(*et);
                }
                // Same synthesis the NameRef arm does: a QUALIFIED
                // name denoting a free function has no type slot, so
                // without this the argument reached the picker with NO
                // type at all and `rank_args_vec` rejected every
                // concrete candidate (its CB-30 "unknown-typed arg"
                // guard). Before #1515, `std::cout << std::endl` found no
                // viable `operator<<(__ostream&, __ostream_manip)` and
                // degraded to the built-in `<<` — the newline was
                // silently dropped. #1118.
                if (NodePtr fnt = synth_function_type(*d, expr, &st)) return fnt;
            }
            return nullptr;
        }
        case NodeKind::ThrowExpr: case NodeKind::DeleteExpr:   // [expr.throw]/1, [expr.delete]/1
            return make_builtin(KeywordId::Void, expr);
        case NodeKind::NewExpr: {
            // `new T(args)` / `new T{args}` → `T*`; `new T[N]` → `T*`
            // (decayed). The expression's TYPE is a pointer to the
            // new'd element. Picker uses `infer_type` to deduce a
            // template ctor's `U` against a `new`-prvalue arg
            // (`Cls<int[]>(new int[3])` shape). Without this branch
            // the call site silently can't deduce U and
            // `try_instantiate_ctor_template` fails — the ctor
            // template never materialises and the default-init path
            // leaves the receiver's pointer field null. CB-130.
            // The placement form, `new (p) T`, has the arguments of the
            // parentheses in front of the type.
            const std::size_t type_slot = expr.is_pack ? 1 : 0;
            if (expr.children.size() <= type_slot || !expr.children[type_slot]) return nullptr;
            const Node* tgt = expr.children[type_slot].get();
            // Array form `new T[N]` carries an `ArrayType(T, N)` slot;
            // the result type per [expr.new]/2 is `T*` (decayed).
            if (tgt->kind == NodeKind::ArrayType
                && !tgt->children.empty()
                && tgt->children[0]) {
                tgt = tgt->children[0].get();
            }
            // `new C(1)` before the class is deduced has no type yet, nor has `new auto(e)`.
            if (semantics::is_undeduced_class(*tgt, scope) || type_contains_auto_anchor(*tgt)) return nullptr;
            auto ptr = std::make_unique<Node>();
            ptr->kind = NodeKind::PointerType;
            ptr->start_loc = expr.start_loc;
            ptr->end_loc = expr.end_loc;
            ptr->children.push_back(deep_copy(*tgt));
            return ptr;
        }
        case NodeKind::StringLit: {
            // `"..."` → `const char*`. Synthesise the type so the
            // overload picker can match against
            // `operator<<(Ostream&, const char*)` etc. The literal's
            // encoding prefix (carried as `keyword_id` per the
            // string-literal rule) determines the element type:
            // `L"…"` → `const wchar_t*`, `u"…"` → `const char16_t*`,
            // `U"…"` → `const char32_t*`, `u8"…"` → `const char8_t*`.
            KeywordId elem_kw = expr.keyword_id;
            if (elem_kw != KeywordId::WCharT
                && elem_kw != KeywordId::Char8T
                && elem_kw != KeywordId::Char16T
                && elem_kw != KeywordId::Char32T) {
                elem_kw = KeywordId::Char;
            }
            auto inner = make_builtin(elem_kw, expr);
            auto cv = std::make_unique<Node>();
            cv->kind = NodeKind::QualifiedType;
            cv->keyword_id = KeywordId::Const;
            cv->start_loc = expr.start_loc;
            cv->end_loc = expr.end_loc;
            cv->children.push_back(std::move(inner));
            auto ptr = std::make_unique<Node>();
            ptr->kind = NodeKind::PointerType;
            ptr->start_loc = expr.start_loc;
            ptr->end_loc = expr.end_loc;
            ptr->children.push_back(std::move(cv));
            return ptr;
        }
        case NodeKind::CallExpr:
        case NodeKind::BinaryOp:
        case NodeKind::UnaryOp:
        case NodeKind::PostfixUnaryOp:
        case NodeKind::SubscriptExpr:
        case NodeKind::CommaExpr: {
            if (expr.kind == NodeKind::CallExpr && !expr.resolved_decl) {
                // `x.~T()` ([expr.prim.id.dtor]/3).
                if (!expr.children.empty() && expr.children[0] && expr.children[0]->is_destructor_name)
                    return make_builtin(KeywordId::Void, expr);
                if (NodePtr t = explicit_nullary_call_type(expr, st)) return t;
            }
            if ((expr.kind == NodeKind::CallExpr || expr.kind == NodeKind::SubscriptExpr) && !expr.resolved_decl)
                if (const NodePtr call = explicit_object_call(expr, st, scope))
                    return infer_type(*call, st, scope, registry);
            if (expr.kind == NodeKind::CommaExpr
                && !value_category::is_overloaded_comma(expr)) {
                // c6f7 — [expr.comma]/1: "The type and value of the result
                // are the type and value of the right operand; the result
                // is of the same value category as its right operand". No
                // arm answered it, so every `decltype(e1, e2)` — the
                // expression-SFINAE idiom `-> decltype(t.mem(), int())` —
                // denoted nothing and the instance lost its return type,
                // and `return p, q;` left a deduced `auto` return open.
                // Same answer as the lowerer's CommaExpr arm, whose
                // ExprBlock takes the last operand's type (lower_expr.cpp);
                // a user `operator,` is the pinned-call reading below.
                //
                // [over.match.oper]/1: an operand of CLASS or ENUMERATION
                // type makes a user `operator,` a candidate, and then the
                // built-in reading above is not the answer. #782: the
                // resolver dispatches it — a pair a user candidate wins is
                // a two-operand CommaExpr pinned to that `operator,`
                // (`value_category::is_overloaded_comma`), answered by the
                // pinned-call block this arm shares with every other
                // operator. An UNPINNED comma answers only when BOTH
                // operands are provably of a type no `operator,` can take —
                // a built-in or a pointer, seen through references, cv and
                // aliases — and otherwise declines (untyped stays loud; an
                // unknown operand type is not a proof, and a class operand
                // the resolver has not seen yet may still dispatch).
                //
                // #2741 — a class or enumeration operand is decided too
                // when the operator resolution's OWN candidate set
                // (`operator_candidates`, the lookup `resolve_operator`
                // runs) is complete and holds nothing viable: then no
                // `operator,` can be selected and the built-in comma is
                // the reading — `auto& [c, d] = (n, m);` typed its
                // initialiser as nothing, and a tuple-like `m` was
                // decomposed member-wise.
                if (expr.children.size() < 2) return nullptr;
                const KnownOperands operands_of_this(expr);   // asked once each: a list nests as deep as it is long
                bool user_operator_possible = false;
                NodePtr last;   // read once: `(a, (b, (c, ...)))` nests as deep as its pack
                for (const auto& op : expr.children) {
                    if (!op) return nullptr;
                    NodePtr ot = infer_type(*op, st, scope, registry);
                    if (ot && &op == &expr.children.back()) last = deep_copy(*ot);
                    peel_arith_operand_type(ot, expr, st.target_info());
                    reduce_arith_operand_aliases(ot, st, expr);
                    if (!ot) return nullptr;
                    // #1723 — an ARRAY, a pointer-to-member and a
                    // function operand are no class or enumeration
                    // either ([over.match.oper]/1), so no `operator,`
                    // can take them: `(arr, arr[1])` is decided too.
                    if (ot->kind != NodeKind::BuiltinType
                        && ot->kind != NodeKind::PointerType
                        && ot->kind != NodeKind::ArrayType
                        && ot->kind != NodeKind::MemberPointerType
                        && ot->kind != NodeKind::FunctionType) {
                        user_operator_possible = true;
                    }
                }
                // Of `a, b, c` each operand is asked with the one before it,
                // the pairs `resolve_comma_operators` splits the list by.
                const Scope* const from = scope || !t_unevaluated_operand ? scope : t_unevaluated_operand->scope();
                for (std::size_t i = 1; user_operator_possible && i < expr.children.size(); ++i) {
                    const std::vector<const Node*> pair{expr.children[i - 1].get(), expr.children[i].get()};
                    // #2741 r2 — scope-less (the key hook typing a
                    // decltype early), `operator_candidates` has every
                    // `operator,` of the program: only an empty set is a
                    // proof there.
                    // A template is asked for its deduction too: `T*` takes no `short`.
                    if (from && operator_order_provably_unviable(st, pair, from, "operator,", registry)) continue;
                    if (expr.children.size() == 2 && choose_operator(expr, st, from).built_in) continue;
                    const OperatorCandidates cands = operator_candidates(st, pair, from, "operator,", registry);
                    if (from || !cands.complete || cands.any()) {
                        if (!t_unevaluated_operand || expr.resolved_decl) return nullptr;
                        if (const NodePtr nested = nested_commas(expr))
                            return infer_type(*nested, st, scope, registry);
                        return unevaluated_member_operator_type(expr, st, from, registry);
                    }
                }
                return qualify_member_expression_type(
                    std::move(last), *expr.children.back(), DecltypeCategoryContext{&st, scope, registry});
            }
            // `&fn` where fn is a free function yields a function
            // pointer with the function's noexcept spec. We compute
            // the FunctionType via the operand's NameRef path and
            // wrap it in PointerType — gives the overload picker
            // the canonical `R(*)(Args) [noexcept]` arg type.
            // L7 (#1776) — a `&` the resolver PINNED to a user
            // `operator&` is that call ([over.match.oper]/2: the
            // operator notation is `operator&(c)` / `c.operator&()`),
            // and its type is the selected function's return type —
            // the pinned-call block below. Read as the built-in
            // address-of, `&c` typed `C*` while it IS an `It`, and
            // the enclosing `&c + 1` found no `operator+(It, int)`
            // candidate and fell to a built-in add on the struct.
            const bool amp_is_user_operator =
                expr.resolved_decl
                && expr.resolved_decl->kind == DeclKind::Function;
            if (expr.kind == NodeKind::UnaryOp
                && expr.punct_id == PunctuatorId::Amp
                && expr.children.size() == 1
                && !amp_is_user_operator) {
                // #828 — [expr.unary.op]/4: when the operand is a
                // qualified-id naming a NON-STATIC member, `&C::m` is
                // a POINTER TO MEMBER, not an ordinary pointer.
                // Without this leg `auto p = &S::get;` and every
                // deduced `template<class F> f(F)` called with
                // `&S::get` (exactly `std::function`'s
                // `__fn_holder<R, F, Args...>`) came back typed
                // `int(*)()`, so the later `(s.*p)()` reading found no
                // MemberPointerType and lowered to a Placeholder.
                const Declaration* member =
                    addressed_member_decl(*expr.children[0]);
                NodePtr inner_ty = infer_type(*expr.children[0], st, scope, registry);
                // `&"abc"` points to the array (#2517).
                if (ast_helpers::peel_parens(expr.children[0].get())->kind == NodeKind::StringLit)
                    if (NodePtr literal = string_literal_lvalue_type(*expr.children[0])) inner_ty = std::move(literal);
                // `&f<int>` before `f` is resolved: which function it names is not known yet.
                if (inner_ty && is_the_operand_itself(*inner_ty, *expr.children[0])) return nullptr;
                // `&declval<T&>()`: the reference is behind `add_rvalue_reference<T&>::type` (#2766).
                if (const Node* t = member ? nullptr : peel_type_alias_chain(inner_ty.get(), st, scope, registry);
                    t && (t->kind == NodeKind::QualifiedName || t->kind == NodeKind::TemplateId)
                    && unevaluated_type_spells_reducible_alias(*t)) {
                    NodePtr reduced = deep_copy(*t);
                    reduce_inferred_operand_type(reduced, st);
                    if (reduced && reduced->kind == NodeKind::ReferenceType) inner_ty = std::move(reduced);
                }
                // In a `decltype` nothing pins it.
                const bool built_in_only = type_takes_no_user_operator(inner_ty.get());
                if (inner_ty && !member && t_unevaluated_operand && !expr.is_builtin_addressof && !built_in_only
                    && (tu_may_declare_nonmember_operator(st, "operator&", 1)
                        || class_declares_unary_member_amp(inner_ty.get(), st, scope, registry))) {
                    const Scope* const from = scope ? scope : t_unevaluated_operand->scope();
                    if (NodePtr called = unevaluated_member_operator_type(expr, st, from, registry)) return called;
                    const OperatorCandidates user = operator_candidates(
                        st, {expr.children[0].get()}, from, "operator&", registry);
                    if ((!user.complete || (from ? user.any_viable : user.any()))
                        && !choose_operator(expr, st, from).built_in) return nullptr;
                }
                // L7 (#1776) — an UNPINNED `&x` whose operand's class
                // declares a unary member `operator&` is not provably
                // the built-in address-of ([over.match.oper]/3: that
                // member is a candidate, and it wins over the built-in
                // for an exact-match operand). Answering `X*` before the
                // resolver pins it committed `auto a = &c;` to `C*` for
                // good; undecided answers nothing, and the pinned call
                // above answers once the pin lands.
                // `__builtin_addressof`'s fold (#2714) is provably built-in.
                if (inner_ty && !member && !expr.resolved_decl
                    && !expr.is_builtin_addressof) {
                    if (class_declares_unary_member_amp(inner_ty.get(), st, scope, registry)) return nullptr;
                    // A free `operator&(const C&)` is a candidate as well.
                    if (!t_unevaluated_operand && !built_in_only
                        && tu_may_declare_nonmember_operator(st, "operator&", 1)) {
                        const OperatorCandidates user = operator_candidates(
                            st, {expr.children[0].get()}, scope, "operator&", registry);
                        if ((!user.complete || (scope ? user.any_viable : user.any()))
                            && !choose_operator(expr, st, scope).built_in) return nullptr;
                    }
                }
                if (!inner_ty && member) {
                    // A member FUNCTION has no type slot, and the
                    // QualifiedName leg only knows how to read one —
                    // synthesise the FunctionType the same way the
                    // NameRef leg does for a free function. Kept HERE
                    // rather than in the QualifiedName leg so no other
                    // caller's "infer_type answered null" contract
                    // shifts underneath it.
                    inner_ty = synth_function_type(*member, expr, &st);
                }
                if (inner_ty && !member) {
                    // #2675 — `&e` points to the object `e` DESIGNATES,
                    // whose type is the expression's, not the member's
                    // declared one: a member of a const object (`&cs.n`,
                    // `&pc->x`, a bare `&n` in a const member function)
                    // is `const int*` ([expr.ref]/6.2, [expr.unary.op]/3).
                    // `infer_type(cs.n)` answers the declared `int`
                    // (what an unparenthesised `decltype` needs), so the
                    // object's cv is added by the one rule the operand
                    // funnel applies (`qualify_member_expression_type`).
                    inner_ty = qualify_member_expression_type(
                        std::move(inner_ty), *expr.children[0],
                        DecltypeCategoryContext{&st, scope, registry});
                }
                if (inner_ty) {
                    if (member) {
                        // #1983 r2 — `&C::f` names a member function
                        // whose TYPE includes its cv / ref qualifiers
                        // ([dcl.fct]/1): stamp them on the FunctionType
                        // with the carriers the member-pointer
                        // declarator uses (`stamp_member_fn_suffix`),
                        // so deduction binds `F = int() const C::*`,
                        // the registry files the qualified key, and
                        // the IR parameter type equals the FuncAddr
                        // argument's.
                        stamp_member_fn_quals_from_decl(*inner_ty, *member);
                        // `auto f(int) const;`: the type has what is deduced.
                        if (inner_ty->kind == NodeKind::FunctionType && !inner_ty->children.empty()
                            && inner_ty->children[0] && type_contains_auto_anchor(*inner_ty->children[0])) {
                            NodePtr result = member->ast_node
                                ? infer_auto_return_type(*member->ast_node, st, member->owning_scope, registry) : nullptr;
                            if (!result || type_contains_auto_anchor(*result)) return nullptr;
                            inner_ty->children[0] = std::move(result);
                        }
                        auto cls = named_class(*member->owning_scope->owning_decl, expr);
                        auto mp = std::make_unique<Node>();
                        mp->kind = NodeKind::MemberPointerType;
                        mp->start_loc = expr.start_loc;
                        mp->end_loc = expr.end_loc;
                        mp->children.push_back(std::move(inner_ty));
                        mp->children.push_back(std::move(cls));
                        return mp;
                    }
                    // `&x` yields a pointer to the operand's type
                    // (function pointer for free functions, ordinary
                    // pointer for any other Type). Without this branch
                    // function-template deduction against a pointer
                    // parameter (`template<class T> f(T*)` called as
                    // `f(&x)`) failed because the deduced arg type
                    // came back as the BuiltinType of `x` rather than
                    // a PointerType wrapping it.
                    // #2220: an expression denotes the referent, never a
                    // reference object. In particular &function_reference
                    // has a function-pointer type, not pointer-to-reference.
                    const Node* operand_type = peel_type_alias_chain(
                        inner_ty.get(), st, scope, registry);
                    if (operand_type && operand_type->kind == NodeKind::ReferenceType
                        && operand_type->children.size() == 1
                        && operand_type->children[0]) {
                        inner_ty = deep_copy(*operand_type->children[0]);
                    }
                    auto ptr = std::make_unique<Node>();
                    ptr->kind = NodeKind::PointerType;
                    ptr->start_loc = expr.start_loc;
                    ptr->end_loc = expr.end_loc;
                    ptr->children.push_back(std::move(inner_ty));
                    return ptr;
                }
            }
            // Compiler intrinsics fold to literals only AFTER the
            // resolver has run, but their return type is fixed by
            // name. Recognise the prefix here so `infer_type` returns
            // the right BuiltinType during the resolver walk —
            // otherwise `!__is_trivially_destructible(T)` ends up
            // with an un-typed operand, `rank_args_vec` skips its
            // conversion check, and any in-scope `operator!`
            // candidate (before #1515, `operator!(const __istream&)`)
            // wins by default.
            if (expr.kind == NodeKind::CallExpr
                && !expr.children.empty()
                && expr.children[0]
                && expr.children[0]->kind == NodeKind::NameRef) {
                std::string_view callee = expr.children[0]->text;
                auto starts_with = [&](std::string_view pfx) {
                    return callee.size() >= pfx.size()
                        && callee.compare(0, pfx.size(), pfx) == 0;
                };
                if (starts_with("__is_") || starts_with("__has_")
                    || callee == "__enum_values_fit") {
                    return make_builtin(KeywordId::Bool, expr);
                }
                if (callee == "__variant_fun_index") {
                    return semantics::size_t_type_node(expr, st.target_info());
                }
            }
            // w118 (#2136) — an UNPINNED call by name inside a
            // `decltype` operand (see `UnevaluatedOperand`): the
            // return type of the candidate the one unevaluated ranker
            // picks, its alias spellings reduced as an operand's are
            // (`typename ar<T>::type` substituted to `ar<S>::type`
            // is `S&&` — [temp.alias]/2, [dcl.typedef]/2 — whether or
            // not `ar<S>` has been instantiated yet). A type callee
            // (`S()`, a functional cast) and a callee nothing ranks
            // answer null here and keep the arms below.
            // A copy of an alias template's body still has the pins of the pattern: `pointer_of<int>()` is not a call of the
            // primary, whose `auto` stands for no type.
            const auto undeduced_pattern = [&] {
                const Declaration* const f = expr.resolved_decl;
                return f->kind == DeclKind::Function && f->is_template && f->ast_node && !f->ast_node->children.empty()
                    && f->ast_node->children[0] && type_contains_auto_anchor(*f->ast_node->children[0])
                    && !tree_has_dependent_name_ref(expr);
            };
            if (t_unevaluated_operand && expr.kind == NodeKind::CallExpr
                && (!expr.resolved_decl || undeduced_pattern()) && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList
                && (expr.children[0]->kind == NodeKind::NameRef
                    || expr.children[0]->kind == NodeKind::QualifiedName
                    || expr.children[0]->kind == NodeKind::TemplateId)) {
                const Scope* sc =
                    scope ? scope : t_unevaluated_operand->scope();
                if (NodePtr rt = semantics::call_expr_return_type(
                        expr, st, const_cast<Scope*>(sc))) {
                    if (unevaluated_type_spells_reducible_alias(*rt)) {
                        reduce_inferred_operand_type(rt, st);
                    }
                    return rt;
                }
            }
            // #2785 — an UNPINNED class assignment whose selected
            // function is the implicitly-declared copy / move
            // assignment ([class.copy.assign]/2-4) is a call to
            // `X& X::operator=(…)`, typed `X&`. The operator resolution
            // leaves exactly that node unpinned, and two shapes were
            // typed as another function or as nothing: beside a
            // declared `operator=` it beats (`template<class T> long
            // operator=(const T&)` against `v = v2` — tied, and a
            // non-template wins, [over.match.best]/2.4), the member
            // arm below answered the template's `long`; reached
            // through a converting constructor (`p = k` with `P(K)`),
            // nothing answered. Both ask the one comparison the
            // resolver and the lowering run (`pick_implicit_assignment`).
            if (expr.kind == NodeKind::BinaryOp
                && expr.punct_id == PunctuatorId::Assign
                && !expr.resolved_decl && expr.children.size() == 2
                && expr.children[0] && expr.children[1]) {
                const Scope* sc = scope ? scope
                    : t_unevaluated_operand ? t_unevaluated_operand->scope()
                    : nullptr;
                const ImplicitAssignmentPick implicit =
                    select_implicit_assignment(expr, st, sc);
                if (implicit.kind != ImplicitAssignmentPick::None
                    && !implicit.is_deleted) {
                    if (NodePtr t = class_assignment_result_type(
                            expr, infer_type(*expr.children[0], st, sc, registry)))
                        return t;
                }
            }
            std::optional<KnownOperands> operands_of_this;
            if (t_unevaluated_operand && !expr.resolved_decl && expr.kind != NodeKind::CallExpr
                && expr.kind != NodeKind::CommaExpr) operands_of_this.emplace(expr);
            // w118 r4 (#2136) — an UNPINNED operator over a class
            // operand inside a `decltype` operand: nothing pins it
            // (resolve_overloads never walks a substituted default),
            // and the built-in arms below answer `c++` with `C` whatever
            // `C::operator++(int)` returns. When the candidate set is
            // member-only, it is the member call's type (see
            // `unevaluated_member_operator_type`); otherwise the arms
            // below, as before.
            //
            // #2717 — a SUBSCRIPT over a class operand is the same
            // question: `v[0]` is `(v).operator[](0)` ([over.sub]/1),
            // and `unevaluated_member_operator_type` already answers it
            // (w118 r6). Left out of this gate, an unpinned `v[0]` fell
            // to the built-in subscript arm below, which types only an
            // array / pointer base — so `decltype(v[0])` read as no
            // type in an early `fold_intrinsics`, and `__is_same(
            // decltype(v[0]), int&)` committed a structural `false`
            // over the raw `DecltypeExpr`. The category side
            // (`operator_expr_category`) already reads the subscript
            // through the same selection.
            if (t_unevaluated_operand && !expr.resolved_decl
                && (expr.kind == NodeKind::PostfixUnaryOp
                    || expr.kind == NodeKind::UnaryOp
                    || expr.kind == NodeKind::BinaryOp
                    || expr.kind == NodeKind::SubscriptExpr)) {
                const Scope* sc =
                    scope ? scope : t_unevaluated_operand->scope();
                if (NodePtr rt = unevaluated_member_operator_type(
                        expr, st, sc, registry)) {
                    return rt;
                }
            }
            // #1241 — a CONSTRUCTOR pin. Since `param_type_at` learned
            // the ctor ParamList slot, `resolve_callee` pins a
            // constructor-call-by-class-name (`S(v + n)` inside a
            // member body) to the selected `CtorDef`. A ctor has no
            // return-type slot, so the FuncDef arm below cannot answer
            // — and answering nothing leaves the ENCLOSING call's
            // argument untyped, which `rank_args_vec` rejects (CB-30),
            // so the outer overload set falls through unresolved to
            // the by-name rescue's arity + source-order pick. The type
            // of a constructor call is its class ([expr.type.conv]).
            if (expr.kind == NodeKind::CallExpr
                && expr.resolved_decl && expr.resolved_decl->ast_node
                && (expr.resolved_decl->ast_node->kind == NodeKind::CtorDef
                    || expr.resolved_decl->ast_node->kind
                           == NodeKind::CtorDecl)
                && expr.resolved_decl->owning_scope
                && expr.resolved_decl->owning_scope->owning_decl) {
                const Declaration* owner =
                    expr.resolved_decl->owning_scope->owning_decl;
                // #1241 r2 — the answer must be the class's PROPER
                // SPELLING, not its bare leaf name. For a class-
                // template INSTANCE the owner Declaration's `name` is
                // the mangled key (`C<int>`); handing that back as a
                // bare NameRef makes every downstream speller treat it
                // as a plain class ARGUMENT, and a plain class argument
                // takes the #989 enclosing-NAMESPACE prefix — so
                // `Box<decltype(C<T>(v))>` inside `namespace ns`
                // spelled `Box<ns::C<int>>` while every `Box<C<T>>`
                // written in source spells `Box<C<int>>` (a TemplateId
                // head sits at `Pos::PathFirst` and takes no namespace).
                // Two keys, one type: the static `Box<C<int>>::n` then
                // resolved to nothing. Rebuild the instance's own
                // TemplateId instead — the head as the source spelled
                // it, the args as the registry filed them
                // (`Declaration::specialization_args`, pinned by
                // `Instance`) — so the node spells exactly like the
                // same type written by hand.
                const Node* head = nullptr;
                if (!expr.children.empty() && expr.children[0]) {
                    const Node& callee = *expr.children[0];
                    if (callee.kind == NodeKind::TemplateId
                        && !callee.children.empty()) {
                        head = callee.children[0].get();
                    } else if (callee.kind == NodeKind::QualifiedName
                               && !callee.children.empty()) {
                        head = callee.children.back().get();
                    } else if (callee.kind == NodeKind::NameRef) {
                        head = &callee;
                    }
                }
                if (owner->specialization_args && head
                    && !head->text.empty()) {
                    auto tid = std::make_unique<Node>();
                    tid->kind = NodeKind::TemplateId;
                    tid->start_loc = expr.start_loc;
                    tid->end_loc = expr.end_loc;
                    auto hd = std::make_unique<Node>();
                    hd->kind = NodeKind::NameRef;
                    hd->text = head->text;
                    hd->resolved_decl = owner;
                    hd->start_loc = expr.start_loc;
                    hd->end_loc = expr.end_loc;
                    tid->children.push_back(std::move(hd));
                    tid->children.push_back(
                        deep_copy(*owner->specialization_args));
                    return tid;
                }
                auto cls = std::make_unique<Node>();
                cls->kind = NodeKind::NameRef;
                cls->text = owner->name;
                cls->resolved_decl = owner;
                cls->start_loc = expr.start_loc;
                cls->end_loc = expr.end_loc;
                return cls;
            }
            // If overload resolution has already picked a target for
            // this expression, use the picked function's declared
            // return type as the expression's value type. Enables
            // chained operator resolution (`a << b << c`).
            //
            // C6 family L — plus the ONE callee overload resolution
            // structurally cannot pin, because it has no name: the
            // IMMEDIATELY-INVOKED lambda `[...](args)`. Its target is
            // the closure class's `operator()`, which
            // `iife_call_operator_decl` names; feeding it through
            // this same block (rather than reading the LambdaExpr's
            // trailing return child) gives the IIFE deduced-`auto`
            // body returns and generic-lambda argument deduction for
            // free.
            if (pick_implicit_assignment(expr, expr.resolved_decl, st, scope).kind
                != ImplicitAssignmentPick::None) {
                NodePtr lhs = infer_type(*expr.children[0], st, scope, registry);
                if (lhs && lhs->kind == NodeKind::ReferenceType) return lhs;
                if (lhs) {
                    auto ref = std::make_unique<Node>();
                    ref->kind = NodeKind::ReferenceType;
                    ref->punct_id = PunctuatorId::Amp;
                    ref->children.push_back(std::move(lhs));
                    return ref;
                }
            }
            if (NodePtr rewritten = rewrite_reversed_builtin_spaceship(expr, st, scope, registry))
                return infer_type(*rewritten, st, scope, registry);
            // #2869 — a comparison pinned to a REWRITTEN candidate
            // ([over.match.oper]/8-9) is not a call of the pinned function
            // alone: `x != y` read as `!(x == y)` is the built-in `!` over
            // the `==`, which /9 requires to return `bool`; `x < y` read as
            // `(x <=> y) < 0` compares the three-way result with `0` — a
            // call of the category's `operator@(C, int)` the resolver chose
            // (`rewritten_zero_cmp`), else the built-in comparison of a
            // scalar, a `bool`. Typed as the pinned `operator<=>`, an `int
            // operator<=>` made `a < b` an `int`.
            if (expr.kind == NodeKind::BinaryOp && expr.resolved_decl) {
                if (expr.is_rewritten_eq) return make_builtin(KeywordId::Bool, expr);
                if (expr.is_rewritten_spaceship) {
                    const Declaration* zd = expr.rewritten_zero_cmp;
                    const Node* zfn = zd ? zd->ast_node.get() : nullptr;
                    if (zfn && (zfn->kind == NodeKind::FuncDef
                                || zfn->kind == NodeKind::FuncDecl)
                        && !zfn->children.empty() && zfn->children[0]) {
                        if (NodePtr r = resolved_return_type(*zd, *zfn)) return r;
                    }
                    if (expr.punct_id != PunctuatorId::Spaceship)
                        return make_builtin(KeywordId::Bool, expr);
                }
            }
            const Declaration* callee_decl = expr.resolved_decl;
            if (!callee_decl && expr.kind == NodeKind::CallExpr
                && !expr.children.empty() && expr.children[0]) {
                callee_decl =
                    iife_call_operator_decl(*expr.children[0], st, scope);
                if (!callee_decl) {
                    if (const Node* r = closureless_iife_written_return(
                            *expr.children[0])) {
                        return deep_copy(*r);
                    }
                }
            }
            if (callee_decl && callee_decl->ast_node) {
                const Node& fn = *callee_decl->ast_node;
                if ((fn.kind == NodeKind::FuncDef
                     || fn.kind == NodeKind::FuncDecl)
                    && !fn.children.empty()) {
                    NodePtr ret = resolved_return_type(*callee_decl, fn);
                    // #2045 — unevaluated calls can ask before the auto
                    // pass rewrites a closure's call operator. Use the same
                    // return deduction engine, without mutating its AST.
                    if (ret && type_contains_auto_anchor(*ret)
                        && !callee_decl->is_template) {
                        if (NodePtr inferred = infer_auto_return_type(
                                fn, st, callee_decl->owning_scope, registry))
                            ret = std::move(inferred);
                    }
                    // c6f4 (#1496 family 4) — a declared return type
                    // `decltype(expr)` ([dcl.type.decltype]/1) denotes
                    // the type of `expr`, and `expr` belongs to the
                    // CALLEE's declaration (`template<class C> auto
                    // begin(C& c) -> decltype(c.begin())`): its names
                    // are the callee's parameters, which no scope of
                    // the CALL SITE can see — so the one authority
                    // answers it here, scope-less, from the pins the
                    // callee's (instance) declaration carries. Handed
                    // back verbatim, the spelling reached the caller's
                    // deduction as an opaque `decltype` node: `auto b
                    // = std::begin(v);` lowered it late, but `auto* b`
                    // ([dcl.spec.auto.deduct] against `P*`) found no
                    // pointer shape and `b` stayed untyped. A
                    // type-dependent operand (the template primary's
                    // own `C&`) is refused inside, as for every key.
                    if (ret && ret->kind == NodeKind::DecltypeExpr
                        && !callee_decl->is_template) {
                        // #2868 — `ret` is a COPY of the written return
                        // type, fresh at every ask, so the in-progress
                        // test is on the written node: `decltype(f())
                        // f()` asks for `f()`'s type while answering its
                        // own return type, and this callee's return type
                        // is then no answer (its earlier declaration is,
                        // `call_expr_return_type`).
                        if (fn.children[0]
                            && decltype_type_in_progress(*fn.children[0])) {
                            return nullptr;
                        }
                        const DecltypeInProgressScope in_progress(
                            fn.children[0] ? *fn.children[0] : *ret);
                        if (NodePtr denoted =
                                infer_decltype_type(*ret, st, callee_decl->owning_scope,
                                                    registry)) {
                            std::function<bool(const Node&)> open_slot =
                                [&](const Node& t) -> bool {
                                    if (t.is_dependent) return true;
                                    if (t.kind == NodeKind::BuiltinType
                                        && t.keyword_id == KeywordId::Auto) {
                                        return true;
                                    }
                                    for (const auto& c : t.children) {
                                        if (c && open_slot(*c)) return true;
                                    }
                                    return false;
                                };
                            if (!open_slot(*denoted)) ret = std::move(denoted);
                        }
                    }
                    // Wave d10 — the same for a declared return spelled
                    // through a member alias of a class-template
                    // specialization (or an alias template naming one)
                    // whose target is a `decltype`:
                    // `std::compare_three_way_result_t<B> operator<=>(…)`.
                    // The reducers answer it from the primary's body,
                    // where it has no answer (see
                    // `instance_member_alias_decltype`).
                    if (ret && !callee_decl->is_template
                        && (ret->kind == NodeKind::QualifiedName
                            || ret->kind == NodeKind::TemplateId)) {
                        if (NodePtr answered = answer_instance_member_alias_leaf(
                                *ret, st, scope, registry)) {
                            ret = std::move(answered);
                        }
                    }
                    // When the callee is a function template, the
                    // raw return type still mentions the template's
                    // params (`T&&` for `std::move<T>`, etc.). Run
                    // deduction from the call args and substitute the
                    // template params in the return type, so callers
                    // (e.g. `auto v = std::move(obj)` in an init-
                    // capture) see the resolved type instead of the
                    // dependent placeholder.
                    if (callee_decl->is_template
                        && callee_decl->template_decl_node
                        && expr.children.size() >= 2
                        && expr.children[1]) {
                        const Node& call_args = *expr.children[1];
                        if (call_args.kind == NodeKind::ArgList) {
                            SubstitutionMap m;
                            SubstitutionPackMap mp;
                            std::vector<NodePtr> storage;
                            // Seed the deduction map with EXPLICIT
                            // template args from the call site's
                            // TemplateId callee (`make<Foo>(42)` →
                            // pre-bind T = Foo). The deduce pass
                            // then fills in any non-explicit params
                            // from the call args. Without this seed,
                            // a function template whose return type
                            // is its template param (`template<class T>
                            // T make(int)` returning `T`) leaves the
                            // return as a dependent NameRef because
                            // `T` isn't reachable from the args
                            // alone — `auto x = make<Foo>(42)` then
                            // sees `auto = T` (unknown) and `x`
                            // lands typed `?`. CB-99.
                            const Node& callee_n = *expr.children[0];
                            if (callee_n.kind == NodeKind::TemplateId
                                && callee_n.children.size() >= 2
                                && callee_n.children[1]
                                && callee_n.children[1]->kind
                                       == NodeKind::TemplateArgList) {
                                const Node& tpl_params =
                                    *callee_decl->template_decl_node
                                        ->children[0];
                                const Node& tpl_args =
                                    *callee_n.children[1];
                                if (tpl_params.kind
                                    == NodeKind::TemplateParamList) {
                                    std::size_t ai = 0;
                                    for (const auto& pp : tpl_params.children) {
                                        if (!pp) continue;
                                        if (pp->kind
                                            != NodeKind::TemplateTypeParam
                                            && pp->kind
                                            != NodeKind::TemplateNonTypeParam) {
                                            continue;
                                        }
                                        if (ai >= tpl_args.children.size()) break;
                                        if (!tpl_args.children[ai]) {
                                            ++ai; continue;
                                        }
                                        // The param's name slot is
                                        // its NameRef child — pick
                                        // it up to key the map.
                                        const Node* name_n = nullptr;
                                        for (const auto& cc : pp->children) {
                                            if (cc && cc->kind == NodeKind::NameRef) {
                                                name_n = cc.get();
                                                break;
                                            }
                                        }
                                        if (name_n) {
                                            m[name_n->text] =
                                                tpl_args.children[ai].get();
                                        }
                                        ++ai;
                                    }
                                }
                            }
                            if (deduce_template_args(
                                    *callee_decl->template_decl_node,
                                    call_args, st, scope,
                                    m, mp, storage)) {
                                SubstitutionResult sr =
                                    substitute(*ret, m, mp, st.target_info());
                                if (sr.ok && sr.tree) {
                                    return std::move(sr.tree);
                                }
                            } else if (!m.empty()) {
                                // Deduction from args failed (e.g.
                                // template param appears only in
                                // return type), but the explicit
                                // template-arg seed gives us enough
                                // to substitute. Try anyway.
                                SubstitutionResult sr =
                                    substitute(*ret, m, mp, st.target_info());
                                if (sr.ok && sr.tree) {
                                    return std::move(sr.tree);
                                }
                            }
                        }
                    }
                    // Operator picked as a MEMBER of a class template
                    // (`v[0]` → `Vec<T>::operator[]`, `it == e` →
                    // `Iter<T>::operator==`): the primary's return slot
                    // still spells `T&`, so an enclosing operator saw a
                    // dependent operand type and found no class
                    // candidate — `*v[0]` fell back to a built-in
                    // pointer dereference and read garbage. The
                    // receiver is the first operand for these node
                    // kinds (a CallExpr's children[0] is its callee,
                    // which the MemberAccess branch below handles).
                    if (expr.kind != NodeKind::CallExpr
                        && !expr.children.empty()
                        && expr.children[0]) {
                        // A deduced type is that of the instance's function, which
                        // the call by name finds: `*it` with `auto& operator*()`.
                        if (ret && type_contains_auto_anchor(*ret) && callee_decl->owning_scope
                            && callee_decl->owning_scope->kind == ScopeKind::Class) {
                            const NodePtr call = member_operator_call(expr, callee_decl->name);
                            NodePtr named = call ? infer_type(*call, st, scope, registry) : nullptr;
                            if (named && !type_contains_auto_anchor(*named)) return named;
                        }
                        if (NodePtr subst = substitute_member_ret(
                                *callee_decl, *expr.children[0],
                                *ret, st, scope, registry)) {
                            return subst;
                        }
                    }
                    // c6f7 — the same substitution for a call THROUGH
                    // AN OBJECT ([over.call.object]) that the resolver
                    // already pinned to a class template's `operator()`
                    // (`g()` with `g` an `E<unsigned>&`). The receiver
                    // is the object the callee NAMES, but the
                    // resolver's callable-object arm re-pins a bare
                    // NameRef callee to the operator (the lowerer's
                    // fn_ast_to_ir_ lookup reads it there), so the
                    // Variable is recovered by the same ordinary lookup
                    // of the written name that produced the resolver's
                    // candidate set; a QualifiedName callee keeps the
                    // Variable on its leaf (CB-102). Only an object
                    // call qualifies: the callee's name is not the
                    // operator's own.
                    if (ret && c6f4b_any_dependent(*ret)
                        && expr.kind == NodeKind::CallExpr
                        && !expr.children.empty() && expr.children[0]
                        && callee_decl->name == "operator()") {
                        const Node& cn = *expr.children[0];
                        const Declaration* obj = nullptr;
                        if (cn.kind == NodeKind::NameRef
                            && cn.text != callee_decl->name) {
                            obj = lookup_single_decl(cn.text, st, scope,
                                                     &cn);
                        } else if (cn.kind == NodeKind::QualifiedName
                                   && !cn.children.empty()
                                   && cn.children.back()) {
                            obj = cn.children.back()->resolved_decl;
                        }
                        if (obj && obj->kind == DeclKind::Variable) {
                            Node recv;
                            recv.kind = NodeKind::NameRef;
                            recv.text = obj->name;
                            recv.resolved_decl = obj;
                            recv.start_loc = cn.start_loc;
                            recv.end_loc = cn.end_loc;
                            if (NodePtr subst = substitute_member_ret(
                                    *callee_decl, recv, *ret, st, scope,
                                    registry)) {
                                return subst;
                            }
                        }
                    }
                    // #2076 — a call PINNED to a member function of a
                    // class answers the same alias-spliced return type the
                    // by-name pick below does (`reference` /
                    // `const_reference` of an instance → `T&`).
                    if (ret && expr.kind == NodeKind::CallExpr
                        && !expr.children.empty() && expr.children[0]
                        && expr.children[0]->kind == NodeKind::MemberAccess
                        && !callee_decl->is_template
                        && callee_decl->owning_scope
                        && callee_decl->owning_scope->kind
                               == ScopeKind::Class) {
                        ret = splice_member_alias_return(
                            std::move(ret), callee_decl->owning_scope);
                    }
                    return ret;
                }
            }
            // MemberAccess-callee `o.method(args)`: the call's value
            // type is the method's return type. Delegate to the
            // MemberAccess branch which knows how to walk the receiver
            // class's scope and pull the FuncDef's return-type AST.
            // Required for `auto n = o.make(&x);` where `make` lives
            // inside a class-template instance — without this, the
            // CallExpr falls through every other branch and returns
            // null, leaving `n`'s `auto` unresolved. CB-75.
            //
            // #2442 — `(o.method)(args)` is the same call
            // ([expr.prim.paren]/1) when `method` names member
            // FUNCTIONS; overload.cpp's walk exposes the access once the
            // member set is known, but a `decltype` folded before that
            // walk (a template argument of a constant) needs the type
            // now.
            //
            // #2661 — a DATA member is never delegated, parenthesised or
            // not: the MemberAccess arm answers the FIELD's type, and
            // `s.fobj(1)` is not the field — it is an object call
            // ([over.call.object]/1, `s.fobj.operator()(1)`) or an
            // indirect call through a pointer / reference to function
            // ([expr.call]/12). Answering `F` here wrote the functor's
            // class into `auto r = s.fobj(1);` before the resolver could
            // pin the call, and a pointer member's call kept the pointer
            // type even after it. A class-type member is typed below by
            // the picked `operator()`, the one collector and picker the
            // resolver pins with; a pointer / reference to function is
            // the callee-type arm's further down.
            const Node* member_callee =
                expr.kind == NodeKind::CallExpr && !expr.children.empty()
                    ? expr.children[0].get() : nullptr;
            while (member_callee && member_callee->kind == NodeKind::ParenExpr
                   && member_callee->children.size() == 1
                   && member_callee->children[0]) {
                member_callee = member_callee->children[0].get();
            }
            const Declaration* member_field =
                member_callee && member_callee->kind == NodeKind::MemberAccess
                    ? member_access_field_decl(*member_callee, st, scope,
                                               registry)
                    : nullptr;
            if (member_field && expr.children.size() >= 2
                && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList) {
                // The c6f4b dependent-argument cut: a dependent call has
                // no answer before instantiation.
                bool dependent_call = c6f4b_any_dependent(*member_callee);
                std::vector<const Node*> call_args;
                for (const auto& c : expr.children[1]->children) {
                    if (!c || dependent_call) break;
                    if (c6f4b_any_dependent(*c)) {
                        dependent_call = true;
                        break;
                    }
                    if (NodePtr at = infer_type(*c, st, scope, registry);
                        at && c6f4b_any_dependent(*at)) {
                        dependent_call = true;
                        break;
                    }
                    call_args.push_back(c.get());
                }
                if (!dependent_call) {
                    if (const Declaration* op =
                            call_operator_for_object_expression(
                                *member_callee, call_args, st, scope,
                                registry)) {
                        if (NodePtr ret = object_call_operator_type(
                                *op, expr, *member_callee, st, scope,
                                registry)) {
                            return ret;
                        }
                    }
                }
            }
            if (member_callee
                && member_callee->kind == NodeKind::MemberAccess
                && !member_field) {
                const Node* saved_args = t_member_call_args;
                t_member_call_args =
                    (expr.children.size() >= 2 && expr.children[1]
                     && expr.children[1]->kind == NodeKind::ArgList)
                        ? expr.children[1].get() : nullptr;
                NodePtr ret = infer_type(*member_callee, st, scope,
                                         registry);
                t_member_call_args = saved_args;
                if (ret) return ret;
            }
            // Brace-init / functional-cast prvalue: `CallExpr(Type,
            // InitList | ArgList)` where the callee is a type-shape
            // node. The expression's type IS that type — return a
            // deep copy so deduction (function-template arg matching
            // a class-typed parameter via this shape) can land on the
            // canonical TemplateId / NameRef the parser produced.
            if (expr.kind == NodeKind::CallExpr
                && expr.children.size() >= 2
                && expr.children[0]
                && expr.children[1]) {
                const Node& callee_n = *expr.children[0];
                // A QualifiedName / NameRef callee names a TYPE only
                // when its `resolved_decl` is a Type / TypeAlias.
                // Without this gate, calls to a *function* through a
                // QualifiedName (e.g. `std::move(x)`) were treated as
                // functional-cast prvalues and `infer_type` returned
                // the callee NameRef itself instead of the function's
                // return type — leaving downstream `auto`-deduction
                // for `[v = std::move(obj)]` with the literal name
                // `std::move` in the field's type slot.
                auto qname_is_type = [](const Node& n) -> bool {
                    if (!n.resolved_decl) return false;
                    return n.resolved_decl->kind == DeclKind::Type
                        || n.resolved_decl->kind == DeclKind::TypeAlias;
                };
                // TemplateId is a TYPE only when its head names a
                // class / alias template. Function templates
                // (`make<Foo>(42)`) carry a TemplateId callee too,
                // but those are CALL targets, not value-init
                // shapes — gate on the leaf's resolved_decl. CB-99.
                auto template_id_is_type = [&](const Node& tid) -> bool {
                    if (tid.kind != NodeKind::TemplateId) return false;
                    if (tid.children.empty() || !tid.children[0]) return false;
                    const Node& head = *tid.children[0];
                    // The `get<0>(e)` of a structured binding: a local `get` is not found ([dcl.struct.bind]/4).
                    if (head.is_adl_only) return false;
                    if (head.resolved_decl) {
                        return head.resolved_decl->kind == DeclKind::Type
                            || head.resolved_decl->kind == DeclKind::TypeAlias;
                    }
                    // Head not pinned yet. An OVERLOADED function
                    // template never gets a `resolved_decl` before
                    // overload resolution runs, and `resolve_auto`
                    // runs first — so falling back to "assume type"
                    // there wrote the callee's own template-id
                    // (`make_unique<S>`) into the `auto` slot, which
                    // no later pass can undo. Ask lookup directly:
                    // if every candidate for the head name is a
                    // function, this is a call, not a value-init
                    // shape. #268.
                    // w118 (#2136) — with NO scope the lookup below
                    // finds nothing for ANY name, and "nothing found"
                    // then reads as "a type": inside a `decltype`
                    // operand typed scope-less (the key hook) an
                    // unpinned FUNCTION template head — two
                    // declarations of one template leave it unpinned
                    // (std::declval in <type_traits> and <utility>) —
                    // answered the call `da<S>()` with its own callee
                    // `da<S>` as the TYPE (#1721's shape; the key
                    // `Box<da<S>>`). No lookup is no proof of a type.
                    if (!scope && t_unevaluated_operand) return false;
                    std::vector<std::string_view> head_path;
                    if (head.kind == NodeKind::NameRef) {
                        head_path.push_back(head.text);
                    } else if (head.kind == NodeKind::QualifiedName) {
                        for (const auto& seg : head.children) {
                            if (!seg || seg->kind != NodeKind::NameRef) {
                                head_path.clear();
                                break;
                            }
                            head_path.push_back(seg->text);
                        }
                    }
                    bool ordinary_found_any = false;
                    if (!head_path.empty()) {
                        LookupRequest req;
                        req.path = std::move(head_path);
                        req.from_scope = const_cast<Scope*>(scope);
                        req.kind = LookupKind::Ordinary;
                        LookupResult res = lookup(st, req);
                        ordinary_found_any = res.found_any();
                        if (res.found_any()
                            && std::all_of(res.candidates.begin(),
                                           res.candidates.end(),
                                           [](const Declaration* d) {
                                               return d && d->kind
                                                   == DeclKind::Function;
                                           })) {
                            return false;
                        }
                    }
                    // #1283 — ordinary lookup found NOTHING for an
                    // UNQUALIFIED head. That is not evidence of a
                    // type: it is the exact shape of an ADL-only
                    // call, `get<0>(p)` being the canonical one
                    // (`std::get` is invisible to unqualified lookup
                    // from a block scope, and the `template for`
                    // desugar synthesises precisely this callee for
                    // every tuple-like range). Assuming "type" here
                    // wrote the callee's own template-id `get<0>`
                    // into the `auto&` slot — a permanent wrong
                    // answer no later round can undo, because the
                    // anchor is gone — and the declaration then
                    // lowered to the half type `(Reference ?)`.
                    // ADL never finds types ([basic.lookup.argdep],
                    // and `adl_lookup_functions` returns only
                    // `DeclKind::Function`), so a name it answers
                    // for is a CALL. Ask it before guessing.
                    // Gated on "ordinary lookup found nothing" exactly:
                    // [basic.lookup.argdep]/1 SUPPRESSES ADL when the
                    // unqualified lookup finds a class member, a block-
                    // scope non-function declaration, or a declaration
                    // that is not a function — a class TEMPLATE found
                    // here is a type, and the probe must not run
                    // (review round 1).
                    if (!ordinary_found_any
                        && head.kind == NodeKind::NameRef
                        && expr.children.size() >= 2
                        && expr.children[1]
                        && !expr.children[1]->children.empty()) {
                        std::vector<const Node*> args;
                        for (const auto& a : expr.children[1]->children) {
                            if (a) args.push_back(a.get());
                        }
                        AdlAssociated assoc =
                            associated_entities(args, st, scope, registry);
                        if (!adl_lookup_functions(head.text,
                                                  assoc.namespaces,
                                                  assoc.classes, scope).empty()) {
                            return false;
                        }
                    }
                    // Otherwise assume type — matches the historic
                    // behaviour before the function-template case
                    // got disambig'd.
                    return true;
                };
                auto names_a_type = [&](const Node& n) -> bool {
                    return template_id_is_type(n)
                        || n.kind == NodeKind::BuiltinType
                        || (n.kind == NodeKind::QualifiedName
                            && qname_is_type(n))
                        || (n.kind == NodeKind::NameRef
                            && n.resolved_decl
                            && (n.resolved_decl->kind == DeclKind::Type
                                || n.resolved_decl->kind
                                    == DeclKind::TypeAlias));
                };
                // #863: a value-initialised POINTER prvalue. The
                // parser cannot spell `S*()`, so a `PointerType` /
                // `MemberPointerType` / `QualifiedType` callee only
                // ever arrives by SUBSTITUTION — `T()` inside a
                // template instantiates to `CallExpr(PointerType(
                // NameRef S), ArgList)` when `T = S*`. Without
                // peeling the wrapper chain this shape matched none
                // of the leaf tests above, `infer_type` answered
                // null, and every consumer that needs the argument's
                // type went blind: deduction against a forwarding
                // pack `Args&&...` produced no binding, so
                // `traits<A>::construct(&slot, T())` (std/vector:46
                // and :354) stayed unresolved and lowered to a
                // `Placeholder`, and `auto x = T();` kept a bare
                // `auto` slot forever. Peel only the wrappers whose
                // pointee/pointer-to-member is itself spelled as a
                // type, then re-ask the same leaf question — the
                // wrapped form is recognised exactly when the bare
                // form is, and nothing else is loosened.
                // Two kinds are deliberately NOT peeled:
                //   * `ReferenceType` — `T()` with `T` a reference
                //     type is ill-formed ([expr.type.conv]), and
                //     typing it here would turn a loud failure into
                //     a silent one.
                //   * a TOP-LEVEL `QualifiedType` — for a non-class
                //     prvalue [expr.type]/2 adjusts `cv T` to `T`
                //     before any further analysis: `T()` with `T =
                //     const S* const` is a `const S*` (#887), read as
                //     that below. A class keeps its cv. It IS peeled
                //     once we are already inside a pointer, where the
                //     qualifier belongs to the pointee and must be
                //     kept: `const S*` is `PointerType(QualifiedType
                //     const (NameRef S))`, the exact shape this issue
                //     is about.
                const Node* callee_leaf = &callee_n;
                NodePtr unqualified;
                if (callee_n.kind == NodeKind::QualifiedType) {
                    unqualified = non_class_prvalue_type(callee_n, st, scope);
                    callee_leaf = unqualified ? unqualified.get()
                                              : ast_helpers::peel_cv(&callee_n);
                }
                bool under_pointer = false;
                for (;;) {
                    const NodeKind k = callee_leaf->kind;
                    const bool peelable =
                        k == NodeKind::PointerType
                        || k == NodeKind::MemberPointerType
                        || (under_pointer && k == NodeKind::QualifiedType);
                    if (!peelable
                        || callee_leaf->children.empty()
                        || !callee_leaf->children[0]) {
                        break;
                    }
                    if (k != NodeKind::QualifiedType) under_pointer = true;
                    callee_leaf = callee_leaf->children[0].get();
                }
                const Node& args = *expr.children[1];
                // `T()` with `T = int (*)(int)` or `int (*)[3]`, and `T{1, 2}` with `T = int[2]`: no
                // expression is spelled so.
                const bool callee_is_type = names_a_type(*callee_leaf)
                    || (under_pointer && callee_leaf->kind == NodeKind::FunctionType)
                    || ((under_pointer || args.kind == NodeKind::InitList) && callee_leaf->kind == NodeKind::ArrayType);
                // C++23 P0849 `auto(x)` / `auto{x}` — decay-copy. The
                // destination is a placeholder, so per
                // [dcl.type.auto.deduct] the result type is the one
                // `auto v = x;` would deduce: the operand's type with
                // top-level ref/cv stripped and arrays / functions
                // decayed. Answering the raw `auto` callee here (what
                // the generic functional-cast leg below does) leaves
                // the initialised declaration typeless forever.
                if (callee_n.kind == NodeKind::BuiltinType
                    && callee_n.keyword_id == KeywordId::Auto
                    && (args.kind == NodeKind::ArgList
                        || args.kind == NodeKind::InitList)
                    && args.children.size() == 1
                    && args.children[0]) {
                    NodePtr operand =
                        infer_type(*args.children[0], st, scope, registry);
                    if (!operand) return nullptr;
                    return decay_auto_inference(std::move(operand));
                }
                // `typename rest::template front_t<H>{}` with the arguments put in: nothing has bound
                // the template of the member type.
                if (callee_n.kind == NodeKind::TemplateId && !callee_n.children.empty() && callee_n.children[0]
                    && callee_n.children[0]->kind == NodeKind::QualifiedName
                    && !callee_n.children[0]->resolved_decl
                    && (args.kind == NodeKind::InitList || args.kind == NodeKind::ArgList)) {
                    if (NodePtr named = member_alias_template_of_class_template(callee_n, st)
                            ? try_reduce_alias_template_id(callee_n, st) : type_of_member_name(callee_n, st, scope)) return named;
                }
                if (callee_is_type
                    && (args.kind == NodeKind::InitList
                        || args.kind == NodeKind::ArgList)) {
                    // `split_view(v, p)` whose arguments wait for a round: no type yet.
                    if ((callee_n.kind == NodeKind::NameRef || callee_n.kind == NodeKind::QualifiedName)
                        && semantics::is_undeduced_class(callee_n, scope)) return nullptr;
                    return unqualified ? std::move(unqualified)
                                       : deep_copy(*expr.children[0]);
                }
                // `typename T::m(1)` with the argument put in: nothing has bound `S::m`.
                if (callee_n.kind == NodeKind::QualifiedName && !callee_n.resolved_decl
                    && (args.kind == NodeKind::InitList || args.kind == NodeKind::ArgList)) {
                    if (NodePtr named = type_of_member_name(callee_n, st, scope)) return named;
                }
                // c6f7 — a functional cast whose destination is spelled
                // `decltype(e)` (#697: `decltype(a)(a)`), a
                // simple-type-specifier like any other
                // ([expr.type.conv]/1, [dcl.type.simple]): the result
                // type is the type the specifier DENOTES, answered by
                // the one decltype authority. Returning the
                // `DecltypeExpr` node itself would be no answer — an
                // enclosing `decltype(decltype(a)(a) + a)` needs the
                // arithmetic type — so the leg above cannot take it.
                if (callee_n.kind == NodeKind::DecltypeExpr
                    && (args.kind == NodeKind::InitList
                        || args.kind == NodeKind::ArgList)) {
                    if (NodePtr denoted = infer_decltype_type(
                            callee_n, st, scope, registry)) {
                        return denoted;
                    }
                }
            }
            // #1051 C6 family I — a call THROUGH an OBJECT of
            // function-pointer (or function-reference) type. The
            // resolver pins such a CallExpr to the VARIABLE it calls
            // (`CallExpr -> fp@3:12`), and every branch above answers
            // only for a pinned FUNCTION / constructor / member, so
            // `auto r = fp(x);` kept a bare `auto` slot forever. Through
            // a generic lambda it costs one more level: `[](auto&& f,
            // int x){ return f(x); }` instantiated with a function
            // pointer deduces `operator()<int(int)*&>`'s `auto` return
            // from `f(x)` — answering nothing there leaves the INSTANCE
            // with no return type, so every call of it is untyped in
            // turn. The type of the call is the function type's return
            // type ([expr.call]/12): ask the callee EXPRESSION for its
            // type and peel the wrappers a pointer-to-function can
            // legally wear — the reference of an `FP&` parameter (and
            // the one `F&&` collapses to), the pointer itself, and cv
            // on either side.
            //
            // Deliberately gated on having peeled at least one
            // POINTER / REFERENCE: a BARE `FunctionType` answer means
            // the callee names a function directly, which the pinned-
            // `FuncDef` branch above already types — firing here too
            // would newly type calls whose pin the resolver has not
            // made yet (an overload set mid-fixpoint), and a wrong
            // answer written into an `auto` slot is permanent.
            //
            // #2442 — a parenthesised callee designates the same
            // function ([expr.prim.paren]/1), so the gate above is
            // judged on the callee with its parentheses peeled: `(g)`
            // and `(a.f)` are NAMES (typed through the call's pin, as
            // `g` and `a.f` are), while `(*fp)`, `(**fpp)` and any
            // other non-name expression of FUNCTION type is a function
            // lvalue with no pin to wait for — its bare `FunctionType`
            // is the answer, not a sign of an unpicked overload set.
            // `(obj.*pmf)` / `(ptr->*pmf)` has no type of its own
            // ([expr.mptr.oper]/6: only the operand of a call), so the
            // call's type is read off the member pointer's function
            // type, once the object is proven to be of (a class
            // derived from) the member pointer's class.
            const Node* callee_bare =
                expr.kind == NodeKind::CallExpr && !expr.children.empty()
                    ? expr.children[0].get() : nullptr;
            while (callee_bare && callee_bare->kind == NodeKind::ParenExpr
                   && callee_bare->children.size() == 1) {
                callee_bare = callee_bare->children[0].get();
            }
            if (callee_bare && callee_bare->kind == NodeKind::BinaryOp && !callee_bare->resolved_decl
                && (callee_bare->punct_id == PunctuatorId::DotStar
                    || callee_bare->punct_id == PunctuatorId::ArrowStar)
                && callee_bare->children.size() == 2
                && callee_bare->children[0] && callee_bare->children[1]) {
                const bool arrow =
                    callee_bare->punct_id == PunctuatorId::ArrowStar;
                // #780 — the operand forms, which read through an alias
                // template in a call's return type (`std::declval`).
                NodePtr l = infer_operand_type(*callee_bare->children[0], st,
                                               scope, registry);
                NodePtr r = infer_operand_type(*callee_bare->children[1], st,
                                               scope, registry);
                auto peel_ref_cv = [&](const Node* t) {
                    t = t ? peel_type_alias_chain(t, st, scope, registry)
                          : nullptr;
                    while (t && (t->kind == NodeKind::ReferenceType
                                 || t->kind == NodeKind::QualifiedType)
                           && !t->children.empty() && t->children[0]) {
                        t = peel_type_alias_chain(t->children[0].get(), st,
                                                  scope, registry);
                    }
                    return t;
                };
                const Node* object = peel_ref_cv(l.get());
                if (arrow) {
                    object = object && object->kind == NodeKind::PointerType
                            && !object->children.empty()
                        ? peel_ref_cv(object->children[0].get())
                        : nullptr;
                }
                const Node* member = peel_ref_cv(r.get());
                const Node* fn_ty = member
                        && member->kind == NodeKind::MemberPointerType
                        && member->children.size() == 2
                        && member->children[0] && member->children[1]
                    ? peel_type_alias_chain(member->children[0].get(), st,
                                            scope, registry)
                    : nullptr;
                // A pointer to a DATA member (of function-pointer type,
                // `(a.*pfp)()`) is an object expression with a type of
                // its own: the callee-type arm below answers it.
                if (fn_ty && fn_ty->kind == NodeKind::FunctionType) {
                    if (!object || fn_ty->children.empty()
                        || !fn_ty->children[0]) {
                        return nullptr;
                    }
                    const Declaration* owner = resolve_class_decl_for_type(
                        member->children[1].get(), st, scope, registry);
                    const Declaration* object_class =
                        resolve_class_decl_for_type(object, st, scope,
                                                    registry);
                    if (!owner || !object_class
                        || (object_class != owner
                            && !derives_from(object_class, owner, st))) {
                        return nullptr;
                    }
                    return deep_copy(*fn_ty->children[0]);
                }
            }
            const bool callee_is_name = callee_bare
                && (callee_bare->kind == NodeKind::NameRef
                    || callee_bare->kind == NodeKind::QualifiedName
                    || callee_bare->kind == NodeKind::TemplateId
                    || callee_bare->kind == NodeKind::MemberAccess);
            if (expr.kind == NodeKind::CallExpr
                && !expr.children.empty()
                && expr.children[0]) {
                if (NodePtr callee_ty =
                        infer_operand_type(*expr.children[0], st, scope, registry)) {
                    const Node* leaf = callee_ty.get();
                    bool through_indirection = !callee_is_name;
                    for (int hop = 0; leaf && hop < 8; ++hop) {
                        // `using FP = int (*)(int); void f(FP& p)` —
                        // the wrapper chain bottoms out in the ALIAS
                        // NAME, not in the FunctionType it stands for.
                        if (const Node* un =
                                peel_alias_by_name(leaf, st, scope, registry)) {
                            leaf = un;
                        }
                        const NodeKind k = leaf->kind;
                        const bool peelable =
                            k == NodeKind::PointerType
                            || k == NodeKind::ReferenceType
                            || k == NodeKind::QualifiedType;
                        if (!peelable || leaf->children.empty()
                            || !leaf->children[0]) {
                            break;
                        }
                        if (k != NodeKind::QualifiedType) {
                            through_indirection = true;
                        }
                        leaf = leaf->children[0].get();
                    }
                    if (through_indirection
                        && leaf->kind == NodeKind::FunctionType
                        && !leaf->children.empty()
                        && leaf->children[0]) {
                        return deep_copy(*leaf->children[0]);
                    }
                }
            }
            // c6f4b (#1496 family 4) — a call THROUGH an OBJECT of CLASS
            // type ([over.call.object]): a CPO / niebloid
            // (`ranges::begin(declval<V&>())`), a function object, a
            // lambda variable. The resolver re-pins such a call to the
            // selected `operator()` (resolve_callee's callable-object
            // arm) — but only on trees `resolve_overloads` walks. A
            // `decltype` expanded TRANSIENTLY (an alias template's
            // type-id copied by lower_type / the key hook:
            // `iterator_t<V> = decltype(ranges::begin(declval<V&>()))`)
            // keeps the name-lookup pin on the VARIABLE, every branch
            // above answers only for a pinned function, and
            // `range_difference_t<vector<int>>` members lowered untyped.
            //
            // DESIGN (c6f4b option 1, chosen over expanding alias ids in
            // instance bodies before the resolve walk): the type of a
            // call is the callee's return type, and answering it is
            // this function's job, from the same candidate set and the
            // same picker the resolver uses —
            // `call_operator_for_object_call` (overload_selection.cpp) is the
            // resolver's own collector + `pick_best`, and a template
            // winner answers only through the instance ALREADY filed
            // for its key (never materialised here, #854). Option 2
            // would have re-spelled every instance body and moved keys;
            // this moves none. The picked declaration then goes through
            // the pinned-function branch above, recursively, as if the
            // resolver had pinned it.
            if (expr.kind == NodeKind::CallExpr
                && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList) {
                const Node& callee_n = *expr.children[0];
                const Declaration* var = nullptr;
                if (expr.resolved_decl
                    && expr.resolved_decl->kind == DeclKind::Variable) {
                    var = expr.resolved_decl;
                } else if (!expr.resolved_decl) {
                    const Node* leaf = &callee_n;
                    if (leaf->kind == NodeKind::QualifiedName
                        && !leaf->resolved_decl
                        && !leaf->children.empty()
                        && leaf->children.back()) {
                        leaf = leaf->children.back().get();
                    }
                    if ((leaf->kind == NodeKind::NameRef
                         || leaf->kind == NodeKind::QualifiedName)
                        && leaf->resolved_decl
                        && leaf->resolved_decl->kind == DeclKind::Variable) {
                        var = leaf->resolved_decl;
                    }
                    // The name in a requires-clause that the resolver has pinned to the `operator()`: a copy of
                    // the clause has lost that.
                    if (leaf->kind == NodeKind::NameRef && !leaf->resolved_decl && !leaf->is_dependent && !leaf->text.empty())
                        if (const Declaration* const named = lookup_single_decl(
                                leaf->text, st, leaf->ordinary_lookup_scope ? leaf->ordinary_lookup_scope : scope, leaf);
                            named && named->kind == DeclKind::Variable) var = named;
                }
                // c6f4b r2 — the dependent-argument cut and the memo:
                // see `c6f4b_object_call_memo`.
                // (The ranker types the arguments of an unevaluated call without a registry: `f(ranges::begin(r))`.)
                const InstanceRegistry* const instances = registry || !t_unevaluated_operand ? registry : st.instance_registry();
                bool dependent_call = false;
                bool memo_ok = true;
                std::string memo_key;
                if (var) {
                    memo_key += std::to_string(
                        reinterpret_cast<std::uintptr_t>(var));
                    memo_key += '|';
                    memo_key += std::to_string(
                        reinterpret_cast<std::uintptr_t>(scope));
                    memo_key += '|';
                    memo_key += std::to_string(
                        reinterpret_cast<std::uintptr_t>(instances));
                    memo_key += '|';
                    memo_key += std::to_string(
                        instances ? instances->entries().size() : 0);
                    memo_key += '|';
                    append_node_shape(callee_n, memo_key);
                    for (const auto& c : expr.children[1]->children) {
                        if (!c) { memo_ok = false; continue; }
                        if (c6f4b_any_dependent(*c)) {
                            dependent_call = true;
                            break;
                        }
                        NodePtr at = infer_type(*c, st, scope, registry);
                        if (!at) { memo_ok = false; continue; }
                        if (c6f4b_any_dependent(*at)) {
                            dependent_call = true;
                            break;
                        }
                        memo_key += '|';
                        memo_key += arg_is_lvalue_for_deduction(
                                        *c, *at, st, scope)
                                        ? 'L' : 'R';
                        memo_key += std::to_string(static_cast<int>(c->kind));
                        append_node_shape(*at, memo_key);
                    }
                    if (dependent_call) var = nullptr;
                }
                if (var && memo_ok) {
                    auto& memo = c6f4b_object_call_memo(st).answers;
                    auto hit = memo.find(memo_key);
                    if (hit != memo.end()) return deep_copy(*hit->second);
                }
                const auto* const untyped = var && memo_ok ? untyped_object_calls(st) : nullptr;
                if (var && !(untyped && untyped->count(memo_key))) {
                    const long cuts = cut_evaluation_count();
                    std::vector<const Node*> call_args;
                    for (const auto& c : expr.children[1]->children) {
                        call_args.push_back(c.get());
                    }
                    if (const Declaration* op = call_operator_for_object_call(
                            *var, call_args, st, scope, instances)) {
                        if (NodePtr ret = object_call_operator_type(
                                *op, expr, callee_n, st, scope, instances)) {
                            if (memo_ok) {
                                c6f4b_object_call_memo(st)
                                    .answers[memo_key] = deep_copy(*ret);
                            }
                            return ret;
                        }
                    }
                    // What was asked on the way may have filed an instance.
                    const std::size_t entries = st.instance_registry() ? st.instance_registry()->entries().size() : 0;
                    if (untyped && cuts == cut_evaluation_count() && untyped_object_call_memo().entries_seen == entries)
                        if (auto* const calls = untyped_object_calls(st)) calls->insert(memo_key);
                }
            }
            // A call through a conversion function of the object ([over.call.object]/2).
            if (expr.kind == NodeKind::CallExpr && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList
                && (!expr.resolved_decl || expr.resolved_decl->kind != DeclKind::Function)
                && !c6f4b_any_dependent(expr)) {
                if (const Declaration* f = conversion_for_object_call(
                        *expr.children[0], *expr.children[1], st, scope, registry)) {
                    Node through;
                    through.kind = NodeKind::CallExpr;
                    through.start_loc = expr.start_loc;
                    through.end_loc = expr.end_loc;
                    through.children.push_back(
                        call_of_conversion_function(deep_copy(*expr.children[0]), *f));
                    through.children.push_back(deep_copy(*expr.children[1]));
                    return infer_type(through, st, scope, registry);
                }
            }
            // w118 (#2136) — a call THROUGH an OBJECT that is not a
            // named variable ([over.call.object]): `declval<F>()(a)`,
            // `std::invoke_result`'s `decltype(declval<Fn>()(declval<
            // Args>()...))`. In an UNEVALUATED operand nothing pins it,
            // and the variable arm above needs a Declaration. The call
            // IS `(e).operator()(args)` ([over.call.object]/1 — the
            // object is the implied object argument of the surrogate-
            // free candidate set, the class's `operator()`s), so it is
            // answered as that member call — the MemberAccess arm, the
            // one member ranker (`pick_unevaluated_among`). A receiver
            // of non-class type has no `operator()` and answers null.
            // So is the call through a parameter of a requires-expression,
            // which has no Declaration of its own either.
            const auto names_requires_parameter = [&](const Node& n) {
                for (const Scope* s = scope; n.kind == NodeKind::NameRef && !n.resolved_decl && s
                     && s->ast_node && s->ast_node->kind == NodeKind::RequiresExpr; s = s->parent) {
                    if (s->find_direct(n.text)) return true;
                }
                return false;
            };
            if (t_unevaluated_operand && expr.kind == NodeKind::CallExpr
                && !expr.resolved_decl && expr.children.size() >= 2
                && expr.children[0] && expr.children[1]
                && expr.children[1]->kind == NodeKind::ArgList
                && (names_requires_parameter(*expr.children[0])
                    || expr.children[0]->kind == NodeKind::CallExpr
                    || expr.children[0]->kind == NodeKind::ParenExpr
                    || expr.children[0]->kind == NodeKind::NamedCast
                    || expr.children[0]->kind == NodeKind::SubscriptExpr
                    || expr.children[0]->kind == NodeKind::UnaryOp
                    || value_category::names_variable_template(*expr.children[0]))) {
                const Node& obj = *expr.children[0];
                if (waits_for_class_of_variable(obj, st, scope)) {
                    note_undecided_alias_pick();
                    return nullptr;
                }
                auto name = std::make_unique<Node>();
                name->kind = NodeKind::NameRef;
                name->text = "operator()";
                name->start_loc = obj.start_loc;
                name->end_loc = obj.end_loc;
                auto access = std::make_unique<Node>();
                access->kind = NodeKind::MemberAccess;
                access->punct_id = PunctuatorId::Dot;
                access->start_loc = obj.start_loc;
                access->end_loc = obj.end_loc;
                access->children.push_back(deep_copy(obj));
                access->children.push_back(std::move(name));
                Node member_call;
                member_call.kind = NodeKind::CallExpr;
                member_call.start_loc = expr.start_loc;
                member_call.end_loc = expr.end_loc;
                member_call.children.push_back(std::move(access));
                member_call.children.push_back(deep_copy(*expr.children[1]));
                // (The `auto` of a lambda whose return type is not deduced yet is no type of the call of a cast,
                // which the traits ask for: `__is_invocable_r(int, G, int)`.)
                const auto known = [&](const NodePtr& t) {
                    return t && !(obj.kind == NodeKind::NamedCast && ast_helpers::is_auto_builtin(*t)); };
                if (NodePtr ret = infer_type(member_call, st, scope, registry); known(ret)) {
                    return ret;
                }
                // #3116 — a LONE member template `operator()`
                // (`template<class A> int& operator()(A&&) const`, the
                // shape of `std::reference_wrapper`'s) is no candidate
                // of the arm's guess (it takes concrete members only)
                // and fewer than two are not ranked, so the call had no
                // type wherever no pin answered it — a class-scope alias
                // (`invoke_result`'s `type`) kept the `decltype` as
                // written and its key named a different type. Ask again
                // as the synthesised operator member call
                // (`t_operator_member_call`), which ranks a lone member
                // too — deducing the template's arguments — and answers
                // nothing for a non-viable set.
                {
                    const Node* saved_op_call = t_operator_member_call;
                    t_operator_member_call = member_call.children[1].get();
                    NodePtr ret = infer_type(member_call, st, scope, registry);
                    t_operator_member_call = saved_op_call;
                    if (known(ret)) return ret;
                }
            }
            // Built-in subscript: `arr[i]` / `ptr[i]` yields the
            // element type of the array / pointer's pointee. Used by
            // `decltype(auto)` value-category preservation and
            // `auto` element-type deduction off raw arrays.
            if (expr.kind == NodeKind::SubscriptExpr
                && expr.children.size() == 2) {
                // wave-d10 — the element of an ARRAY operand carries the
                // array object's cv ([basic.type.qualifier]/3): a member
                // array of a const object (`cs.arr`, `std::move(cs).arr`
                // — [expr.ref]/6.2, the cv `qualify_member_expression_type`
                // adds onto the elements), a reference to a const array,
                // a const array spelled through an alias. A POINTER
                // operand's own cv is not its pointee's. Typed `C`, the
                // element of `cs.arr` bound `f(C&)`, a non-const
                // reference to a const object, and `std::move(cs).arr[0]`
                // picked `f(C&&)` / `C(C&&)` over the const overloads.
                const DecltypeCategoryContext cv_ctx{&st, scope, registry};
                auto element_of = [&](NodePtr owner,
                                      const Node& operand) -> NodePtr {
                    owner = qualify_member_expression_type(
                        std::move(owner), operand, cv_ctx);
                    if (!owner) return nullptr;
                    StrippedCv cv;
                    const Node* b = strip_wrappers_and_aliases(
                        owner.get(), st, scope, registry, &cv);
                    if (!b || b->children.empty() || !b->children[0]) {
                        return nullptr;
                    }
                    if (b->kind == NodeKind::PointerType) {
                        return deep_copy(*b->children[0]);
                    }
                    if (b->kind != NodeKind::ArrayType) return nullptr;
                    NodePtr elem = deep_copy(*b->children[0]);
                    add_object_cv(elem, cv.is_const, cv.is_volatile);
                    return elem;
                };
                NodePtr base_owner = infer_type(*expr.children[0], st, scope, registry);
                if (!base_owner) return nullptr;
                // `std::move(arr)[0]`: the array is `remove_reference_t<C (&)[2]>&&`.
                if (operand_type_spells_alias_template(*base_owner))
                    reduce_inferred_operand_type(base_owner, st);
                // Peel ReferenceType / QualifiedType wrappers before
                // asking for the element type — a reference bound to
                // an array (`auto& r = arr; r[0]`, which is exactly
                // what the range-for desugaring produces) infers as
                // `Reference(ArrayType …)`, and without the peel the
                // subscript reported "no type" and the surrounding
                // `auto` slot stayed unresolved. Aliases are peeled at
                // every layer too: `using A3 = int[3]; A3 a; a[0]`
                // infers the base as the alias NAME, and without the
                // peel the range-for over `a` — whose iterator is
                // `&__range_K[0]` — left `__it_K` untyped (#2584).
                const Node* base = strip_wrappers_and_aliases(
                    base_owner.get(), st, scope, registry);
                if (!base) return nullptr;
                if ((base->kind == NodeKind::ArrayType
                     || base->kind == NodeKind::PointerType)
                    && !base->children.empty()) {
                    return element_of(std::move(base_owner),
                                      *expr.children[0]);
                }
                // `x[1]` with `operator int*()`, and `1[x]`.
                if (NodePtr index = infer_type(*expr.children[1], st, scope, registry);
                    class_operands_converted(expr, {&base_owner, &index}, st, scope, registry)) {
                    const Node* const b = strip_wrappers_and_aliases(base_owner.get(), st, scope, registry);
                    const bool first = b && (b->kind == NodeKind::PointerType || b->kind == NodeKind::ArrayType);
                    return element_of(std::move(first ? base_owner : index), *expr.children[first ? 0 : 1]);
                }
                // #2761 — [expr.sub]/2: `E1[E2]` is `*((E1)+(E2))`, so
                // either operand may be the array / pointer and the
                // other the integral / unscoped-enum index: `1[a]`,
                // `0[p]`. A class left operand was the `operator[]`
                // arm's above; only a built-in index (an arithmetic
                // or enumeration type, never a pointer, which the
                // first test already took) lets the RIGHT operand
                // supply the element type. Like the forward form, this
                // types a scoped-enum or floating index too, which is
                // ill-formed — typing is not the place that rejects it.
                if (base->kind != NodeKind::BuiltinType
                    && !enum_decl_named_by_type(base)) {
                    return nullptr;
                }
                NodePtr rhs_owner = infer_type(*expr.children[1], st, scope, registry);
                if (!rhs_owner) return nullptr;
                return element_of(std::move(rhs_owner), *expr.children[1]);
            }
            // No resolved overload — apply the [expr.arith.conv]
            // usual-arithmetic-conversions ladder to BinaryOp /
            // UnaryOp operands. The ladder itself (`arith_operand_kind` /
            // `usual_arith_result_type` over the T2 kind rules, plus
            // the `peel_arith_operand_type` normaliser) lives at file
            // scope, because the CONDITIONAL operator performs the
            // very same conversions on its two arms ([expr.cond]/7)
            // and must not grow a second copy of the rank table
            // (#898).
            //
            // #723 — `a++` / `a--` on a built-in operand. A user-
            // defined `operator++` is already handled above (the
            // resolved-overload branch reads its return type); this is
            // the fallback for scalars and pointers, which had NO arm
            // at all: PostfixUnaryOp shares the case label with
            // UnaryOp / BinaryOp but neither of their arithmetic
            // ladders below tests for it, so the node fell out of
            // `infer_type` as null. An un-typed argument ranks
            // identically against EVERY candidate of an overload set,
            // so `std::to_string(g++)` (nine overloads) never picked
            // one and lowered to a Placeholder — which in turn left
            // `"x" + std::to_string(g++)` untyped and surfaced two
            // frames up as a bogus "ambiguous member 'push_back' …
            // multiple subobjects" on the enclosing container call.
            //
            // [expr.post.incr]/1: the result is a PRVALUE of the
            // cv-unqualified operand type. No integral promotion —
            // unlike unary `+` / `-` / `~` below, `char c; c++` stays
            // a `char` — so hand back the operand's own type with any
            // reference / cv wrapper peeled off.
            if (expr.kind == NodeKind::PostfixUnaryOp
                && expr.children.size() == 1) {
                NodePtr o = infer_type(*expr.children[0], st, scope, registry);
                if (!o) return nullptr;
                (void)class_operands_converted(expr, {&o}, st, scope, registry);
                const Node* v = o.get();
                while (v->kind == NodeKind::ReferenceType
                       || v->kind == NodeKind::QualifiedType) {
                    if (v->children.empty() || !v->children[0]) break;
                    v = v->children[0].get();
                }
                // `x++` of a class is an operator function's result, which
                // the arms above did not decide.
                const Declaration* const cls = resolve_class_decl_for_type(v, st, scope, registry);
                if (cls && cls->kind == DeclKind::Type && !cls->is_template && cls->introduced_scope
                    && cls->ast_node && cls->ast_node->kind == NodeKind::ClassDecl
                    && !class_has_unfolded_operator_member(cls))
                    return nullptr;
                return v == o.get() ? std::move(o) : deep_copy(*v);
            }
            if (expr.kind == NodeKind::UnaryOp
                && expr.children.size() == 1) {
                NodePtr o = infer_type(*expr.children[0], st, scope, registry);
                if (!o) return nullptr;
                // The object of `w->operator=(y)`, with the `operator->` of a class `w`.
                if (expr.is_named_assign)
                    if (NodePtr p = arrow_pointer_type(*expr.children[0], st, scope)) o = std::move(p);
                // `!declval<T>()`, which returns `add_rvalue_reference_t<T>`: the type that an alias
                // template names, when that is no class.
                if (expr.punct_id == PunctuatorId::LogicalNot || expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Minus || expr.punct_id == PunctuatorId::Tilde) {
                    NodePtr value = deep_copy(*o);
                    peel_arith_operand_type(value, expr, st.target_info());
                    if (value->kind == NodeKind::TemplateId || value->kind == NodeKind::QualifiedName) {
                        reduce_arith_operand_aliases(value, st, expr);
                        if (value && (value->kind == NodeKind::BuiltinType || value->kind == NodeKind::PointerType
                                      || value->kind == NodeKind::MemberPointerType)) o = std::move(value);
                    }
                }
                if (expr.punct_id != PunctuatorId::LogicalNot && expr.punct_id != PunctuatorId::Amp)
                    (void)class_operands_converted(expr, {&o}, st, scope, registry);
                // `*h.a`, `+h.a`: an element of an array in a constant object is constant ([expr.ref]/6.2).
                if (expr.punct_id == PunctuatorId::Star || expr.punct_id == PunctuatorId::Plus) {
                    const auto array_in = [&](const NodePtr& type, StrippedCv& cv) {
                        const Node* const a = strip_wrappers_and_aliases(type.get(), st, scope, registry, &cv);
                        return a && a->kind == NodeKind::ArrayType && !a->children.empty() && a->children[0] ? a : nullptr;
                    };
                    StrippedCv cv;
                    if (array_in(o, cv)) {
                        o = qualify_member_expression_type(std::move(o), *expr.children[0],
                                                           DecltypeCategoryContext{&st, scope, registry});
                        cv = {};
                        if (const Node* const a = o ? array_in(o, cv) : nullptr) {
                            NodePtr array = deep_copy(*a);
                            add_object_cv(array->children[0], cv.is_const, cv.is_volatile);
                            o = std::move(array);
                        }
                        if (!o) return nullptr;
                    }
                }
                // [expr.pre.incr]/1-2: a built-in prefix `++` / `--`
                // yields its UPDATED OPERAND, an lvalue of the operand's
                // own type — not promoted like unary `+` / `-` / `~`
                // below: `++uc` is an `unsigned char`, so `g(++uc)` binds
                // `g(unsigned char&)` and `unsigned char& r = ++uc;`
                // binds `uc` (both were refused as an `int`). An
                // arithmetic or pointer operand only (`++p` had no type
                // at all); a class or enum operand's user `operator++`
                // is answered by its pin above.
                if (expr.punct_id == PunctuatorId::PlusPlus
                    || expr.punct_id == PunctuatorId::MinusMinus) {
                    if (o->kind == NodeKind::ReferenceType) {
                        if (o->children.empty() || !o->children[0]) return nullptr;
                        o = deep_copy(*o->children[0]);
                    }
                    const Node* v = peel_type_alias_chain(o.get(), st, scope, registry);
                    while (v && v->kind == NodeKind::QualifiedType && !v->children.empty())
                        v = v->children[0].get();
                    if (v && (v->kind == NodeKind::PointerType
                              || (v->kind == NodeKind::BuiltinType
                                  && v->keyword_id != KeywordId::Auto
                                  && v->keyword_id != KeywordId::Decltype))) {
                        return o;
                    }
                }
                // Unary `+` of an array or a function is the pointer it
                // decays to ([expr.unary.op]/7).
                if (expr.punct_id == PunctuatorId::Plus) {
                    const Node* v = o.get();
                    if (v->kind == NodeKind::ReferenceType && !v->children.empty())
                        v = v->children[0].get();
                    v = peel_type_alias_chain(v, st, scope, registry);
                    if (v && ((v->kind == NodeKind::ArrayType && !v->children.empty()
                               && v->children[0])
                              || v->kind == NodeKind::FunctionType)) {
                        auto ptr = std::make_unique<Node>();
                        ptr->kind = NodeKind::PointerType;
                        ptr->start_loc = expr.start_loc;
                        ptr->end_loc = expr.end_loc;
                        ptr->children.push_back(deep_copy(
                            v->kind == NodeKind::ArrayType ? *v->children[0] : *v));
                        return ptr;
                    }
                }
                if (expr.punct_id == PunctuatorId::Plus) {
                    const Node* v = o->kind == NodeKind::ReferenceType && !o->children.empty()
                        ? o->children[0].get() : o.get();
                    v = ast_helpers::peel_cv(peel_type_alias_chain(v, st, scope, registry));
                    if (v && v->kind == NodeKind::PointerType) return deep_copy(*v);
                }
                if (expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Star) {
                    if (NodePtr fp = closure_pointer_type(*o, expr, st, scope, registry)) {
                        return expr.punct_id == PunctuatorId::Plus
                            ? std::move(fp) : std::move(fp->children[0]);
                    }
                }
                // `*ptr` → pointee type. ArrayType decays to its
                // element type via the same path (`*arr` indexes the
                // first element). Required for function-template arg
                // deduction against shapes like `pred(*first)` where
                // the call site needs the deref's value type to
                // deduce the predicate's template parameter.
                if (expr.punct_id == PunctuatorId::Star) {
                    // c6f7 — an ALIAS-TEMPLATE spelling of the operand
                    // type is not a type either ([temp.alias]/2): a
                    // function template declared `add_rvalue_reference_t
                    // <T> declval()` (std/type_traits) answers its call
                    // with the substituted `add_rvalue_reference_t<int*&>`,
                    // and `peel_alias_by_name` below chases NAME aliases
                    // only — so `decltype(*declval<int*&>())`, the body of
                    // `iter_reference_t` and through it of every
                    // `range_reference_t<V> operator*()` of <ranges>,
                    // found no pointer and came back untyped. Reduced
                    // through the engine's two reducers (the pair the
                    // member-access receiver leg uses), bounded by the
                    // shared `kArgReductionBackstop` (specialize.h,
                    // #1619); a dependent or non-total reduction
                    // answers null and `o` is left as it was.
                    // Applied again below the reference / cv wrappers the
                    // peel strips (`declval<iterator_t<V>&>()` answers
                    // `iterator_t<V>&`); `reduced` owns every hop.
                    std::vector<NodePtr> reduced;
                    const auto reduce_alias_ids =
                        [&](const Node* t) -> const Node* {
                            for (int hop = 0;
                                 hop < kArgReductionBackstop && t; ++hop) {
                                NodePtr r;
                                if (t->kind == NodeKind::QualifiedName) {
                                    r = reduce_member_alias_for_key(*t, st);
                                } else if (t->kind == NodeKind::TemplateId) {
                                    r = try_reduce_alias_template_id(*t, st);
                                }
                                if (!r) break;
                                reduced.push_back(std::move(r));
                                t = reduced.back().get();
                            }
                            return t;
                        };
                    // Peel using-alias / typedef chains first, for the
                    // same reason the BinaryOp ladder below does: a
                    // container's `iterator` member alias hides the
                    // `T*` the deref needs to see, and without the peel
                    // `auto& x = *c.begin();` never deduces (the `auto`
                    // slot stays open and the member access on `x`
                    // lowers to Placeholder). #532.
                    // n3 + #1618 (n6) — the two legs ALTERNATE: a name alias
                    // may denote an alias-template id (`using Pt =
                    // ptr_t<int>;`, `using It = it_t<V>;`) and an
                    // alias-template body may be a name alias, so one
                    // reduce-then-peel left `Pt` at `ptr_t<int>` and
                    // `decltype(*j)` untyped. Iterated to a fixpoint
                    // under the same backstop. A `decltype` the chain
                    // bottoms out in (`it_t<V> = decltype(beg(
                    // declval<V&>()))`) is a type-id too
                    // ([dcl.type.decltype]/1): it denotes what the ONE
                    // decltype authority answers for it.
                    const auto normalize =
                        [&](const Node* t) -> const Node* {
                            for (int hop = 0;
                                 hop < kArgReductionBackstop && t; ++hop) {
                                t = reduce_alias_ids(t);
                                if (t && t->kind == NodeKind::DecltypeExpr) {
                                    NodePtr r = infer_decltype_type(
                                        *t, st, scope, registry);
                                    if (!r) break;
                                    reduced.push_back(std::move(r));
                                    t = reduced.back().get();
                                    continue;
                                }
                                const Node* u = peel_alias_by_name(
                                    t, st, scope, registry);
                                if (!u || u == t) break;
                                t = u;
                            }
                            return t;
                        };
                    // c1 (#1620 residue) — the operand type is often an
                    // INSTANTIATED return slot (`declval<X&>`'s
                    // `add_rvalue_reference_t<X&>`), and its alias-
                    // template ARGUMENTS are still spelled as written:
                    // `add_rvalue_reference_t<iterator_t<vector<int>>&>`
                    // reduces (above) to `iterator_t<vector<int>>&`,
                    // which is not a fully reduced shape, so the
                    // top-level reducers refused the whole chain and
                    // `decltype(*std::declval<std::ranges::iterator_t<V>
                    // &>())` — and with it `range_reference_t<V>` in a
                    // class-template member — came back untyped. The
                    // ONE walker for an inferred type (#1052,
                    // `reduce_inferred_alias_ids`: children first, its
                    // `decltype` arm through the one authority, a
                    // dependent or unreducible id left byte-identical)
                    // reduces the arguments before the chain is asked.
                    reduce_inferred_alias_ids(o, st);
                    const Node* d = normalize(o.get());
                    // A reference/cv wrapper hides the pointer the same
                    // way an alias does: `for (auto& p : v)` types `p`
                    // as ReferenceType(PointerType(T)), and deref acts
                    // on the referred-to value — peel like the
                    // postfix-++ case above, re-unwrapping aliases the
                    // wrapper may have hidden (#729: the unpeeled shape
                    // returned null here, the member call taking `*p`
                    // was never pinned, and lowering's fallback
                    // re-derivation misreported it as an ambiguous
                    // member).
                    while (d->kind == NodeKind::ReferenceType
                           || d->kind == NodeKind::QualifiedType) {
                        if (d->children.empty() || !d->children[0]) break;
                        d = normalize(d->children[0].get());
                    }
                    if (d->kind == NodeKind::PointerType
                        && !d->children.empty()) {
                        return deep_copy(*d->children[0]);
                    }
                    if (d->kind == NodeKind::ArrayType
                        && !d->children.empty()) {
                        return deep_copy(*d->children[0]);
                    }
                    if (d->kind == NodeKind::FunctionType) return deep_copy(*d);   // [conv.func]
                    // #729 — CLASS operand: `*it` on an iterator
                    // dispatches the member `operator*`; its return
                    // type (class-scope aliases chased) is the
                    // deref's type. Without this arm the desugared
                    // range-for's `const auto& d = *__it;` never
                    // deduced whenever the container's iterator is a
                    // class rather than a raw pointer.
                    if (d->kind == NodeKind::NameRef
                        || d->kind == NodeKind::QualifiedName
                        || d->kind == NodeKind::TemplateId) {
                        if (const Declaration* cd =
                                resolve_class_decl_for_type(
                                    d, st, scope, registry)) {
                            // w118 r6 (#2136) — the `operator*` overload
                            // resolution SELECTS (arity, the object's cv
                            // and value category against each member's
                            // cv- / ref-qualifier), not the first one by
                            // name: `int operator*(int) const; int&
                            // operator*() const;` is `int&`. Inside a
                            // decltype operand the r4 arm above already
                            // asked. Nothing selected: the by-name first
                            // member below, as before — and its category
                            // is never read as a call's
                            // (`selected_operator_return_type`).
                            if (!t_unevaluated_operand && scope) {
                                if (NodePtr r = selected_operator_return_type(
                                        expr, st, scope, registry)) {
                                    return r;
                                }
                            }
                            // Typed before its scope is known: later, where a function may be better.
                            if (t_unevaluated_operand && !scope && !t_unevaluated_operand->scope()
                                && tu_may_declare_nonmember_operator(st, "operator*", 1)) return nullptr;
                            if (const Scope* cs = class_scope_of(*cd)) {
                                if (NodePtr r = member_return_type(
                                        *cs, "operator*")) {
                                    return r;
                                }
                            }
                        }
                    }
                    return nullptr;
                }
                // #902 — the same normaliser the BinaryOp ladder below
                // runs on both its operands, and for the same reason:
                // an alias chain hides the arithmetic type from
                // `arith_operand_kind`, which then answers -1 and the whole
                // unary expression came back UNTYPED. `size_t` is the
                // shape that matters — it bottoms out in
                // `decltype(sizeof 0)` (#864) — so `+i` / `-i` / `~i`
                // on any index inferred nothing, the enclosing call's
                // template parameter was never deduced, and the result
                // lowered to a Placeholder. Binary `i + 0` on the same
                // variable always worked, which is what kept this
                // hidden.
                //
                // H6 (#1659 #1996) — [expr.unary.op]/7-/10: the operand
                // of unary `+` / `-` / `~` undergoes the integral
                // promotions, and for an UNSCOPED-enum operand that is
                // [conv.prom]/3-4 — the SAME promotion the BinaryOp arm
                // asks (`promote_unscoped_enum_operand`), so `-A` / `~A`
                // / `+A` is the enum's promoted type instead of untyped
                // (`arith_operand_kind` knows BuiltinTypes only). A scoped
                // enum keeps the null (its unary arithmetic is
                // ill-formed); a user `operator-(E)` pinned on this
                // node was answered above.
                // #2509 — [expr.unary.op]/9: the built-in `!` contextually
                // converts its operand to `bool` and yields a `bool`, never
                // the promoted operand type (the ladder below answered `int`
                // for `!b`, so `f(bool)` / `f(float)` tied and the first
                // candidate won). A user `operator!` pinned on this node was
                // answered above; `logical_not_verdict` answers whether the
                // built-in is provably the one, and otherwise `!` stays
                // undecided — never typed as its operand.
                if (expr.punct_id == PunctuatorId::LogicalNot) {
                    // The candidate lookup needs the use site's scope; a
                    // decltype typed before its scope is known lends the
                    // unevaluated operand's (as the #2136 operator arm
                    // does). With neither, the verdict is Undecided.
                    const Scope* sc = scope ? scope
                        : (t_unevaluated_operand ? t_unevaluated_operand->scope()
                                                 : nullptr);
                    const LogicalNotVerdict lv = logical_not_verdict(
                        o.get(), *expr.children[0], expr, st, sc, registry, &expr);
                    if (lv == LogicalNotVerdict::Builtin
                        || lv == LogicalNotVerdict::BuiltinIfWellFormed)
                        return make_builtin(KeywordId::Bool, expr);
                    return nullptr;
                }
                //
                // The operand is read as a prvalue first (reference, cv
                // and alias peeled), so `E&` / `const E&` / an alias of `E`
                // promote as `E` does. And the promotion is the built-in
                // operator's: a user `operator-(E)` the resolver has not
                // pinned yet is the function `-e` calls, so the type is
                // left to that pin when one provably applies
                // (`enum_operands_reading`).
                if (expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Minus
                    || expr.punct_id == PunctuatorId::Tilde) {
                    NodePtr pv = deep_copy(*o);
                    peel_arith_operand_type(pv, expr, st.target_info());
                    const EnumOperatorReading rd = enum_operands_reading(
                        expr, {expr.children[0].get()}, {pv.get()}, st,
                        scope, registry);
                    if (rd == EnumOperatorReading::User) return nullptr;
                    if (rd == EnumOperatorReading::Builtin) o = std::move(pv);
                    promote_unscoped_enum_operand(o, *expr.children[0], expr, st.target_info());
                }
                peel_arith_operand_type(o, expr, st.target_info());
                promote_bit_field_operand(o, *expr.children[0], st, scope,
                                          registry);
                // [expr.unary.op]/7-/10: the promoted operand's type.
                const std::optional<ArithOperandKind> ok =
                    arith_operand_kind(*o, st.target_info());
                if (!ok) return nullptr;
                return promoted_arith_type(*ok, expr, st.target_info());
            }
            if (expr.kind == NodeKind::BinaryOp
                && expr.children.size() == 2) {
                // #756 — a comparison or a logical operator yields `bool`
                // ([expr.eq]/[expr.rel]/[expr.log.and]), whatever its
                // operands are. The arithmetic ladder below answered the
                // operands' common type instead — `int` for `a == 5`
                // (harmless by luck) but the ENUM type for `p == B` and
                // nothing for a class operand — so `std::cout << (p ==
                // B)` found no `operator<<` and lowered to a builtin
                // shift over `cout`. A user-declared operator the
                // resolver pinned on this node was answered above, by
                // its own return type; this leg covers the built-in
                // candidates and the rewritten `==`/`<=>` forms.
                //
                // An unscoped-enumeration operand with a user `operator@`
                // that provably applies is the user function's call, typed
                // by its pin (`enum_operands_reading`) — `W
                // operator<(E, E)` makes `a < b` a `W`. The rewritten
                // forms all yield `bool` and need no such check.
                //
                // #2869 — a CLASS operand likewise: an unpinned comparison,
                // `&&` or `||` is `bool` only when no candidate it may select yields
                // anything else (`class_comparison_reading`).
                switch (expr.punct_id) {
                    case PunctuatorId::Equal:
                    case PunctuatorId::NotEqual:
                    case PunctuatorId::Less:
                    case PunctuatorId::Greater:
                    case PunctuatorId::LessEqual:
                    case PunctuatorId::GreaterEqual:
                    case PunctuatorId::LogicalAnd:
                    case PunctuatorId::LogicalOr: {
                        const Declaration* sel = nullptr;
                        if (enum_operands_reading(
                                expr, {expr.children[0].get(),
                                       expr.children[1].get()},
                                {}, st, scope, registry,
                                t_unevaluated_operand ? &sel : nullptr)
                            == EnumOperatorReading::User)
                            return selected_enum_operator_return_type(sel);
                        bool pending = false;
                        if (NodePtr sel = class_comparison_reading(
                                expr, st, scope, registry, pending))
                            return sel;
                        if (pending) return nullptr;
                        return make_builtin(KeywordId::Bool, expr);
                    }
                    default:
                        break;
                }
                NodePtr l = infer_type(*expr.children[0], st, scope, registry);
                NodePtr r = infer_type(*expr.children[1], st, scope, registry);
                // #780 — `.*` / `->*` read their operands as OPERANDS: a
                // `declval<T>()` returns through an alias template.
                if (expr.punct_id == PunctuatorId::DotStar
                    || expr.punct_id == PunctuatorId::ArrowStar) {
                    l = infer_operand_type(*expr.children[0], st, scope, registry);
                    r = infer_operand_type(*expr.children[1], st, scope, registry);
                }
                // #2193: these built-in operators preserve an object's type,
                // including cv. An unbound class assignment / operator->*
                // is not evidence for the builtin interpretation.
                if (l && r) {
                    const Node* left = peel_type_alias_chain(
                        l.get(), st, scope, registry);
                    while (left && (left->kind == NodeKind::ReferenceType
                                    || left->kind == NodeKind::QualifiedType)
                           && !left->children.empty())
                        left = peel_type_alias_chain(left->children[0].get(),
                                                     st, scope, registry);
                    // An enumeration left operand too: the built-in
                    // `E& operator=(E&, E)` ([over.built]) — no user
                    // `operator=` can take one, it is never a promotion.
                    if (expr.punct_id == PunctuatorId::Assign && left
                        && (left->kind == NodeKind::BuiltinType
                            || left->kind == NodeKind::PointerType
                            || left->kind == NodeKind::MemberPointerType
                            || enum_decl_named_by_type(left))) {
                        // An lvalue also where `l` names an `int&&`.
                        if (l->kind == NodeKind::ReferenceType && !l->children.empty() && l->children[0])
                            return deep_copy(*l->children[0]);
                        return l;
                    }
                    // [expr.assign]/1, /6: a built-in COMPOUND assignment
                    // yields its left operand too, an lvalue of that
                    // operand's own type — `s += 1` is a `short`, not the
                    // promoted `int` the ladder below answers, so `short&
                    // r = (s += 1);` / `g(s += 1)` for `g(short&)` bind
                    // `s`. A scalar right operand only: a class or enum
                    // one may select a free `operator@=` (pinned above
                    // when it is selected).
                    bool compound = false;
                    switch (expr.punct_id) {
                    case PunctuatorId::PlusAssign: case PunctuatorId::MinusAssign:
                    case PunctuatorId::StarAssign: case PunctuatorId::SlashAssign:
                    case PunctuatorId::PercentAssign: case PunctuatorId::AmpAssign:
                    case PunctuatorId::PipeAssign: case PunctuatorId::CaretAssign:
                    case PunctuatorId::LeftShiftAssign:
                    case PunctuatorId::RightShiftAssign:
                        compound = true;
                        break;
                    default:
                        break;
                    }
                    // `x += 1` with `operator int&()` of the class of `x`.
                    if (compound && left && left->kind != NodeKind::BuiltinType && left->kind != NodeKind::PointerType
                        && class_operands_converted(expr, {&l, &r}, st, scope, registry)) {
                        left = peel_type_alias_chain(l.get(), st, scope, registry);
                        while (left && (left->kind == NodeKind::ReferenceType || left->kind == NodeKind::QualifiedType)
                               && !left->children.empty())
                            left = peel_type_alias_chain(left->children[0].get(), st, scope, registry);
                    }
                    if (compound && left
                        && ((left->kind == NodeKind::BuiltinType
                             && left->keyword_id != KeywordId::Auto
                             && left->keyword_id != KeywordId::Decltype)
                            || left->kind == NodeKind::PointerType)) {
                        (void)class_operands_converted(expr, {&l, &r}, st, scope, registry);
                        const Node* right = peel_type_alias_chain(r.get(), st, scope, registry);
                        while (right && (right->kind == NodeKind::ReferenceType
                                         || right->kind == NodeKind::QualifiedType)
                               && !right->children.empty())
                            right = peel_type_alias_chain(right->children[0].get(),
                                                          st, scope, registry);
                        if (right && right->kind == NodeKind::BuiltinType
                            && right->keyword_id != KeywordId::Auto
                            && right->keyword_id != KeywordId::Decltype) {
                            if (l->kind == NodeKind::ReferenceType && !l->children.empty()
                                && l->children[0]) {
                                return deep_copy(*l->children[0]);
                            }
                            return l;
                        }
                    }
                    // #2741 — an UNPINNED class assignment whose only
                    // candidates are the implicitly-declared copy / move
                    // `operator=` ([class.copy.assign]/2-4): the operator
                    // resolution's own candidate set is complete and none
                    // of it viable, and the right operand is of the
                    // receiver's class (or one derived from it), so the
                    // expression is a call to `X& X::operator=(…)` and
                    // its type is `X&` — the answer the pinned-template
                    // arm above gives through `pick_implicit_assignment`.
                    // Typed as nothing, `auto& [e, f] = (m = n);` was
                    // decomposed member-wise for a tuple-like `M`.
                    if (expr.punct_id == PunctuatorId::Assign
                        && !expr.resolved_decl) {
                        if (NodePtr t = implicit_class_assignment_type(
                                expr, l, r, st, scope, registry))
                            return t;
                    }
                    const bool arrow = expr.punct_id == PunctuatorId::ArrowStar;
                    if ((arrow || expr.punct_id == PunctuatorId::DotStar)
                        && (!arrow || (left && left->kind == NodeKind::PointerType))) {
                        const Node* member = peel_type_alias_chain(
                            r.get(), st, scope, registry);
                        while (member && (member->kind == NodeKind::ReferenceType
                                          || member->kind == NodeKind::QualifiedType)
                               && !member->children.empty())
                            member = peel_type_alias_chain(member->children[0].get(),
                                                           st, scope, registry);
                        if (member && member->kind == NodeKind::MemberPointerType
                            && member->children.size() == 2 && member->children[0]
                            && member->children[0]->kind != NodeKind::FunctionType) {
                            const Node* object = arrow
                                ? (left->children.empty() ? nullptr : left->children[0].get())
                                : l.get();
                            const Declaration* owner = resolve_class_decl_for_type(
                                member->children[1].get(), st, scope, registry);
                            const Declaration* object_class = resolve_class_decl_for_type(
                                object, st, scope, registry);
                            // A member pointer's owner is part of the builtin
                            // operation's validity: the object is of its class
                            // or of one it is an accessible, unambiguous base
                            // of ([expr.mptr.oper]/3). Do not turn a merely
                            // structural match into a type answer.
                            if (!owner || !object_class
                                || (object_class != owner
                                    && !semantics::derived_to_base_convertible(object_class, owner)
                                    && !concrete_base_convertible(object_class, owner, st))) {
                                return nullptr;
                            }
                            NodePtr result = deep_copy(*member->children[0]);
                            for (KeywordId qualifier : {KeywordId::Const, KeywordId::Volatile}) {
                                if (!value_category::is_cv_qualified_type(object, qualifier, {})
                                    || value_category::is_cv_qualified_type(result.get(), qualifier, {}))
                                    continue;
                                auto cv = std::make_unique<Node>();
                                cv->kind = NodeKind::QualifiedType;
                                cv->keyword_id = qualifier;
                                cv->children.push_back(std::move(result));
                                result = std::move(cv);
                            }
                            return result;
                        }
                    }
                }
                // An operand of unscoped-enumeration type promotes
                // ([conv.prom]/3-4) as a PRVALUE — `E&`, `const E&` and an
                // alias of `E` alike — and only under the built-in
                // operator: a user `operator|(E, E)` the resolver has not
                // pinned yet is the function `a | b` calls, so the type is
                // left to that pin when one provably applies
                // (`enum_operands_reading`).
                switch (expr.punct_id) {
                case PunctuatorId::Plus: case PunctuatorId::Minus: case PunctuatorId::Star: case PunctuatorId::Slash:
                case PunctuatorId::Percent: case PunctuatorId::Amp: case PunctuatorId::Pipe: case PunctuatorId::Caret:
                case PunctuatorId::LeftShift: case PunctuatorId::RightShift:
                    if (l && r) (void)class_operands_converted(expr, {&l, &r}, st, scope, registry);
                    break;
                default:
                    break;
                }
                {
                    NodePtr pl = l ? deep_copy(*l) : nullptr;
                    NodePtr pr = r ? deep_copy(*r) : nullptr;
                    peel_arith_operand_type(pl, expr, st.target_info());
                    peel_arith_operand_type(pr, expr, st.target_info());
                    const Declaration* sel = nullptr;
                    const EnumOperatorReading rd = enum_operands_reading(
                        expr, {expr.children[0].get(), expr.children[1].get()},
                        {pl.get(), pr.get()}, st, scope, registry,
                        t_unevaluated_operand ? &sel : nullptr);
                    if (rd == EnumOperatorReading::User)
                        return selected_enum_operator_return_type(sel);
                    if (rd == EnumOperatorReading::Builtin) {
                        l = std::move(pl);
                        r = std::move(pr);
                    }
                }
                promote_unscoped_enum_operand(l, *expr.children[0], expr, st.target_info());
                promote_unscoped_enum_operand(r, *expr.children[1], expr, st.target_info());
                if (!l || !r) return nullptr;
                // Peel using-alias / typedef chains so the pointer-
                // arithmetic and rank ladders below see the concrete
                // type. CPO `auto`-return slots come back as the
                // member alias (`vector<int>::iterator`) — without
                // the peel `ranges::begin(v) + 2` fails to recognise
                // the lhs as a pointer and the BinaryOp returns
                // nullptr. CB-202(c). A chain that bottoms out in
                // `decltype(sizeof …)` (i.e. `size_t`) resolves to
                // `unsigned long` in the same step — #864.
                peel_arith_operand_type(l, expr, st.target_info());
                peel_arith_operand_type(r, expr, st.target_info());
                promote_bit_field_operand(l, *expr.children[0], st, scope,
                                          registry);
                promote_bit_field_operand(r, *expr.children[1], st, scope,
                                          registry);
                // c6f7 — and through an ALIAS-TEMPLATE spelling, as the
                // conditional operator's arms already are (#1398's
                // `reduce_alias_template_ids`, hoisted to one helper):
                // a member alias `using Idx = conditional_t<…, ptrdiff_t,
                // Bound>;` (std/ranges repeat_view's iterator) peels to
                // the TemplateId `conditional_t<…>`, which has no
                // arithmetic rank, so `x.cur <=> y.cur` — the whole body
                // of the iterator's `friend auto operator<=>` — typed as
                // nothing and the friend's `auto` return was never
                // deduced.
                reduce_arith_operand_aliases(l, st, expr);
                reduce_arith_operand_aliases(r, st, expr);
                // …and under `<=>` an operand whose ENUMERATION type only
                // that reduction revealed promotes like one spelled
                // directly: `std::declval<const E&>()` called through the
                // primary in a class template instance is typed
                // `add_rvalue_reference_t<const E&>`, so `std::declval<
                // const E&>() <=> std::declval<const E&>()` — a defaulted
                // `<=>`'s return type over a `T v` with `T = E` — typed
                // as nothing for an unscoped `E` (wave d10 F5). A no-op
                // for an operand already promoted above. Only `<=>`: the
                // user-operator check above (`enum_operands_reading`) did
                // not see such an operand as an enumeration either.
                if (expr.punct_id == PunctuatorId::Spaceship) {
                    promote_unscoped_enum_operand(l, *expr.children[0], expr, st.target_info());
                    promote_unscoped_enum_operand(r, *expr.children[1], expr, st.target_info());
                }
                // #1635 — the built-in three-way comparison
                // ([expr.spaceship]) yields a comparison-category CLASS,
                // never the operands' arithmetic type: the ladder below
                // answered `int` for `a <=> b` by accident and nothing
                // for pointers. Pointers ([expr.spaceship]/7) and two
                // operands of one scoped enumeration (/6: compared as
                // the underlying integral type) are `strong_ordering`;
                // arithmetic operands (an unscoped enumeration already
                // promoted above) take the usual arithmetic conversions
                // (/4), and a FLOATING result is `partial_ordering`,
                // an integral one `strong_ordering`. Anything else —
                // a pointer against a non-pointer, a class operand no
                // `operator<=>` was pinned for — has no built-in
                // candidate, and stays untyped.
                if (expr.punct_id == PunctuatorId::Spaceship) {
                    // #1685 — [over.match.oper]/3 + [over.built]/19: no
                    // user `operator<=>` was pinned (that is answered
                    // above), so a CLASS operand reaches the built-in
                    // candidates through its conversion function — the
                    // type-side twin of the IR's #619 funnel, with the
                    // same two rules (exact match to the other operand,
                    // else the unique scalar target).
                    // Both destinations from the ORIGINAL operand types,
                    // as the funnel picks them.
                    {
                        NodePtr lc = deep_copy(*l);
                        builtin_operand_class_conversion(lc, r.get(), st, scope, registry, expr);
                        builtin_operand_class_conversion(r, l.get(), st, scope, registry, expr);
                        l = std::move(lc);
                    }
                    // #1684 — [expr.spaceship]/3: array-to-pointer
                    // conversion first, so an array operand is a pointer.
                    const bool lp = l->kind == NodeKind::PointerType
                        || l->kind == NodeKind::ArrayType;
                    const bool rp = r->kind == NodeKind::PointerType
                        || r->kind == NodeKind::ArrayType;
                    if (lp || rp) {
                        if (!(lp && rp)) return nullptr;
                        return std_comparison_category_type(st, false, expr);
                    }
                    auto scoped_enum_of = [](const Node& t) -> const Node* {
                        const Declaration* d = t.resolved_decl;
                        if (!d && t.kind == NodeKind::QualifiedName
                            && !t.children.empty() && t.children.back()) {
                            d = t.children.back()->resolved_decl;
                        }
                        const Node* ed = d ? d->ast_node.get() : nullptr;
                        if (ed && ed->kind == NodeKind::EnumDecl
                            && (ed->keyword_id == KeywordId::Class
                                || ed->keyword_id == KeywordId::Struct)) {
                            return ed;
                        }
                        return nullptr;
                    };
                    if (const Node* le = scoped_enum_of(*l)) {
                        if (le != scoped_enum_of(*r)) return nullptr;
                        return std_comparison_category_type(st, false, expr);
                    }
                    NodePtr u = usual_arith_result_type(*l, *r, expr, st.target_info());
                    if (!u) return nullptr;
                    const bool floating = semantics::is_floating_type_keyword(u->keyword_id);
                    return std_comparison_category_type(st, floating, expr);
                }
                // Pointer arithmetic — `p + i`, `p - i`, `p - q`:
                //   ptr + int      → ptr
                //   int + ptr      → ptr
                //   ptr - int      → ptr
                //   ptr - ptr      → std::ptrdiff_t ([expr.add]/5)
                // Arrays decay to pointers in this context per
                // [conv.array]/1, so `arr + 0` and `arr - 0` produce a
                // pointer to the array's element type. Without this
                // function-template deduction against an iterator-
                // shaped param (`template<class It> f(It, It)` called
                // as `f(arr + 0, arr + 3)`) saw both args as
                // un-inferable and rejected the candidate.
                auto as_pointer = [](NodePtr&& t) -> NodePtr {
                    if (!t) return nullptr;
                    if (t->kind == NodeKind::PointerType) return std::move(t);
                    if (t->kind == NodeKind::ArrayType
                        && !t->children.empty()) {
                        auto ptr = std::make_unique<Node>();
                        ptr->kind = NodeKind::PointerType;
                        ptr->start_loc = t->start_loc;
                        ptr->end_loc = t->end_loc;
                        ptr->children.push_back(deep_copy(*t->children[0]));
                        return ptr;
                    }
                    return nullptr;
                };
                if (expr.punct_id == PunctuatorId::Plus
                    || expr.punct_id == PunctuatorId::Minus) {
                    // The elements of an array in a const object are const ([expr.ref]/6.2).
                    const auto operand = [&](const Node& t, std::size_t i) -> NodePtr {
                        if (t.kind != NodeKind::ArrayType) return deep_copy(t);
                        return qualify_member_expression_type(deep_copy(t), *expr.children[i],
                                                              DecltypeCategoryContext{&st, scope, registry});
                    };
                    NodePtr lp = as_pointer(operand(*l, 0));
                    NodePtr rp = as_pointer(operand(*r, 1));
                    // #2628 — [over.match.oper]/1-3: an operand of class
                    // (or enumeration) type makes a user `operator+` /
                    // `operator-` a candidate, and the built-in `ptr ± n`
                    // reading is the answer only once none of them can be
                    // selected. Answering the pointer operand's type for
                    // an UNPINNED `Str{2} + p` committed `auto x` to
                    // `const char*` before overload resolution pinned the
                    // user `Str operator+(const Str&, const char*)` (the
                    // `auto` pass runs first in the resolve chain, and a
                    // deduced type is final) — `auto s = std::string("a")
                    // + "b"; s.size()` was a member call on a pointer.
                    // The proof is the one the comma arm uses: the
                    // operator resolution's own candidate set, complete
                    // and with nothing viable. A pinned operator never
                    // reaches here (its return type answered above). A
                    // DEPENDENT operand (`s + p` with `S s` in a template
                    // pattern) is no proof either — the candidate set is
                    // incomplete, so the pattern's `auto` stays open and
                    // each instance deduces its own. An integral operand,
                    // or one whose type is not provably a class or an
                    // enumeration, keeps the built-in reading, as before.
                    const Node* other = lp && !rp ? r.get()
                                      : rp && !lp ? l.get() : nullptr;
                    const Node* other_core = other
                        ? peel_type_alias_chain(other, st, scope, registry)
                        : nullptr;
                    while (other_core
                           && (other_core->kind == NodeKind::ReferenceType
                               || other_core->kind == NodeKind::QualifiedType)
                           && !other_core->children.empty())
                        other_core = peel_type_alias_chain(
                            other_core->children[0].get(), st, scope, registry);
                    const bool other_may_select_user_op = other_core
                        && (other_core->kind == NodeKind::TemplateId
                            || tree_has_dependent_name_ref(*other_core)
                            || ((other_core->kind == NodeKind::NameRef
                                 || other_core->kind == NodeKind::QualifiedName)
                                && (resolve_class_decl_for_type(
                                        other_core, st, scope, registry)
                                    || enum_decl_named_by_type(other_core))));
                    if (other_may_select_user_op) {
                        const OperatorCandidates cands = operator_candidates(
                            st, std::vector<const Node*>{expr.children[0].get(),
                                                         expr.children[1].get()},
                            scope,
                            expr.punct_id == PunctuatorId::Plus ? "operator+"
                                                                : "operator-",
                            registry);
                        if (!cands.complete || cands.any_viable
                            || (!scope && cands.any()))
                            return nullptr;
                    }
                    if (lp && rp) {
                        // ptr - ptr → std::ptrdiff_t, the target's
                        // `ptrdiff_type` (#2290: it was `int`).
                        if (expr.punct_id == PunctuatorId::Minus) {
                            return semantics::ptrdiff_t_type_node(
                                expr, st.target_info());
                        }
                        // ptr + ptr is ill-formed; fall through.
                    } else if (lp) {
                        return lp;
                    } else if (rp && expr.punct_id == PunctuatorId::Plus) {
                        return rp;
                    }
                }
                // [expr.shift]/1: the type of the PROMOTED LEFT operand,
                // not the operands' common type (`1 << 2L` is `int`).
                if (expr.punct_id == PunctuatorId::LeftShift
                    || expr.punct_id == PunctuatorId::RightShift) {
                    const std::optional<ArithOperandKind> lk =
                        arith_operand_kind(*l, st.target_info());
                    const std::optional<ArithOperandKind> rk =
                        arith_operand_kind(*r, st.target_info());
                    if (!lk || !rk || lk->is_float || rk->is_float) {
                        return nullptr;
                    }
                    return promoted_arith_type(*lk, expr, st.target_info());
                }
                return usual_arith_result_type(*l, *r, expr, st.target_info());
            }
            return nullptr;
        }
        case NodeKind::TernaryExpr: {
            // #898 — [expr.cond]: the conditional operator has a type
            // of its own. There was NO arm here before, so `infer_type`
            // answered null for every `c ? a : b`; an argument with no
            // inferable type ranks IDENTICALLY against every candidate
            // of an overload set (CB-30), so `which(c ? i : l)` picked
            // whichever `which` happened to be DECLARED FIRST instead
            // of the `long` one. The matching wrong ANSWER — `(c ? i :
            // d) / 2` dividing as integers — lives one phase later, in
            // lower_expr.cpp's TernaryExpr case, which now runs the
            // IR-side twin of this ladder (ir/arith_conv.h).
            if (expr.children.size() < 3
                || !expr.children[1] || !expr.children[2]) {
                return nullptr;
            }
            // [expr.cond]/2: when exactly one arm is a throw-expression
            // it yields no value and never completes normally, so the
            // conditional's type is the OTHER arm's. Two throw arms
            // make the whole thing `void`.
            const bool then_throws =
                expr.children[1]->kind == NodeKind::ThrowExpr;
            const bool else_throws =
                expr.children[2]->kind == NodeKind::ThrowExpr;
            if (then_throws != else_throws) {
                return type_with_object_cv(
                    then_throws ? *expr.children[2] : *expr.children[1],
                    st, scope, registry);
            }
            if (then_throws) return make_builtin(KeywordId::Void, expr);
            OperandCopies operands_of_this(expr);   // asked once each: a chain nests as deep as it is long
            NodePtr t = infer_operand_type(*expr.children[1], st, scope, registry);
            NodePtr e = infer_operand_type(*expr.children[2], st, scope, registry);
            if (!t || !e) return nullptr;
            // [expr.cond]/4: of a class and its base, or of one type with more and with
            // less cv, one arm is converted to match the other.
            if (ConditionalConversion to = conditional_conversion(expr, *t, *e, st, scope); to.arm)
                (to.arm == 1 ? t : e) = std::move(to.type);
            // #1992 — the arms' CONSTNESS, read before the prvalue peel
            // below drops it: the [expr.cond]/4 class-arm leg further
            // down asks whether a conversion FUNCTION is callable on the
            // class arm, and a non-const member is not callable on a
            // `const S` operand ([over.match.funcs]/4).
            const bool t_const = value_category::is_const_qualified_type(t.get());
            const bool e_const = value_category::is_const_qualified_type(e.get());
            const bool t_volatile = value_category::is_cv_qualified_type(t.get(), KeywordId::Volatile, {});
            const bool e_volatile = value_category::is_cv_qualified_type(e.get(), KeywordId::Volatile, {});
            // An arithmetic conditional is a PRVALUE ([expr.cond]/7),
            // so the reference / cv wrappers an lvalue arm carries are
            // not part of its type — and `const int` has no rank. Peel
            // them the way the postfix-++ arm above does. (The
            // glvalue-glvalue form of [expr.cond]/4 is an lvalue, but
            // `value_category::is_lvalue_expr_shape` has no
            // TernaryExpr arm either, so every consumer of this answer
            // already treats a conditional as a prvalue; reporting the
            // stripped type keeps the two halves consistent.)
            //
            // This runs BEFORE `peel_arith_operand_type` and the order
            // is load-bearing: `unwrap_alias` only fires on a NameRef /
            // QualifiedName at the TOP of the type, so a `const
            // size_type&` arm hides its alias behind the wrappers and
            // the normaliser would walk straight past it.
            auto peel_prvalue = [](NodePtr ty) -> NodePtr {
                const Node* v = ty.get();
                while (v && (v->kind == NodeKind::ReferenceType
                             || v->kind == NodeKind::QualifiedType)) {
                    if (v->children.empty() || !v->children[0]) break;
                    v = v->children[0].get();
                }
                if (!v) return nullptr;
                return v == ty.get() ? std::move(ty) : deep_copy(*v);
            };
            t = peel_prvalue(std::move(t));
            e = peel_prvalue(std::move(e));
            if (!t || !e) return nullptr;
            // Same normaliser the BinaryOp arm uses: peel `using` /
            // `typedef` chains, and resolve a chain bottoming out in
            // `decltype(sizeof …)` (i.e. `size_t`) to `unsigned long`.
            // An alias may itself expand to a cv-qualified type, so
            // strip once more afterwards.
            peel_arith_operand_type(t, expr, st.target_info());
            peel_arith_operand_type(e, expr, st.target_info());
            t = peel_prvalue(std::move(t));
            e = peel_prvalue(std::move(e));
            if (!t || !e) return nullptr;
            // The peels above reduce an alias NAME (`unwrap_alias`
            // fires on a NameRef / QualifiedName). An ALIAS TEMPLATE
            // specialization is a `TemplateId`, so they walk straight
            // past it — and that is the spelling EVERY `std::move` /
            // `std::forward` return type arrives in
            // (`remove_reference_t<T>&&`). So the two arms of
            // `auto body = c ? std::move(inner) : NodePtr{};` — the
            // shape cpplet's own `namespace_decl` rule is written in —
            // reached the comparison below as
            // `remove_reference_t<unique_ptr<Node, default_delete<
            // Node>>&>` against `unique_ptr<Node, default_delete<
            // Node>>`: ONE type under two spellings, `types_equal`
            // says no, the arithmetic ladder answers null for a class,
            // and the whole conditional — hence the `auto` it
            // initialises and every later use of `body` — came back
            // UNTYPED. `try_reduce_alias_template_id` is the same
            // reduction the registry key and `lower_type` already run
            // (instantiate_aliases.cpp), bounded at 8 hops; re-peel afterwards
            // because the alias target may itself be a reference /
            // cv-qualified / another alias.
            reduce_arith_operand_aliases(t, st, expr);
            reduce_arith_operand_aliases(e, st, expr);
            t = peel_prvalue(std::move(t));
            e = peel_prvalue(std::move(e));
            if (!t || !e) return nullptr;
            // [expr.cond]/3-4: compatible glvalue arms keep their common
            // category and cv. Incomparable arithmetic cv sets instead
            // undergo lvalue-to-rvalue conversion; class arms are invalid.
            const unsigned tq = (t_const ? 1u : 0u) | (t_volatile ? 2u : 0u);
            const unsigned eq = (e_const ? 1u : 0u) | (e_volatile ? 2u : 0u);
            const bool incomparable = (tq & ~eq) && (eq & ~tq);
            const DecltypeCategoryContext category{&st, scope, registry};
            const bool common_glvalue =
                (value_category::is_lvalue_expr_shape(*expr.children[1])
                 && value_category::is_lvalue_expr_shape(*expr.children[2]))
                || (expression_is_xvalue(*expr.children[1], category)
                    && expression_is_xvalue(*expr.children[2], category))
                // #3139 — lvalue arms the shape classifier cannot read
                // (`declval<const T&>()`: a `T&` behind an alias template).
                || (conditional_arm_is_lvalue(*expr.children[1], category)
                    && conditional_arm_is_lvalue(*expr.children[2], category));
            // #3139 — a class PRVALUE keeps its cv-qualification too
            // ([expr.cond]/4.3.1, [basic.lval]/6 for non-class only):
            // `false ? declval<const S(&)()>()() : …` is a `const S`.
            if ((tq || eq)
                && (common_glvalue
                    || resolve_class_decl_for_type(t.get(), st, scope, registry))
                && same_canonical_type(*t, *e, st.target_info())) {
                if (incomparable && resolve_class_decl_for_type(t.get(), st, scope, registry)) return nullptr;
                if (!incomparable) {
                    auto qualify = [&](KeywordId kw) {
                        auto cv = std::make_unique<Node>();
                        cv->kind = NodeKind::QualifiedType; cv->keyword_id = kw;
                        cv->start_loc = expr.start_loc; cv->end_loc = expr.end_loc;
                        cv->children.push_back(std::move(t)); t = std::move(cv);
                    };
                    if (t_const || e_const) qualify(KeywordId::Const);
                    if (t_volatile || e_volatile) qualify(KeywordId::Volatile);
                    return t;
                }
            }
            // [expr.cond]/7 first sentence: operands of the SAME type
            // give the conditional that type — the conversions never
            // run, so no promotion either. `c ? ch1 : ch2` is a `char`,
            // not an `int`, and pushing it through the ladder below
            // would hand the overload ranker the wrong one.
            if (t->kind == NodeKind::BuiltinType
                && e->kind == NodeKind::BuiltinType
                && t->keyword_id == e->keyword_id
                && builtin_identity_modifiers(t->keyword_id, t->type_modifiers)
                       == builtin_identity_modifiers(e->keyword_id,
                                                     e->type_modifiers)) {
                return t;
            }
            // #1000 — the same sentence of [expr.cond]/7 for a
            // NON-arithmetic conditional: two arms of the same type
            // give the conditional THAT type, no conversion involved.
            // The ladder below only knows arithmetic, so a CLASS
            // conditional answered null — and an argument with no
            // inferable type is invisible to overload ranking, which
            // is why `x = c ? a : b;` never found `S::operator=` at
            // all and lowered to a memberwise `Assign` (the #788
            // carve-out in bind_callsites.cpp reads a null RHS type as
            // "no user operator takes this"). That bitwise assign
            // copies a temporary's owning members out and then the
            // temporary is destroyed at the end of the full
            // expression, which is how `r.s_ = c ? s_ : s_.substr(n);`
            // left `r.s_` pointing at freed memory once the lvalue arm
            // became a real copy ([expr.cond]/4).
            //
            // Deliberately AFTER the peels: an alias arm (`string_type`
            // vs `basic_string<char>`) and a `const S&` arm must reach
            // the same spelling as a bare `S` arm. Value CATEGORY is
            // not part of this answer — `value_category::
            // is_lvalue_expr_shape` already has the [expr.cond]/4 arm
            // and every consumer asks it separately.
            if (t->kind != NodeKind::BuiltinType && types_equal(*t, *e)) {
                return t;
            }
            // #1495 — the SAME sentence again, for one type reaching
            // the two arms under two SPELLINGS. `types_equal` is
            // STRUCTURAL: a member read `t->kind` infers the member's
            // declared spelling (a bare `NameRef K` written inside
            // `namespace ir`), while an ENUMERATOR operand infers the
            // CB-163 synthesis — `QualifiedName(ir, K)` — so
            // `t ? t->kind : K::Ref` compared `K` against `ir::K`,
            // answered "not the same type", fell through the
            // arithmetic ladder (which knows nothing of enums) and
            // came back NULL. That is a whole conditional with no
            // type; when it is a `return` of a lambda with a DEDUCED
            // return, [dcl.spec.auto]/9's agreement check
            // (`resolve_auto.cpp`) gets NOTHING from that return and
            // the closure's `operator()` keeps no return type at all,
            // so the `auto` call result reached the lowerer untyped
            // (`const TypeKind lk = peeled_kind(...)`,
            // lower_operators.cpp:1340 — #1495's census sites).
            // `same_canonical_type` (overload_types.cpp, #1385) is the one
            // predicate for "two spellings, one type": it asks the
            // canonical registry-key speller, which qualifies through
            // the pin and peels aliases at any depth, and refuses the
            // unspellable escape hatches — so it can only ever
            // CONFIRM an identity `types_equal` missed, never invent
            // one. Returning the QUALIFIED spelling when exactly one
            // arm carries it keeps the answer usable in a scope where
            // the bare name does not resolve.
            if (t->kind != NodeKind::BuiltinType
                && e->kind != NodeKind::BuiltinType
                && same_canonical_type(*t, *e, st.target_info())) {
                if (e->kind == NodeKind::QualifiedName
                    && t->kind != NodeKind::QualifiedName) {
                    return e;
                }
                return t;
            }
            // [expr.cond]/7 → [expr.type]/5, the COMPOSITE POINTER
            // TYPE, in the ONE shape where it is provable from the two
            // arm types alone: exactly one arm is the `nullptr`
            // sentinel (`BuiltinType(Nullptr)`, what the NullPtrLit arm
            // of `infer_type` answers) and the other is a pointer or a
            // pointer-to-member. [expr.type]/5.3 then makes the
            // composite the OTHER arm's type — no conversion to choose,
            // no cv-union to compute, no base to find. Without it
            // `auto* p = c ? q : nullptr;` deduced NOTHING (the ladder
            // below only knows arithmetic), so `p` reached the lowerer
            // untyped and every use of it became a Placeholder —
            // `!p` / `*p` / `p->m` (the `NsdmiInit` arm of cps_interp's
            // own `exec_stmt`, 13 untyped operands from one `auto*`).
            // Deliberately NOT widened to the cv-union / derived-to-
            // base / `void*` arms of [expr.type]/5: each needs a
            // conversion decision this function does not make, and a
            // WRONG composite is worse than none — an argument with no
            // inferable type is merely invisible to the ranker (CB-30),
            // one with the wrong type outranks the right candidate.
            const auto is_null_sentinel = [](const Node* n) {
                return n && n->kind == NodeKind::BuiltinType
                       && n->keyword_id == KeywordId::Nullptr;
            };
            const auto is_pointerish = [](const Node* n) {
                return n && (n->kind == NodeKind::PointerType
                             || n->kind == NodeKind::MemberPointerType);
            };
            if (is_null_sentinel(t.get()) && is_null_sentinel(e.get())) return t;
            // The literal 0 is a null pointer constant too ([conv.ptr]/1).
            const auto is_null_constant = [&](const Node* type, const Node* arm) {
                while (arm && arm->kind == NodeKind::ParenExpr && arm->children.size() == 1)
                    arm = arm->children[0].get();
                return is_null_sentinel(type)
                    || (arm && arm->kind == NodeKind::IntegerLit
                        && arm->int_value == 0 && arm->ud_suffix.empty());
            };
            if (is_null_constant(t.get(), expr.children[1].get()) && is_pointerish(e.get())) return e;
            if (is_null_constant(e.get(), expr.children[2].get()) && is_pointerish(t.get())) return t;
            // `c ? [](int x) { … } : [](int x) { … }`: two closures without captures meet at the pointer to
            // function that both convert to ([over.built], the built-in `operator?:`), and so do a closure
            // and a function or such a pointer.
            {
                NodePtr first = closure_pointer_type(*t, expr, st, scope, registry);
                NodePtr second = closure_pointer_type(*e, expr, st, scope, registry);
                if (first || second) {
                    const auto function_of = [](const Node& type) -> const Node& {
                        return type.kind == NodeKind::PointerType && type.children.size() == 1 && type.children[0]
                            ? *type.children[0] : type;
                    };
                    if (same_canonical_type(function_of(first ? *first : *t), function_of(second ? *second : *e),
                                            st.target_info())) return first ? std::move(first) : std::move(second);
                }
            }
            // #1854 — [expr.cond]/7: arms of different types that are
            // pointers once the array-to-pointer and function-to-pointer
            // conversions ran (/7, first sentence) meet at their
            // COMPOSITE POINTER TYPE (/7.3, [expr.type]/4) — a prvalue:
            // `c ? p : q` with `int* p; const int* q` is a `const int*`,
            // `c ? p : arr` with `int arr[3]` an `int*`. No composite
            // (unrelated pointees) answers null, never one arm's type.
            const auto decay = [&](NodePtr ty) -> NodePtr {
                if (ty->kind == NodeKind::PointerType) return ty;
                if (ty->kind == NodeKind::ArrayType
                    && (ty->children.empty() || !ty->children[0])) {
                    return nullptr;
                }
                auto ptr = std::make_unique<Node>();
                ptr->kind = NodeKind::PointerType;
                ptr->start_loc = expr.start_loc;
                ptr->end_loc = expr.end_loc;
                ptr->children.push_back(ty->kind == NodeKind::ArrayType
                                            ? std::move(ty->children[0])
                                            : std::move(ty));
                return ptr;
            };
            {
                const auto decays_to_pointer = [](const Node* n) {
                    return n && (n->kind == NodeKind::PointerType
                                 || n->kind == NodeKind::ArrayType
                                 || n->kind == NodeKind::FunctionType);
                };
                // [expr.cond]/4.1 comes first: two lvalue arrays of ONE
                // bound whose elements differ only in cv, one set
                // including the other, are an LVALUE of the more
                // qualified array type (the other binds to a reference to
                // it directly) — `c ? a : ca` with `int a[3]; const int
                // ca[3]` is a `const int[3]`, not a `const int*`. Bounds
                // that cannot be compared answer null.
                if (t->kind == NodeKind::ArrayType
                    && e->kind == NodeKind::ArrayType) {
                    const ArrayPair pair = array_pair(*t, tq, *e, eq, st, scope, registry);
                    if (pair == ArrayPair::Unknown
                        || (pair != ArrayPair::Other
                            && !(value_category::is_lvalue_expr_shape(*expr.children[1])
                                 && value_category::is_lvalue_expr_shape(*expr.children[2])))) {
                        return nullptr;
                    }
                    if (pair == ArrayPair::First || pair == ArrayPair::Second) {
                        NodePtr more = pair == ArrayPair::First ? std::move(t) : std::move(e);
                        const unsigned top = pair == ArrayPair::First ? tq : eq;
                        std::vector<KeywordId> quals;
                        if (top & 1u) quals.push_back(KeywordId::Const);
                        if (top & 2u) quals.push_back(KeywordId::Volatile);
                        if (!quals.empty()) qualify_array_element(more, quals);
                        return more;
                    }
                    // Incomparable cv or two bounds: neither binds, so /7 decays both.
                }
                // A string literal is typed `const char*` here, not as the
                // `const char[N]` lvalue it is, so beside an ARRAY arm the
                // bound that decides /4.1 against /7 is unknown.
                const auto is_string_literal = [](const Node* n) {
                    while (n && n->kind == NodeKind::ParenExpr
                           && !n->children.empty()) {
                        n = n->children[0].get();
                    }
                    return n && n->kind == NodeKind::StringLit;
                };
                if ((is_string_literal(expr.children[1].get())
                     && e->kind == NodeKind::ArrayType)
                    || (is_string_literal(expr.children[2].get())
                        && t->kind == NodeKind::ArrayType)) {
                    return nullptr;
                }
                const bool t_ptr = decays_to_pointer(t.get());
                const bool e_ptr = decays_to_pointer(e.get());
                if ((t_ptr || is_null_sentinel(t.get()))
                    && (e_ptr || is_null_sentinel(e.get()))) {
                    if (!t_ptr) return decay(std::move(e));
                    if (!e_ptr) return decay(std::move(t));
                    NodePtr dt = decay(std::move(t));
                    NodePtr de = decay(std::move(e));
                    if (!dt || !de) return nullptr;
                    return composite_pointer_type(*dt, *de, st, scope, registry);
                }
            }
            // #1992 — [expr.cond]/4: exactly ONE arm has class type and
            // the other a provably NON-class type (arithmetic, `bool`,
            // `nullptr_t`, a pointer, a pointer-to-member, an enum). An
            // implicit conversion sequence is formed from each operand
            // to the type the other has after the lvalue-to-rvalue /
            // array-to-pointer conversions ([expr.cond]/4.3.3); exactly
            // one direction viable makes THAT the conditional's type
            // (a prvalue, [expr.cond]/6), both or neither is ill-formed.
            // `os << (c ? s : "?")` with a `std::string s` found no
            // `operator<<` without this — the conditional had no type,
            // so it was lowered as a BUILT-IN shift of the stream.
            // The ONE question asked both ways is `user_conversion_exists`
            // (overload_selection.cpp, the #1939 `is_convertible` leg): a
            // non-explicit converting constructor of the class for the
            // scalar source, or the one best non-explicit conversion
            // function of the class whose result standard-converts to
            // the scalar. It is one-sided (false for a shape it cannot
            // read), so "exactly one true" can at worst type an
            // ill-formed conditional that the lowering's own
            // [expr.cond]/4.3 probe (lower_expr.cpp) rejects loudly;
            // both true answers null — never a guess.
            {
                const auto provably_non_class = [&](const Node& ty) {
                    switch (ty.kind) {
                        case NodeKind::BuiltinType:
                            return ty.keyword_id != KeywordId::Void;
                        case NodeKind::PointerType:
                        case NodeKind::MemberPointerType:
                            return true;
                        default:
                            break;
                    }
                    const Node* peeled =
                        strip_wrappers_and_aliases(&ty, st, scope, registry);
                    if (!peeled) return false;
                    if (peeled->kind == NodeKind::BuiltinType) {
                        return peeled->keyword_id != KeywordId::Void;
                    }
                    if (peeled->kind == NodeKind::PointerType
                        || peeled->kind == NodeKind::MemberPointerType) {
                        return true;
                    }
                    if ((peeled->kind == NodeKind::NameRef
                         || peeled->kind == NodeKind::QualifiedName)
                        && peeled->resolved_decl
                        && peeled->resolved_decl->ast_node
                        && peeled->resolved_decl->ast_node->kind
                               == NodeKind::EnumDecl) {
                        return true;
                    }
                    return false;
                };
                const auto class_decl_of =
                    [&](const Node& ty) -> const Declaration* {
                    if (ty.kind == NodeKind::BuiltinType
                        || ty.kind == NodeKind::PointerType
                        || ty.kind == NodeKind::MemberPointerType) {
                        return nullptr;
                    }
                    const Declaration* d =
                        resolve_class_decl_for_type(&ty, st, scope, registry);
                    if (!d || d->kind != DeclKind::Type || !d->ast_node
                        || d->ast_node->kind != NodeKind::ClassDecl) {
                        return nullptr;
                    }
                    return d;
                };
                // An implicit conversion sequence is formed from a class that is complete.
                bool waits = false;
                for (const Node* arm : {t.get(), e.get()}) {
                    const Node* const named = peel_type_alias_chain(arm, st, scope, registry);
                    if (named && named->kind == NodeKind::TemplateId
                        && !class_instance_for_type(*named, st, scope, registry))
                        waits |= request_class_instance(*named, st);
                }
                if (waits) {
                    note_undecided_alias_pick();   // a specialization that reads the type waits too
                    return nullptr;
                }
                const Declaration* tc = class_decl_of(*t);
                const Declaration* ec = class_decl_of(*e);
                // /4.3.3: an array and a function are pointers then.
                for (NodePtr* const other : {&t, &e})
                    if ((tc != nullptr) != (ec != nullptr)
                        && ((*other)->kind == NodeKind::ArrayType || (*other)->kind == NodeKind::FunctionType)
                        && !(*other = decay(std::move(*other)))) return nullptr;
                // #3139 — [expr.cond]/4.1, /4.3.2: an operand of a class
                // DERIVED from the other operand's class converts to that
                // base (a glvalue binds directly, a prvalue is sliced) and
                // the base never converts to the derived class, so the
                // conditional has the base type, with the base operand's
                // cv-qualification when that is at least the derived
                // operand's — the other order is declined (g++ rejects it).
                // `false ? der : base` was untyped before: no user-defined
                // conversion runs between the two.
                if (tc && ec && tc != ec) {
                    const bool t_derived = derives_from(tc, ec, st);
                    if (t_derived != derives_from(ec, tc, st)) {
                        const unsigned dq = t_derived ? tq : eq;
                        const unsigned bq = t_derived ? eq : tq;
                        if (dq & ~bq) return nullptr;
                        NodePtr base = t_derived ? std::move(e) : std::move(t);
                        for (const KeywordId kw : {KeywordId::Const, KeywordId::Volatile}) {
                            if (!(bq & (kw == KeywordId::Const ? 1u : 2u))) continue;
                            auto cv = std::make_unique<Node>();
                            cv->kind = NodeKind::QualifiedType;
                            cv->keyword_id = kw;
                            cv->start_loc = expr.start_loc;
                            cv->end_loc = expr.end_loc;
                            cv->children.push_back(std::move(base));
                            base = std::move(cv);
                        }
                        return base;
                    }
                }
                const bool t_is_cls = tc && (ec || provably_non_class(*e));
                const bool e_is_cls = ec && (tc || provably_non_class(*t));
                if (t_is_cls || e_is_cls) {
                    if (const NodePtr converted = conditional_with_converted_operands(expr, st, scope)) {
                        for (std::size_t i = 1; i < 3; ++i) {
                            const Node& arm = *converted->children[i];
                            if (arm.kind == expr.children[i]->kind && arm.keyword_id == expr.children[i]->keyword_id)
                                operands_of_this.add(arm, *expr.children[i]);   // not the converted one
                        }
                        return infer_type(*converted, st, scope, registry);
                    }
                    const Declaration* cd = t_is_cls ? tc : ec;
                    const Node& cls_ty = t_is_cls ? *t : *e;
                    const Node& oth_ty = t_is_cls ? *e : *t;
                    const Node& cls_ex = *expr.children[t_is_cls ? 1 : 2];
                    const Node& oth_ex = *expr.children[t_is_cls ? 2 : 1];
                    const bool cls_const = t_is_cls ? t_const : e_const;
                    const bool oth_const = t_is_cls ? e_const : t_const;
                    const bool oth_lv = oth_ex.kind != NodeKind::StringLit
                        && value_category::is_lvalue_expr_shape(oth_ex);
                    const bool to_class = user_conversion_exists(
                        oth_ty, t_is_cls ? ec : tc, cls_ty, cd, st, scope,
                        oth_lv, oth_const, /*to_lvalue_ref=*/false);
                    const bool to_other = user_conversion_exists(
                        cls_ty, cd, oth_ty, t_is_cls ? ec : tc, st, scope,
                        value_category::is_lvalue_expr_shape(cls_ex),
                        cls_const, /*to_lvalue_ref=*/false);
                    if (to_class == to_other) return nullptr;
                    // #3139 — [expr.cond]/4.3.3: the target is the type the
                    // converted-to operand has after lvalue-to-rvalue
                    // conversion, which keeps a CLASS type's cv
                    // ([conv.lval]/1): `false ? s : cm` (`const M cm`,
                    // `M(const S&)`) is a `const M`.
                    const bool to_t = to_class == t_is_cls;
                    NodePtr result = to_t ? std::move(t) : std::move(e);
                    if ((to_t ? t_const : e_const) && (to_t ? tc : ec)) {
                        auto cv = std::make_unique<Node>();
                        cv->kind = NodeKind::QualifiedType;
                        cv->keyword_id = KeywordId::Const;
                        cv->start_loc = expr.start_loc;
                        cv->end_loc = expr.end_loc;
                        cv->children.push_back(std::move(result));
                        result = std::move(cv);
                    }
                    return result;
                }
            }
            // Otherwise the usual arithmetic conversions decide, on the
            // one shared ladder. Anything they do not cover
            // ([expr.cond]/4-6 — class conversions, the rest of the
            // composite POINTER type) stays un-inferable rather than
            // guessing one arm: `usual_arith_result_type` answers null
            // there, which is exactly the behaviour every
            // non-arithmetic conditional had before this arm existed.
            //
            // #1740 — [expr.cond]/7.2: the usual arithmetic conversions
            // apply to an unscoped-enumeration arm exactly as they do to
            // a BinaryOp operand ([expr.arith.conv]/1.3: integral
            // promotion first), so `c ? K : 7` is an `int`. The ladder
            // knows no enum, and the arm answered null — `decltype(c ?
            // K : 7) x` declared an untyped `x`. Same helper the BinaryOp
            // arm runs; a scoped enum does not promote and stays null
            // (loud). Two arms of the SAME enum returned above, unpromoted.
            promote_unscoped_enum_operand(t, *expr.children[1], expr, st.target_info());
            promote_unscoped_enum_operand(e, *expr.children[2], expr, st.target_info());
            return usual_arith_result_type(*t, *e, expr, st.target_info());
        }
        case NodeKind::ParenExpr:
            if (!expr.children.empty()) {
                return infer_type(*expr.children[0], st, scope, registry);
            }
            return nullptr;
        case NodeKind::CoAwaitExpr:
            return awaited_value_type(st, expr, scope);
        case NodeKind::NamedCast:
        case NodeKind::CastExpr: {
            // `static_cast<T>(x)` / `(T)x` — the expression's TYPE is
            // the cast's target type. Without this branch
            // `value_category::is_lvalue_expr_shape(...)` correctly reports a NamedCast as
            // non-lvalue but `infer_type` returns null, so
            // `rank_args_vec` skips the position entirely and the
            // ref-binding penalty in `conversion_rank` never gets a
            // chance to fire — the lvalue / rvalue ref overload pair
            // ties at rank 0 and the picker resolves by source order.
            //
            // Peel any outer ReferenceType wrapper from the target:
            // `static_cast<T&>(x)` and `static_cast<T&&>(x)` produce
            // expressions whose TYPE is `T`; the reference part is
            // encoded in the value category (lvalue / xvalue), which
            // the picker reads separately via `is_lvalue_expr_shape`. Without
            // the peel, the ranker would compare arg type
            // `ReferenceType(T, &&)` against the candidate's param
            // pattern (e.g. `pair<T1,T2>&`) — non-ref-pattern-vs-
            // ref-arg fails in `deduce_pattern` and every overload
            // rejects.
            if (!expr.children.empty() && expr.children[0]) {
                const Node* tgt = expr.children[0].get();
                // `const L&&` where `L` names `T&` is `T&`.
                const NodePtr collapsed = tree_has_dependent_name_ref(*tgt)
                    ? nullptr : collapsed_reference_argument(*tgt, st, scope);
                if (collapsed) tgt = collapsed.get();
                if (tgt && tgt->kind == NodeKind::ReferenceType
                    && !tgt->children.empty()
                    && tgt->children[0]) {
                    tgt = tgt->children[0].get();
                }
                return deep_copy(*tgt);
            }
            return nullptr;
        }
        case NodeKind::InitList: {
            // [dcl.type.auto.deduct]/4: `auto p{x};` deduces the type of the element, and `auto p = {x};`,
            // marked by the parser (`take_copy_initializer`), an `initializer_list`, as every longer list.
            if (expr.children.size() == 1 && expr.children[0] && expr.punct_id != PunctuatorId::Assign) {
                return infer_type(*expr.children[0], st, scope, registry);
            }
            return infer_initializer_list_type(expr, st, scope, registry);
        }
        case NodeKind::MemberAccess: {
            // `obj.field` / `ptr->field`. If member-call resolution
            // annotated the inner NameRef with a function decl,
            // produce that function's return type. Otherwise look
            // up the member as a field in the receiver's class scope
            // and return its declared type.
            // #2031 — the enclosing call's arguments, when THIS access
            // is its callee; consumed here so nothing nested sees them.
            const Node* call_args = t_member_call_args;
            t_member_call_args = nullptr;
            const Declaration** field_out = t_member_field_out;
            t_member_field_out = nullptr;
            if (expr.children.size() != 2) return nullptr;
            // `x.C::m` — the member `m` of the class `C`, a base of `x`'s or its own
            // ([class.qual]): asked of an object of type `C` with the cv of `x`. A qualified
            // member function is typed by its caller.
            const Node* const member = expr.children[1].get();
            const bool qualified = member && member->kind == NodeKind::QualifiedName
                && member->children.size() >= 2 && member->children.back() && !call_args;
            const Node& method = qualified ? *member->children.back() : *member;
            if (method.kind != NodeKind::NameRef) return nullptr;
            if (qualified && method.resolved_decl
                && method.resolved_decl->kind != DeclKind::Variable) return nullptr;
            if (!qualified && method.resolved_decl && method.resolved_decl->ast_node) {
                const Node& fn = *method.resolved_decl->ast_node;
                if ((fn.kind == NodeKind::FuncDef
                     || fn.kind == NodeKind::FuncDecl)
                    && !fn.children.empty()) {
                    // When `method.resolved_decl` points to a method
                    // of a class TEMPLATE and the receiver is a
                    // concrete instance, the primary method's return
                    // slot still references the primary's template
                    // params (`T&`) — substitute from the receiver's
                    // TemplateId args. Without this, an earlier resolve
                    // pass that pinned `method.resolved_decl` to the
                    // primary (when the instance hadn't been
                    // materialised yet) leaves later passes returning
                    // the dependent shape, and recursive calls like
                    // `cref(t.get())` (cref-of-cref) can't deduce
                    // their template args. CB-72.
                    //
                    // #731 — but when the pinned method's return slot
                    // still carries an `auto` anchor (the primary's
                    // return is undeduced BY DESIGN — its body is
                    // dependent), the copy answers nothing: splicing it
                    // kept chained instance deductions
                    // (`auto get() { return c.get(); }`) open forever.
                    // Fall through to the receiver lookup below, which
                    // lands on the INSTANCE scope whose copy of the
                    // method has a real deduced return.
                    NodePtr ret_copy = deep_copy(*fn.children[0]);
                    if (NodePtr subst = substitute_member_ret(
                            *method.resolved_decl, *expr.children[0],
                            *ret_copy, st, scope, registry)) {
                        if (!type_contains_auto_anchor(*subst)) {
                            return subst;
                        }
                    } else if (!type_contains_auto_anchor(*ret_copy)) {
                        // #2076 — the pinned method's alias-spliced
                        // return, as the by-name pick answers it.
                        const Scope* owner = method.resolved_decl->owning_scope;
                        if (owner && owner->kind == ScopeKind::Class
                            && !method.resolved_decl->is_template) {
                            return splice_member_alias_return(
                                std::move(ret_copy), owner);
                        }
                        return ret_copy;
                    }
                }
            }
            if (waits_for_class_of_variable(*expr.children[0], st, scope)) {
                note_undecided_alias_pick();
                return nullptr;
            }
            NodePtr recv = infer_type(*expr.children[0], st, scope, registry);
            if (!recv) return nullptr;
            if (qualified) {
                NodePtr* slot = &recv;
                while (((*slot)->kind == NodeKind::ReferenceType || (*slot)->kind == NodeKind::QualifiedType
                        || (*slot)->kind == NodeKind::PointerType)
                       && !(*slot)->children.empty() && (*slot)->children[0]) {
                    slot = &(*slot)->children[0];
                }
                NodePtr named = deep_copy(member->children.size() == 2 ? *member->children[0] : *member);
                if (member->children.size() > 2) named->children.pop_back();
                *slot = std::move(named);
            }
            // #3195 — a receiver DECLARED with a `decltype` type
            // (`[](decltype(gr) r) { return r.k; }`, `decltype(g)& r`)
            // answers that specifier as written, and a `decltype` is no
            // class name the lookup below can enter: the member was
            // never found, a deduced return stayed `auto` and every call
            // of the function was untyped. Put the specifier — at the
            // top, under the reference / cv / pointer wrappers the peels
            // below strip, or in the arguments of an alias template
            // (`decay_t<decltype(c)>`), whose reduction has no scope to
            // look `c` up in — through `infer_decltype_type`, the one
            // authority for what a `decltype` denotes ([dcl.type.decltype]
            // /1); kept as written when it has no answer.
            overload_internal::name_decltypes(recv, st, scope);
            // w118 (#2136) — inside a `decltype` operand the receiver
            // is typed before anything is instantiated: a call PINNED
            // to a function template answers its substituted return
            // spelling (`typename add_rvalue_reference<S>::type`,
            // std::declval's <utility> declaration), whose class the
            // lookup below cannot reach until that member's class is
            // instantiated. Reduced as an operand's type is (the
            // member-alias reduction needs no instance).
            // #970 — an evaluated receiver can name the same alias-
            // template through a member alias (`using Parent =
            // conditional_t<Const, const View, View>; Parent* parent`).
            // The name-alias chase below exposes the template-id AFTER
            // the template-id reducer has run. Normalize this spelling
            // with the existing operand-type funnel before either peel,
            // preserving the receiver's pointer / reference / cv shape.
            // Keep the broader qualified-member guard unevaluated-only
            // (#2136): a class-template argument's written member alias
            // can still be part of the instance lookup contract.
            if (operand_type_spells_alias_template(*recv)
                || (t_unevaluated_operand
                    && unevaluated_type_spells_reducible_alias(*recv))) {
                reduce_inferred_operand_type(recv, st);
            }
            // `K k; k.m()` and `dv<K&>().m()` with `using K = decltype(x);`.
            if (NodePtr denoted = answer_operand_decltype_leaf(*recv, st, scope, registry)) recv = std::move(denoted);
            if (t_unevaluated_operand) read_to_class(recv, st, registry);
            const Node* base = recv.get();
            // #731 — remember whether the `->` was satisfied by a raw
            // pointer peel; a class-typed receiver keeps the arrow
            // pending and is routed through `operator->` after the
            // class scope is resolved below.
            bool arrow_consumed = expr.punct_id != PunctuatorId::Arrow;
            if (expr.punct_id == PunctuatorId::Arrow
                && base->kind == NodeKind::PointerType
                && !base->children.empty()) {
                base = base->children[0].get();
                arrow_consumed = true;
            }
            // Peel one layer of ReferenceType / QualifiedType: a
            // reference-typed receiver (`const P& p; p.x`) lands
            // here with `recv = Reference(QualifiedType const NameRef P)`,
            // but field lookup wants the underlying class name. The
            // peel is conservative — single reference + single const
            // wrapper — matching how `recv` is produced from
            // VarDecl / ParamDecl type slots.
            while (base
                   && (base->kind == NodeKind::ReferenceType
                       || base->kind == NodeKind::QualifiedType)) {
                if (base->children.empty()) break;
                base = base->children[0].get();
            }
            if (!base) return nullptr;
            // A raw pointer that was hiding under the reference/cv
            // wrappers (`T*&`, `T* const`) satisfies the arrow the
            // same way the top-level peel above does.
            if (!arrow_consumed
                && base->kind == NodeKind::PointerType
                && !base->children.empty()) {
                base = base->children[0].get();
                arrow_consumed = true;
                while (base
                       && (base->kind == NodeKind::ReferenceType
                           || base->kind == NodeKind::QualifiedType)) {
                    if (base->children.empty()) break;
                    base = base->children[0].get();
                }
                if (!base) return nullptr;
            }
            // c6f4b r2 (R4b) — a receiver typed by a CONCRETE
            // `Cls<args>::member` qualified name or an alias-template
            // id: the call `declval<V&>()` answers its callee's
            // declared return with the template arguments put in
            // (`typename add_rvalue_reference<vector<int>&>::type`,
            // or `add_rvalue_reference_t<vector<int>&>` for the other
            // std declaration). That IS the type ([temp.alias]/2, and
            // the member alias of a concrete specialization), but the
            // class-scope lookup below needs the CLASS it denotes, so
            // `decltype(declval<V&>().begin())` found no `begin` and
            // every member typed through it lowered untyped. Reduce it
            // through the engine's own two reducers — the member-alias
            // leg the registry key uses (`reduce_member_alias_for_key`,
            // no registry, no materialisation) and the alias-template
            // expander (`try_reduce_alias_template_id`) — then peel
            // the reference / cv / pointer the answer carries exactly
            // as for a written receiver type. A dependent or
            // non-total reduction answers null and the receiver is
            // left as it was.
            NodePtr reduced_recv;
            for (int hop = 0; hop < 4 && base; ++hop) {
                NodePtr r;
                if (base->kind == NodeKind::QualifiedName) {
                    r = reduce_member_alias_for_key(*base, st);
                } else if (base->kind == NodeKind::TemplateId) {
                    r = try_reduce_alias_template_id(*base, st);
                }
                if (!r) break;
                reduced_recv = std::move(r);
                base = reduced_recv.get();
                while (base
                       && (base->kind == NodeKind::ReferenceType
                           || base->kind == NodeKind::QualifiedType)
                       && !base->children.empty()) {
                    base = base->children[0].get();
                }
                if (base && !arrow_consumed
                    && base->kind == NodeKind::PointerType
                    && !base->children.empty()) {
                    base = base->children[0].get();
                    arrow_consumed = true;
                    while (base
                           && (base->kind == NodeKind::ReferenceType
                               || base->kind == NodeKind::QualifiedType)
                           && !base->children.empty()) {
                        base = base->children[0].get();
                    }
                }
            }
            if (!base) return nullptr;
            // CB-125: peel using-alias chain when the base is a
            // NameRef bound to a UsingAliasDecl whose target is a
            // TemplateId. This handles the `using Node =
            // __list_node<T>;` shape inside `list<T>` — without
            // the peel, the lookup lands on the alias decl
            // (whose `introduced_scope` doesn't contain the
            // forwarded class's fields), `infer_type` returns
            // null, and the picker drops the `operator=` dispatch
            // on `nn->val = v`. Restricted to NameRef bases with
            // TemplateId targets so we don't disturb other alias
            // paths.
            // #729 widening: chase the whole alias chain (resolved_decl
            // via unwrap_alias, or name lookup for unannotated copies),
            // peeling reference/cv wrappers an alias target may carry
            // (`using value_type = T;` in a vector<NodePtr> instance
            // reaches `std::unique_ptr<Node>` only through
            // value_type -> NodePtr -> unique_ptr<...>). The base is
            // still replaced ONLY when the chase lands on a TemplateId
            // — non-TemplateId targets keep the original name, exactly
            // the old contract.
            //
            // #1283 gap 4c — with ONE addition: when the arrow is
            // still PENDING and the chase bottoms out in a
            // `PointerType`, the alias WAS the pointer (`using
            // TypePtr = Type*;`). Consuming it does not widen the
            // TemplateId contract above (a class NAME is still never
            // replaced by a different spelling) — it is the very peel
            // the two `PointerType` arms above already do for a
            // WRITTEN `Type*`, one alias hop later. Without it the
            // lookup below landed on the ALIAS declaration, whose
            // scope holds no fields, so `infer_type` returned null:
            // the range-for's `auto& __range_K = t->xs` stayed
            // undeduced — `(Reference ?)`, the #1283 half-type — and
            // `__range_K.begin()` lowered to `Placeholder
            // "member-call on non-class type"`, trapping at run time.
            // The rounds let an alias-to-pointer whose POINTEE is
            // itself an alias (`using VecPtr = Vec*;` with `using Vec
            // = vector<int>;`) reach the TemplateId arm afterwards.
            // L7 (#2108) — the class the LAST round's alias chase
            // landed on, by its pin (see the QualifiedName arm below).
            const Declaration* chased_class = nullptr;
            for (int round = 0; round < 4; ++round) {
                if (base->kind != NodeKind::NameRef
                    && base->kind != NodeKind::QualifiedName) {
                    break;
                }
                const Node* probe = base;
                for (int i = 0; i < 8 && probe; ++i) {
                    if (probe->kind == NodeKind::ReferenceType
                        || probe->kind == NodeKind::QualifiedType) {
                        probe = probe->children.empty()
                                    ? nullptr
                                    : probe->children[0].get();
                        continue;
                    }
                    if (probe->kind == NodeKind::TemplateId) break;
                    if (probe->kind != NodeKind::NameRef
                        && probe->kind != NodeKind::QualifiedName) {
                        break;
                    }
                    const Node* next = unwrap_alias(probe);
                    if (next == probe
                        && probe->kind == NodeKind::NameRef) {
                        next = peel_alias_by_name(probe, st, scope,
                                                  registry);
                    }
                    if (!next || next == probe) break;
                    probe = next;
                }
                chased_class =
                    (probe && probe->kind == NodeKind::NameRef
                     && probe->resolved_decl
                     && probe->resolved_decl->kind == DeclKind::Type
                     && probe->resolved_decl->ast_node
                     && probe->resolved_decl->ast_node->kind
                            == NodeKind::ClassDecl
                     // never a class nested in a template PRIMARY: its
                     // members are spelled in the primary's parameters
                     && !(probe->resolved_decl->owning_scope
                          && probe->resolved_decl->owning_scope->kind
                                 == ScopeKind::Class
                          && probe->resolved_decl->owning_scope->owning_decl
                          && probe->resolved_decl->owning_scope
                                 ->owning_decl->is_template))
                        ? probe->resolved_decl
                        : nullptr;
                if (probe && probe->kind == NodeKind::TemplateId) {
                    base = probe;
                    break;
                }
                if (arrow_consumed || !probe
                    || probe->kind != NodeKind::PointerType
                    || probe->children.empty()) {
                    break;
                }
                base = probe->children[0].get();
                arrow_consumed = true;
                while (base
                       && (base->kind == NodeKind::ReferenceType
                           || base->kind == NodeKind::QualifiedType)) {
                    if (base->children.empty()) break;
                    base = base->children[0].get();
                }
                if (!base) return nullptr;
            }
            // CB-67 — `a.rbegin()` where `a`'s type is a TemplateId
            // (`array<int, 4>`). The base lookup needs to land on
            // the class-instance Declaration so the inner class
            // scope's `rbegin` method is reachable. Spell the
            // TemplateId canonically (mirrors how the instantiator
            // files instances under their `name<args>` form) and
            // route the lookup through it.
            std::string tid_canonical;
            std::vector<std::string_view> qualified_path;
            const Declaration* nested_in_instance = nullptr;
            if (base->kind == NodeKind::TemplateId) {
                // Recursive spelling so nested-TemplateId args
                // (`outer<int, myalloc<int>>`) canonicalise to the
                // same key the instantiator registers them under.
                // CB-82: without this the canonical builder bailed
                // on the nested arg, infer_type returned null, and
                // `auto b = l.begin()` later fell back to the
                // primary template's begin (whose return-type
                // NameRef points at the primary's nested iter —
                // not in `class_ast_to_ir_`).
                // Leaf-everywhere shape: QualifiedNames truncate to
                // their leaf in head AND arg position, defaults kept.
                if (!spell_instance_key(*base, KeyPath::Leaf,
                                        /*strip_defaults=*/false,
                                        tid_canonical, st.target_info())) {
                    return nullptr;
                }
                // `Q<long>::In<char>` is filed with the members of `Q<long>`: no path of names leads there.
                const Node& head = *base->children[0];
                if (head.kind == NodeKind::QualifiedName
                    && std::any_of(head.children.begin(), head.children.end(),
                                   [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; })) {
                    const Declaration* const cls = class_decl_for_type(*base, st, scope, registry);
                    if (cls && !cls->is_template && !cls->is_dependent) nested_in_instance = cls;
                }
            } else if (base->kind == NodeKind::QualifiedName) {
                // #942 — a receiver whose declared type is written
                // QUALIFIED (`ns::N d;` / `Outer::Nested d;`) was
                // rejected outright here, and `base->text` is empty
                // for a QualifiedName anyway, so even reaching the
                // lookup below would have looked up "".
                //
                // Field access was the whole of the damage, and it is
                // easy to miss: a member CALL takes the
                // `method.resolved_decl` shortcut at the top of this
                // branch, `d.field` in a condition or an `int`
                // initializer never asks for the type, and lowering
                // has its own class resolution. What breaks is a site
                // that needs the AST-level type of `d.field` —
                // `std::cout << d.n` finds no viable `operator<<` for
                // an untyped operand and lowers to a BUILTIN shift
                // over `cout`, trapping as "unsupported pointer binary
                // op".
                //
                // Spell the path from the components and let the same
                // lookup below do the work. A component that is not a
                // plain NameRef (`Cont<int>::iterator`) keeps today's
                // decline: the TemplateId cascade above is where that
                // shape belongs.
                for (const auto& c : base->children) {
                    if (!c || c->kind != NodeKind::NameRef) {
                        qualified_path.clear();
                        break;
                    }
                    qualified_path.push_back(c->text);
                }
                // A class nested in a class-template specialization
                // (`W<int>::Ctx c; c.k`) is resolved through the
                // instance, never through the pattern's nested class.
                if (qualified_path.empty()) {
                    nested_in_instance = instance_nested_class_decl(
                        *base, st, scope, registry);
                    // L7 (#2108) — a MEMBER ALIAS of a specialization
                    // (`allocator<E>::value_type`, which std::vector's
                    // `iterator = pointer` reaches through
                    // `allocator_traits<A>::pointer` = `value_type*`)
                    // names no nested class, but the alias chase above
                    // already followed it to the class it denotes, and
                    // that NameRef is PINNED to the class's
                    // Declaration ([dcl.typedef]/2: the alias IS that
                    // type). The pin is the identity, so no spelling
                    // is substituted. Without it `ei->name` was
                    // untyped while `(*ei).name` was a `std::string`,
                    // and `ei->name != "ab"` lost its `operator!=` to
                    // a built-in Ne on the class value.
                    if (!nested_in_instance) {
                        nested_in_instance = chased_class;
                    }
                    if (!nested_in_instance) return nullptr;
                }
            } else if (base->kind != NodeKind::NameRef) {
                return nullptr;
            }
            // Try unqualified lookup first (matches a bare-name
            // alias parked in the surrounding scope). For
            // namespaced TemplateId heads (`ns::W<int, 8>`), fall
            // back to a qualified path [ns..., W<int, 8>] when
            // the unqualified lookup misses — the instantiator
            // parks specs in the primary's owning namespace. CB-86.
            // #1008 — the receiver's declared type node may name its
            // template with a BARE NameRef head that ordinary lookup
            // from THIS scope cannot see. That is what `auto`
            // deduction writes: `auto p = std::make_unique<P>(…)`
            // stamps `unique_ptr<P>` with the head pinned to
            // `std::unique_ptr` but spelled unqualified, while the
            // hand-written `std::unique_ptr<P> p = …` keeps the
            // QualifiedName every namespaced retry below reads. So the
            // whole cascade missed on the `auto` spelling only, and
            // `infer_type` answered null — which made
            // `operand_is_class_typed` false at `p->n_ == "main"`,
            // cleared the free-operator candidate set in
            // `resolve_operator`, and silently lowered a BUILTIN
            // `BinaryOp Eq` over two `basic_string_view` structs.
            //
            // The pin IS the missing qualification: the primary
            // template's Declaration knows the namespace it lives in,
            // and the instance is filed in that same namespace scope.
            // Retry every key shape from THERE when the use-site
            // lookup misses — one place, so all the spellings below
            // inherit it, and never in preference to a use-site hit.
            const Scope* head_pin_scope = nullptr;
            {
                const Node* head =
                    (base->kind == NodeKind::TemplateId
                     && !base->children.empty() && base->children[0])
                        ? base->children[0].get()
                        : nullptr;
                const Declaration* primary =
                    head ? class_template_primary(*head) : nullptr;
                if (primary && primary->owning_scope
                    && primary->owning_scope->kind == ScopeKind::Namespace
                    && primary->owning_scope != scope) {
                    head_pin_scope = primary->owning_scope;
                }
            }
            auto try_lookup = [&](std::vector<std::string_view> path)
                                  -> LookupResult {
                LookupRequest r;
                r.tu = base->tu_index;
                r.path = path;
                r.from_scope = const_cast<Scope*>(scope);
                r.kind = LookupKind::Ordinary;
                LookupResult out = lookup(st, r);
                if (head_pin_scope
                    && (!out.found_any() || out.is_ambiguous)) {
                    LookupRequest r2;
                    r2.tu = base->tu_index;
                    r2.path = std::move(path);
                    r2.from_scope = const_cast<Scope*>(head_pin_scope);
                    r2.kind = LookupKind::Ordinary;
                    LookupResult alt = lookup(st, r2);
                    if (alt.found_any() && !alt.is_ambiguous) return alt;
                }
                return out;
            };
            std::vector<std::string_view> unqualified =
                !qualified_path.empty()
                    ? qualified_path
                    : std::vector<std::string_view>{
                          base->kind == NodeKind::TemplateId
                              ? st.intern(tid_canonical)
                              : base->text};
            // #517 — the leaf-everywhere `tid_canonical` spelling above
            // truncates a QualifiedName ARGUMENT to
            // its leaf, so `RI<Cont<int>::iterator>` keys as
            // `RI<iterator>`. That degenerate key can COLLIDE with a
            // real instance the instantiator filed for a class-scope
            // alias whose argument was never substituted: `using
            // reverse_iterator = std::reverse_iterator<iterator>;`
            // inside `list<T>` registers `reverse_iterator<iterator>`.
            // Landing on THAT instance reads `base()`'s return slot in
            // the primary's dependent spelling, so `auto b = r.base()`
            // deduced nothing and every later use of `b` lowered as an
            // untyped local. The full-path-arg spelling is strictly more
            // specific, so when the registry holds it, it is the
            // instance the receiver actually names — try it first and
            // leave every existing fallback untouched when it misses.
            // A receiver TemplateId reaches here AFTER `build_mapping`
            // appended the primary's defaults (`Cont<int>` becomes
            // `Cont<int, int>` with `is_default_filled_arg` set), while
            // the registry key was spelled from the user-written shape.
            // So try the stripped spelling first and the as-written one
            // second; both are more specific than `tid_canonical`.
            LookupResult res;
            bool res_pinned = false;
            for (int strip_defaults = 1;
                 base->kind == NodeKind::TemplateId && !res_pinned
                     && strip_defaults >= 0;
                 --strip_defaults) {
                std::string full_arg_key;
                // Bare head, full-path args; the loop tries the
                // default-stripped shape first, then as-written.
                bool ok = spell_instance_key(
                    *base, KeyPath::LeafHead,
                    /*strip_defaults=*/strip_defaults != 0, full_arg_key, st.target_info());
                if (ok && full_arg_key != tid_canonical) {
                    LookupResult full_res =
                        try_lookup({st.intern(full_arg_key)});
                    if ((!full_res.found_any() || full_res.is_ambiguous)
                        && !base->children.empty() && base->children[0]
                        && base->children[0]->kind
                                == NodeKind::QualifiedName) {
                        const Node& qn = *base->children[0];
                        std::vector<std::string_view> qpath;
                        bool qok = true;
                        for (std::size_t i = 0;
                             i + 1 < qn.children.size(); ++i) {
                            if (!qn.children[i]
                                || qn.children[i]->kind != NodeKind::NameRef) {
                                qok = false; break;
                            }
                            qpath.push_back(qn.children[i]->text);
                        }
                        if (qok) {
                            qpath.push_back(st.intern(full_arg_key));
                            full_res = try_lookup(std::move(qpath));
                        }
                    }
                    if (full_res.found_any() && !full_res.is_ambiguous) {
                        res = full_res;
                        res_pinned = true;
                    }
                }
            }
            if (nested_in_instance) {
                res.candidates.push_back(nested_in_instance);
                res_pinned = true;
            }
            if (!res_pinned) res = try_lookup(unqualified);
            // #3161 — the receiver's type is the DECLARED type of the
            // object, copied out of its declaration (`inline Entry
            // table[64];` inside `std::__env_detail`), so a bare class
            // name in it was bound where it was WRITTEN, and its pin
            // says to what. Looking the spelling up again from the USE
            // site answers a different question: from `std::unsetenv`
            // the walk reaches the global namespace, where a user's own
            // `struct Entry { std::string_view name; };` lives, and
            // `__env_detail::table[idx].name = nullptr` was typed as
            // the user's `string_view` member — the copy assignment
            // picked from it selected the deleted
            // `basic_string_view(nullptr_t)` and rejected a program
            // that never names `unsetenv` ([basic.lookup]/1: a name in
            // a declaration is looked up where the declaration is).
            // The pin wins only when it is a non-template class at
            // namespace scope or nested in classes that are no templates
            // (`ref at(int);` in `struct BS { struct ref …; }`, #2758),
            // and the use-site hit lives in another scope — a different
            // entity by construction. A redeclared class (same scope), a
            // class nested in a template or a block (whose pin may be a
            // pattern's in an instantiated body), an alias hop, and a
            // use-site miss keep today's answer. A template-id is read by
            // the pin of its head (`Kt<3> k();` with a member template
            // `Kt` beside a namespace-scope one).
            const auto written_in_concrete_scope = [](const Declaration& d) {
                const Scope* sc = d.owning_scope;
                for (; sc && sc->kind == ScopeKind::Class; sc = sc->parent) {
                    if (!sc->owning_decl || sc->owning_decl->is_template) return false;
                }
                return sc && (sc->kind == ScopeKind::Namespace || sc->kind == ScopeKind::Global);
            };
            if (!res_pinned || base->kind == NodeKind::TemplateId) {
                const Declaration* pinned = nullptr;
                if (base->kind == NodeKind::NameRef && chased_class
                    && base->resolved_decl == chased_class && !chased_class->is_template) {
                    pinned = chased_class;
                } else if (base->kind == NodeKind::TemplateId && !base->children.empty()
                           && base->children[0] && base->children[0]->resolved_decl
                           && base->children[0]->resolved_decl->is_template) {
                    pinned = base->children[0]->resolved_decl;
                }
                const bool member_template = pinned && pinned->is_template
                    && pinned->owning_scope && pinned->owning_scope->kind == ScopeKind::Class;
                const bool other_entity = pinned && written_in_concrete_scope(*pinned)
                    && !res.is_ambiguous
                    && (res.found_any() || member_template)
                    && std::all_of(res.candidates.begin(), res.candidates.end(),
                                   [&](const Declaration* d) {
                                       return d && d->owning_scope != pinned->owning_scope;
                                   });
                if (other_entity && pinned->is_template) {
                    pinned = class_instance_for_type(*base, st, pinned->owning_scope, registry);
                    // No instance yet: never one of a namesake.
                    if (member_template && (!pinned || pinned->is_template)) return nullptr;
                }
                if (other_entity && pinned && !pinned->is_template) {
                    res = LookupResult{};
                    res.candidates.push_back(pinned);
                    res_pinned = true;
                }
            }
            if ((!res.found_any() || res.is_ambiguous)
                && base->kind == NodeKind::TemplateId
                && !base->children.empty()
                && base->children[0]
                && base->children[0]->kind == NodeKind::QualifiedName) {
                const Node& qn = *base->children[0];
                std::vector<std::string_view> qpath;
                bool ok = true;
                for (std::size_t i = 0; i + 1 < qn.children.size(); ++i) {
                    if (!qn.children[i]
                        || qn.children[i]->kind != NodeKind::NameRef) {
                        ok = false; break;
                    }
                    qpath.push_back(qn.children[i]->text);
                }
                if (ok) {
                    qpath.push_back(st.intern(tid_canonical));
                    res = try_lookup(std::move(qpath));
                }
            }
            // CB-203: if both attempts missed AND the TemplateId
            // carries any `is_default_filled_arg` children (post-
            // build_mapping mutation), retry with those stripped.
            // Per-instance class registration uses the user-written
            // shape from before the mutation, so the stripped form
            // is what the registry holds. Restricted to the
            // strip-required case — otherwise the regular path
            // still wins.
            if ((!res.found_any() || res.is_ambiguous)
                && base->kind == NodeKind::TemplateId) {
                std::string stripped;
                // CB-203 / CB-205: spell with default-filled args
                // stripped. The top-level TemplateId's head is emitted
                // BARE (leaf only) so the result matches the
                // `inst->name` form produced by instantiate_keys.cpp's
                // `spell_canonical` — which writes the primary's bare
                // name followed by spell()'d args. Nested QualifiedName
                // ARG paths are emitted in FULL so they line up with
                // the canonical_name.cpp `spell` used at registration.
                if (spell_instance_key(*base, KeyPath::LeafHead,
                                       /*strip_defaults=*/true, stripped, st.target_info())
                    && stripped != tid_canonical) {
                    res = try_lookup({st.intern(stripped)});
                    // Also try qpath when the base's head is a
                    // QualifiedName, mirroring the regular post-
                    // `unqualified` retry above. The instance class is
                    // parked in its primary template's owning namespace
                    // scope, not at the current call site's scope.
                    if (!res.found_any()
                        && !base->children.empty()
                        && base->children[0]
                        && base->children[0]->kind == NodeKind::QualifiedName) {
                        const Node& qn = *base->children[0];
                        std::vector<std::string_view> qpath;
                        bool ok = true;
                        for (std::size_t i = 0;
                             i + 1 < qn.children.size(); ++i) {
                            if (!qn.children[i]
                                || qn.children[i]->kind != NodeKind::NameRef) {
                                ok = false; break;
                            }
                            qpath.push_back(qn.children[i]->text);
                        }
                        if (ok) {
                            qpath.push_back(st.intern(stripped));
                            res = try_lookup(std::move(qpath));
                        }
                    }
                }
                // Second strip attempt: spell QualifiedName args with
                // their full path (mirrors the CB-125 full-path
                // retry). Class instances whose template-arg type
                // lives in a namespace (`Holder<std::vector<int>>`)
                // are registered under the full-path spelling.
                if (!res.found_any()
                    && base->kind == NodeKind::TemplateId) {
                    std::string stripped_full;
                    if (spell_instance_key(*base, KeyPath::Full,
                                           /*strip_defaults=*/true,
                                           stripped_full, st.target_info())
                        && stripped_full != tid_canonical
                        && stripped_full != stripped) {
                        res = try_lookup({st.intern(stripped_full)});
                    }
                }
            }
            // CB-125 second-attempt: the `tid_canonical` spelling truncates
            // a QualifiedName arg to its leaf
            // (`Node<std::tracked<int>>` → `Node<tracked<int>>`),
            // missing instances the instantiator registered under
            // their full-path canonical name. When the leaf-only
            // key misses OR resolves only to the primary template,
            // retry with a full-path spelling. Only adopt the
            // second result when it yields a concrete (non-
            // primary) Type — preserves existing test paths that
            // rely on the leaf form.
            bool only_primary = false;
            if (res.found_any() && !res.is_ambiguous) {
                bool any_concrete = false;
                for (const Declaration* d : res.candidates) {
                    if (d && d->kind == DeclKind::Type) {
                        if (!d->is_template) any_concrete = true;
                    }
                }
                if (!any_concrete) only_primary = true;
            }
            if ((!res.found_any() || res.is_ambiguous || only_primary)
                && base->kind == NodeKind::TemplateId) {
                std::string full;
                if (spell_instance_key(*base, KeyPath::Full,
                                       /*strip_defaults=*/false, full, st.target_info())
                    && full != tid_canonical) {
                    LookupResult full_res = try_lookup({st.intern(full)});
                    bool got_concrete = false;
                    if (full_res.found_any() && !full_res.is_ambiguous) {
                        for (const Declaration* d : full_res.candidates) {
                            if (d && d->kind == DeclKind::Type && !d->is_template) {
                                got_concrete = true;
                                break;
                            }
                        }
                    }
                    if (got_concrete) res = std::move(full_res);
                }
            }
            // Last key shape: BARE head + FULL-path args, with the
            // default-filled args KEPT. That is exactly the form
            // instantiate_keys.cpp registers a class instance under (its
            // `spell_canonical` writes the primary's bare name then
            // canonical_name.cpp's `spell` for every arg, defaults
            // included) — and it is the one combination none of the
            // attempts above produce: `spell` truncates namespaced
            // args to their leaf, and both strip variants drop the
            // default-filled args. Without it, a container whose
            // element type lives in a namespace
            // (`vector<N::S>` → `vector<N::S, allocator<N::S>>`)
            // never finds its instance scope, so `auto& x =
            // *a.begin();` leaves the `auto` open and the member
            // access on `x` lowers to Placeholder. #532.
            if ((!res.found_any() || res.is_ambiguous)
                && base->kind == NodeKind::TemplateId) {
                std::string bare_full;
                if (spell_instance_key(*base, KeyPath::LeafHead,
                                       /*strip_defaults=*/false, bare_full, st.target_info())
                    && bare_full != tid_canonical) {
                    res = try_lookup({st.intern(bare_full)});
                    // The instance is parked in the primary
                    // template's owning namespace, not at the call
                    // site — mirror the qualified retry the plain
                    // `tid_canonical` attempt does above.
                    if ((!res.found_any() || res.is_ambiguous)
                        && !base->children.empty()
                        && base->children[0]
                        && base->children[0]->kind
                                == NodeKind::QualifiedName) {
                        const Node& qn = *base->children[0];
                        std::vector<std::string_view> qpath;
                        bool ok = true;
                        for (std::size_t i = 0;
                             i + 1 < qn.children.size(); ++i) {
                            if (!qn.children[i]
                                || qn.children[i]->kind
                                        != NodeKind::NameRef) {
                                ok = false; break;
                            }
                            qpath.push_back(qn.children[i]->text);
                        }
                        if (ok) {
                            qpath.push_back(st.intern(bare_full));
                            res = try_lookup(std::move(qpath));
                        }
                    }
                }
            }
            // #731 — final attempt: the registration key with default
            // args COMPLETED recursively from the head template's
            // params (overload_types.cpp's CB-135 receiver-retry speller).
            // A receiver written `vector<unique_ptr<Leaf>>` registers
            // as `vector<unique_ptr<Leaf, default_delete<Leaf>>,
            // allocator<...>>` — no as-written spelling above can
            // reconstruct that, and the miss left every member call
            // on such a receiver un-inferred (the range-for auto
            // chain over `vector<unique_ptr<T>>` never resolved).
            // Fires when the previous attempts found nothing OR only
            // the primary template.
            {
                bool have_concrete = false;
                if (res.found_any() && !res.is_ambiguous) {
                    for (const Declaration* d : res.candidates) {
                        if (d && d->kind == DeclKind::Type
                            && !d->is_template) {
                            have_concrete = true;
                            break;
                        }
                    }
                }
                if (!have_concrete
                    && base->kind == NodeKind::TemplateId) {
                    std::string filled;
                    if (spell_receiver_key_fill_defaults(*base, filled, st.target_info())) {
                        LookupResult r = try_lookup({st.intern(filled)});
                        if (r.found_any() && !r.is_ambiguous) {
                            for (const Declaration* d : r.candidates) {
                                if (d && d->kind == DeclKind::Type
                                    && !d->is_template) {
                                    res = std::move(r);
                                    have_concrete = true;
                                    break;
                                }
                            }
                        }
                    }
                }
                // Structural registry match — the only route that
                // survives dependent defaults (`allocator<T>`) the
                // spellings above cannot substitute.
                if (!have_concrete && registry
                    && base->kind == NodeKind::TemplateId) {
                    // The arguments of the instance stand as they were written, `Box<id_t<double>>`.
                    const Declaration* const primary = class_template_primary(*base->children[0]);
                    const Declaration* d = primary ? class_template_instance_decl(*base, primary) : nullptr;
                    if (!d || d->is_template || d->is_dependent)
                        d = find_instance_structural(*base, *registry, st, scope);
                    if (d) {
                        res = LookupResult{};
                        res.candidates.push_back(d);
                    }
                }
            }
            // #948 — the #729 alias chase above replaces `base` only
            // when it lands on a TemplateId, so a class-scope alias to
            // a plain class (`using reference = Frame&;`, which is what
            // `std::vector::front()` returns) kept the ALIAS name: the
            // lookup asked for a class called `reference`, found the
            // alias declaration itself (kind `Type`, no
            // `introduced_scope`), reached no member scope, and
            // `infer_type` answered null — so a template parameter
            // deduced from `<call-through-alias>.member` was never
            // deduced and the call lowered to `Placeholder "call target
            // unresolved"`. `x[0].member` was unaffected, because the
            // subscript path does not go through this branch.
            //
            // A RETRY rather than a replacement, and deliberately so:
            // `base` still spells the key every attempt above needs,
            // and cb105's contract — instance member keys use the ALIAS
            // name — depends on that spelling surviving. This only adds
            // a last resort for the case where the alias name reaches
            // no class scope at all.
            const bool res_has_class_scope = [&] {
                if (!res.found_any() || res.is_ambiguous) return false;
                for (const Declaration* d : res.candidates) {
                    if (d && d->kind == DeclKind::Type
                        && d->introduced_scope) return true;
                }
                return false;
            }();
            if (!res_has_class_scope
                && (base->kind == NodeKind::NameRef
                     || base->kind == NodeKind::QualifiedName)) {
                const Node* peeled =
                    strip_wrappers_and_aliases(base, st, scope, registry);
                if (peeled && peeled != base) {
                    std::vector<std::string_view> ppath;
                    if (peeled->kind == NodeKind::NameRef) {
                        ppath.push_back(peeled->text);
                    } else if (peeled->kind == NodeKind::QualifiedName) {
                        for (const auto& c : peeled->children) {
                            if (!c || c->kind != NodeKind::NameRef) {
                                ppath.clear();
                                break;
                            }
                            ppath.push_back(c->text);
                        }
                    }
                    if (!ppath.empty()) {
                        LookupResult pres = try_lookup(std::move(ppath));
                        if (pres.found_any() && !pres.is_ambiguous) {
                            for (const Declaration* d : pres.candidates) {
                                if (d && d->kind == DeclKind::Type
                                    && d->introduced_scope) {
                                    res = std::move(pres);
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            // #987 — every attempt above asks a NAME-based question,
            // and a class NESTED IN A CLASS-TEMPLATE INSTANCE has no
            // answer to it: it is filed inside the instance's own
            // scope under its BARE name (`iterator`), unreachable from
            // the call site. The receiver's type node carries the pin
            // instead (`substitute_member_ret` re-points it at the
            // instance's nested class), so trust it as a LAST resort —
            // after every existing lookup has failed to reach a class
            // scope, which keeps the cb105 spelling contract intact.
            //
            // #997 — the same pin can land on a class-scope ALIAS of
            // that nested class (`using iter = iterator;`) or on one
            // naming a type of a DEPENDENT BASE (`using It = typename
            // Base<T>::iterator;`). Such a declaration has no
            // `introduced_scope` of its own, so peel it to the class it
            // names first; the peel resolves the target in the scope the
            // ALIAS was declared in, the only scope where the instance's
            // bare nested name is findable.
            if ((base->kind == NodeKind::NameRef
                 || base->kind == NodeKind::QualifiedName)
                && base->resolved_decl
                && base->resolved_decl->kind == DeclKind::Type) {
                const Declaration* pin =
                    base->resolved_decl->introduced_scope
                        ? base->resolved_decl
                        : peel_alias_decl_to_class(base->resolved_decl, st,
                                                   registry);
                bool have_scope = false;
                if (res.found_any() && !res.is_ambiguous) {
                    for (const Declaration* d : res.candidates) {
                        if (d && d->kind == DeclKind::Type
                            && d->introduced_scope) {
                            have_scope = true;
                            break;
                        }
                    }
                }
                if (pin && !have_scope) {
                    res = LookupResult{};
                    res.candidates.push_back(pin);
                }
            }
            if (!res.found_any() || res.is_ambiguous) return nullptr;
            // The candidate set may carry a Function decl (ctor /
            // dtor of the class itself) alongside the Type. In a
            // type / member-access context we need the Type; pick it
            // by kind rather than insisting on a single-candidate
            // lookup. CB-35.
            const Declaration* cls = nullptr;
            for (const Declaration* d : res.candidates) {
                if (d && d->kind == DeclKind::Type && d->introduced_scope) {
                    cls = d;
                    break;
                }
            }
            if (!cls) return nullptr;
            // For class templates, `introduced_scope` is the
            // TemplateParams wrapper — the actual member scope is
            // the Class child. For instantiated specs, the
            // `introduced_scope` IS the Class scope directly. Walk
            // through TemplateParams wrappers to land on the Class
            // scope before doing the field lookup.
            const Scope* class_scope = cls->introduced_scope;
            if (class_scope->kind != ScopeKind::Class) {
                for (const Scope* c : class_scope->children) {
                    if (c && c->kind == ScopeKind::Class) {
                        class_scope = c;
                        break;
                    }
                }
            }
            // #731 — `->` on a CLASS receiver (smart pointer): no raw
            // pointer peel fired, so the member lives behind
            // `operator->`. Follow the operator's return type down to
            // the pointee class — chaining like the language does,
            // with a small cap — and re-anchor the member lookup
            // there. Without this, `p->text` with `p` a
            // `unique_ptr<Node>` inferred nothing, the whole
            // desugared range-for auto chain over
            // `vector<unique_ptr<Node>>` stayed open, and lowering's
            // fallback misreported the downstream call as an
            // ambiguous member.
            for (int hop = 0; !arrow_consumed && hop < 4; ++hop) {
                const auto* arrows = class_scope->find_direct("operator->");
                std::vector<Declaration*> inherited;
                if ((!arrows || arrows->empty()) && cls) {
                    bool ambiguous = false, undecided = false;
                    collect_class_base_members(cls, "operator->", inherited, ambiguous, &undecided);
                    if (!ambiguous && !undecided) arrows = &inherited;
                }
                if (!arrows || arrows->empty()) return nullptr;
                const Scope* arrow_scope = class_scope;
                const Node* op_ret = nullptr;
                for (const Declaration* d : *arrows) {
                    if (!d || !d->ast_node || d->is_template) continue;
                    if ((d->ast_node->kind == NodeKind::FuncDef
                         || d->ast_node->kind == NodeKind::FuncDecl)
                        && !d->ast_node->children.empty()) {
                        op_ret = d->ast_node->children[0].get();
                        if (arrows == &inherited && d->owning_scope) arrow_scope = d->owning_scope;
                        break;
                    }
                }
                if (!op_ret) return nullptr;
                // Peel wrappers and class-scope aliases (`pointer` =
                // `T*`) off the operator's return type. The alias's
                // NameRef may lack a resolved_decl inside an instance
                // tree — fall back to a direct name lookup in the
                // class's own scope.
                const Node* t = op_ret;
                for (int peel = 0; t && peel < 8; ++peel) {
                    if (t->kind == NodeKind::ReferenceType
                        || t->kind == NodeKind::QualifiedType) {
                        t = t->children.empty() ? nullptr
                                                : t->children[0].get();
                        continue;
                    }
                    if (t->kind == NodeKind::NameRef) {
                        if (const Node* u = unwrap_alias(t); u && u != t) {
                            t = u;
                            continue;
                        }
                        const auto* ali = arrow_scope->find_direct(t->text);
                        const Node* target = nullptr;
                        if (ali) {
                            for (const Declaration* d : *ali) {
                                if (!d || !d->ast_node) continue;
                                const Node& dn = *d->ast_node;
                                if (dn.kind == NodeKind::UsingAliasDecl
                                    && dn.children.size() >= 2) {
                                    target = dn.children[1].get();
                                    break;
                                }
                                if (dn.kind == NodeKind::TypedefDecl
                                    && !dn.children.empty()) {
                                    target = dn.children[0].get();
                                    break;
                                }
                            }
                        }
                        if (target && target != t) {
                            t = target;
                            continue;
                        }
                    }
                    break;
                }
                if (!t) return nullptr;
                if (t->kind == NodeKind::PointerType) {
                    arrow_consumed = true;
                    t = t->children.empty() ? nullptr
                                            : t->children[0].get();
                    while (t
                           && (t->kind == NodeKind::ReferenceType
                               || t->kind == NodeKind::QualifiedType)) {
                        t = t->children.empty() ? nullptr
                                                : t->children[0].get();
                    }
                    if (!t) return nullptr;
                }
                // #938 — the pointee may still be an ALIAS. `operator->`
                // returns `pointer`, and `unique_ptr<std::string>`'s
                // peels to `std::string`, whose `resolved_decl` is the
                // `using string = basic_string<char, …>` declaration:
                // `DeclKind::Type` with no `introduced_scope`, so both
                // arms below decline and the whole chain answers
                // nothing. Reduce to the shape that names a class
                // first; that is also what hands a TemplateId to the
                // #934 cascade below, which is the only lookup here
                // that finds an instance parked in its primary
                // template's namespace.
                t = strip_wrappers_and_aliases(t, st, scope, registry);
                NodePtr denoted;   // `conditional_t<(Kind & 1) != 0, const V, V>`
                if (t && t->kind == NodeKind::TemplateId && template_id_names_alias_template(*t)) {
                    denoted = deep_copy(*t);
                    reduce_inferred_alias_ids(denoted, st);
                    t = denoted ? strip_wrappers_and_aliases(denoted.get(), st, scope, registry) : nullptr;
                }
                if (!t) return nullptr;
                // Re-anchor `class_scope` on the (pointee or chained
                // smart-pointer) class. Prefer the type node's own
                // resolved_decl; fall back to name lookup.
                const Declaration* next_cls = nullptr;
                if (t->kind == NodeKind::NameRef
                    || t->kind == NodeKind::QualifiedName) {
                    if (t->resolved_decl
                        && t->resolved_decl->kind == DeclKind::Type
                        && t->resolved_decl->introduced_scope) {
                        next_cls = t->resolved_decl;
                    } else if (t->kind == NodeKind::NameRef) {
                        LookupResult r = try_lookup({t->text});
                        if (r.found_any() && !r.is_ambiguous) {
                            for (const Declaration* d : r.candidates) {
                                if (d && d->kind == DeclKind::Type
                                    && d->introduced_scope) {
                                    next_cls = d;
                                    break;
                                }
                            }
                        }
                    }
                } else if (t->kind == NodeKind::TemplateId) {
                    // #934 — find the instance the key names. The
                    // sibling class-instance sites ~350 lines above
                    // already carry all three of these retries; this
                    // arm, the #731 arrow chain, had none of them, so
                    // `infer_type` answered NOTHING for `it->member`
                    // whenever the pointee instance was registered
                    // under any spelling but the bare leaf one, or
                    // parked in a namespace the call site cannot see
                    // unqualified. It answers nothing SILENTLY: the
                    // damage lands a phase later, as an unresolved
                    // template call (a `Placeholder`) or, for a member
                    // `operator=` template, as a lost dispatch that
                    // lowers to a raw `Assign` into a struct slot and
                    // traps at the next read — the #811 shape one arm
                    // over.
                    //
                    // Two key spellings, because a class instance may
                    // be registered under either: leaf-only ARG paths
                    // (`pair<const string_view, K>`) or full ones
                    // (`pair<const std::string_view, K>`, which is what
                    // `unordered_map`'s iterator actually needs). And
                    // three lookups per key, because the instantiator
                    // parks a spec in its PRIMARY TEMPLATE'S OWNING
                    // NAMESPACE, not at the call site's scope: the
                    // plain one, a qualified path rebuilt from a
                    // `ns::W<…>` head, and — for a return type written
                    // bare INSIDE its own namespace, which is how
                    // `__umap_iterator::operator->` spells
                    // `pair<const Key, T>*` — a lookup from the
                    // operator's own class scope.
                    auto probe_key = [&](const std::string& k)
                                         -> LookupResult {
                        LookupResult r = try_lookup({st.intern(k)});
                        if (!r.found_any()
                            && !t->children.empty() && t->children[0]
                            && t->children[0]->kind
                                   == NodeKind::QualifiedName) {
                            const Node& qn = *t->children[0];
                            std::vector<std::string_view> qpath;
                            bool ok = true;
                            for (std::size_t i = 0;
                                 i + 1 < qn.children.size(); ++i) {
                                if (!qn.children[i]
                                    || qn.children[i]->kind
                                           != NodeKind::NameRef) {
                                    ok = false;
                                    break;
                                }
                                qpath.push_back(qn.children[i]->text);
                            }
                            if (ok) {
                                qpath.push_back(st.intern(k));
                                r = try_lookup(std::move(qpath));
                            }
                        }
                        if (!r.found_any() && arrow_scope) {
                            LookupRequest lr;
                            lr.path = {st.intern(k)};
                            lr.from_scope = const_cast<Scope*>(arrow_scope);
                            lr.kind = LookupKind::Ordinary;
                            r = lookup(st, lr);
                        }
                        return r;
                    };
                    std::vector<std::string> keys;
                    {
                        std::string k;
                        if (spell_instance_key(*t, KeyPath::Leaf,
                                               /*strip_defaults=*/false, k, st.target_info())) {
                            keys.push_back(k);
                        }
                        std::string kf;
                        if (spell_instance_key(*t, KeyPath::LeafHead,
                                               /*strip_defaults=*/false, kf, st.target_info())
                            && (keys.empty() || kf != keys.front())) {
                            keys.push_back(kf);
                        }
                    }
                    for (const std::string& k : keys) {
                        LookupResult r = probe_key(k);
                        if (!r.found_any() || r.is_ambiguous) continue;
                        for (const Declaration* d : r.candidates) {
                            if (d && d->kind == DeclKind::Type
                                && !d->is_template
                                && d->introduced_scope) {
                                next_cls = d;
                                break;
                            }
                        }
                        if (next_cls) break;
                    }
                }
                if (!next_cls) return nullptr;
                cls = next_cls;
                class_scope = next_cls->introduced_scope;
                if (class_scope->kind != ScopeKind::Class) {
                    for (const Scope* c : class_scope->children) {
                        if (c && c->kind == ScopeKind::Class) {
                            class_scope = c;
                            break;
                        }
                    }
                }
            }
            if (!arrow_consumed) return nullptr;
            // w110 (#2122) — the receiver class's OWN lookup set, built
            // by the one producer member access reads (lookup.h
            // `class_own_member_set`): own declarations first, each
            // using-declaration entry as the base INSTANCE's members it
            // denotes. The raw bucket held a using-declaration's
            // PATTERN entries as registered (the primary's, or since
            // w110 a specialisation's, `F(T)` with `T` unbound), which
            // this unevaluated pick ranked as if they were members — an
            // `F(T)` of the pattern beat nothing or tied everything,
            // and `decltype(d().F(x))` through an unpinned call
            // answered nothing.
            std::vector<Declaration*> own_hits;
            class_own_member_set(class_scope, method.text, own_hits);
            const std::vector<Declaration*>* hit =
                own_hits.empty() ? nullptr : &own_hits;
            // #811 — an INHERITED member is not in the receiver class's
            // own scope, and `find_direct` never leaves it, so
            // `infer_type` used to answer NOTHING for `d.base_member`.
            // Two things then broke silently, both one phase later:
            // `auto x = d.base_member;` stayed undeduced, and the
            // lowerer's `resolve_binary_op_target` — which reads the
            // receiver's class back out of `infer_type` — could not find
            // the class, so it dropped the `operator=` dispatch on
            // `d.base_member = rhs`. The assignment then lowered to a
            // RAW `Assign` with the RHS unconverted, storing e.g. a
            // `StringConst` straight into a struct-typed field slot;
            // the next read of that field trapped at runtime with
            // "FieldAccess parent is not a struct value". Walk the
            // transitive bases the same way qualified lookup does
            // (lookup.cpp's `Derived::name` step). Strictly a fallback:
            // a name in the class's own scope hides the base's, so this
            // fires only when `find_direct` missed, and an ambiguous
            // base path keeps the old "answer nothing" behaviour.
            std::vector<Declaration*> base_hits;
            if ((!hit || hit->empty()) && cls) {
                bool base_ambiguous = false;
                collect_class_base_members(cls, method.text, base_hits,
                                           base_ambiguous);
                if (base_ambiguous) return nullptr;
                if (!base_hits.empty()) hit = &base_hits;
            }
            if (!hit || hit->empty()) return nullptr;
            // `find_direct` returns the per-name overload set in
            // declaration order. The field's Declaration can live
            // alongside Mem-init / ctor-shaped entries that share
            // the same name (e.g. `_alloc` is the name of both the
            // field and a `_alloc(a)` mem-init the parser folded as
            // a ctor-shape). Walk the set for the VarDecl /
            // FieldDecl / ParamDecl entry — that's the one with a
            // real type slot — and fall back to the first hit so
            // synthesised-type variables (structured bindings) keep
            // working.
            const Declaration* fd = nullptr;
            for (const Declaration* d : *hit) {
                if (!d || !d->ast_node) continue;
                if (d->ast_node->kind == NodeKind::VarDecl
                    || d->ast_node->kind == NodeKind::FieldDecl
                    || d->ast_node->kind == NodeKind::BitFieldDecl
                    || d->ast_node->kind == NodeKind::ParamDecl) {
                    fd = d;
                    break;
                }
            }
            if (qualified && !fd) return nullptr;
            if (field_out && fd && fd->kind == DeclKind::Variable) {
                *field_out = fd;   // #2076
            }
            // A member's type slot is written in the CLASS's own scope,
            // so a sibling class template of a namespaced container
            // comes back spelled BARE (`It<int>`, never `ns::It<int>`).
            // At a use site outside that namespace the bare name
            // resolves to nothing: the receiver of `auto it = c.begin();
            // it + 1` has no class, the member `operator+` is never
            // dispatched, and the expression lowers to a Placeholder
            // (#517). Prepend the enclosing namespace path — but only
            // when the caller really sits outside it, so the spelling
            // dump goldens pin for same-namespace code is untouched.
            auto qualify_for_caller = [&](NodePtr t) -> NodePtr {
                // #945 — the same hazard one spelling over, and the one
                // the #942 QualifiedName receiver arm made reachable: a
                // member's type slot written PARTLY qualified inside its
                // own namespace (`chrono::year year() const;` in
                // `namespace std::chrono`) is spellable there and
                // nowhere else. Copied verbatim to a caller at global
                // scope, `chrono::year` resolves to nothing, the local
                // it deduces lowers with NO IR type, and the `(int)y`
                // conversion silently disappears — the struct is
                // compared to an int as if it were one.
                //
                // Prepend only the part of the namespace path the
                // written prefix does NOT already spell: `chrono::year`
                // under `std::chrono` gets `std`, not `std::chrono`.
                const bool is_qname = t && t->kind == NodeKind::QualifiedName
                                      && t->children.size() >= 2;
                if (!t
                    || (!is_qname
                        && (t->kind != NodeKind::TemplateId
                            || t->children.empty() || !t->children[0]
                            || t->children[0]->kind != NodeKind::NameRef))) {
                    return t;
                }
                std::vector<std::string_view> ns_path;
                const Scope* ns = nullptr;
                for (const Scope* s = cls->owning_scope; s; s = s->parent) {
                    if (s->ast_node
                        && s->ast_node->kind == NodeKind::NamespaceDecl
                        && !s->ast_node->children.empty()
                        && s->ast_node->children[0]
                        && s->ast_node->children[0]->kind
                               == NodeKind::NameRef) {
                        if (!ns) ns = s;
                        ns_path.push_back(s->ast_node->children[0]->text);
                    }
                }
                if (!ns || ns_path.empty()) return t;
                // Caller already inside — the bare name resolves.
                for (const Scope* s = scope; s; s = s->parent) {
                    if (s == ns) return t;
                }
                // `ns_path` was collected innermost-first; the written
                // spelling reads outermost-first.
                std::vector<std::string_view> outer(ns_path.rbegin(),
                                                    ns_path.rend());
                auto make_path_prefix = [&](std::size_t count,
                                            const Node& src) {
                    std::vector<NodePtr> out;
                    for (std::size_t i = 0; i < count; ++i) {
                        auto nr = std::make_unique<Node>();
                        nr->kind = NodeKind::NameRef;
                        nr->text = outer[i];
                        nr->start_loc = src.start_loc;
                        nr->end_loc = src.end_loc;
                        out.push_back(std::move(nr));
                    }
                    return out;
                };
                if (is_qname) {
                    // Components before the leaf are what the type
                    // already spells. Find where that prefix sits in the
                    // namespace path and prepend only what precedes it;
                    // a prefix that is not a suffix of the path is
                    // something else entirely and is left alone.
                    std::vector<std::string_view> written;
                    for (std::size_t i = 0; i + 1 < t->children.size(); ++i) {
                        if (!t->children[i]
                            || t->children[i]->kind != NodeKind::NameRef) {
                            return t;
                        }
                        written.push_back(t->children[i]->text);
                    }
                    if (written.empty() || written.size() >= outer.size()) {
                        return t;
                    }
                    const std::size_t start = outer.size() - written.size();
                    for (std::size_t i = 0; i < written.size(); ++i) {
                        if (outer[start + i] != written[i]) return t;
                    }
                    auto prefix = make_path_prefix(start, *t);
                    if (prefix.empty()) return t;
                    for (auto& c : t->children) prefix.push_back(std::move(c));
                    t->children = std::move(prefix);
                    return t;
                }
                // Only qualify a name the namespace actually declares.
                const auto* nh = ns->find_direct(t->children[0]->text);
                if (!nh || nh->empty()) return t;
                auto qn = std::make_unique<Node>();
                qn->kind = NodeKind::QualifiedName;
                qn->start_loc = t->start_loc;
                qn->end_loc = t->end_loc;
                for (auto& part : make_path_prefix(outer.size(), *t)) {
                    qn->children.push_back(std::move(part));
                }
                qn->children.push_back(std::move(t->children[0]));
                t->children[0] = std::move(qn);
                return t;
            };
            // Member method (FuncDef / FuncDecl) — return type lives at
            // children[0]. Required for `o.make` where `make` is a
            // method of a class template instance and the method's
            // NameRef has no `resolved_decl` set (no phase-1 pin); the
            // unqualified-method-call path above won't fire, leaving the
            // FuncDef-shaped Declaration to surface here. CB-75.
            //
            // Overload-set picker (no call-arg context available
            // here):
            //   * drop function-template Decls (`is_template`) —
            //     their primary signature has a dependent return
            //     type the caller can't lower.
            //   * dispatch on receiver cv-qualification: a const-
            //     qualified receiver picks the const-qualified
            //     method overload; a non-const receiver picks the
            //     non-const one. Matches `begin() noexcept` vs
            //     `begin() const noexcept` on the typical
            //     `auto b = v.begin()` shape.
            //   * if still ambiguous, bail — the caller's
            //     CallExpr-with-resolved_decl branch will run after
            //     a later resolve_overloads pass pins the site.
            if (!fd) {
                // Receiver const-ness — re-walk `recv` (we already
                // peeled to `base`, but the const qualifier is
                // recorded on the outer QualifiedType wrapper).
                bool recv_is_const = false;
                {
                    const Node* probe = recv.get();
                    while (probe) {
                        if (probe->kind == NodeKind::QualifiedType
                            && probe->keyword_id == KeywordId::Const) {
                            recv_is_const = true;
                            break;
                        }
                        if (probe->kind == NodeKind::ReferenceType
                            || probe->kind == NodeKind::PointerType) {
                            if (probe->children.empty()) break;
                            probe = probe->children[0].get();
                            continue;
                        }
                        break;
                    }
                }
                // The type of `a.m` does not carry the cv of `a`.
                if (!recv_is_const && hit->size() > 1)
                    recv_is_const = member_object_is_const(expr, scope, st);
                const Declaration* matching_cv = nullptr;
                const Declaration* any_concrete = nullptr;
                int n_concrete = 0;
                for (const Declaration* d : *hit) {
                    if (!d || !d->ast_node) continue;
                    if (d->is_template) continue;
                    // A specialization that another call made is chosen through its template.
                    if (d->is_specialization && d->specialization_of
                        && std::find(hit->begin(), hit->end(), d->specialization_of) != hit->end()) continue;
                    if (d->ast_node->kind != NodeKind::FuncDef
                        && d->ast_node->kind != NodeKind::FuncDecl) {
                        continue;
                    }
                    ++n_concrete;
                    if (!any_concrete) any_concrete = d;
                    if (d->is_const_method == recv_is_const
                        && !matching_cv) {
                        matching_cv = d;
                    }
                }
                // #2031 — the FIRST same-cv overload is a guess the
                // call's arguments decide. When this access is a call's
                // callee, rank the class's WHOLE same-name set — member
                // templates included, the set `resolve_member_call`
                // ranks — through the one ranker. A concrete winner, or
                // a template whose declared return type does not depend
                // on the deduction, replaces the guess; a template
                // winner whose return type names its parameters answers
                // that type with the ranker's deduced bindings
                // substituted, and one that still needs a deduction
                // (`auto`, `decltype`, a pack) answers NOTHING here —
                // the guess is known wrong; the call's own pin answers
                // after `resolve_overloads`. No single best (an untyped
                // argument, a tie) keeps the guess.
                if (call_args) {
                    // w118 r4 — the synthesised operator member call
                    // (`t_operator_member_call`) ranks a lone member
                    // too, and a non-viable set answers nothing. A lone
                    // member template is no guess: it is ranked as well.
                    const bool operator_call =
                        t_operator_member_call
                        && t_operator_member_call == call_args;
                    UnevaluatedPick up = pick_unevaluated_among(
                        *hit, expr, recv_is_const, *call_args, st, scope,
                        operator_call || n_concrete == 0 ? 1 : 2);
                    if (operator_call && !up.decl) return nullptr;
                    // An argument without a type yet (`p.y(mk(1))` while the call `mk(1)` has no
                    // pin) decides between members of different types: a later pass knows it.
                    if (!up.decl && member_types_differ(*hit)
                        && std::any_of(call_args->children.begin(), call_args->children.end(),
                                       [&](const NodePtr& a) {
                                           const NodePtr t = a ? infer_type(*a, st, scope, registry) : nullptr;
                                           return a && (!t || type_contains_auto_anchor(*t));
                                       }))
                        return nullptr;
                    if (up.decl) {
                        if (up.owned_return) {
                            return std::move(up.owned_return);
                        }
                        if (up.is_template && !up.return_type) {
                            return nullptr;
                        }
                        matching_cv = up.decl;
                    }
                }
                const Declaration* picked_fn =
                    matching_cv ? matching_cv
                                : (n_concrete == 1 ? any_concrete : nullptr);
                if (picked_fn && !picked_fn->ast_node->children.empty()) {
                    NodePtr ret = deep_copy(*picked_fn->ast_node->children[0]);
                    // #3025 — a declared return type `decltype(e)`
                    // denotes the type of `e` ([dcl.type.decltype]/1).
                    // The picked member is the receiver's own declaration
                    // (an instance's, re-resolved in its scopes), so its
                    // slot is answered as the pinned-call block answers a
                    // non-template callee's (c6f4) — from the member's
                    // class scope, where an operator in `e` the resolver
                    // has not pinned yet still finds its candidates.
                    // Handed back verbatim, the member call synthesised
                    // for an UNPINNED operator (`unevaluated_member_
                    // operator_type`) typed `V<W>{} + V<W>{}` as the
                    // opaque `decltype(dv<const W&>() + …)`, and
                    // `is_same<…, int>` committed false. A slot already
                    // being answered (the authority's #2868 guard
                    // answers null) or an answer with an open slot keeps
                    // the spelling.
                    if (ret && ret->kind == NodeKind::DecltypeExpr
                        && !picked_fn->is_template) {
                        if (NodePtr denoted = infer_decltype_type(
                                *picked_fn->ast_node->children[0], st,
                                picked_fn->owning_scope, registry)) {
                            std::function<bool(const Node&)> open_slot =
                                [&](const Node& t) -> bool {
                                    if (t.is_dependent
                                        || t.kind == NodeKind::DecltypeExpr) {
                                        return true;
                                    }
                                    if (t.kind == NodeKind::BuiltinType
                                        && t.keyword_id == KeywordId::Auto) {
                                        return true;
                                    }
                                    for (const auto& c : t.children) {
                                        if (c && open_slot(*c)) return true;
                                    }
                                    return false;
                                };
                            if (!open_slot(*denoted)) return denoted;
                        }
                    }
                    // A method whose return slot is a class-scope
                    // ALIAS (`using iterator = It<T>;` → `iterator
                    // begin()`) hands the caller the alias NAME. The
                    // name is correct but opaque: overload resolution
                    // spells a receiver's class by that name and finds
                    // no class `iterator`, so `auto it = c.begin();
                    // it + 1` never dispatches the member `operator+`
                    // and lowers to a Placeholder (#517 item 2).
                    // Splice the alias's TARGET — read out of the
                    // INSTANCE's own scope, so it is the substituted
                    // `It<int>` — in its place. Restricted to
                    // TemplateId targets: the class-shaped case is the
                    // one that needs a spellable name, and leaving
                    // scalar aliases (`size_type`) alone keeps their
                    // spelling stable.
                    //
                    // #935 — chase the alias CHAIN, not one hop of
                    // it. `using const_iterator = iterator;` on top
                    // of `using iterator = __umap_iterator<Key, T>;`
                    // is two hops, and the bare-NameRef rule below
                    // stopped on the first: `const_iterator` was
                    // left in place, so every `auto it =
                    // const_map.find(k)` stayed undeduced and its
                    // template-deduced consumers lowered to a
                    // Placeholder. Walk WITHOUT committing and adopt
                    // only a target the splice rule actually accepts,
                    // so a chain that ends in a spelling-stable bare
                    // name (`using value_type = T;`) keeps the name
                    // it had rather than an intermediate alias's.
                    ret = splice_member_alias_return(std::move(ret),
                                                     class_scope);
                    // CB-203: if the picked method's return-type slot
                    // is a bare NameRef referring to a nested type of
                    // the class template (its `resolved_decl` lives in
                    // a Class scope different from the instance's),
                    // repoint it to the same-named member in the
                    // INSTANCE'S class_scope so downstream
                    // `class_ast_to_ir_` finds the per-instance class.
                    // CB-205: skip the repoint when the leaf maps to a
                    // member-typedef / using-alias rather than a
                    // nested CLASS — for an alias the resolved Decl
                    // chases to the same underlying type either way,
                    // while repointing it can collide with an
                    // identically-named nested class in the
                    // *caller's* enclosing scope (e.g. `iterator`
                    // shadows when the call site lives inside a
                    // class with its own nested `iterator`).
                    auto leaf_is_class = [](const Declaration* d) {
                        return d && d->ast_node
                            && d->ast_node->kind == NodeKind::ClassDecl;
                    };
                    if (ret && ret->kind == NodeKind::NameRef
                        && ret->resolved_decl
                        && leaf_is_class(ret->resolved_decl)
                        && ret->resolved_decl->owning_scope
                        && ret->resolved_decl->owning_scope->kind
                                == ScopeKind::Class
                        && ret->resolved_decl->owning_scope
                                != class_scope) {
                        const auto* mhit =
                            class_scope->find_direct(ret->text);
                        if (mhit) {
                            for (Declaration* md : *mhit) {
                                if (!md
                                    || (md->kind != DeclKind::Type
                                        && md->kind != DeclKind::TypeAlias)) {
                                    continue;
                                }
                                ret->resolved_decl = md;
                                break;
                            }
                        }
                    }
                    return qualify_for_caller(std::move(ret));
                }
                // For multiple concrete overloads with no cv-match,
                // fall through — resolved_decl path will run after
                // resolve_overloads pins the call site.
            }
            if (!fd) fd = hit->front();
            if (const Node* t = type_slot_of(*fd)) {
                NodePtr ret = deep_copy(*t);
                name_types_of_decltypes(ret, *fd, st, scope, registry);
                drop_cv_over_reference(ret, *fd, st, scope, registry);
                // CB-205: same gate as the picked_fn path — only
                // repoint when the original Decl is a nested CLASS,
                // not an alias.
                auto leaf_is_class_fd = [](const Declaration* d) {
                    return d && d->ast_node
                        && d->ast_node->kind == NodeKind::ClassDecl;
                };
                if (ret && ret->kind == NodeKind::NameRef
                    && ret->resolved_decl
                    && leaf_is_class_fd(ret->resolved_decl)
                    && ret->resolved_decl->owning_scope
                    && ret->resolved_decl->owning_scope->kind
                            == ScopeKind::Class
                    && ret->resolved_decl->owning_scope != class_scope) {
                    const auto* mhit =
                        class_scope->find_direct(ret->text);
                    if (mhit) {
                        for (Declaration* md : *mhit) {
                            if (!md
                                || (md->kind != DeclKind::Type
                                    && md->kind != DeclKind::TypeAlias)) {
                                continue;
                            }
                            ret->resolved_decl = md;
                            break;
                        }
                    }
                }
                ret = qualify_for_caller(std::move(ret));
                // #3031 — `s.m` of a `static constexpr` member is const.
                qualify_constexpr_object(ret, *fd, st, scope, registry);
                return ret;
            }
            return nullptr;
        }
        default:
            return nullptr;
    }
}
