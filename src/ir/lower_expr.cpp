#include "ir/lower_internal.h"
#include "parser/rule_helpers.h"
#include "parser/literal_value.h"
#include "semantics/fold_constants.h"
#include "semantics/operand_validity.h"
#include "semantics/ast_helpers.h"
#include "semantics/ast_layout.h"

#include "ir/arith_conv.h"
#include "ir/callable_select.h"
#include "ir/exception_rules.h"
#include "semantics/canonical_name.h"
#include "semantics/validate_member_types.h"

#include <algorithm>

// Expression lowering.
//
//   lower_expr             — the main dispatcher; switches on
//                            `n.kind` and routes to the per-kind
//                            handler. Handles all the simple
//                            shapes inline (literals, casts,
//                            sizeof, ternary, paren, ...) and
//                            delegates the bigger ones to their
//                            own files.
//   lower_name_ref         — NameRef -> VarRef / GlobalRef /
//                            FuncAddr / enumerator constant.
//   lower_qualified_name   — `A::B::name` walk + final resolution.
//   fold_constexpr_init    — fold a constexpr Variable's init
//                            expression into a literal IR.
//   eval_int_constexpr     — recursive integer-only constexpr eval
//                            for static_assert / array bounds.
//   type_spec_has_reference — small AST predicate used by the
//                              dispatcher.

namespace ir {
namespace detail {

// True iff `type_spec` has a `ReferenceType` wrapper anywhere
// along the chain (`auto&`, `auto&&`, `const auto&`).
bool Lowerer::type_spec_has_reference(const Node& t) {
    if (t.kind == NodeKind::ReferenceType) return true;
    if (t.kind == NodeKind::QualifiedType
        && !t.children.empty()) {
        return type_spec_has_reference(*t.children[0]);
    }
    return false;
}

// Width of the IR integer type for a compile-time constant of
// `value`. [lex.icon]/2 gives an integer literal the first type in
// its candidate list that can represent the value, and an
// enumerator without a fixed underlying type follows the same rule;
// cpplet only models 32- and 64-bit integers, so the question
// reduces to "does the value still fit in 32 bits?".
//
// Getting it wrong is not cosmetic: the IR type is what the
// interpreter's `narrow_int` narrows every arithmetic result to, so
// a 3-billion constant typed int32 wraps to a negative number the
// moment it takes part in arithmetic (`1 + 3000000000` came back as
// -1294967295 — issue #442).
//
// T2 (#2300) — over kinds on the module's target: the first SIGNED kind
// of int, long, long long that holds the value, by width.
TypePtr Lowerer::const_int_type(std::int64_t value) {
    const target::IntKind ladder[] = {target::IntKind::Int, target::IntKind::Long,
                                      target::IntKind::LongLong};
    for (target::IntKind k : ladder) {
        if (semantics::int_kind_holds_value(k, value, false, module_->target.info)) {
            return module_->types.int_t(k);
        }
    }
    return module_->types.int_t(target::IntKind::LongLong);
}

// The IR type of an integer / floating / character literal: the ONE
// semantics rule for each ([lex.icon]/3, [lex.fcon]/1, [lex.ccon]) on the
// module's target. Null for a user-defined literal (a call).
TypePtr Lowerer::literal_type(const Node& lit) {
    switch (lit.kind) {
        case NodeKind::IntegerLit: {
            const std::optional<target::IntKind> k =
                semantics::integer_literal_kind_of(lit, module_->target.info);
            return k ? module_->types.int_t(*k) : nullptr;
        }
        case NodeKind::FloatLit: {
            const std::optional<target::FloatKind> k =
                semantics::floating_literal_kind_of(lit, module_->target.info);
            return k ? module_->types.float_t(*k) : nullptr;
        }
        case NodeKind::CharLit:
        case NodeKind::StringLit:
            return character_literal_type(lit);
        default:
            return nullptr;
    }
}

TypePtr Lowerer::character_literal_type(const Node& lit) {
    return module_->types.int_t(semantics::character_literal_kind_of(lit));
}

// The IR type of an ENUMERATOR used as a value: an IntConst typed as its
// enum's IR type (`enum_ir_type`: the STORAGE kind, decorated with the
// [conv.prom]/3 promotion where the two differ, #2314, and tagged with
// the enumeration, #2548 — the one answer lower_type's enum arm also
// reads): `UA` of
// `enum UL : unsigned long` is an `unsigned long`, so `sizeof(UA + 1)`
// is 8 and `UA * 2` stays unsigned; `enum : u64 { K = 5 }` makes `K` a
// u64. A storage NARROWER than int is kept too ([dcl.enum]/5: after
// the closing brace an enumerator's type is its enumeration's, whose
// size is the underlying type's — `sizeof(XC)` of `enum XE : char` is
// 1); an arithmetic use promotes it to `int` exactly as it promotes a
// `char` variable ([conv.prom], `usual_arith_type`). No answer (values
// that do not fold) keeps the width-fit int (#442). `value` is the
// enumerator's `semantics::enumerator_value`.
TypePtr Lowerer::enumerator_type(const Declaration& d, std::int64_t value) {
    TypePtr fit = const_int_type(value);
    if (!d.enum_decl_node || d.enum_decl_node->kind != NodeKind::EnumDecl)
        return fit;
    TypePtr ut = enum_ir_type(*d.enum_decl_node);
    if (!ut || (ut->kind != TypeKind::Int && ut->kind != TypeKind::Bool))
        return fit;
    return ut;
}

IrNodePtr Lowerer::enumerator_constant(const Declaration& d, const Node& src) {
    const std::optional<std::int64_t> v =
        semantics::enumerator_value(d, module_->target.info);
    if (!v) {
        // Its own value, or that of one before it. An enumerator is not declared in its own value, nor in one before
        // it ([basic.scope.pdecl]/3), but the name can be bound to it.
        std::unordered_set<std::string_view> undeclared;
        const std::function<bool(const Node&)> names_one = [&](const Node& e) {
            const Declaration* const named = e.kind == NodeKind::NameRef ? e.resolved_decl : nullptr;
            return (named && named->kind == DeclKind::Enumerator && named->enum_decl_node == d.enum_decl_node
                    && undeclared.count(e.text))
                || std::any_of(e.children.begin(), e.children.end(), [&](const NodePtr& c) { return c && names_one(*c); });
        };
        if (d.enum_decl_node)
            for (std::size_t i = d.enum_decl_node->children.size(); i-- > 0;) {
                const Node* const part = d.enum_decl_node->children[i].get();
                if (!part || part->kind != NodeKind::Enumerator || !part->children[0]) continue;
                undeclared.insert(part->children[0]->text);
                const Node* const value = ast_helpers::child_at(*part, 1);
                if (value && value->kind != NodeKind::IntegerLit && !names_one(*value)) note_unread_constant(*value, nullptr);
            }
        return placeholder(src, "enumerator: value does not fold");
    }
    auto out = make_node(IrKind::IntConst, src);
    out->int_value = *v;
    out->type = enumerator_type(d, *v);
    return out;
}

// A literal with a `ud_suffix` is a *call* to the matching literal
// operator ([lex.ext]/2), not the constant it is spelled with.
// `resolve_udl` (semantics/overload_operators.cpp) already looks the operator up
// and pins it on the literal node; until this expansion existed the
// lowerer emitted the bare constant and the operator never ran, so
// `13d` reached the interpreter as a plain `13` — which is why
// `chrono::day{13} == 13d` was false while `day{13} == day{13}` was
// true (#498).
//
// Numeric cooked, raw-spelling and character-pack forms use the same
// protocol argument builder as semantic resolution (#2214). Character and
// two-parameter string literals retain their existing cooked expansion.
// c3 — the class `std::meta::info` names, for the `^^X` prvalue. Looked
// up once, qualified from the global scope (the type is
// `std::meta::info` whatever scope the `^^` is written in), and lowered
// through a lowerer-owned NameRef pinned to the class Declaration so
// `lower_type` answers exactly as for a written `std::meta::info`.
// nullptr when the program did not include <meta>.
TypePtr Lowerer::reflection_info_type() {
    if (info_type_resolved_) return info_type_;
    info_type_resolved_ = true;
    LookupRequest req;
    req.path = {"std", "meta", "info"};
    req.from_scope = &st_.root();
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st_, req);
    const Declaration* cls = nullptr;
    for (const Declaration* d : res.candidates) {
        if (d && d->kind == DeclKind::Type && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl) {
            cls = d;
            break;
        }
    }
    if (!cls) return nullptr;
    info_type_ref_ = std::make_unique<Node>();
    info_type_ref_->kind = NodeKind::NameRef;
    info_type_ref_->text = cls->name;
    info_type_ref_->resolved_decl = cls;
    TypePtr t = lower_type(*info_type_ref_);
    if (t && t->kind == TypeKind::Struct) info_type_ = t;
    return info_type_;
}

IrNodePtr Lowerer::try_lower_udl(const Node& n) {
    if (n.ud_suffix.empty()) return nullptr;
    if (udl_expanding_ == &n) return nullptr;
    if (const char* error = numeric_literal_operator_error(n, st_, current_scope_)) {
        report_lowering_error(diag_loc(n), error);
        return placeholder(n, error);
    }
    if (!n.resolved_decl || !n.resolved_decl->ast_node) return nullptr;
    auto it = fn_ast_to_ir_.find(NodeKey{n.resolved_decl->ast_node});
    if (it == fn_ast_to_ir_.end() || !it->second) return nullptr;
    Function* target = prefer_definition_over_declaration(it->second);
    const bool string_form = (n.kind == NodeKind::StringLit
                              && target->params.size() == 2
                              && target->params[0] && target->params[1]);
    const bool numeric_pack = (n.kind == NodeKind::IntegerLit || n.kind == NodeKind::FloatLit)
        && target->params.empty();
    if (!string_form && !numeric_pack
        && (target->params.size() != 1 || !target->params[0])) {
        return nullptr;
    }

    NodePtr numeric_args;
    const Node* argument = &n;
    if (n.kind == NodeKind::IntegerLit || n.kind == NodeKind::FloatLit) {
        const NumericLiteralProtocol protocol = numeric_literal_protocol(
            *n.resolved_decl, n, st_, current_scope_);
        numeric_args = numeric_literal_arguments(n, protocol);
        if (!numeric_args) return nullptr;
        if (protocol == NumericLiteralProtocol::CharacterPack) {
            auto call = make_node(IrKind::Call, n);
            call->callee = target;
            call->type = target->return_type;
            return call;
        }
        if (numeric_args->children.size() != 1) return nullptr;
        const Node& owned_args = own_synth_node(std::move(numeric_args));
        argument = owned_args.children[0].get();
    }
    const Node* prev = udl_expanding_;
    udl_expanding_ = &n;
    IrNodePtr arg = lower_expr(*argument);
    udl_expanding_ = prev;
    if (!arg || arg->kind == IrKind::Placeholder) return nullptr;

    if (string_form) {
        auto len = make_node(IrKind::IntConst, n);
        len->int_value = static_cast<std::int64_t>(string_lit_units(module_->target.info, n));
        len->type = target->params[1]->type;
        auto call = make_node(IrKind::Call, n);
        call->callee = target;
        call->type = target->return_type;
        call->children.push_back(std::move(arg));
        call->children.push_back(std::move(len));
        return call;
    }

    // The literal operator's parameter is the widest type of its
    // category (`unsigned long long` / `long double`), while the
    // constant we just lowered carries the literal's own type — wrap
    // so the callee's slot holds a payload of the declared width.
    TypePtr pt = target->params[0]->type;
    const auto is_arith = [](TypePtr t) {
        return t && (t->kind == TypeKind::Int || t->kind == TypeKind::Float);
    };
    if (pt != arg->type && is_arith(pt) && is_arith(arg->type)) {
        auto cv = make_node(IrKind::Convert, n);
        cv->type = pt;
        cv->children.push_back(std::move(arg));
        arg = std::move(cv);
    }

    auto call = make_node(IrKind::Call, n);
    call->callee = target;
    call->type = target->return_type;
    call->children.push_back(std::move(arg));
    return call;
}

NodePtr Lowerer::with_converted_arm(const Node& n) {
    if (n.children.size() != 3 || !n.children[1] || !n.children[2]
        || n.children[1]->kind == NodeKind::ThrowExpr || n.children[2]->kind == NodeKind::ThrowExpr) return nullptr;
    const NodePtr a = infer_operand_type(*n.children[1], st_, current_scope_, &reg_);
    const NodePtr b = infer_operand_type(*n.children[2], st_, current_scope_, &reg_);
    if (!a || !b) return nullptr;
    ConditionalConversion to = conditional_conversion(n, *a, *b, st_, current_scope_);
    if (to.ill_formed) {
        std::string first, second;
        if (canonical::spell(*a, first, st_.target_info()) && canonical::spell(*b, second, st_.target_info()))
            report_lowering_error(diag_loc(n), "operands of '?:' have different types '" + first + "' and '" + second + "'");
        return nullptr;
    }
    if (!to.arm || !to.to_base) return nullptr;
    const auto class_of = [&](const Node& type) -> Class* {
        TypePtr t = lower_type(type);
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t && t->kind == TypeKind::Struct ? t->class_def : nullptr;
    };
    Class* const derived = class_of(to.arm == 1 ? *a : *b);
    Class* const base = class_of(*to.type);
    if (derived && base && base_is_repeated(derived, base)) {
        report_lowering_error(diag_loc(*n.children[to.arm]), "ambiguous conversion from '" + std::string(derived->name)
            + "' to its base '" + std::string(base->name) + "'");
        return nullptr;
    }
    NodePtr out = deep_copy(n);
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::NamedCast;
    cast->keyword_id = KeywordId::StaticCast;
    cast->start_loc = n.children[to.arm]->start_loc;
    cast->end_loc = n.children[to.arm]->end_loc;
    cast->tu_index = n.tu_index;
    cast->children.push_back(std::move(to.type));
    cast->children.push_back(std::move(out->children[to.arm]));
    out->children[to.arm] = std::move(cast);
    return out;
}

// #2645 — see lower_internal.h.
void Lowerer::convert_class_conditional_arms(const Node& n,
                                             IrNodePtr& then_arm,
                                             IrNodePtr& else_arm,
                                             TypePtr then_t, TypePtr else_t) {
    if (!then_t || !else_t || !then_t->class_def || !else_t->class_def
        || then_t->class_def == else_t->class_def) {
        return;
    }
    {
        // [expr.cond]/4.3.1-4.3.2: a base/derived pair is a slice, not
        // this leg.
        std::vector<std::size_t> path;
        bool ambig = false;
        if (path_to_subobject(then_t->class_def, else_t->class_def, path,
                              ambig)
            || ambig) {
            return;
        }
        if (path_to_subobject(else_t->class_def, then_t->class_def, path,
                              ambig)
            || ambig) {
            return;
        }
    }
    const Node& then_ast = *n.children[1];
    const Node& else_ast = *n.children[2];
    NodePtr then_ty = infer_type(then_ast, st_, current_scope_, &reg_);
    NodePtr else_ty = infer_type(else_ast, st_, current_scope_, &reg_);
    // An arm's category is read off its expression below; its type is
    // the referent's ([expr.type]/1).
    const auto peel_ref = [](NodePtr& t) {
        if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()
            && t->children[0]) {
            NodePtr inner = std::move(t->children[0]);
            t = std::move(inner);
        }
    };
    peel_ref(then_ty);
    peel_ref(else_ty);
    if (!then_ty || !else_ty) return;
    const Declaration* then_cls =
        class_decl_for_type(*then_ty, st_, current_scope_, &reg_);
    const Declaration* else_cls =
        class_decl_for_type(*else_ty, st_, current_scope_, &reg_);
    if (!then_cls || !else_cls || then_cls == else_cls) return;
    // Two closures: both become the pointer to function that `infer_type` gives the conditional.
    if (closure_pointer_type(*then_ty, n, st_, current_scope_, &reg_)) {
        if (!infer_type(n, st_, current_scope_, &reg_)) return;
        if (IrNodePtr pointer = closure_to_fn_ptr_arg(then_arm, nullptr, then_ast)) then_arm = std::move(pointer);
        if (IrNodePtr pointer = closure_to_fn_ptr_arg(else_arm, nullptr, else_ast)) else_arm = std::move(pointer);
        return;
    }
    // [expr.cond]/4: "can E1 be implicitly converted to T2" — the
    // source expression's category and constness pick the conversion
    // function's object parameter; a constructor ignores them unless it
    // binds a reference. One-sided: false for a shape it cannot read.
    const auto convertible = [&](const Node& from_ty,
                                 const Declaration* from_cls,
                                 const Node& from_ex, const Node& to_ty,
                                 const Declaration* to_cls) {
        bool undecided = false;
        const bool yes = user_conversion_exists(
            from_ty, from_cls, to_ty, to_cls, st_, current_scope_,
            value_category::is_lvalue_expr_shape(from_ex),
            value_category::is_const_qualified_type(&from_ty),
            /*to_lvalue_ref=*/false, /*allow_explicit=*/false, nullptr,
            /*ranking=*/false, nullptr, nullptr, nullptr, &undecided);
        return yes && !undecided;
    };
    const bool else_to_then =
        convertible(*else_ty, else_cls, else_ast, *then_ty, then_cls);
    const bool then_to_else =
        convertible(*then_ty, then_cls, then_ast, *else_ty, else_cls);
    if (else_to_then && then_to_else) {
        std::string msg = "conditional expression is ambiguous: '";
        msg.append(then_t->class_def->name.data(),
                   then_t->class_def->name.size());
        msg += "' and '";
        msg.append(else_t->class_def->name.data(),
                   else_t->class_def->name.size());
        msg += "' can each be converted to the other";
        report_lowering_error(diag_loc(n), std::move(msg));
        return;
    }
    if (!else_to_then && !then_to_else) return;
    IrNodePtr& src = else_to_then ? else_arm : then_arm;
    const Node& src_ast = else_to_then ? else_ast : then_ast;
    TypePtr target = else_to_then ? then_t : else_t;
    // Copy-initialisation of a prvalue `T2` ([expr.cond]/4.3.3): the
    // converting constructor first, the source's own conversion
    // function when no constructor converts (a declined attempt hands
    // the arm back unchanged).
    if (maybe_convert_arg_via_ctor(src, target, src_ast,
                                   /*bind_reference=*/false,
                                   /*allow_class_arg=*/true)) {
        return;
    }
    convert_via_source_conversion_fn(src, target, src_ast, ConvInit::Copy,
                                     &src_ast);
}

// #3008 — is the operand of a cast to a base class PROVABLY an lvalue?
// Only such an operand is direct-initialised through the base's
// constructors (the cast arm in `lower_expr`); anything else keeps the
// restamp, which is the safe side. `is_lvalue_expr_shape` under
// `ObjectLValue` is NECESSARY: it proves `.` only through an lvalue
// object. It is not sufficient, because it reads every built-in
// subscript as an lvalue, and `std::move(s).arr[0]` / `mks().arr[1]` are
// xvalues ([expr.sub]/2: an array xvalue or prvalue operand gives an
// xvalue). So the shapes it recurses through are re-walked here: a
// built-in `E1[E2]` is proven when its pointer operand is a pointer (an
// lvalue whatever the pointer's own category) or its ARRAY operand is
// itself proven; an operand whose type this cannot name proves nothing.
// A user-defined operator was answered by its return type and stands.
// Kept local: value_category.h's subscript arm is #2913's to change.
bool Lowerer::cast_operand_proven_lvalue(const Node& e) {
    using value_category::MemberProof;
    if (!value_category::is_lvalue_expr_shape(e, MemberProof::ObjectLValue))
        return false;
    if (value_category::operator_call_result_category(e)
        != value_category::OpCallCategory::Builtin) {
        return true;
    }
    switch (e.kind) {
        case NodeKind::ParenExpr:
            return !e.children.empty() && e.children[0]
                && cast_operand_proven_lvalue(*e.children[0]);
        case NodeKind::MemberAccess:
            if (e.punct_id != PunctuatorId::Dot) return true;   // `->`
            return e.children.size() >= 2 && e.children[0]
                && cast_operand_proven_lvalue(*e.children[0]);
        case NodeKind::TernaryExpr:
            return e.children.size() >= 3 && e.children[1] && e.children[2]
                && cast_operand_proven_lvalue(*e.children[1])
                && cast_operand_proven_lvalue(*e.children[2]);
        case NodeKind::CommaExpr:
            return !e.children.empty() && e.children.back()
                && cast_operand_proven_lvalue(*e.children.back());
        case NodeKind::SubscriptExpr:
            // Either operand may be the array / pointer one (`1[xs]`,
            // #612), so both are probed; the index is never either.
            for (std::size_t i = 0; i < 2 && i < e.children.size(); ++i) {
                if (!e.children[i]) continue;
                TypePtr t = ast_named_expr_type(*e.children[i]);
                if (!t) {   // an element of a multi-dimensional array
                    if (const Node* ty = ast_expr_type_node(*e.children[i]))
                        t = lower_type(*ty);
                }
                if (t && t->kind == TypeKind::Reference) t = t->pointee;
                if (!t) continue;
                if (t->kind == TypeKind::Pointer) return true;
                if (t->kind == TypeKind::Array)
                    return cast_operand_proven_lvalue(*e.children[i]);
            }
            return false;
        default:
            return true;
    }
}

// #1328 / #3121 / #3122 — see lower_internal.h. The operand of a cast to
// `void`, in every spelling.
IrNodePtr Lowerer::discard_void_cast_operand(IrNodePtr& inner,
                                             const Node& operand,
                                             const Node& cast,
                                             TypePtr void_t) {
    const IrNode* given = inner.get();
    IrNodePtr owned = own_discarded_value(std::move(inner), operand);
    if (!owned) return placeholder(cast, "cast: operand didn't lower");
    // The type of a `new` says what it makes, that of a string literal its characters: no type of the cast.
    if (owned.get() != given || to_rvalue_wraps(*owned) || owned->kind == IrKind::New
        || owned->kind == IrKind::StringConst) {
        auto cv = make_node(IrKind::Convert, cast);
        cv->type = void_t;
        cv->children.push_back(std::move(owned));
        return cv;
    }
    inner = std::move(owned);
    return nullptr;
}

// #2005 — how many member functions / member function templates the
// class's own body declares under `name` (an out-of-line definition is
// not counted twice: only the class body is read). Wrappers peeled:
// `DeclModifierList` (`static`, `constexpr`, …) and `TemplateDecl`.
static std::size_t member_function_declarations(const Class& cls,
                                                std::string_view name) {
    if (!cls.ast_back) return 0;
    const Node* body = nullptr;
    for (const auto& c : cls.ast_back->children) {
        if (c && c->kind == NodeKind::ClassBody) { body = c.get(); break; }
    }
    if (!body) return 0;
    std::size_t count = 0;
    for (const auto& member : body->children) {
        const Node* m = member.get();
        for (int depth = 0; m && depth < 8; ++depth) {
            if ((m->kind == NodeKind::DeclModifierList
                 || m->kind == NodeKind::TemplateDecl)
                && !m->children.empty()) {
                m = m->children.back().get();
                continue;
            }
            break;
        }
        if (m && (m->kind == NodeKind::FuncDef || m->kind == NodeKind::FuncDecl)
            && m->children.size() >= 2 && m->children[1]
            && m->children[1]->kind == NodeKind::NameRef
            && m->children[1]->text == name) {
            ++count;
        }
    }
    return count;
}

// Every conversion function of the class yields a class, so no standard conversion follows.
static bool converts_to_no_scalar(const Class& cls) {
    if (class_is_lambda_closure(&cls) || callable_select::class_declares_conversion_template(&cls)) return false;
    const auto yields_class = [](const Function* f) {
        TypePtr t = f->return_type;
        if (t && t->kind == TypeKind::Reference) t = t->pointee;
        return t && t->kind == TypeKind::Struct;
    };
    const std::vector<Function*> fns = callable_select::conversion_functions_in_hierarchy(&cls);
    return std::all_of(fns.begin(), fns.end(), yields_class);
}

// The type a chain of alias names stands for; null: a name with no declaration.
static const Node* behind_alias_name(const Node* t) {
    for (int hop = 0; t && hop < 32; ++hop) {
        if (t->kind != NodeKind::NameRef && t->kind != NodeKind::QualifiedName) return t;
        if (t->is_dependent) return nullptr;
        const Declaration* d = t->resolved_decl;
        if (!d && t->kind == NodeKind::QualifiedName && !t->children.empty() && t->children.back())
            d = t->children.back()->resolved_decl;
        if (!d || !d->ast_node) return nullptr;
        t = ast_helpers::alias_target_of(*d->ast_node);
    }
    return nullptr;
}

// Contract in lower_internal.h.
IrNodePtr Lowerer::temporary_of_reference_cast(const Node& n, const IrNode& operand, TypePtr ref_type) {
    const TypePtr to = ref_type->pointee;
    TypePtr from = operand.type;
    if (from && from->kind == TypeKind::Reference) from = from->pointee;
    if (!to || to->kind != TypeKind::Struct || !to->class_def || !from
        || operand.kind == IrKind::Placeholder || n.children[1]->kind == NodeKind::InitList) return nullptr;
    if (!ref_type->ref_is_rvalue
        && declared_reference_constness(n.children[0].get()) != RefConst::Const) return nullptr;
    if (from->kind == TypeKind::Struct) {
        const auto of_target = [&](const Class* c) {
            return !c || c == to->class_def || callable_select::class_is_base_of(to->class_def, c);
        };
        if (of_target(from->class_def) || callable_select::class_is_base_of(from->class_def, to->class_def)) return nullptr;
        // A template decides by what it yields for the class: an object, or a reference to bind.
        const bool is_const = ast_receiver_is_const(*n.children[1]);
        const int category = conversion_source_category(&operand, *n.children[1]);
        if (callable_select::class_declares_conversion_template(from->class_def)) {
            const Function* f = instantiate_class_conversion_template(
                from->class_def, to, n, /*dst_bt=*/nullptr, /*dst_decl=*/nullptr, /*bound_to=*/{ref_type, n.children[0].get()},
                [&](const Function& m) { return object_can_call(m, is_const, category); });
            if (!f) f = instantiate_class_conversion_template(from->class_def, to, n);   // the cast refuses it, or none
            if (!f || !f->return_type || f->return_type->kind == TypeKind::Reference) return nullptr;
        }
        for (const Function* m : callable_select::conversion_functions_in_hierarchy(from->class_def)) {
            const TypePtr r = m && object_can_call(*m, is_const, category) ? m->return_type : nullptr;
            if (r && r->kind == TypeKind::Reference && r->pointee && r->pointee->kind == TypeKind::Struct
                && of_target(r->pointee->class_def)) return nullptr;
        }
    }
    const Node* const written = behind_alias_name(n.children[0].get());
    if (!written || written->kind != NodeKind::ReferenceType || written->children.empty()) return nullptr;
    auto cast = std::make_unique<Node>();
    cast->kind = NodeKind::NamedCast;
    cast->keyword_id = KeywordId::StaticCast;
    cast->start_loc = n.start_loc;
    cast->end_loc = n.end_loc;
    cast->children.push_back(deep_copy(*written->children[0]));
    cast->children.push_back(deep_copy(*n.children[1]));
    return lower_expr(own_synth_node(std::move(cast)));
}

IrNodePtr Lowerer::object_of_another_type(IrNodePtr& ref, TypePtr ref_type, const Node& n, bool derived) {
    const TypePtr named = ref_type->pointee;
    if (!named || !ref->type || ref->type->kind != TypeKind::Reference) return nullptr;
    const bool address = ref->kind == IrKind::UnaryOp && ref->un_op == UnOp::AddrOf
        && !ref->children.empty() && ref->children[0];
    const TypePtr operand = rvalue_type(address ? ref->children[0]->type : ref->type);
    if (!operand || operand == named || operand->kind == TypeKind::Function
        || named->kind == TypeKind::Function) return nullptr;
    const bool classes = operand->kind == TypeKind::Struct && named->kind == TypeKind::Struct;
    if (derived && (!classes || !callable_select::class_is_base_of(operand->class_def, named->class_def))) return nullptr;
    if (classes && !derived && n.keyword_id != KeywordId::ReinterpretCast) {
        std::vector<std::size_t> path;
        bool ambig = false;
        if (path_to_subobject(operand->class_def, named->class_def, path, ambig) || ambig
            || path_to_subobject(named->class_def, operand->class_def, path, ambig) || ambig) return nullptr;
    }
    const auto wrap = [&](IrKind kind, TypePtr type, IrNodePtr child) {
        auto out = make_node(kind, n);
        out->type = type;
        out->children.push_back(std::move(child));
        return out;
    };
    const int step = derived ? 0 : 5;   // no step to a base class
    if (ref_type->ref_is_rvalue) {
        if (address && !classes) return nullptr;
        if (address) ref->type = module_->types.reference_to(operand, RefKind::RValue);
        auto same = wrap(IrKind::Convert, ref_type, std::move(ref));
        same->int_value = step;
        return same;
    }
    if (!address) {
        ref = wrap(IrKind::UnaryOp, nullptr, std::move(ref));
        ref->un_op = UnOp::AddrOf;
    }
    ref->type = module_->types.pointer_to(operand);
    ref->int_value = 0;
    if (derived && ref->kind == IrKind::UnaryOp && ref->un_op == UnOp::AddrOf && ref->children[0]->kind == IrKind::UnaryOp
        && ref->children[0]->un_op == UnOp::Deref && ref->children[0]->children[0]->type == ref->type)
        ref = std::move(ref->children[0]->children[0]);   // `&*p`
    auto same = wrap(IrKind::Convert, module_->types.pointer_to(named), std::move(ref));
    same->int_value = step;
    auto object = wrap(IrKind::UnaryOp, named, std::move(same));
    object->un_op = UnOp::Deref;
    return object;
}

IrNodePtr Lowerer::lower_expr(const Node& n) {
    // #2194 — stop before the legacy arrow loops, and use the normal
    // reachability-aware diagnostic funnel for eagerly created bodies.
    const Node* arrow = n.kind == NodeKind::MemberAccess ? &n : nullptr;
    if (n.kind == NodeKind::CallExpr && !n.children.empty()
        && n.children[0] && n.children[0]->kind == NodeKind::MemberAccess)
        arrow = n.children[0].get();
    if (arrow && arrow->arrow_chain_error != ArrowChainError::None) {
        const char* message = arrow->arrow_chain_error == ArrowChainError::Cycle
            ? "cyclic operator-> chain"
            : "operator-> chain exceeds the limit of 1024 calls";
        if (deleted_call_reported_.insert(NodeKey{arrow}).second)
            report_lowering_error(diag_loc(*arrow), message);
        return placeholder(n, message);
    }
    if ((n.kind == NodeKind::CastExpr || n.kind == NodeKind::NamedCast)
        && cast_being_lowered_ != &n) {
        // #810 — mark what the cast lowers to (ir.h `from_cast`), down to
        // the operand a consumer may peel out of it.
        const Node* outer = cast_being_lowered_;
        cast_being_lowered_ = &n;
        IrNodePtr out = lower_expr(n);
        cast_being_lowered_ = outer;
        for (IrNode* v = out.get(); v;
             v = v->children.empty() ? nullptr : v->children[0].get()) {
            v->from_cast = true;
        }
        return out;
    }
    if (IrNodePtr udl = try_lower_udl(n)) return udl;
    switch (n.kind) {
        case NodeKind::IntegerLit: {
            auto out = make_node(IrKind::IntConst, n);
            out->int_value = n.int_value;
            // [lex.icon]/3 — the ONE rule (`literal_type`): the suffix,
            // the base and the value on the module's target. Without the
            // suffix the IR hard-typed every literal as signed int32, so
            // `0x10u << 28` came back as 0x1'0000'0000 instead of
            // wrapping to 0; without the base `0x80000000` was a `long`
            // (#2299).
            out->type = literal_type(n);
            if (!out->type) return placeholder(n, "integer literal: no type");
            return out;
        }
        case NodeKind::BoolLit: {
            // BoolLit's truth value is carried in keyword_id
            // (True / False) — int_value is unused at the parser
            // side. Reading int_value here would always yield 0.
            auto out = make_node(IrKind::BoolConst, n);
            out->bool_value = (n.keyword_id == KeywordId::True);
            out->type = module_->types.bool_t();
            return out;
        }
        case NodeKind::FloatLit: {
            auto out = make_node(IrKind::FloatConst, n);
            out->float_value = n.float_value;
            out->text = n.float_spelling();   // #2300 T5: a wider format's value
            // [lex.fcon]/1 — `1.0f` is a float, `1.0L` a long double
            // (#2289: every floating literal was Float(64)).
            out->type = literal_type(n);
            if (!out->type) return placeholder(n, "floating literal: no type");
            return out;
        }
        case NodeKind::CharLit: {
            // Phase 5 stores an entire code unit in little-endian bytes.
            // Share its value with constant evaluation and key spelling.
            const auto value = ast_literals::character_value(n, module_->target.info);
            if (!value) return placeholder(n, "unsupported character literal");
            auto out = make_node(IrKind::IntConst, n);
            out->int_value = *value;
            out->type = character_literal_type(n);
            return out;
        }
        case NodeKind::NullPtrLit: {
            // `nullptr` literal. Static type is `std::nullptr_t`,
            // implicitly converts to any pointer type via [conv.ptr].
            // We synthesise a `Pointer(Void)` type here; the
            // surrounding context (var-decl / call / return) wraps
            // with `Convert` to the target pointer type when needed.
            auto out = make_node(IrKind::NullPtrConst, n);
            out->type = module_->types.pointer_to(
                module_->types.void_t());
            return out;
        }
        case NodeKind::StringLit: {
            // `"hello"` / `L"hello"` / `u"hello"` / `U"hello"` /
            // `u8"hello"`. `text` is already lex-decoded (escapes
            // resolved, adjacent literals concatenated) and
            // stored as raw little-endian bytes — one byte per
            // code unit for char / u8, two bytes for char16_t,
            // the TARGET's size of wchar_t / char32_t (D12).
            // The element type comes from the source prefix
            // stashed on `keyword_id` (see `wrap_token_as_node`
            // and the `string-literal` rule).
            int char_bits = 8;
            bool char_is_signed = true;
            char_lit_element_shape(module_->target.info, n, char_bits,
                                   char_is_signed);
            auto out = make_node(IrKind::StringConst, n);
            out->text = n.text;
            // Stash the element width on the IR node so the
            // tree-interp's `StringConst` materialiser knows
            // how many lex bytes to fold into each cell. Reuse
            // `field_index` (an existing uint32_t scratch slot
            // on IrNode) for the bit-width; the materialiser
            // reads the pointee kind's storage size on the module's
            // target first and falls back to this when the type
            // lookup misses (defensive).
            out->field_index = static_cast<std::uint32_t>(char_bits);
            (void)char_is_signed;
            TypePtr char_t = character_literal_type(n);
            out->type = module_->types.pointer_to(char_t);
            return out;
        }
        case NodeKind::NameRef:
            return lower_name_ref(n);
        case NodeKind::QualifiedName:
            return lower_qualified_name(n);
        case NodeKind::CastExpr:
        case NodeKind::NamedCast: {
            // `(T)x` / `static_cast<T>(x)` / `const_cast<T>(x)` /
            // `reinterpret_cast<T>(x)`. Most cases are type-only
            // (cv-strips, pointer reinterprets, integral width
            // changes that the tree-interp's int64 payload
            // already covers). For the narrow case of integer ⇄
            // floating-point conversion we DO need a runtime
            // conversion so subsequent arithmetic picks the
            // right path — `static_cast<long long>(3.14)` must
            // land as the integer `3` not the float `3.14`.
            // Wrap in `IrKind::Convert` only when the kind
            // actually changes; otherwise return the operand
            // with the cast's result type stamped on top.
            if (n.children.size() < 2) {
                return placeholder(n, "cast: missing parts");
            }
            TypePtr target_type = lower_type(*n.children[0]);
            // #2300 T7c-2a — a cast TO a pointer to member is a `Convert`
            // of its operand, never a restamp of it: the operand's own
            // class is what base_adjust reads to stamp a `static_cast`'s
            // base offset ([expr.static.cast]/12; `int_value` 5 for
            // `reinterpret_cast` / `const_cast`, the same value,
            // [expr.reinterpret.cast]/10), and a restamped literal `0`
            // (`static_cast<int C::*>(0)`) would read as the member at
            // offset 0. The literal is the null member pointer
            // ([conv.mem]/1).
            // An `&C::f` operand of a member FUNCTION pointer cast is left
            // to the path below: its overload
            // set is resolved against the cast's type there ([over.over];
            // `static_cast<int (M::*)() const>(&M::im)`), and its value is
            // a member pointer of the operand's own class already.
            const Node* cast_op = n.children[1].get();
            while (cast_op && cast_op->kind == NodeKind::ParenExpr
                   && cast_op->children.size() == 1)
                cast_op = cast_op->children[0].get();
            const bool member_address_operand =
                cast_op && cast_op->kind == NodeKind::UnaryOp
                && cast_op->punct_id == PunctuatorId::Amp;
            if (target_type && target_type->member_of
                && n.int_value != 1 // bit_cast copies the representation below
                && !(member_address_operand && target_type->kind == TypeKind::Pointer)) {
                IrNodePtr op = to_rvalue(lower_expr(*n.children[1]));
                if (!op || !op->type)
                    return placeholder(n, "cast: operand didn't lower");
                if (op->kind == IrKind::IntConst && op->int_value == 0
                    && !op->type->member_of && op->type->kind == TypeKind::Int) {
                    auto np = make_node(IrKind::NullPtrConst, n);
                    np->type = target_type;
                    return np;
                }
                if (op->kind == IrKind::NullPtrConst) {
                    op->type = target_type;
                    return op;
                }
                // A CLASS operand converts through its conversion
                // function (`(int S::*)x` with `operator int S::*()`):
                // the class-to-scalar arm below, which re-lowers it.
                TypePtr op_class = op->type;
                if (op_class->kind == TypeKind::Reference) op_class = op_class->pointee;
                const bool class_operand = !op->type->member_of && op_class
                    && op_class->kind == TypeKind::Struct && op_class->class_def;
                if (!class_operand) {
                    if (!op->type->member_of)
                        return placeholder(n, "cast to a pointer to member from "
                                              "a value that is none");
                    auto cv = make_node(IrKind::Convert, n);
                    cv->type = target_type;
                    cv->int_value = (n.keyword_id == KeywordId::ReinterpretCast
                                     || n.keyword_id == KeywordId::ConstCast) ? 5 : 0;
                    cv->children.push_back(std::move(op));
                    return cv;
                }
            }
            // #624 — dynamic_cast with a RUNTIME check. Only when the
            // operand's static class is polymorphic ([expr.dynamic.
            // cast]/6 — the non-polymorphic forms are static and keep
            // the type-restamp path below). The check itself runs
            // against the pointee Value's dynamic class — the same
            // identity virtual dispatch reads — so a cross-cast to a
            // wrong sibling now yields null instead of a silently
            // non-null pointer.
            if (n.keyword_id == KeywordId::DynamicCast && target_type) {
                const auto static_class_of = [](TypePtr t) -> Class* {
                    if (!t) return nullptr;
                    // Peel the outer pointer / reference, then any
                    // FURTHER reference layers. `&r` where `r` is a
                    // `B&` lowers to a pointer whose pointee is
                    // Reference(Struct B), not Struct B — so the
                    // single-level peel this used to do returned null,
                    // `src` came out non-polymorphic, and the whole
                    // cast degraded to the static restamp below:
                    // `dynamic_cast<E*>(&rb)` handed back a NON-null
                    // `E*` aliasing a `D`, with no runtime check at
                    // all. The pointer form's null-on-failure contract
                    // only held when the operand was already a plain
                    // pointer variable.
                    if (t->kind == TypeKind::Pointer
                        || t->kind == TypeKind::Reference) {
                        t = t->pointee;
                    }
                    while (t && t->kind == TypeKind::Reference) {
                        t = t->pointee;
                    }
                    if (t && t->kind == TypeKind::Struct) {
                        return t->class_def;
                    }
                    return nullptr;
                };
                if (target_type->kind == TypeKind::Pointer) {
                    // Pointer form: `dynamic_cast<D*>(p)` /
                    // `dynamic_cast<void*>(p)` — failure is null.
                    IrNodePtr ptr = to_rvalue(lower_expr(*n.children[1]));
                    if (!ptr) {
                        return placeholder(n, "cast: operand didn't lower");
                    }
                    Class* src = static_class_of(ptr->type);
                    Class* tgt = target_type->pointee
                                     && target_type->pointee->kind
                                            == TypeKind::Struct
                                 ? target_type->pointee->class_def
                                 : nullptr;
                    // [expr.dynamic.cast]/5 — a cast to a base (or to the
                    // same class) asks nothing of the object: it is the
                    // implicit conversion, to the operand's OWN base
                    // however many the whole object has.
                    if (src && tgt && (src == tgt || callable_select::class_is_base_of(tgt, src))) {
                        if (src != tgt) report_invalid_base_conversion(n, *src, *tgt);
                        auto up = make_node(IrKind::Convert, n);
                        up->type = target_type;
                        up->children.push_back(std::move(ptr));
                        return up;
                    }
                    if (src && !src->vtable.empty()) {
                        auto dc = make_node(IrKind::DynCast, n);
                        dc->type = target_type;
                        dc->class_ref = tgt;
                        dc->children.push_back(std::move(ptr));
                        return dc;
                    }
                    // Non-polymorphic source: static form — restamp.
                    ptr->type = target_type;
                    return ptr;
                }
                if (target_type->kind == TypeKind::Reference
                    && target_type->pointee
                    && target_type->pointee->kind == TypeKind::Struct) {
                    // Reference form: `dynamic_cast<D&>(b)` — failure
                    // throws std::bad_cast ([expr.dynamic.cast]/9),
                    // which must UNWIND and be catchable, not abort.
                    IrNodePtr operand_lv = lower_expr(*n.children[1]);
                    if (!operand_lv) {
                        return placeholder(n, "cast: operand didn't lower");
                    }
                    Class* src = static_class_of(operand_lv->type);
                    // (/5 — to a base: the generic path's conversion.)
                    const Class* tgt = target_type->pointee->class_def;
                    if (src && src != tgt && !callable_select::class_is_base_of(tgt, src)
                        && !src->vtable.empty()) {
                        // #2300 T7d-2b — bound as the SOURCE class: the
                        // executor reads the operand's dynamic type through
                        // its static class's vptr (the node's own type is
                        // the target).
                        IrNodePtr ref = bind_ref(std::move(operand_lv),
                                                  module_->types.reference_to(
                                                      module_->types.struct_of(src),
                                                      RefKind::LValue),
                                                  n, RefBind::Initialise,
                                                  /*a class glvalue*/ nullptr);
                        auto dc = make_node(IrKind::DynCast, n);
                        dc->type = target_type;
                        dc->class_ref = target_type->pointee->class_def;
                        dc->int_value = 1;   // reference form
                        dc->children.push_back(std::move(ref));
                        // #808 — the failure path, carried STRUCTURALLY
                        // as a second child rather than as backend
                        // magic (ir.h's EH contract: every exception
                        // semantic must be representable in the IR, so
                        // a future non-interpreter backend can see the
                        // throw instead of reinventing it). The node is
                        // a `Throw` whose `type` is `std::bad_cast`;
                        // that class is empty with a trivial ctor, so
                        // the thrown object is fully described by its
                        // type and needs no constructor call. The
                        // dynamic type a handler matches on is exactly
                        // this `type`, which is why it must be minted
                        // HERE — the interpreter holds the Module by
                        // const reference and cannot intern a type.
                        //
                        // Absent <typeinfo> there is no bad_cast class
                        // to throw; the child is then omitted and the
                        // interpreter keeps its loud abort, which stays
                        // strictly better than a silent wrong object.
                        Class* bc_cls = nullptr;
                        for (const auto& c : module_->classes) {
                            if (c && c->name == "std::bad_cast") {
                                bc_cls = c.get();
                                break;
                            }
                        }
                        // #2300 T7d-2b — the thrown object is CONSTRUCTED
                        // (`throw std::bad_cast()`): a polymorphic class in
                        // bytes has no dynamic type until its constructor
                        // stores its vptr.
                        if (bc_cls) {
                            if (IrNodePtr thr = throw_default_constructed(bc_cls, n))
                                dc->children.push_back(std::move(thr));
                        }
                        return dc;
                    }
                    // Non-polymorphic: fall through to the generic
                    // reference-cast path below.
                    // (operand_lv is discarded; the generic path
                    // re-lowers the operand.)
                }
            }
            // Reference target (`static_cast<T&&>(lvalue)` /
            // `static_cast<const T&>(lvalue)`): the result is a
            // bound reference, not a value read. Route the
            // operand through `bind_ref` so the IR carries an
            // honest `Value*` payload (AddrOf of the lvalue) —
            // the move ctor's reference param needs this to
            // mean "share storage with the source", not "copy
            // the source's value". Mark the AddrOf node with
            // `int_value = 1` so downstream value-context
            // consumers (lower_binary_op's arithmetic /
            // comparison path) can recognise it as a synthetic
            // cast wrapping and peel the AddrOf back to the
            // underlying lvalue, recovering the referent's value.
            // Distinguishes from the user-written `&x` form
            // (which leaves int_value at its default 0). CB-207.
            if (target_type
                && target_type->kind == TypeKind::Reference) {
                IrNodePtr operand_lv = lower_expr(*n.children[1]);
                if (!operand_lv) {
                    return placeholder(n, "cast: operand didn't lower");
                }
                // #1091 — a REFERENCE target reaches the source
                // class's conversion operators too. The two arms that
                // run one (the scalar arm and the #494 class→class
                // arm, both below) are gated on `is_scalar_kind` /
                // `target_type->kind == Struct`, which a `Reference`
                // satisfies NEITHER — and this arm returns before
                // either is reached. So `static_cast<int&>(w)` for a
                // `W` with `operator int&()` degraded to
                // `AddrOf(w)` restamped `int&`: the struct's own
                // payload read back through an int reference.
                //
                // A named cast is direct-initialisation
                // ([expr.static.cast]/4), so an `explicit` conversion
                // operator is a candidate.
                Class* src_cls = nullptr;
                if (operand_lv->type
                    && operand_lv->type->kind != TypeKind::Pointer) {
                    // `class_of_operand` answers Yes for a POINTER to
                    // a class as well; a pointer operand is not an
                    // object of that class and must not run its
                    // conversion operator.
                    src_cls = class_of_operand(*operand_lv)
                                  .class_or_null_folding_unknown();
                }
                TypePtr referent = target_type->pointee;
                if (src_cls && referent
                    && referent->kind == TypeKind::Struct
                    && referent->class_def) {
                    // A base ⇄ derived reference cast is a STANDARD
                    // conversion and outranks any user-defined one, so
                    // it keeps the plain restamp below even when the
                    // source happens to declare `operator Base&()`.
                    std::vector<std::size_t> path;
                    bool ambig = false;
                    if (referent->class_def == src_cls
                        || path_to_subobject(src_cls, referent->class_def,
                                             path, ambig)
                        || ambig
                        || path_to_subobject(referent->class_def, src_cls,
                                             path, ambig)
                        || ambig) {
                        src_cls = nullptr;
                    }
                }
                // `reinterpret_cast<int&>(w)` reinterprets the object
                // representation — it never runs a conversion function
                // ([expr.reinterpret.cast]); only static_cast, the
                // C-style cast and the functional form do (#1091 review).
                if (n.keyword_id == KeywordId::ReinterpretCast) src_cls = nullptr;
                // `(T&)e` too is `static_cast<T&>(e)` where a function gives the lvalue
                // ([expr.cast]/4).
                Function* const by_function = src_cls
                    ? conversion_to_reference(src_cls, target_type, n.children[0].get(),
                                              *n.children[1], ConvInit::Direct, operand_lv.get())
                    : nullptr;
                // #2175 — only a cast that IS a reference initialisation
                // (`static_cast`, and a C-style cast that static_cast
                // can perform: to an rvalue reference or to an lvalue
                // reference to CONST — [expr.cast]/4) may bind a
                // converted temporary ([dcl.init.ref]/5.4.2). A
                // reinterpret_cast / const_cast — and a C-style cast to
                // a non-const lvalue reference, which static_cast cannot
                // perform from an object of another type and so falls to
                // reinterpret_cast — designates the operand's own object.
                // The written type is read through typedef / alias
                // names (`typedef const long& CLR; (CLR)i`); a name
                // that does not resolve answers "not static_cast" —
                // the direct binding the prefix gave every cast.
                const auto c_style_is_static = [&]() {
                    const Node* t = behind_alias_name(n.children[0].get());
                    if (!t || t->kind != NodeKind::ReferenceType) return false;
                    if (t->punct_id == PunctuatorId::LogicalAnd) return true;
                    const Node* r = behind_alias_name(
                        t->children.empty() ? nullptr : t->children[0].get());
                    return r && r->kind == NodeKind::QualifiedType
                        && r->keyword_id == KeywordId::Const;
                };
                const bool same_object =
                    n.keyword_id == KeywordId::ReinterpretCast
                    || n.keyword_id == KeywordId::ConstCast
                    || (n.kind == NodeKind::CastExpr && !c_style_is_static());
                if (by_function && n.keyword_id != KeywordId::ConstCast)
                    return call_conversion_to_reference(std::move(operand_lv), by_function, src_cls, n);
                if (n.keyword_id == KeywordId::StaticCast || n.keyword_id == KeywordId::DynamicCast)
                    report_invalid_base_conversion(n, operand_lv->type, target_type, /*object=*/false,
                                                   /*down=*/n.keyword_id == KeywordId::StaticCast);
                if (!same_object) {
                    if (IrNodePtr made = temporary_of_reference_cast(n, *operand_lv, target_type))
                        operand_lv = std::move(made);
                    if (operand_lv->kind == IrKind::Placeholder) return operand_lv;
                }
                // #2889 — `static_cast<T&>(e)` is `T t(e);`
                // ([expr.static.cast]/4): DIRECT-initialisation, so an
                // `explicit` conversion function is a candidate.
                IrNodePtr ref = bind_ref(std::move(operand_lv), target_type, n,
                                         same_object ? RefBind::SameObject
                                                     : RefBind::Initialise,
                                         spelled_type_here(n.children[0].get()),
                                         ConvInit::Direct, n.children[1].get());
                if (ref && ref->kind == IrKind::UnaryOp
                    && ref->un_op == UnOp::AddrOf) {
                    ref->int_value = 1;
                }
                // `reinterpret_cast<T&>(x)` is `*reinterpret_cast<T*>(&x)`
                // ([expr.reinterpret.cast]/11), also of a class with a base `T`
                // somewhere else, and so is `(T&)x` of an `x` that is no relative
                // ([expr.cast]/4).
                // `static_cast<D&>(b)` is `*static_cast<D*>(&b)`: an object of `D`, where `b` is one of its base.
                if (n.keyword_id != KeywordId::ConstCast && n.keyword_id != KeywordId::ReinterpretCast && ref)
                    if (IrNodePtr object = object_of_another_type(ref, target_type, n, /*derived=*/true)) return object;
                if (same_object && n.keyword_id != KeywordId::ConstCast && ref)
                    if (IrNodePtr object = object_of_another_type(ref, target_type, n, /*derived=*/false)) return object;
                // #1264 — the cast's own RESULT TYPE, which decides its
                // value category. [expr.static.cast]/1: the result of
                // `static_cast<T&&>(e)` is an XVALUE and of
                // `static_cast<T&>(e)` an LVALUE, whatever `e` was; on
                // the IR side that datum is `Type::ref_is_rvalue`, the
                // authority `ctor_param_score` reads (callable_select.
                // cpp — an rvalue-ref param scores 110 against an
                // rvalue arg and 80 against an lvalue one, so the form
                // IS the copy-vs-move pick). Every arm of `bind_ref`
                // stamps `ref_type` on what it builds EXCEPT one: an
                // operand that is already a reference-valued rvalue —
                // a call returning `T&` — carries a `Value*` payload,
                // so it is bound by being passed through UNCHANGED,
                // keeping the CALLEE's `T&`. `T tmp = static_cast<T&&>
                // (v[0]);` therefore reached the pick as an lvalue and
                // selected the COPY constructor (a hard "call to
                // deleted constructor" for a move-only `T`), while the
                // same cast over a named object — which binds through
                // the `AddrOf` arm, stamped — moved. Restamp only when
                // the referred-to type is IDENTICAL and the two differ
                // in the `&`/`&&` form alone: a base-cast pass-through
                // (`static_cast<Base&>(derived_ref())`) keeps whatever
                // it kept before, so no subobject identity moves here.
                if (ref && ref->type
                    && ref->type->kind == TypeKind::Reference
                    && ref->type->pointee == target_type->pointee
                    && ref->type->ref_is_rvalue
                           != target_type->ref_is_rvalue) {
                    ref->type = target_type;
                }
                // #2157 — a base / derived reference cast over an operand
                // that is ALREADY a reference-valued rvalue (the inner
                // cast of `static_cast<B2&>(static_cast<X&>(d))`, a call
                // returning `X&`) passed through `bind_ref` unchanged and
                // kept the OPERAND's class: the member access on it then
                // looked `acc` up in `X` (both bases declare it) instead
                // of in `B2`. The result of the cast is an lvalue of the
                // TARGET class ([expr.static.cast]/2) — the type the
                // named-lvalue arm (`AddrOf`, stamped `ref_type`) already
                // gives it — so restamp when the two classes are related
                // by one unambiguous derivation path.
                if (ref && ref->type
                    && ref->type->kind == TypeKind::Reference
                    && ref->type->pointee && target_type->pointee
                    && ref->type->pointee != target_type->pointee
                    && ref->type->pointee->kind == TypeKind::Struct
                    && target_type->pointee->kind == TypeKind::Struct
                    && ref->type->pointee->class_def
                    && target_type->pointee->class_def) {
                    Class* from = ref->type->pointee->class_def;
                    Class* to = target_type->pointee->class_def;
                    std::vector<std::size_t> path;
                    bool ambig = false;
                    if (path_to_subobject(from, to, path, ambig)
                        || (!ambig
                            && path_to_subobject(to, from, path, ambig))) {
                        // #2300 T7d-1 review r2 — a CONVERSION of the
                        // operand, never a restamp of it: restamping the
                        // inner cast's node erased its class, so in
                        // `static_cast<DD&>(static_cast<B2&>(a))` the
                        // explicit adjustment saw `A&` -> `DD&` (A a
                        // repeated base of DD: ambiguous, no offset) and
                        // the B2 -> DD step was lost. base_adjust stamps
                        // this `Convert` with the base offset (#2065), as
                        // it does a pointer cast's.
                        auto cv = make_node(IrKind::Convert, n);
                        cv->type = target_type;
                        cv->children.push_back(std::move(ref));
                        ref = std::move(cv);
                    }
                }
                return ref;
            }
            TargetTypeScope cast_target(*this, target_type);
            IrNodePtr inner = lower_expr(*n.children[1]);
            // `(B*)&d` disregards the access of the base ([expr.cast]/4), `(B)d` does not.
            if (inner && target_type && (n.keyword_id == KeywordId::StaticCast
                                         || (n.kind == NodeKind::CastExpr && target_type->kind == TypeKind::Struct)))
                report_invalid_base_conversion(n, inner->type, target_type, /*object=*/true, /*down=*/true);
            // #1328 / #3121 — a cast to `void` DISCARDS its operand
            // ([expr.static.cast]/6, [expr.cast]/4 → [expr.context]/2):
            // a class prvalue materialises a temporary destroyed at the
            // end of the full-expression, and a glvalue is not loaded.
            // `discard_void_cast_operand` (lower_internal.h) decides it,
            // for this spelling and the functional `void(e)` alike. When
            // it hands the operand back, the restamp below stays as it
            // was.
            if (inner && inner->type && target_type
                && target_type->kind == TypeKind::Void && n.int_value != 1) {
                if (IrNodePtr cv = discard_void_cast_operand(
                        inner, *n.children[1], n, target_type)) {
                    return cv;
                }
            }
            // #3008 — a cast to a class type from an operand of that
            // class (or of a class derived from it) is the
            // direct-initialisation `T t(e);` ([expr.static.cast]/4,
            // [expr.cast]/4). The restamp below relabelled the operand,
            // so `static_cast<X>(n)` ran no copy constructor.
            //   * Same class: a glvalue operand is COPIED or MOVED by T's
            //     constructor, a prvalue is the result object itself
            //     ([dcl.init.general]/16.6.1). The whole-object funnel
            //     that `T{a}` uses decides which, from the operand as
            //     lowered.
            //   * An LVALUE of a class DERIVED from T: T's constructors
            //     are ranked against the derived operand
            //     ([over.match.ctor]): the copy constructor slices it, or
            //     a better match such as `T(const D&)` wins. That is the
            //     functional cast `T(e)` ([expr.type.conv]/2), built by
            //     the one `T(args)` prvalue builder, as the non-class arm
            //     below does. (The `T{a}` funnel does not rank: it copied
            //     a derived rvalue and refused a move-only T.) The
            //     operand must be PROVEN an lvalue
            //     (`cast_operand_proven_lvalue`, above `lower_expr`): the
            //     default `Unknown` proof calls every `.` member access an
            //     lvalue, and `std::move(s).d` / `mks().d` are xvalues
            //     ([expr.ref]/6.2), as are `std::move(s).arr[0]` /
            //     `mks().arr[1]` ([expr.sub]/2) — the copy-constructor
            //     pick refused them for a move-only T. `s.d`, `ps->d`,
            //     `s.arr[1]` and `p[0]` stay proven.
            //   * A derived RVALUE (wave-d10): T's constructors are ranked
            //     against it the same way, by the one selector
            //     (`select_init_ctor`), over the operand ALREADY lowered —
            //     lowering an rvalue twice would register its temporaries
            //     twice. An rvalue `D` binds `T(T&&)` better than
            //     `const T&` ([over.ics.rank]/3.2.3), so the slice MOVES
            //     (`static_cast<B>(mk())`, `static_cast<B>(std::move(d))`
            //     run `B(B&&)`). A crowned constructor with a body is
            //     called (`emit_ctor_prvalue`, the builder's own tail); a
            //     deleted one is ill-formed; a trivial copy/move has no
            //     body and IS the bitwise slice the restamp below does.
            if (inner && inner->type && target_type
                && target_type->kind == TypeKind::Struct
                && target_type->class_def && n.int_value != 1
                && n.keyword_id != KeywordId::ReinterpretCast
                && n.keyword_id != KeywordId::ConstCast) {
                TypePtr src_t = inner->type;
                if (src_t->kind == TypeKind::Reference && src_t->pointee)
                    src_t = src_t->pointee;
                if (src_t->kind == TypeKind::Struct && src_t->class_def
                    && src_t->class_def == target_type->class_def) {
                    return own_class_prvalue(std::move(inner), target_type,
                                             *n.children[1]);
                }
                if (src_t->kind == TypeKind::Struct && src_t->class_def
                    && callable_select::class_is_base_of(
                           target_type->class_def, src_t->class_def)) {
                    auto holder = std::make_unique<Node>();
                    holder->kind = NodeKind::ArgList;
                    holder->start_loc = n.children[1]->start_loc;
                    holder->end_loc = n.children[1]->end_loc;
                    holder->children.push_back(deep_copy(*n.children[1]));
                    const Node& args = own_synth_node(std::move(holder));
                    if (cast_operand_proven_lvalue(*n.children[1])) {
                        if (IrNodePtr built = build_class_init_prvalue(
                                n, args, target_type,
                                /*allow_il_ctor=*/false)) {
                            return built;
                        }
                        return placeholder(n, "cast to a base class: no "
                                              "viable constructor for the "
                                              "operand");
                    }
                    // An unproven BUILT-IN ELEMENT (`std::move(s).arr[0]`,
                    // `mks().arr[1]`, a 2-D `[1][k]`) keeps the restamp:
                    // `ctor_pick_arg_type` reads every built-in subscript
                    // as an lvalue (value_category.h, #2913's arm), so the
                    // pick would crown the copy of an xvalue element and
                    // refuse a move-only T the restamp runs.
                    const Node* op = n.children[1].get();
                    while (op && op->kind == NodeKind::ParenExpr
                           && op->children.size() == 1) {
                        op = op->children[0].get();
                    }
                    const bool element_operand =
                        op && op->kind == NodeKind::SubscriptExpr
                        && value_category::operator_call_result_category(*op)
                               == value_category::OpCallCategory::Builtin;
                    if (!element_operand) {
                        std::vector<IrNodePtr> arg_irs;
                        arg_irs.push_back(std::move(inner));
                        // [expr.ref]/6.2: `std::move(s).d` / `mks().d` are
                        // xvalues, which only the lowered value can prove.
                        std::vector<TypePtr> arg_types{ctor_pick_arg_type(
                            *n.children[1], arg_irs[0]->type,
                            member_proof_of(arg_irs[0].get(), *n.children[1]))};
                        InitCtorPick pick = select_init_ctor(
                            target_type->class_def, arg_types, arg_irs, args,
                            n, ConvInit::Direct);
                        if (callable_select::is_deleted_function(pick.ctor)) {
                            report_deleted_ctor_pick(n, *pick.ctor);
                            return placeholder(n, "cast to a base class: the "
                                                  "selected constructor is "
                                                  "deleted");
                        }
                        if (pick.ctor && current_fn_
                            && callable_select::ctor_has_runtime_body(
                                   pick.ctor)) {
                            std::vector<const Node*> arg_asts{
                                n.children[1].get()};
                            return emit_ctor_prvalue(n, target_type,
                                                     pick.ctor, arg_irs,
                                                     arg_asts,
                                                     pick.needs_conversion);
                        }
                        inner = std::move(arg_irs[0]);
                    }
                    // A trivial copy of the base object of what the xvalue names.
                    if (inner->type && inner->type->kind == TypeKind::Reference) {
                        auto base = make_node(IrKind::Convert, n);
                        base->type = module_->types.reference_to(target_type, RefKind::RValue);
                        base->children.push_back(std::move(inner));
                        auto image = make_node(IrKind::LValueToRValue, n);
                        image->type = target_type;
                        image->children.push_back(std::move(base));
                        return image;
                    }
                }
            }
            // #2501 — `__builtin_bit_cast` reads its operand's OBJECT
            // representation ([bit.cast]/1: `std::bit_cast` takes it by
            // `const From&`), so no array-to-pointer conversion applies:
            // an array glvalue — named, a member, or through a reference
            // to an array (`std::bit_cast<S>(arr)`'s parameter) — is read
            // as the array's image, never decayed to `&arr[0]` the way
            // `to_rvalue`'s [conv.array] arm does. A string literal is
            // such an array lvalue too ([lex.string]/10), lowered in its
            // decayed form: retyped to its array, it is read as one.
            TypePtr bc_array_t =
                (n.int_value == 1 && inner && inner->type
                 && to_rvalue_wraps(*inner))
                    ? inner->type : nullptr;
            if (bc_array_t && bc_array_t->kind == TypeKind::Reference)
                bc_array_t = bc_array_t->pointee;
            if (n.int_value == 1 && !bc_array_t) {
                if (TypePtr lit_t = string_literal_array_type(inner.get())) {
                    inner->type = lit_t;
                    bc_array_t = lit_t;
                }
            }
            if (bc_array_t && bc_array_t->kind == TypeKind::Array) {
                auto load = make_node(IrKind::LValueToRValue, n);
                load->type = bc_array_t;
                load->children.push_back(std::move(inner));
                inner = std::move(load);
            } else {
                inner = to_rvalue(std::move(inner));
            }
            if (!inner) return placeholder(n, "cast: operand didn't lower");
            if (!target_type) return inner;
            // #1706 — a Reference-typed operand (`(unsigned char)kr`
            // over `int& kr`, a by-reference closure field) is read
            // down to its referent's value first, so every decision
            // below sees the VALUE's type: with the Reference label
            // none of them fired and the cast was a relabel that
            // skipped the width mask / bool test.
            if (target_type->kind == TypeKind::Bool
                || target_type->kind == TypeKind::Int
                || target_type->kind == TypeKind::Float
                || target_type->kind == TypeKind::Pointer) {
                inner = read_scalar_referent(std::move(inner), n);
            }
            // `__builtin_bit_cast`-routed shape carries
            // `n.int_value == 1` (set in intrinsics.cpp's fold).
            // Always emit a Convert with the same marker so the
            // tree-interp eval does bit-pattern reinterpretation
            // rather than value-preserving conversion. The
            // standard `bit_cast` rule (same sizeof on both sides)
            // is enforced at sema time by the user — here we just
            // thread the marker through.
            if (n.int_value == 1) {
                // [bit.cast]/1: `To` and `From` must have the same size
                // (`bit_cast<unsigned long long>(1.0L)` is ill-formed:
                // 8 vs 16 bytes on x86_64) — asked of the target's
                // layout, so the answer is per target (#2300 T5).
                // The source is the OBJECT a reference operand names
                // (#2575: `std::bit_cast`'s `const From&` parameter, a
                // `const P&` argument) — never the reference's own width.
                TypePtr from_type = inner->type;
                while (from_type && from_type->kind == TypeKind::Reference)
                    from_type = from_type->pointee;
                const std::int64_t to_size =
                    type_byte_size(module_->target, target_type);
                const std::int64_t from_size =
                    from_type ? type_byte_size(module_->target, from_type) : -1;
                if (to_size > 0 && from_size > 0 && to_size != from_size) {
                    diag_.error(diag_loc(n),
                        "__builtin_bit_cast: the source type's size ("
                        + std::to_string(from_size)
                        + ") is not the destination type's ("
                        + std::to_string(to_size) + ")");
                }
                auto cv = make_node(IrKind::Convert, n);
                cv->type = target_type;
                cv->int_value = 1;
                cv->children.push_back(std::move(inner));
                return cv;
            }
            const bool target_is_fp =
                target_type->kind == TypeKind::Float;
            const bool target_is_int =
                target_type->kind == TypeKind::Int
                || target_type->kind == TypeKind::Bool;
            const bool target_is_bool_strict =
                target_type->kind == TypeKind::Bool;
            const bool target_is_int_strict =
                target_type->kind == TypeKind::Int;
            const bool inner_is_fp =
                inner->type && inner->type->kind == TypeKind::Float;
            const bool inner_is_int =
                inner->type
                && (inner->type->kind == TypeKind::Int
                     || inner->type->kind == TypeKind::Bool);
            const bool inner_is_bool_strict =
                inner->type && inner->type->kind == TypeKind::Bool;
            const bool inner_is_int_strict =
                inner->type && inner->type->kind == TypeKind::Int;
            // #724 — pointer → integer (`reinterpret_cast<size_t>(p)`,
            // `(long)p`, `(std::uintptr_t)p`). Without a Convert the cast
            // was a no-op type-restamp: the value kept its `Value*`
            // payload while claiming an Int type, so the very next
            // arithmetic op on it hit apply_bin_op's pointer path and
            // died with "unsupported pointer binary op". This is the
            // whole of `std::hash<T*>`, hence every `unordered_set<T*>` /
            // `unordered_map<T*, V>`.
            const bool inner_is_ptr =
                inner->type && inner->type->kind == TypeKind::Pointer;
            // #1706 — and pointer → bool ([conv.bool], a null test):
            // the relabel kept the `Value*` payload under a Bool type,
            // so `(bool)p + 0` did pointer arithmetic on it.
            if ((target_is_int_strict || target_is_bool_strict)
                && inner_is_ptr) {
                auto cv = make_node(IrKind::Convert, n);
                cv->type = target_type;
                cv->children.push_back(std::move(inner));
                return cv;
            }
            // #2300 T7a — integer → pointer ([expr.reinterpret.cast]/5,
            // `(T*)u`, `reinterpret_cast<T*>(u)`): the executor maps the
            // integer to the address it spells (a pointer into the byte
            // heap, or null). A relabel left an integer payload under a
            // pointer type, which neither dereferences nor steps in
            // elements. Not for a pointer to member (`member_of`).
            if (target_type->kind == TypeKind::Pointer
                && !target_type->member_of && inner_is_int_strict) {
                auto cv = make_node(IrKind::Convert, n);
                cv->type = target_type;
                cv->children.push_back(std::move(inner));
                return cv;
            }
            if ((target_is_fp && inner_is_int)
                || (target_is_int && inner_is_fp)
                // #1834 — fp -> fp (`static_cast<float>(d)`,
                // `(float)d`): the Convert is where the backend rounds
                // to single precision. #2300 T5: of the SAME kind too —
                // a cast removes the extra range and precision an
                // evaluation method above 0 leaves (C 6.3.1.8/2,
                // [expr.pre]/6): `(double)(1.0 / 3)` under i386's
                // FLT_EVAL_METHOD 2 is a binary64 value.
                || (target_is_fp && inner_is_fp)
                || (target_is_int_strict && inner_is_bool_strict)
                || (target_is_bool_strict && inner_is_int_strict)) {
                // Bool ↔ Int crossings need the Convert too —
                // [conv.prom]/6 promotes `bool` to `int` with
                // `false → 0, true → 1`. Without the wrap the
                // interp would stuff a Bool payload into an Int
                // slot. CB-37.
                auto cv = make_node(IrKind::Convert, n);
                cv->type = target_type;
                cv->children.push_back(std::move(inner));
                return cv;
            }
            // Int-to-int signedness / width adjust: when target
            // and inner are both Int but differ in bit-width or
            // signedness, emit a Convert so the interp can mask
            // the int64 payload into the target's range.
            // Required for `(unsigned char)c1 < (unsigned char)c2`
            // (char_traits<char>::lt's standard "compare as
            // unsigned" idiom for bytes ≥ 0x80) — without the
            // Convert, the cast was a no-op type-restamp and the
            // comparison ran with the signed-char int64 payload.
            // An IDENTITY question (#2300 T3 review B1): the cast's
            // value has the DESTINATION type, decorations included, and
            // the executor reads the type of the VALUE it computes with
            // (a comparison's signedness, an enumeration's range
            // promotion) — restamping the IR node below does not reach
            // the value an operand read produces. So any two distinct
            // integer types get the Convert, one representation or not:
            // `static_cast<unsigned>(e)` of an `enum { a = 1 }` (stored
            // in `unsigned int`, promoting to `int`) must compare as
            // `unsigned`.
            if (target_type->kind == TypeKind::Int
                && inner->type
                && inner->type->kind == TypeKind::Int
                && inner->type != target_type) {
                auto cv = make_node(IrKind::Convert, n);
                cv->type = target_type;
                cv->children.push_back(std::move(inner));
                return cv;
            }
            // CB-127: `(bool)x` / `static_cast<bool>(x)` and the
            // same for `(int)x` / `(float)x` when `x` is class-
            // typed. Look up the class's `operator <target>`
            // conversion function and dispatch through it.
            // Without this the cast was a no-op type-restamp and
            // the destination scalar slot stored the struct's
            // raw payload (a ValueList) — which `to_int` /
            // `to_bool` flatten to 0, so `(bool)p` for a smart-
            // pointer's `operator bool()` always yielded `false`.
            // Mirrors `lower_var_decl`'s class-to-primitive path.
            // CB-157 — peel a Reference operand (`(int)y` where `y` is
            // a `const Y&` param). The conversion operator is called on
            // the referent; the reference value already carries the
            // pointer to it, so it becomes the `this` arg directly
            // (no AddrOf). Without this, `inner->type` was
            // `Reference(Struct)` (not `Struct`), the path below was
            // skipped, and the cast degraded to a no-op type-restamp —
            // stuffing the struct payload into the scalar slot.
            TypePtr inner_struct_t = inner->type;
            const bool inner_is_ref =
                inner_struct_t
                && inner_struct_t->kind == TypeKind::Reference;
            if (inner_is_ref) inner_struct_t = inner_struct_t->pointee;
            // #814 — POINTER targets belong here too. The gate used to
            // list Int / Bool / Float only, so `static_cast<char*>(obj)`
            // (and the C-style spelling) never found the class's
            // `operator char*` and degraded to the no-op type-restamp
            // below — stuffing the struct payload into a pointer slot,
            // i.e. a silent null. `is_scalar_kind` already counts
            // Pointer, and the shared pick (`pick_class_scalar_
            // conversion` since H5 r1) compares pointee identity, so
            // delegating to it both widens the gate and drops a
            // hand-rolled duplicate of it.
            if (inner_struct_t
                && inner_struct_t->kind == TypeKind::Struct
                && inner_struct_t->class_def
                && is_scalar_kind(target_type)) {
                Class* cls = inner_struct_t->class_def;
                // #2300 T7d-2a review r5 — EVERY closure, not only one
                // without the conversion: `Fn(l)`, `(Fn)l` and
                // `static_cast<Fn>(l)` of a captureless closure are its
                // conversion to a pointer to function too
                // ([expr.prim.lambda.closure]/8). Only the refusal was
                // routed here, so the cast restamped the closure: a null
                // pointer, silently. The same converter the stores use
                // (a generic closure without the `operator()<…>` traps, #1419; a non-pointer target
                // is declined to the arms below).
                if (cls->ast_back && cls->ast_back->lambda_pointer_conversion
                        != LambdaPointerConversion::NotClosure) {
                    if (IrNodePtr fp = closure_to_fn_ptr_arg(inner, target_type, n)) {
                        return fp;
                    }
                }

                // #2124 r3 — a conversion-function TEMPLATE is a
                // candidate too ([over.match.conv]/1): its
                // specialisation for the cast's type-id, deduced from
                // the type-id itself (`static_cast<long long>(s)`
                // names a type the IR one cannot). The gate used to
                // see only a concrete operator, so `static_cast<int>`
                // through `template<class T> operator T()` restamped
                // the struct: 0, silently.
                const Node* cast_tid = n.children[0].get();
                // H5 r1 — the gate asks the ONE pick the emitter asks
                // (`pick_class_scalar_conversion`): the class's AND its
                // bases' functions (`(int)d` through `B::operator int`
                // restamped the struct: 0, #1966), a conversion
                // template, and an AMBIGUOUS set too — the emitter
                // reports it instead of the silent restamp below.
                // (A `NamedCast` without a keyword is an implicit conversion, `conditional_with_converted_operands`.)
                const ConvInit init = n.kind == NodeKind::NamedCast && n.keyword_id == KeywordId::Invalid
                    ? ConvInit::Copy : ConvInit::Direct;
                const callable_select::ScalarConversionPick gate =
                    pick_class_scalar_conversion(
                        cls, target_type, /*allow_explicit=*/init == ConvInit::Direct,
                        ast_receiver_is_const(*n.children[1]),
                        conversion_source_category(inner.get(),
                                                   *n.children[1]),
                        cast_tid, n);
                if (gate.fn || gate.ambiguous) {
                    // Re-lower the operand as an LVALUE (not the
                    // to_rvalue'd `inner`) so the receiver is the
                    // referent itself (the tree-interp auto-derefs a
                    // reference operand to its referent).
                    // #1223 r3 / #1488 r2 — the pick and the emission
                    // are `apply_user_conversion`'s, the one producer
                    // of a conversion candidate set: this site used to
                    // build the `Call` by hand around the first
                    // declared member, so a const operand ran a
                    // NON-const `operator int()` ([over.match.funcs]/5)
                    // and `const S&` picked by declaration order. A
                    // cast is direct-initialisation, so `explicit`
                    // members are candidates.
                    IrNodePtr recv = lower_expr(*n.children[1]);
                    if (!recv) return placeholder(n, "cast: operand didn't lower");
                    IrNodePtr conv = apply_user_conversion(std::move(recv),
                                                           target_type, n,
                                                           init,
                                                           n.children[1].get(),
                                                           cast_tid);
                    // The user-defined conversion sequence ends in a
                    // SECOND standard conversion, from the function's
                    // result to the cast's type ([over.ics.user]/1,
                    // [expr.static.cast]/4, [dcl.init.general]/16.7):
                    // `(unsigned char)b` through `operator int()`
                    // returning -1 is 255, `(bool)b` through it is
                    // `true`, `(int)d` through `operator double()`
                    // truncates. A store applies it for a declaration
                    // or an argument of that type, but a cast has no
                    // store: the call's value went on under its own
                    // type, so `int g = (unsigned char)b;` was -1. The
                    // arithmetic crossings the scalar arms above
                    // convert, between distinct types (an enumeration
                    // and its underlying type are distinct too). A
                    // pointer result keeps its old route (a derived-
                    // to-base step there is not a value conversion).
                    TypePtr ct = conv ? conv->type : nullptr;
                    if (ct && ct->kind == TypeKind::Reference) ct = ct->pointee;
                    auto arith = [](const TypePtr& t) {
                        return t && (t->kind == TypeKind::Int
                                     || t->kind == TypeKind::Bool
                                     || t->kind == TypeKind::Float);
                    };
                    // #3243 — a POINTER result converted to `bool` is the
                    // boolean conversion ([conv.bool]): `(bool)p` through
                    // `operator int*()` is `p.operator int*() != nullptr`.
                    // It went on as the pointer value, which the bool
                    // slot read as false. A pointer to member function
                    // is a Pointer too (with `member_of`): its `Convert`
                    // to bool is the null test of its representation,
                    // as for `(bool)mfp` of a plain one.
                    const bool ptr_to_bool =
                        ct && ct->kind == TypeKind::Pointer
                        && target_type->kind == TypeKind::Bool;
                    if (conv && conv->kind != IrKind::Placeholder
                        && ((arith(ct) && arith(target_type)) || ptr_to_bool)
                        && ct != target_type) {
                        auto cv = make_node(IrKind::Convert, n);
                        cv->type = target_type;
                        cv->children.push_back(to_rvalue(std::move(conv)));
                        return cv;
                    }
                    // `static_cast<int>(c)` with `operator int&()` is a value, not the object.
                    return conv && conv->type && conv->type->kind == TypeKind::Reference
                            && target_type->kind != TypeKind::Reference
                        ? referent_value(std::move(conv)) : std::move(conv);
                }
                // w59-r3 (#1515) — `static_cast<bool>(x)` / `(bool)x`
                // is the direct-initialisation `bool t(x);`, which IS
                // the contextual conversion to bool ([conv]/4), so its
                // candidate set is `contextual_convert`'s: the class's
                // AND its bases' conversion functions ([over.match.conv],
                // [class.member.lookup]), explicit ones included. The
                // own-class matcher above never sees a base's member,
                // so `(bool)ifs` on a `basic_ifstream` (whose `explicit
                // operator bool` lives on the virtual `basic_ios` base)
                // fell to the restamp below and read the struct as
                // FALSE, silently.
                if (target_type->kind == TypeKind::Bool) {
                    IrNodePtr recv = lower_expr(*n.children[1]);
                    if (!recv) return placeholder(n, "cast: operand didn't lower");
                    IrNodePtr conv = contextual_convert(
                        std::move(recv), BuiltinOperand::Bool, "cast to bool",
                        *n.children[1]);
                    TypePtr ct = conv ? conv->type : nullptr;
                    if (ct && ct->kind == TypeKind::Reference && ct->pointee) {
                        ct = ct->pointee;
                    }
                    if (conv && (!ct || ct->kind != TypeKind::Struct)) {
                        return conv;
                    }
                }
            }
            // #494 — a CLASS target. `static_cast<C>(x)` / `(C)x`
            // direct-initialises a `C` temporary from `x`
            // ([expr.static.cast]/4), so the user-defined conversions
            // apply exactly as they do at a copy-init or by-value
            // argument site. Without this the cast fell through to the
            // type-restamp below and the SOURCE object's payload was
            // relabelled a `C`: silent wrong values wherever the two
            // layouts line up (chrono's `static_cast<sys_days>(ymd)`
            // read back as day 0 for every date).
            //
            // Both directions run, in the order `lower_var_decl` runs
            // them: the source's conversion OPERATOR first (CB-159),
            // then the target's converting CTOR (#649). Slicing to a base
            // is claimed by neither helper, so it keeps the restamp path
            // it has today.
            if (target_type->kind == TypeKind::Struct
                && target_type->class_def
                && inner_struct_t
                && inner_struct_t->kind == TypeKind::Struct
                && inner_struct_t->class_def
                && inner_struct_t->class_def != target_type->class_def) {
                const bool constructs =
                    n.keyword_id != KeywordId::ReinterpretCast
                    && n.keyword_id != KeywordId::ConstCast
                    && !callable_select::class_is_base_of(
                           target_type->class_def, inner_struct_t->class_def);
                // `static_cast<T>(e)` / `(T)e` over an operand of another
                // class, a base of T too, is `T t(e);` ([expr.static.cast]/4,
                // [expr.cast]/4): T's constructors are the candidates
                // ([over.match.ctor]), and the source's conversion
                // function takes part only through T's copy / move
                // constructor. The two helpers below ran the other way
                // round — the source's `operator T()` first (CB-159),
                // then a NON-template converting constructor — so a
                // constructor TEMPLATE (`template<class R> explicit
                // V(R&&)`) was never a candidate: `(V)o` fell through to
                // the restamp and relabelled the `O` operand a `V`
                // without running any constructor, and an exact-match
                // `X(const OX&)` lost to `OX::operator X()`. The ONE
                // `T(args)` prvalue builder the functional cast `T(e)`
                // uses (the #2024 non-class arm below) ranks them as
                // [over.match.ctor] does, so it runs first; a null answer
                // (no viable constructor, e.g. a template SFINAE'd out
                // for the operand) keeps the two helpers below.
                if (constructs) {
                    auto holder = std::make_unique<Node>();
                    holder->kind = NodeKind::ArgList;
                    holder->start_loc = n.children[1]->start_loc;
                    holder->end_loc = n.children[1]->end_loc;
                    holder->children.push_back(deep_copy(*n.children[1]));
                    const Node& args = own_synth_node(std::move(holder));
                    if (IrNodePtr built = build_class_init_prvalue(
                            n, args, target_type, /*allow_il_ctor=*/false)) {
                        return built;
                    }
                }
                // Re-lower as an LVALUE — the conversion needs the
                // subject's identity for the `this` argument, same as
                // the scalar arm above.
                IrNodePtr subject = lower_expr(*n.children[1]);
                if (!subject) {
                    return placeholder(n, "cast: operand didn't lower");
                }
                // #1069 — a named cast is DIRECT-initialisation
                // ([expr.static.cast]/4), where an `explicit`
                // conversion function IS a candidate.
                IrNodePtr conv =
                    apply_user_conversion(std::move(subject), target_type, n,
                                          ConvInit::Direct,
                                          n.children[1].get());
                // The helper returns its argument untouched when no
                // operator matched; it fired iff the result now names
                // the target class.
                if (conv && conv->type
                    && conv->type->kind == TypeKind::Struct
                    && conv->type->class_def == target_type->class_def) {
                    return conv;
                }
                // #1062 — a named / functional cast is
                // DIRECT-initialisation ([expr.static.cast]/4,
                // [expr.type.conv]/2), so an `explicit` converting ctor
                // IS a candidate here. This is the one funnel entry
                // that is not copy-init.
                if (conv
                    && maybe_convert_arg_via_ctor(conv, target_type, n,
                                                  /*bind_reference=*/false,
                                                  /*allow_class_arg=*/true,
                                                  ConvInit::Direct)) {
                    return conv;
                }
                // #2283 — neither conversion claimed the operand (one of
                // a derived class keeps the restamp below): with no viable
                // constructor of the target the cast is ill-formed, not a
                // relabel of the operand.
                if (conv && constructs) {
                    if (report_no_viable_ctor(target_type->class_def, {conv.get()},
                                              {n.children[1].get()}, n)) {
                        return placeholder(n, "cast to class: no viable "
                                              "constructor for the operand");
                    }
                }
            }
            // #2024 — a NON-class operand cast to a class:
            // `static_cast<C>(e)` is `C t(e);` ([expr.static.cast]/4)
            // and `(C)e` is that same static_cast ([expr.cast]/4) — so
            // both are the functional cast `C(e)` ([expr.type.conv]/2),
            // DIRECT-initialisation of a prvalue `C`: explicit ctors and
            // ctor-template specialisations are candidates. The restamp
            // below left the scalar where a `C` object belongs
            // ("FieldAccess parent is not a struct value"). Built by the
            // ONE `T(args)` prvalue builder `C(e)` already uses
            // (`build_class_init_prvalue` → `select_init_ctor`), over an
            // arena-owned `ArgList` holding a copy of the operand — the
            // CB-124 `(T)(e)` rewrite's precedent (lower_call.cpp). A
            // refusal is loud, never the raw scalar.
            if (target_type->kind == TypeKind::Struct
                && target_type->class_def
                && n.keyword_id != KeywordId::ReinterpretCast
                && n.keyword_id != KeywordId::ConstCast
                && inner->type
                && inner->type->kind != TypeKind::Struct
                && !(inner->type->kind == TypeKind::Reference
                     && inner->type->pointee
                     && inner->type->pointee->kind == TypeKind::Struct)) {
                auto holder = std::make_unique<Node>();
                holder->kind = NodeKind::ArgList;
                holder->start_loc = n.children[1]->start_loc;
                holder->end_loc = n.children[1]->end_loc;
                holder->children.push_back(deep_copy(*n.children[1]));
                const Node& args = own_synth_node(std::move(holder));
                if (IrNodePtr built = build_class_init_prvalue(
                        n, args, target_type, /*allow_il_ctor=*/false)) {
                    return built;
                }
                return placeholder(n, "cast to class: no viable "
                                      "constructor for the operand");
            }
            // #2300 T7c review r1 — a cast between POINTERS where a class
            // is pointed to on either side keeps its operand's own type
            // and becomes a `Convert`: a relabel of the operand node lost
            // what the operand computes, so `reinterpret_cast<char*>(
            // static_cast<B*>(&c))` restamped the `C*` as `char*` and the
            // base adjustment the inner cast needs was never made (it
            // read 0 for the offset of `B`), while `reinterpret_cast<B*>(
            // &c)` — the SAME address, [expr.reinterpret.cast]/7 — was
            // adjusted as if it were a `static_cast`. A static_cast / C-
            // style / functional cast is `int_value` 0, which base_adjust
            // stamps with the offset when the two classes are a derived
            // class and its base; a `reinterpret_cast` / `const_cast` is
            // `int_value` 5, the address unchanged (the executor
            // relabels it; base_adjust leaves it alone).
            if (inner->type && inner->type->kind == TypeKind::Pointer
                && target_type->kind == TypeKind::Pointer
                && inner->type != target_type
                && !inner->type->member_of && !target_type->member_of) {
                auto class_pointee = [](TypePtr t) -> bool {
                    return t && t->pointee && t->pointee->kind == TypeKind::Struct;
                };
                // #2300 T7d-4 — and a string literal: its node's type IS
                // its element type (`StringConst` builds the array of
                // `pointee` code units), so `(void*)"A"` restamped as
                // `void*` was a literal with no character type, built as
                // host cells instead of its static block of bytes.
                if (class_pointee(inner->type) || class_pointee(target_type)
                    || inner->kind == IrKind::StringConst) {
                    auto cv = make_node(IrKind::Convert, n);
                    cv->type = target_type;
                    cv->int_value = (n.keyword_id == KeywordId::ReinterpretCast
                                     || n.keyword_id == KeywordId::ConstCast)
                                        ? 5 : 0;
                    cv->children.push_back(std::move(inner));
                    return cv;
                }
            }
            inner->type = target_type;
            return inner;
        }
        case NodeKind::ReflectionExpr: {
            // C1 Tier 1+. `^^X` produces a `std::meta::info`
            // prvalue. The runtime payload is the
            // `^^X`-site's id in the SymbolTable's reflection
            // registry (set by `fold_reflection_operator`,
            // stashed on `n.int_value`). At AST-fold time,
            // metafunctions still read identity from
            // `n.resolved_decl` directly; the id is consulted
            // only when a metafunction's argument is a non-
            // literal info (variable / function-result info).
            //
            // `info` is a class with a single `int id_` field and a
            // cpplet-internal `explicit info(int)` (std/meta), so the
            // prvalue is that construction: DIRECT-initialisation
            // from the id. An int-typed IntConst in its place held
            // only while every consumer was the var-decl-from-prvalue
            // path (which stores the int into the single slot) or a
            // BUILT-IN `==` over two such ints; a class operand —
            // `info::operator==(const info&)`, a `f(std::meta::info)`
            // parameter — needs a class value, and copy-initialising
            // one from the int finds only the explicit ctor ("no
            // viable conversion"). Without <meta> there is no class
            // to build and the IntConst stays.
            auto out = make_node(IrKind::IntConst, n);
            out->int_value = n.int_value;
            out->type = module_->types.int_t(::target::IntKind::Int);
            if (TypePtr info_t = reflection_info_type()) {
                // On success `out` IS the construction; on a refusal
                // it is left the IntConst it was.
                maybe_convert_arg_via_ctor(out, info_t, n,
                                           /*bind_reference=*/false,
                                           /*allow_class_arg=*/false,
                                           ConvInit::Direct);
            }
            return out;
        }
        case NodeKind::ThisExpr: {    // `this` inside a method body resolves to the
            // synthetic `this` parameter (a `Pointer(Struct(C))`
            // local set up by `collect_one_function`).
            // #2300 T7d-4 review r2 — a lambda's `this`: the capture it
            // reads (bind_capture_types) — its value (`[this]`), or the
            // captured copy's address (`[*this]`), built here, never
            // through an operator lookup.
            if (!n.children.empty() && n.children[0]) {
                IrNodePtr cap = lower_expr(*n.children[0]);
                if (!cap || cap->kind == IrKind::Placeholder) return cap;
                if (n.int_value == 1) {
                    if (!cap->type) return placeholder(n, "this: [*this] capture untyped");
                    auto addr = make_node(IrKind::UnaryOp, n);
                    addr->un_op = UnOp::AddrOf;
                    addr->type = module_->types.pointer_to(cap->type);
                    addr->children.push_back(std::move(cap));
                    return addr;
                }
                return to_rvalue(std::move(cap));
            }
            if (!this_var_) return placeholder(n, "this outside a method");
            auto out = make_node(IrKind::VarRef, n);
            out->var_ref = this_var_;
            out->type = this_var_->type;
            // #2300 T7d-4 review r1 B3 — `this` is a PRVALUE ([expr.prim.
            // this]/2): the VALUE of the hidden parameter, never the
            // parameter object. A reference binds a materialised temporary
            // holding the pointer ([dcl.init.ref]/5.3) — `make_unique<M>(
            // this)`'s `S*&&` bound the parameter itself, and a write
            // through it (`p = nullptr`) changed `this` for the rest of the
            // member function. The same in an NSDMI (`this` = the object
            // under construction) and a member coroutine's body; a lambda's
            // `this` is the captured pointer's value (bind_capture_types).
            return to_rvalue(std::move(out));
        }
        case NodeKind::BinaryOp:
            return lower_binary_op(n);
        case NodeKind::UnaryOp:
        case NodeKind::PostfixUnaryOp:
            return lower_unary_op(n);
        case NodeKind::CallExpr: {
            if (n.children.size() == 3 && n.children[2]
                && n.children[2]->kind == NodeKind::Block
                && names_temporaries(n.children[2]->text))
                return lower_suspended_call(n);
            auto call = lower_call_expr(n);
            if (n.constant_evaluated && call) mark_constant_evaluated(*call);
            return call;
        }
        case NodeKind::MemberAccess:
            return lower_member_access(n);
        case NodeKind::SubscriptExpr:
            return lower_subscript_expr(n);
        case NodeKind::TypeidExpr:
            return lower_typeid_expr(n);
        case NodeKind::NewExpr:
            return lower_new_expr(n);
        case NodeKind::DeleteExpr:
            return lower_delete_expr(n);
        case NodeKind::ParenExpr:
            if (!n.children.empty() && n.children[0]) {
                return lower_expr(*n.children[0]);
            }
            return placeholder(n, "empty paren-expr");
        case NodeKind::LambdaExpr: {
            // `lower_lambdas` synthesizes a closure class for each
            // LambdaExpr and tags the expr with the class name in
            // `n.text`. The lambda value itself is a prvalue
            // construction of that class — fields are filled from
            // the capture list. For an empty `[]` capture this is
            // a default-construct. Captures by-value / by-ref are
            // not yet plumbed here.
            if (n.text.empty()) {
                return placeholder(n, "lambda: no synth class");
            }
            LookupRequest req;
            req.path = {n.text};
            req.from_scope = current_scope_
                ? current_scope_ : const_cast<Scope*>(&st_.root());
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st_, req);
            if (!res.found_any() || res.is_ambiguous
                || res.candidates.size() != 1) {
                return placeholder(n, "lambda: closure class not found");
            }
            const Declaration* d = res.candidates.front();
            if (!d || !d->ast_node) {
                return placeholder(n, "lambda: closure decl missing");
            }
            auto cls_it = class_ast_to_ir_.find(NodeKey{d->ast_node});
            if (cls_it == class_ast_to_ir_.end()) {
                return placeholder(n, "lambda: closure IR not built");
            }
            Class* cls = cls_it->second;
            // docs/design/on-use-units.md — instantiating the lambda-
            // EXPRESSION instantiates the lambda's body, whether or not
            // the closure is ever invoked.
            note_use(current_unit(), UnitKey::closure(cls));
            TypePtr ct = module_->types.struct_of(cls);
            auto out = make_node(IrKind::Construct, n);
            out->class_ref = cls;
            out->type = ct;
            // Pass capture values aligned with the closure's
            // own-field order. The CaptureList sits at
            // `n.children[0]`; `bind_capture_types` laid out one
            // field per capture entry in the same order. For
            // `[this]`, the corresponding value is the enclosing
            // method's `this` pointer (a VarRef on `this_var_`);
            // for `[x]` value capture, the outer variable's
            // rvalue. By-reference (`[&x]`) and init captures
            // (`[v = expr]`) aren't routed yet.
            const Node* cap_list = (n.children.empty()
                                      || !n.children[0])
                ? nullptr : n.children[0].get();
            if (cap_list
                && cap_list->kind == NodeKind::CaptureList) {
                // #1988 — a `[=]` capture-default: its by-copy simple
                // captures are the IMPLICIT ones, and cpplet may capture
                // an entity that is not odr-used (named only in an
                // unevaluated operand), so the deleted-copy report stays
                // off for every one of them (`own_into`).
                const bool default_copy_captures =
                    cap_list->punct_id == PunctuatorId::Assign;
                const std::size_t own_field_count = [&]{
                    std::size_t k = 0;
                    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                        if (i < cls->field_origin.size()
                            && cls->field_origin[i] != cls) continue;
                        ++k;
                    }
                    return k;
                }();
                out->children.reserve(own_field_count);
                // The closure field a capture value initialises, by
                // position: the i-th own field pairs with the i-th
                // filled `Construct` child (`bind_capture_types` laid
                // the fields out in capture order). Both the by-ref
                // `Reference` test below and the #1045 ownership
                // funnel read it; it used to be open-coded twice.
                auto own_field_at =
                    [&](std::size_t idx) -> const std::remove_reference_t<decltype(cls->fields[0])>* {
                    std::size_t k = 0;
                    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                        if (i < cls->field_origin.size()
                            && cls->field_origin[i] != cls) continue;
                        if (k == idx) return &cls->fields[i];
                        ++k;
                    }
                    return nullptr;
                };
                auto own_field_type_at = [&](std::size_t idx) -> TypePtr {
                    const auto* const field = own_field_at(idx);
                    return field ? field->type : nullptr;
                };
                // #1045 — the capture half of D2 (docs/design/
                // by-value-param-ownership.md). The closure object is
                // an AGGREGATE `Construct` and a capture value is a
                // FIELD value, not a parameter (#1004: never
                // `pass_arg`), so a by-value capture of a
                // `passed_by_address` class goes through
                // `own_aggregate_element`: copy/move-CONSTRUCTED into
                // the field, never a bitwise image of a live object
                // the enclosing scope keeps owning (closure and outer
                // variable then free the same heap — the
                // use-after-free `CPPLET_HEAP_POISON=1` catches).
                // `src` carries the value category: a capture NAME is
                // an lvalue (copy), an init-capture's initialiser
                // answers for itself (`[y = std::move(x)]` moves,
                // `[t = T{1}]` elides). Non-class fields, reference
                // fields and bitwise-copied classes pass straight
                // through to `to_rvalue`.
                // #2300 T7d-2b review r2 — an ARRAY captured by copy
                // initialises its field element by element
                // ([expr.prim.lambda.capture]/15): an array aggregate
                // `Construct` of the owned elements, each a class
                // element copy-constructed into its slot (`own_
                // aggregate_element`) or a scalar read — never a bitwise
                // image of the outer array (Q8 refused `[arr]` of a
                // polymorphic `E arr[2]`).
                std::function<IrNodePtr(const std::function<IrNodePtr()>&, TypePtr,
                                        const Node&)>
                    own_array_elements;
                own_array_elements = [&](const std::function<IrNodePtr()>& place,
                                         TypePtr t, const Node& src) -> IrNodePtr {
                    if (!t || t->kind != TypeKind::Array)
                        return own_aggregate_element(place(), t, src, /*direct_init=*/true);
                    auto agg = make_node(IrKind::Construct, n);
                    agg->type = t;
                    TypePtr idx_t = module_->types.int_t(::target::IntKind::Int);
                    for (std::uint32_t i = 0; i < t->array.size; ++i) {
                        auto elem_place = [&, i]() -> IrNodePtr {
                            auto sub = make_node(IrKind::Subscript, n);
                            sub->type = t->array.elem;
                            sub->children.push_back(place());
                            auto k = make_node(IrKind::IntConst, n);
                            k->int_value = static_cast<std::int64_t>(i);
                            k->type = idx_t;
                            sub->children.push_back(std::move(k));
                            return sub;
                        };
                        agg->children.push_back(
                            own_array_elements(elem_place, t->array.elem, src));
                    }
                    return agg;
                };
                // Every element type: a scalar array's field used to be
                // handed the DECAYED outer array (`&arr[0]`) and the
                // executor refused it ("a non-array value encoded as an
                // array object", pre-existing for `[n]` of `int n[3]`).
                auto array_needs_elements = [&](TypePtr t) {
                    return t && t->kind == TypeKind::Array && t->array.size > 0;
                };
                auto own_capture_value =
                    [&](IrNodePtr v, const Node& src, bool direct_init = true) -> IrNodePtr {
                    TypePtr ft = own_field_type_at(out->children.size());
                    // #3134 — an array captured by copy is copied element
                    // by element ([expr.prim.lambda.capture]/15) from
                    // whatever glvalue the capture's name denotes here: the
                    // variable itself, a REFERENCE to an array (/10: the
                    // field has the referenced array type — `const char
                    // (&r)[6] = "hello"; [r]{…}`), or, inside an enclosing
                    // lambda, that closure's own array or reference field
                    // (`[r]{ [r]{…} }`, `[&]{ [r]{…} }`). Each element
                    // reads a fresh clone of that lvalue chain. Handed to
                    // `own_aggregate_element` instead, the field got the
                    // decayed `&r[0]` and the executor refused it ("a char*
                    // value stored into an array object"). Only a chain of
                    // names, member accesses and dereferences is re-read
                    // per element — what a capture's source lowers to.
                    std::function<bool(const IrNode&)> pure_lvalue_chain =
                        [&](const IrNode& x) -> bool {
                        if (x.kind != IrKind::VarRef && x.kind != IrKind::FieldAccess
                            && x.kind != IrKind::LValueToRValue
                            && !(x.kind == IrKind::UnaryOp && x.un_op == UnOp::Deref))
                            return false;
                        for (const auto& c : x.children)
                            if (!c || !pure_lvalue_chain(*c)) return false;
                        return true;
                    };
                    const bool array_glvalue = v && v->type && array_needs_elements(ft)
                        && (v->type == ft
                            || (v->type->kind == TypeKind::Reference
                                && v->type->pointee == ft));
                    if (array_glvalue && v->kind != IrKind::LValueToRValue
                        && pure_lvalue_chain(*v)) {
                        const IrNode& source_lvalue = *v;
                        auto place = [&]() -> IrNodePtr {
                            return clone_lvalue_ir(source_lvalue, n);
                        };
                        return own_array_elements(place, ft, src);
                    }
                    return own_aggregate_element(std::move(v), ft, src, direct_init);
                };
                // #1283 C2 (b) — the closure `Field` declaration route.
                // A by-ref capture has no `ReferenceType` node of its
                // own: `cap.is_pack` IS the `&` (the per-kind flag
                // overload, CLAUDE.md), so that is where the bit comes
                // from. When the field did not lower, the two by-ref
                // arms below used to fall to `own_capture_value` — a
                // by-VALUE copy into a field the lambda then writes
                // through, so the enclosing variable never sees the
                // write (#1283 measured `lambda_capture_nested_class_
                // type_template` go 42 -> 50 with no message). Refuse
                // instead. Exempt an uninstantiated primary's body,
                // where nothing is expected to lower — the same ground
                // the `CPPLET_DBG_UNTYPED` census calls `PrimaryBody`,
                // computed once for the whole capture list.
                const bool in_primary_body =
                    current_fn_ && current_fn_->ast_back
                    && tree_has_dependent_name_ref(*current_fn_->ast_back);
                auto refuse_unlowered_capture =
                    [&](const Node& cap_src) -> IrNodePtr {
                    if (in_primary_body) return nullptr;
                    return refuse_unlowered_reference(
                        *this, /*declared_reference=*/true, nullptr,
                        std::string("captured ")
                            + std::string(spell_ast_expr(cap_src)) + "&",
                        cap_src);
                };
                std::size_t filled = 0;
                for (const auto& cap_ptr : cap_list->children) {
                    if (!cap_ptr) continue;
                    const Node& cap = *cap_ptr;
                    if (filled >= own_field_count) break;
                    // A pack without elements (`walk_lambda_with_packs`).
                    if (cap.punct_id == PunctuatorId::Ellipsis && cap.children.empty()) continue;
                    if (cap.keyword_id == KeywordId::This) {
                        // Outer this — emit a VarRef rvalue on
                        // the current method's `this_var_`. If
                        // we're not inside a method, leave the
                        // slot null (Construct uses default-init).
                        // `[*this]` (cap.is_pack true) wants the
                        // OBJECT, not the pointer; we deref the
                        // outer-this pointer to land on the
                        // value.
                        // Nested-lambda case: when the enclosing
                        // method's `this` is itself a closure
                        // (`this_var_` points at an outer
                        // closure class that has its own
                        // `__this` field), forward THAT field —
                        // the user-visible "outer this" lives
                        // there, not in the closure pointer
                        // itself. Without this, an inner
                        // `[this]` capture inside a
                        // `[this]`-capturing lambda would
                        // receive the outer closure pointer
                        // (`__lambda_X*`) which doesn't match
                        // the inner closure's `__this` field
                        // type (`EnclosingClass*`).
                        if (this_var_ && this_var_->type
                            && this_var_->type->kind == TypeKind::Pointer
                            && this_var_->type->pointee
                            && this_var_->type->pointee->kind
                                 == TypeKind::Struct
                            && this_var_->type->pointee->class_def) {
                            Class* cur_cls =
                                this_var_->type->pointee->class_def;
                            std::size_t this_field_idx = SIZE_MAX;
                            for (std::size_t i = 0;
                                 i < cur_cls->fields.size(); ++i) {
                                if (i < cur_cls->field_origin.size()
                                    && cur_cls->field_origin[i]
                                         != cur_cls) continue;
                                if (cur_cls->fields[i].name == "__this") {
                                    this_field_idx = i;
                                    break;
                                }
                            }
                            if (this_field_idx != SIZE_MAX) {
                                auto self_ref = make_node(IrKind::VarRef, n);
                                self_ref->var_ref = this_var_;
                                self_ref->type = this_var_->type;
                                auto deref = make_node(IrKind::UnaryOp, n);
                                deref->un_op = UnOp::Deref;
                                deref->type = this_var_->type->pointee;
                                deref->children.push_back(
                                    to_rvalue(std::move(self_ref)));
                                auto fa = make_node(IrKind::FieldAccess, n);
                                fa->class_ref = cur_cls;
                                fa->field_index =
                                    static_cast<std::uint32_t>(
                                        this_field_idx);
                                fa->type =
                                    cur_cls->fields[this_field_idx].type;
                                fa->children.push_back(std::move(deref));
                                // #2496 — the outer closure's `__this`
                                // is the enclosing object's ADDRESS
                                // (it captured `[this]`) or its COPY
                                // (`[*this]`); `this` inside it names
                                // that copy. An inner `[this]` takes
                                // the pointer (the copy's address); an
                                // inner `[*this]` copy-constructs the
                                // object it designates, like the
                                // non-nested arm below.
                                const TypePtr outer_t = fa->type;
                                const bool outer_holds_object =
                                    outer_t && outer_t->kind == TypeKind::Struct;
                                if (cap.is_pack) {
                                    IrNodePtr obj = std::move(fa);
                                    if (!outer_holds_object && outer_t
                                        && outer_t->kind == TypeKind::Pointer
                                        && outer_t->pointee) {
                                        auto d = make_node(IrKind::UnaryOp, n);
                                        d->un_op = UnOp::Deref;
                                        d->type = outer_t->pointee;
                                        d->children.push_back(
                                            to_rvalue(std::move(obj)));
                                        obj = std::move(d);
                                    }
                                    out->children.push_back(
                                        own_into(std::move(obj),
                                                 own_field_type_at(
                                                     out->children.size()),
                                                 cap,
                                                 ConsumerKind::AggregateElement,
                                                 SlotPolicy::ConsumerOwns,
                                                 InitCategory::Lvalue, /*into=*/nullptr, /*direct_init=*/true)
                                            .as_value(*this, cap));
                                } else if (outer_holds_object) {
                                    auto addr = make_node(IrKind::UnaryOp, n);
                                    addr->un_op = UnOp::AddrOf;
                                    addr->type = module_->types.pointer_to(outer_t);
                                    addr->children.push_back(std::move(fa));
                                    out->children.push_back(std::move(addr));
                                } else {
                                    out->children.push_back(
                                        to_rvalue(std::move(fa)));
                                }
                                ++filled;
                                continue;
                            }
                        }
                        if (this_var_) {
                            auto vr = make_node(IrKind::VarRef, n);
                            vr->var_ref = this_var_;
                            vr->type = this_var_->type;
                            if (cap.is_pack
                                && this_var_->type
                                && this_var_->type->kind
                                     == TypeKind::Pointer
                                && this_var_->type->pointee) {
                                // `[*this]` — store the object
                                // by value. Deref the outer-this
                                // pointer so the construct arg is
                                // the lvalue object `*this`.
                                // #2496 — the member is DIRECT-
                                // initialised from it
                                // ([expr.prim.lambda.capture]/15):
                                // the class's copy constructor runs
                                // once, through the element funnel,
                                // as for a by-copy local capture.
                                // `to_rvalue` stored a bitwise image
                                // (no copy ctor, a self-pointer left
                                // naming the original). The category
                                // is stated: `*this` is an lvalue,
                                // and the capture node classifies as
                                // nothing.
                                auto deref = make_node(IrKind::UnaryOp, n);
                                deref->un_op = UnOp::Deref;
                                deref->type = this_var_->type->pointee;
                                deref->children.push_back(
                                    to_rvalue(std::move(vr)));
                                out->children.push_back(
                                    own_into(std::move(deref),
                                             own_field_type_at(
                                                 out->children.size()),
                                             cap,
                                             ConsumerKind::AggregateElement,
                                             SlotPolicy::ConsumerOwns,
                                             InitCategory::Lvalue, /*into=*/nullptr, /*direct_init=*/true)
                                        .as_value(*this, cap));
                            } else {
                                out->children.push_back(
                                    to_rvalue(std::move(vr)));
                            }
                        } else {
                            out->children.push_back(nullptr);
                        }
                        ++filled;
                        continue;
                    }
                    if (cap.children.empty()) continue;
                    const Node& cap_name = *cap.children[0];
                    if (cap_name.kind != NodeKind::NameRef) continue;
                    // Init-capture `[v = expr]` / `[&v = expr]`
                    // — lower the expr. For by-ref init the
                    // closure field is a Reference; we need to
                    // bind to the expr's lvalue rather than
                    // rvalue-load it.
                    if (cap.children.size() >= 2 && cap.children[1]) {
                        // `[v = {1, 2}]` is a `std::initializer_list`.
                        if (IrNodePtr list = lower_list_element(
                                *cap.children[1], own_field_type_at(out->children.size()))) {
                            out->children.push_back(std::move(list));
                            ++filled;
                            continue;
                        }
                        IrNodePtr init_ir = lower_expr(*cap.children[1]);
                        if (cap.is_pack) {
                            TypePtr ref_t =
                                own_field_type_at(out->children.size());
                            if (ref_t
                                && ref_t->kind == TypeKind::Reference) {
                                out->children.push_back(
                                    bind_ref(std::move(init_ir),
                                              ref_t, n, RefBind::Initialise,
                                              own_field_at(out->children.size())->type_ast));
                                ++filled;
                                continue;
                            }
                            // #1283 C2 (b) — see `refuse_unlowered_
                            // capture`: a by-ref init-capture whose
                            // field type did not lower is refused, not
                            // copied.
                            if (!ref_t) {
                                if (IrNodePtr refusal =
                                        refuse_unlowered_capture(cap_name)) {
                                    out->children.push_back(
                                        std::move(refusal));
                                    ++filled;
                                    continue;
                                }
                            }
                        }
                        // #1045 — the initialiser's own value category
                        // decides copy vs move vs elision.
                        out->children.push_back(
                            own_capture_value(std::move(init_ir),
                                              *cap.children[1], !cap.is_init_assign));
                        ++filled;
                        continue;
                    }
                    // Plain by-value `[x]` or by-ref `[&x]`
                    // capture. Lookup the OUTER `x` directly —
                    // `cap_name`'s `resolved_decl` was pinned at
                    // the closure's own field (the lambda's body
                    // scope shadows the outer name with the
                    // field), so we can't rely on
                    // `lower_expr(cap_name)` here. Walk the scope
                    // chain starting at the lambda's enclosing
                    // scope and pick the first Variable
                    // declaration in our var_map.
                    //
                    // Nested-lambda twist: when this lambda is
                    // being constructed inside another lambda's
                    // `operator()`, the outer's locals don't
                    // exist anymore — only the outer closure's
                    // fields do. We synthesize `this->field` as
                    // the source instead of `VarRef(outer_var)`.
                    if (current_scope_) {
                        IrNodePtr src_lvalue;
                        TypePtr src_type = nullptr;
                        for (Scope* s = current_scope_; s != nullptr;
                             s = s->parent) {
                            const auto* decls = s->find_direct(cap_name.text);
                            if (!decls) continue;
                            bool stopped = false;
                            for (Declaration* dd : *decls) {
                                if (dd->kind != DeclKind::Variable) continue;
                                if (dd->owning_scope
                                    && dd->owning_scope->kind
                                         == ScopeKind::Class) {
                                    // Found in an enclosing
                                    // closure class — read the
                                    // field through `this`. Only
                                    // applies when `this_var_`
                                    // points at this very class.
                                    if (!this_var_ || !this_var_->type
                                        || this_var_->type->kind
                                             != TypeKind::Pointer
                                        || !this_var_->type->pointee
                                        || this_var_->type->pointee->kind
                                             != TypeKind::Struct) continue;
                                    Class* this_cls =
                                        this_var_->type->pointee->class_def;
                                    if (!this_cls) continue;
                                    // Confirm `this_cls` corresponds
                                    // to the class scope holding
                                    // this declaration.
                                    auto cit = class_ast_to_ir_.find(NodeKey{dd->owning_scope->ast_node});
                                    if (cit == class_ast_to_ir_.end()
                                        || cit->second != this_cls) continue;
                                    // Find the field index by name.
                                    std::size_t fidx = SIZE_MAX;
                                    TypePtr ftype = nullptr;
                                    for (std::size_t i = 0;
                                         i < this_cls->fields.size(); ++i) {
                                        if (i < this_cls->field_origin.size()
                                            && this_cls->field_origin[i]
                                                 != this_cls) continue;
                                        if (this_cls->fields[i].name
                                              == cap_name.text) {
                                            fidx = i;
                                            ftype = this_cls->fields[i].type;
                                            break;
                                        }
                                    }
                                    if (fidx == SIZE_MAX) continue;
                                    auto self_ref = make_node(IrKind::VarRef, n);
                                    self_ref->var_ref = this_var_;
                                    self_ref->type = this_var_->type;
                                    auto deref = make_node(IrKind::UnaryOp, n);
                                    deref->un_op = UnOp::Deref;
                                    deref->type = this_var_->type->pointee;
                                    deref->children.push_back(
                                        to_rvalue(std::move(self_ref)));
                                    auto fa = make_node(IrKind::FieldAccess, n);
                                    fa->class_ref = this_cls;
                                    fa->field_index =
                                        static_cast<std::uint32_t>(fidx);
                                    fa->type = ftype;
                                    fa->children.push_back(std::move(deref));
                                    src_lvalue = std::move(fa);
                                    src_type = ftype;
                                    stopped = true;
                                    break;
                                }
                                auto it = var_map_.find(dd);
                                if (it != var_map_.end()) {
                                    Variable* outer_var = it->second;
                                    auto vr = make_node(IrKind::VarRef, n);
                                    vr->var_ref = outer_var;
                                    vr->type = outer_var->type;
                                    src_lvalue = std::move(vr);
                                    src_type = outer_var->type;
                                    stopped = true;
                                    break;
                                }
                            }
                            if (stopped) break;
                        }
                        if (src_lvalue) {
                            IrNodePtr vr = std::move(src_lvalue);
                            // By-ref capture (`[&x]`) — bind the
                            // closure's reference field to the
                            // outer variable's storage. `bind_ref`
                            // takes the lvalue's address and types
                            // it as the field's Reference type.
                            if (cap.is_pack) {
                                // The matching field's type lives
                                // on the IR Class, found by
                                // position — the i-th own-field
                                // matches the i-th non-`this`
                                // capture in order.
                                TypePtr ref_t =
                                    own_field_type_at(
                                        out->children.size());
                                IrNodePtr unlowered =
                                    ref_t ? nullptr
                                          : refuse_unlowered_capture(
                                                cap_name);
                                if (ref_t
                                    && ref_t->kind
                                         == TypeKind::Reference) {
                                    out->children.push_back(
                                        bind_ref(std::move(vr),
                                                  ref_t, n, RefBind::Initialise,
                                                  /*by-ref capture: the
                                                    entity's own type, no
                                                    spelled one*/ nullptr));
                                } else if (unlowered) {
                                    // #1283 C2 (b) — a by-ref capture
                                    // whose field type did not lower
                                    // is refused, never copied.
                                    out->children.push_back(
                                        std::move(unlowered));
                                } else {
                                    out->children.push_back(
                                        own_capture_value(std::move(vr),
                                                          cap_name));
                                }
                                ++filled;
                                continue;
                            }
                            // #1045 — `[x]` of an owning class:
                            // `cap_name` is a NameRef, so the funnel
                            // reads an lvalue and copy-constructs.
                            // #1988 — under a `[=]` capture-default a
                            // by-copy simple capture is an IMPLICIT one
                            // ([expr.prim.lambda.capture]/2 forbids
                            // `[=, x]`), and cpplet may have captured it
                            // although it is not odr-used: no deleted-
                            // copy report for any of them.
                            if (default_copy_captures)
                                ++implicit_copy_capture_depth_;
                            IrNodePtr capv = own_capture_value(
                                std::move(vr), cap_name);
                            if (default_copy_captures)
                                --implicit_copy_capture_depth_;
                            out->children.push_back(std::move(capv));
                            ++filled;
                            continue;
                        }
                    }
                    // #1976 — a by-name capture whose entity no
                    // enclosing variable provides: loud. It used to
                    // leave the slot null (a silently default-
                    // initialised field — for a reference capture a
                    // garbage read of the NEXT field).
                    out->children.push_back(placeholder(
                        cap_name, "closure capture '"
                                  + std::string(cap_name.text)
                                  + "': no enclosing variable"));
                    ++filled;
                }
            }
            return out;
        }
        case NodeKind::ThrowExpr: {
            // [expr.throw]/1: a throw-expression IS an expression, of
            // type void. It lowers to the same structural IrKind::Throw
            // a `throw expr;` statement does — the backend contract for
            // exceptions is Try/Catch/Throw nodes plus cleanup vectors,
            // so a throw in expression position must not become some
            // interpreter-private construct. #568 stage C.
            auto out = lower_throw(n);
            out->type = module_->types.void_t();
            return out;
        }
        case NodeKind::TernaryExpr: {
            if (n.children.size() < 3) {
                return placeholder(n, "ternary missing operand");
            }
            if (NodePtr converted = with_converted_arm(n)) return lower_expr(own_synth_node(std::move(converted)));
            if (NodePtr converted = conditional_with_converted_operands(n, st_, current_scope_))
                return lower_expr(own_synth_node(std::move(converted)));
            // [expr.cond]/2: if exactly one arm is a throw-expression,
            // the conditional's type is the OTHER arm's — the throw arm
            // contributes no value and never completes normally. Note
            // this asks the AST, not the lowered node, because the
            // throw's own IR type is void either way.
            const bool then_throws =
                n.children[1] && n.children[1]->kind == NodeKind::ThrowExpr;
            const bool else_throws =
                n.children[2] && n.children[2]->kind == NodeKind::ThrowExpr;
            // [expr.cond]/1 — the condition is CONTEXTUALLY converted
            // to bool, exactly like `if` / `while` / `!`. #939: this
            // was the one contextual-conversion site that never called
            // the helper (its own doc comment claims "ternary cond"),
            // so `p ? a : b` on a `unique_ptr` / `optional` / any class
            // with `operator bool` handed the raw struct to the
            // interpreter's `to_bool`, which reads it as FALSE. Silent:
            // the wrong arm is a perfectly good value.
            // #2159 — through the one contextual conversion, so any
            // conversion function (not only `operator bool`) applies.
            auto cond = contextual_convert(
                to_rvalue(lower_expr(*n.children[0])), BuiltinOperand::Bool,
                "condition of `?:`", *n.children[0]);
            // Lower the arms without to_rvalue first so we can detect
            // the glvalue-glvalue shape ([expr.cond]/4-9) — when both
            // arms are lvalues of the same lowered type, the ternary
            // itself is an lvalue and yields a reference to the chosen
            // operand. Required so `a < b ? a : b` inside
            // `const T& min(const T& a, const T& b)` returns a
            // reference to ONE OF the caller's arguments, not a
            // dangling AddrOf-of-Materialize temp inside the callee.
            // Nested glvalue-ternaries also count as glvalue arms.
            auto then_lv = lower_expr(*n.children[1]);
            auto else_lv = lower_expr(*n.children[2]);
            const IrNode* const then_written = then_lv.get();
            const IrNode* const else_written = else_lv.get();
            // w21 — [expr.cond]/4.3: when exactly one operand has class
            // type `T` and the other a NON-class type `S`, an implicit
            // conversion sequence is attempted in BOTH directions: the
            // scalar operand to a prvalue `T` (copy-initialisation —
            // NON-explicit converting constructors, [over.match.copy])
            // and the class operand to `S` after [conv.lval] /
            // [conv.array] (NON-explicit conversion functions,
            // [over.match.conv]). Both formable is ill-formed ("the
            // conditional expression is ambiguous"), exactly one is
            // applied, neither leaves the arms as they were. Both legs
            // are asked SILENTLY first: the constructor leg through
            // `convert_arg_via_ctor`'s probe mode (no #1062 report, no
            // template instantiation), the conversion-function leg
            // through `pick_builtin_operand_conversion`, the class-
            // operand rule the built-in operators already use. Before
            // this nothing converted either arm: the funnel copied the
            // class arm next to a raw scalar (`c ? std::move(p) :
            // nullptr` over a move-only class was a loud "no callable
            // copy constructor", `k ? w : 5` bound a struct as an int).
            if (!then_throws && !else_throws && then_lv && else_lv
                && then_lv->type && else_lv->type) {
                const auto class_of = [](TypePtr t) -> TypePtr {
                    if (t && t->kind == TypeKind::Reference) t = t->pointee;
                    return t && t->kind == TypeKind::Struct && t->class_def
                               ? t : nullptr;
                };
                TypePtr tc = class_of(then_lv->type);
                TypePtr ec = class_of(else_lv->type);
                if ((tc != nullptr) != (ec != nullptr)) {
                    const bool cls_then = tc != nullptr;
                    IrNodePtr& cls_arm = cls_then ? then_lv : else_lv;
                    IrNodePtr& sc_arm = cls_then ? else_lv : then_lv;
                    const Node& cls_ast = *n.children[cls_then ? 1 : 2];
                    const Node& sc_ast = *n.children[cls_then ? 2 : 1];
                    TypePtr cls_t = cls_then ? tc : ec;
                    // `S`: the scalar operand's type after [conv.lval]
                    // and [conv.array].
                    TypePtr sc_t = sc_arm->type;
                    if (sc_t->kind == TypeKind::Reference && sc_t->pointee)
                        sc_t = sc_t->pointee;
                    if (sc_t->kind == TypeKind::Array && sc_t->array.elem)
                        sc_t = module_->types.pointer_to(sc_t->array.elem);
                    IrNodePtr pointer = sc_t->kind == TypeKind::Pointer
                        ? closure_to_fn_ptr_arg(cls_arm, sc_t, cls_ast) : nullptr;
                    if (pointer) {
                        cls_arm = std::move(pointer);
                    } else if (sc_t->kind != TypeKind::Void) {
                        CtorProbe ctor_leg = CtorProbe::NotFormable;
                        convert_arg_via_ctor(sc_arm, cls_t, nullptr, sc_ast,
                                             ConvInit::Copy, nullptr,
                                             InitCategory::AsWritten,
                                             &ctor_leg);
                        // The conversion-function leg: the class's
                        // non-explicit, object-viable scalar conversion
                        // `via`, then a standard conversion `via` -> `S`.
                        // w21 r5 — that step is asked of the AST
                        // (`standard_conversion_between`, the predicate
                        // the ctor leg's probe shares): the IR types an
                        // enum as Int, and `operator int` never reaches
                        // an ENUM operand (int -> E is not implicit).
                        // `pick_builtin_operand_conversion` returns null
                        // for two distinct candidate targets with no
                        // exact match — that leg then reads "not
                        // formed" (the pre-w21 behaviour).
                        StdConv conv_leg = StdConv::No;
                        TypePtr via = nullptr, converted = sc_t;   // what the class operand becomes
                        if (is_scalar_kind(sc_t)) {
                            const bool src_const =
                                ast_receiver_is_const(cls_ast);
                            via = pick_builtin_operand_conversion(
                                cls_t->class_def, sc_t,
                                /*allow_explicit=*/false, nullptr,
                                src_const);
                            const int cls_cat = conversion_source_category(
                                cls_arm.get(), cls_ast);
                            Function* conv_fn = via
                                ? pick_class_scalar_conversion(
                                      cls_t->class_def, via,
                                      /*allow_explicit=*/false, src_const,
                                      cls_cat, nullptr, cls_ast).fn
                                : nullptr;
                            if (!via) {
                                // H5 r1 — no non-template destination:
                                // the one pick, which also sees a
                                // conversion-function TEMPLATE deduced
                                // for the other arm's type ([temp.
                                // deduct.conv]; `c ? 7 : Q{}` with
                                // `template<class T> operator T()`
                                // stored the raw `Q`: 0, #2022).
                                const callable_select::ScalarConversionPick
                                    tp = pick_class_scalar_conversion(
                                        cls_t->class_def, sc_t,
                                        /*allow_explicit=*/false, src_const,
                                        cls_cat, nullptr, cls_ast);
                                if (tp.fn && tp.fn->return_type) {
                                    conv_fn = tp.fn;
                                    via = tp.fn->return_type;
                                    if (via->kind == TypeKind::Reference
                                        && via->pointee) {
                                        via = via->pointee;
                                    }
                                }
                            }
                            if (via) {
                                conv_leg = standard_conversion_between(
                                    ast_type_scalar_category(
                                        conv_fn ? conv_fn->ret_type_ast
                                                : nullptr,
                                        via),
                                    via,
                                    ast_operand_scalar_category(sc_ast,
                                                                *sc_arm),
                                    sc_t);
                            }
                            // No constructor leg: [expr.cond]/4.3 forms
                            // nothing (or, Unknown, only this leg can),
                            // the operands stay as they are and /6 hands
                            // them to overload resolution over the
                            // built-in `operator?:` candidates
                            // ([over.built]/27: every pair of promoted
                            // arithmetic types), which reaches the class
                            // operand's conversion function exactly as
                            // the built-in operators do — `k ? r : e`
                            // with `explicit R(int)` + `operator int`
                            // and an enum `e` is an int.
                            if (conv_leg != StdConv::Yes
                                && ctor_leg == CtorProbe::NotFormable
                                && (same_scalar_type(via, sc_t)
                                    || (is_arithmetic_kind(via)
                                        && is_arithmetic_kind(sc_t))
                                    || (sc_t->kind == TypeKind::Bool
                                        && via->kind
                                               == TypeKind::Pointer))) {
                                conv_leg = StdConv::Yes;
                                if (sc_t->enum_of) converted = via;
                            }
                        }
                        if (conv_leg == StdConv::Yes
                            && ctor_leg == CtorProbe::Formable) {
                            std::string msg =
                                "conditional expression is ambiguous: '";
                            msg.append(cls_t->class_def->name.data(),
                                       cls_t->class_def->name.size());
                            msg += "' can be converted to the other operand's"
                                   " type and vice versa";
                            report_lowering_error(diag_loc(n), std::move(msg));
                        } else if (conv_leg == StdConv::Yes) {
                            // [over.best.ics]/3: the user-defined
                            // sequence ends in the SECOND standard
                            // conversion `via` -> `S` (`operator int` at
                            // a bool operand yields true, not the int).
                            // #2124 r3 — the destination is the OTHER
                            // arm's type ([expr.cond]/4.3); its AST type
                            // (`1LL` is `long long`, not the IR's
                            // 64-bit `long`) is what a conversion
                            // template deduces T from. Kept alive with
                            // the module, like every synthesised node.
                            const Node* sc_decl = nullptr;
                            if (NodePtr it = infer_type(sc_ast, st_,
                                                        current_scope_,
                                                        &reg_)) {
                                sc_decl = it.get();
                                module_->synth_ast_nodes.push_back(
                                    std::move(it));
                            }
                            cls_arm = promote_integral_if_needed(
                                converted,
                                apply_user_conversion(
                                    std::move(cls_arm), converted, cls_ast,
                                    ConvInit::Copy, &cls_ast,
                                    converted == sc_t ? sc_decl : nullptr),
                                cls_ast);
                            // Between two integer types it has no node there: the
                            // conditional is a `S`, not a `long long` (#2553).
                            if (cls_arm && cls_arm->type && converted->kind == TypeKind::Int
                                && cls_arm->kind != IrKind::Placeholder
                                && rvalue_type(cls_arm->type)->kind == TypeKind::Int
                                && rvalue_type(cls_arm->type) != converted) {
                                auto cv = make_node(IrKind::Convert, cls_ast);
                                cv->type = converted;
                                cv->children.push_back(to_rvalue(std::move(cls_arm)));
                                cls_arm = std::move(cv);
                            }
                        } else if (ctor_leg != CtorProbe::NotFormable) {
                            maybe_convert_arg_via_ctor(sc_arm, cls_t, sc_ast,
                                                       /*bind_reference=*/false);
                        }
                        // #2015: nothing makes one type of the two.
                        if (conv_leg == StdConv::No && ctor_leg != CtorProbe::Formable && !via
                            && is_scalar_kind(sc_t) && sc_arm && sc_arm->type && !class_of(sc_arm->type)
                            && converts_to_no_scalar(*cls_t->class_def)) {
                            report_lowering_error(diag_loc(n), "operands of '?:' have different types '"
                                + std::string(cls_t->class_def->name) + "' and '" + type_name(sc_t)
                                + "', and neither converts to the other");
                        }
                    }
                } else if (tc && ec && tc->class_def != ec->class_def) {
                    convert_class_conditional_arms(n, then_lv, else_lv, tc,
                                                   ec);
                }
            }
            // #2622 — an assignment-shaped arm's value category is the
            // AST's to PROVE, never the IR shape's to guess. A simple
            // assignment or prefix `++` (`Assign` / `UnaryOp PreInc`)
            // reads as the lvalue it designates ([expr.ass]/1,
            // #2500); a compound assignment or a built-in comma lowers
            // to an `ExprBlock`, which `ternary_arm_category` reads as a
            // prvalue. Neither shape survives a prvalue conversion that
            // leaves no node of its own (`int(x = 3)`,
            // `static_cast<decltype(x)>(x += 1)`, `auto{x += 1}`, unary
            // `+`), nor tells a comma `(y, x)` (an lvalue) from
            // `(y, 5)`. So both defer to `is_lvalue_expr_shape` — the
            // predicate `infer_type` and overload ranking ask, true only
            // on a proof: an `Assign` arm it does not prove an lvalue is
            // READ here ([conv.lval] through its place), and an
            // `ExprBlock` arm it does prove one is BOUND as the lvalue
            // (`bind_ref`, which already binds a comma / compound tail),
            // so the arm carries a Reference type every later reader of
            // this Ternary (`is_glvalue_ternary`, `bind_ref`,
            // `to_rvalue_wraps`) sees. An unproven `ExprBlock` stays the
            // prvalue it always read as, and an xvalue arm already
            // carries its `T&&` type. A class or array arm is one only as
            // a built-in comma (`c ? s : (n++, s)`, [expr.comma]/1): bound
            // here, or the conditional is a copy of `s`.
            const auto settle_assignment_arm = [&](IrNodePtr& arm,
                                                   const Node& ast,
                                                   const IrNode* written) {
                if (!arm || !arm->type
                    || arm->type->kind == TypeKind::Reference) {
                    return;
                }
                const bool assign_shape = yields_operand_lvalue(*arm);
                if (!assign_shape && arm->kind != IrKind::ExprBlock) return;
                const TypePtr vt = arm->type;
                if (vt->kind == TypeKind::Void) return;
                if ((vt->kind == TypeKind::Struct || vt->kind == TypeKind::Array)
                    && assign_shape) {
                    return;
                }
                const bool lvalue = value_category::is_lvalue_expr_shape(ast);
                if (assign_shape) {
                    if (lvalue) return;
                    auto load = make_node(IrKind::LValueToRValue, ast);
                    load->type = vt;
                    load->children.push_back(std::move(arm));
                    arm = std::move(load);
                    return;
                }
                // A converted arm is no longer the expression `ast` spells.
                if (!lvalue || arm.get() != written) return;
                // A bit-field has no address: the block stays the value.
                const IrNode* named = arm.get();
                while (named && named->kind == IrKind::ExprBlock)
                    named = named->children.empty() ? nullptr
                                                    : named->children.back().get();
                if (!named || designates_bit_field(*named)) return;
                arm = bind_ref(std::move(arm),
                               module_->types.reference_to(vt, RefKind::LValue),
                               ast, RefBind::SameObject,
                               /*dest_type_ast=*/nullptr);  // no declared
                                                            // reference
                if (vt->kind != TypeKind::Struct && vt->kind != TypeKind::Array)
                    return;
                // The object itself, `*(n++, &s)`: what the readers of a class
                // or array glvalue narrow, copy and decay.
                auto object = make_node(IrKind::UnaryOp, ast);
                object->un_op = UnOp::Deref;
                object->type = vt;
                object->children.push_back(std::move(arm));
                arm = std::move(object);
            };
            if (!then_throws) settle_assignment_arm(then_lv, *n.children[1], then_written);
            if (!else_throws) settle_assignment_arm(else_lv, *n.children[2], else_written);
            // #1820 — [expr.cond]/4: an array lvalue and a string literal
            // of the SAME array type `charT[N]` are two lvalues of one
            // type, so the conditional is an lvalue of it (`c ? g_arr :
            // "zz"` with `const char g_arr[3]`). The literal arm is still
            // the decayed `StringConst`; bind it as the static array
            // object it is (`bind_ref`'s #1696 leg) so both arms are
            // glvalues. Left a prvalue, both arms decayed to pointers and
            // a `const char (&)[3]` bound to the conditional held one. The
            // IR array types are the proof of "same type" here (character
            // KIND and bound; a `char[3]` arm binds `const char(&)[3]`
            // directly, /4.1, so cv does not change the category), and
            // the AST oracle below reads the literal as decayed.
            bool literal_array_arm = false;
            // A literal arm is a string literal, or a conditional of
            // literals (`c ? g : (d ? "ab" : "cd")`), each of type `want`.
            const std::function<bool(const IrNode*, TypePtr)> literal_tree =
                [&](const IrNode* e, TypePtr want) {
                    if (!e) return false;
                    if (e->kind == IrKind::StringConst)
                        return string_literal_array_type(e) == want;
                    return e->kind == IrKind::Ternary
                        && e->children.size() == 3
                        && literal_tree(e->children[1].get(), want)
                        && literal_tree(e->children[2].get(), want);
                };
            const auto literal_as_array_arm = [&](IrNodePtr& lit,
                                                  const IrNode* other,
                                                  const Node& ast) {
                if (!lit || !other
                    || (lit->kind != IrKind::StringConst
                        && lit->kind != IrKind::Ternary))
                    return;
                if (!is_glvalue_ternary_arm_leaf(*other)
                    && other->kind != IrKind::Ternary) return;
                TypePtr ot = other->type;
                if (ot && ot->kind == TypeKind::Reference) ot = ot->pointee;
                if (!ot || ot->kind != TypeKind::Array) return;
                if (!literal_tree(lit.get(), ot)) return;
                lit = bind_ref(std::move(lit),
                               module_->types.reference_to(ot, RefKind::LValue),
                               ast, RefBind::SameObject,
                               /*dest_type_ast=*/nullptr);  // no declared
                                                            // reference
                literal_array_arm = true;
            };
            if (!then_throws && !else_throws) {
                literal_as_array_arm(then_lv, else_lv.get(), *n.children[1]);
                literal_as_array_arm(else_lv, then_lv.get(), *n.children[2]);
            }
            auto arm_is_glvalue = [](const IrNode* arm) {
                if (!arm) return false;
                // #965 (now in the shared leaf rule, #1890) — a
                // REFERENCE-typed arm is a glvalue too: a
                // call returning `C&` / `C&&` (`r1()`, `std::move(a)`)
                // yields the bound storage as a `Value*`. Left out,
                // `c ? r1() : r2()` fell into the rvalue path below,
                // which `to_rvalue`s both arms to VALUES while copying
                // the arm's REFERENCE type onto the conditional — a
                // node whose static type promises an address and whose
                // payload is a struct. Every consumer that trusts the
                // type then misreads it (`bind_ref` returned it
                // unchanged as an "already a Value*" rvalue and the
                // copy constructor was handed a struct where it
                // expected a reference).
                if (is_glvalue_ternary_arm_leaf(*arm)) return true;
                // A nested conditional is what ITS arms make it: with a
                // prvalue one (`c ? (d ? S(1) : S(2)) : o`) the other arm of
                // this conditional is copied, not named.
                return is_glvalue_ternary(*arm);
            };
            const bool then_is_lv =
                !then_throws && arm_is_glvalue(then_lv.get());
            const bool else_is_lv =
                !else_throws && arm_is_glvalue(else_lv.get());
            // #1337 landing (the review's bug 1): the two glvalue arms
            // name ONE object type whether an arm is spelled through a
            // reference or not — `v[0] ? *v[0] : site` with `site` a
            // `const N&` parameter is `(Struct N)` on the Deref side
            // and `(Reference (Struct N))` on the VarRef side, and
            // comparing the TypePtrs by IDENTITY called them different,
            // so [expr.cond]/4's lvalue conditional fell to the prvalue
            // path below and BOTH arms were copy-initialised — a bitwise
            // image of a `unique_ptr`-owning class before the deleted
            // implicit copy was modelled, a loud refusal after (six
            // sites of cpplet's own src/ir). Peel the reference wrapper
            // before comparing: the arena interns types, so two spellings
            // of one class meet at the same `Struct` TypePtr. The
            // conditional's own type is the OBJECT type (an lvalue of
            // `N`), which is what every consumer of an lvalue Ternary
            // already reads; a reference-typed VarRef arm evaluates to
            // the referent's lvalue in the interpreter exactly as it
            // does outside a conditional.
            auto peel_ref = [](TypePtr t) -> TypePtr {
                return t && t->kind == TypeKind::Reference && t->pointee
                           ? t->pointee
                           : t;
            };
            const TypePtr common_glvalue_t = then_lv && else_lv
                ? glvalue_arms_object_type(then_lv->type, else_lv->type)
                : nullptr;
            const bool same_type = common_glvalue_t
                // #2391 — `glvalue_arms_object_type` is #1337's peeled
                // identity, plus two bit-fields of one declared type.
                // w12-r2 — the LOWERED types agreeing is not [expr.cond]/4's
                // "same type": an unscoped enum lowers to its underlying
                // integer, so `c ? e : i` (`E e; int i;`) compared equal
                // here and `auto&& r = c ? e : i; r = 9;` wrote into `e`.
                // The AST-type half is the value-category authority's one
                // predicate, the same one its own TernaryExpr arm asks.
                && (literal_array_arm   // #1820, above
                    || !value_category::ternary_arms_provably_differ_in_type(n));
            // #1890 r2 — and of the SAME value category ([expr.cond]/4–5):
            // `c ? a : std::move(b)` is a PRVALUE, built below with a
            // copy from `a` and a move from `b` (see
            // `ternary_arm_category`).
            // The arm's IR is a place in both; that `mv(s).m` is an xvalue
            // is what its object says (`has_category_of_operands`).
            const auto arm_is_xvalue = [&](const IrNode* arm, const Node& ast) {
                return arm && ternary_arm_category(*arm) == TernaryArmCategory::LValue
                    && value_category::has_category_of_operands(ast)
                    && argument_value_category(ast, nullptr, st_, current_scope_)
                           == refbind::Category::XValue;
            };
            const bool then_xvalue = then_is_lv && arm_is_xvalue(then_lv.get(), *n.children[1]);
            const bool else_xvalue = else_is_lv && arm_is_xvalue(else_lv.get(), *n.children[2]);
            const auto category_of = [](const IrNode* arm, bool xvalue) {
                return xvalue ? TernaryArmCategory::XValue : ternary_arm_category(*arm);
            };
            const bool same_category = !then_is_lv || !else_is_lv
                || category_of(then_lv.get(), then_xvalue) == category_of(else_lv.get(), else_xvalue);
            const auto is_ref = [](const IrNode& e) {
                return e.type && e.type->kind == TypeKind::Reference;
            };
            // Two xvalues of which one is carried as an address (`mv(a)`, a call) and the
            // other as its place (`mv(s).m`): both as addresses. A bit-field has none, and
            // the pair is read as values.
            const auto wants_address = [&](bool xvalue, const IrNodePtr& arm, const IrNodePtr& other) {
                return then_is_lv && else_is_lv && xvalue && !is_ref(*arm) && is_ref(*other);
            };
            const bool address_then = wants_address(then_xvalue, then_lv, else_lv);
            const bool address_else = wants_address(else_xvalue, else_lv, then_lv);
            const auto has_address = [](const IrNode& e) {
                return !(e.type && e.type->kind == TypeKind::Int && e.type->int_.field_bits);
            };
            const bool one_shape = (!address_then || has_address(*then_lv))
                && (!address_else || has_address(*else_lv));
            const auto as_address = [&](IrNodePtr& arm) {
                auto addr = make_node(IrKind::UnaryOp, *arm->ast_back);
                addr->un_op = UnOp::AddrOf;
                addr->type = module_->types.reference_to(arm->type, RefKind::RValue);
                addr->children.push_back(std::move(arm));
                arm = std::move(addr);
            };
            // #2391 — a conditional of integer bit-fields has their
            // DECLARED type ([expr.cond]/5), which is what its value
            // promotes by (g++ and clang: `(c ? s.a : s.b) - 5` over
            // `unsigned a : 3, b : 4` is unsigned arithmetic), so has that
            // of one and a throw (#3208). The store and the read go through
            // the selected arm's place, which keeps that arm's own width.
            const auto of_bit_fields = [&](TypePtr t) {
                if (!t || t->kind != TypeKind::Int || !t->int_.field_bits) return t;
                if (t->enum_of) return enum_ir_type(*static_cast<const Node*>(t->enum_of));
                return t->int_.has_enum_promotion ? t : module_->types.int_t(t->int_.kind);
            };
            // #1853 — [expr.cond]/2.1: with exactly one throw arm the
            // result has the type and value category of the OTHER
            // operand. A glvalue other arm makes the conditional that
            // glvalue — the node every glvalue-conditional reader knows
            // (`is_glvalue_ternary`, `ternary_arm_category` and
            // `bind_ref`'s distribution skip the throw arm; the
            // interpreter's place walk starts the throw when it is the
            // selected arm). Read as a prvalue, `(c ? k : throw 1) = 16`
            // had no place and `N& f() { return c ? a : throw 1; }`
            // returned a temporary's address.
            if (then_throws != else_throws) {
                IrNodePtr& other = then_throws ? else_lv : then_lv;
                if (other && other->type
                    && (is_glvalue_ternary_arm_leaf(*other)
                        || is_glvalue_ternary(*other))) {
                    auto out = make_node(IrKind::Ternary, n);
                    out->type = of_bit_fields(other->type);
                    out->children.push_back(std::move(cond));
                    out->children.push_back(std::move(then_lv));
                    out->children.push_back(std::move(else_lv));
                    return out;
                }
            }
            if (then_is_lv && else_is_lv && same_type && same_category && one_shape) {
                if (address_then) as_address(then_lv);
                if (address_else) as_address(else_lv);
                auto out = make_node(IrKind::Ternary, n);
                out->type = then_lv->type == else_lv->type
                                ? then_lv->type
                                : common_glvalue_t;
                out->type = of_bit_fields(out->type);
                out->children.push_back(std::move(cond));
                out->children.push_back(std::move(then_lv));
                out->children.push_back(std::move(else_lv));
                return out;
            }
            // #1000 — [expr.cond]/4. Reaching here the arms did NOT
            // agree on one glvalue shape, so the conditional is a
            // PRVALUE and every glvalue arm is COPY-INITIALISED into
            // the result object. Nothing did that: `to_rvalue` below
            // read the glvalue arm out as a bitwise IMAGE of a live
            // object, and each consumer of a class prvalue then took
            // ownership of somebody else's heap — `C r = c ? a : C(9);`
            // and `return c ? a : C(9);` both handed back an alias of
            // `a` whose destructor freed `a`'s buffer (a HEAP_POISON
            // trap on the next read of `a`). The by-value ARGUMENT site
            // was already safe: `init_by_value_param` classifies the
            // image as `AliasImage` and copies it. Do the copy HERE
            // instead, once, so all three sites see one prvalue —
            // and the argument site stops paying the extra copy its
            // `force_copy` deviation costs on the prvalue arm.
            //
            // The result type is not settled yet (the arithmetic
            // ladder below), but a class conditional never reaches it:
            // both arms are the same class type or the composite is
            // not modelled, so each arm's own type is the target.
            //
            // #1044 — the arm's OWN type used to be the only source of
            // the target, so an arm that has no type left `t` null and
            // `own_conditional_arm` returned at its first line: the
            // untyped arm fell through to `to_rvalue` as an unowned
            // image, the one shape #1023 refuses at the other two
            // ownership funnels. [expr.cond]/4 says a class
            // conditional's arms share one type, so the OTHER arm is
            // the composite when this one has none — and with a target
            // in hand `require_typed` inside the funnel can see that an
            // untyped arm is reaching a by-address class slot. Nothing
            // else moves: an arm that has its own type never consults
            // the other one, and an untyped arm at a class that is NOT
            // passed by address still passes through.
            const auto arm_target = [](const IrNode* self,
                                       const IrNode* other) -> TypePtr {
                const auto peel = [](TypePtr t) {
                    if (t && t->kind == TypeKind::Reference) t = t->pointee;
                    return t;
                };
                if (TypePtr own = peel(self ? self->type : nullptr)) return own;
                return peel(other ? other->type : nullptr);
            };
            if (!then_throws && !else_throws) {
                // The target is computed BEFORE the call: `std::move(then_lv)`
                // into the parameter and `arm_target(then_lv.get(), …)` are
                // indeterminately sequenced as sibling arguments, and on
                // clang the move ran first — `self` was always null and the
                // target always the OTHER arm's (#1044 review finding 1).
                if (then_is_lv) {
                    TypePtr tt = arm_target(then_lv.get(), else_lv.get());
                    then_lv = own_conditional_arm(std::move(then_lv), tt,
                                                  *n.children[1]);
                }
                if (else_is_lv) {
                    TypePtr et = arm_target(else_lv.get(), then_lv.get());
                    else_lv = own_conditional_arm(std::move(else_lv), et,
                                                  *n.children[2]);
                }
            }
            auto then_e = to_rvalue(std::move(then_lv));
            auto else_e = to_rvalue(std::move(else_lv));
            auto out = make_node(IrKind::Ternary, n);
            // #965 — reaching here means the arms did NOT agree on one
            // glvalue shape (a `C&` arm next to a prvalue one, say), so
            // both were converted to VALUES above. The result type must
            // be a value type to match: `to_rvalue` keeps its operand's
            // type on the `LValueToRValue` wrapper, so a reference arm
            // would otherwise hand the conditional a Reference type
            // over a struct payload. Strip it here — the invariant is
            // that a reference-typed Ternary carries address-yielding
            // arms, and this branch has none.
            //
            // #2616 — relabelling is only the VALUE when evaluating the
            // arm already reads the referent. [expr.cond]/7 applies
            // [conv.lval] to every arm of this prvalue conditional, and
            // an arm that carries the bound ADDRESS — the xvalue of
            // `c ? p : static_cast<int*&&>(q)`, which `bind_ref` lowers
            // to a Reference-typed `AddrOf` that `to_rvalue` leaves
            // alone — must be read through it, or the selected "pointer"
            // is `&q`. `referent_value` is the one reader (relabel when
            // the arm reads through, a load of the `Deref` when it
            // carries the address). A class or array referent keeps the
            // relabel: its arms are the ownership funnel's above.
            auto devalue = [](IrNodePtr& e) {
                if (e && e->type && e->type->kind == TypeKind::Reference
                    && e->type->pointee) {
                    const TypeKind rk = e->type->pointee->kind;
                    // (`static_cast<const B&>(x)`: the address, not a read)
                    const bool address = e->kind == IrKind::UnaryOp
                                         && e->un_op == UnOp::AddrOf;
                    if ((rk == TypeKind::Struct && !address) || rk == TypeKind::Array) {
                        e->type = e->type->pointee;
                    } else {
                        e = referent_value(std::move(e));
                    }
                }
            };
            devalue(then_e);
            devalue(else_e);
            // A throw arm has type void and never yields a value, so
            // the other arm names the result type ([expr.cond]/2).
            if (then_throws && !else_throws) {
                out->type = else_e ? else_e->type : nullptr;
            } else {
                const TypePtr tt = then_e ? then_e->type : nullptr;
                const TypePtr et = else_e ? else_e->type : nullptr;
                // [expr.cond]/7: two operands of DIFFERENT arithmetic
                // types have no common type on their own — the usual
                // arithmetic conversions ([expr.arith.conv]) give the
                // conditional its COMPOSITE type and BOTH arms convert
                // to it. Copying the `then` arm's type (what this did
                // until #898) made `c ? i : d` an `int` expression, so
                // `(c ? i : d) / 2` divided as integers. Same shared
                // ladder the binary operators use (arith_conv.h), so
                // the width the conditional is TYPED with is the width
                // the interpreter WRAPS its result to (#637).
                // `promote_integral_if_needed` inserts the payload
                // conversion the interp needs when the CATEGORIES
                // differ (int -> double); a pure width / signedness
                // change needs no node, the int64 payload already
                // round-trips.
                report_invalid_composite_pointer(n, tt, et);
                if (tt && et && tt != et && tt->enum_of && tt->enum_of == et->enum_of) {
                    // A bit-field of an enumeration, and a value of it.
                    out->type = of_bit_fields(tt);
                } else if (tt != et && is_arith_type(tt) && is_arith_type(et)) {
                    const TypePtr common =
                        usual_arith_type(module_->types,
                                         module_->target.info, tt, et);
                    out->type = common;
                    then_e = promote_integral_if_needed(
                        common, std::move(then_e), n);
                    else_e = promote_integral_if_needed(
                        common, std::move(else_e), n);
                } else if (tt && et && tt != et && tt->member_of && et->member_of
                           && tt->kind == et->kind) {
                    // #2300 T7c-2a — [expr.cond]/7.3 + [expr.type]/4: two
                    // pointers to member of a base and of a derived class
                    // have the DERIVED one's as their composite type; the
                    // arm of the base's converts (base_adjust.cpp, the
                    // conditional's arms, [conv.mem]/2).
                    out->type =
                        callable_select::class_is_base_of(tt->member_of,
                                                          et->member_of)
                            ? et : tt;
                } else if (then_e && et && et->member_of
                           && then_e->kind == IrKind::IntConst && then_e->int_value == 0
                           && tt && !tt->member_of) {
                    // #2300 T7c-2a — `c ? 0 : pm`: the literal is a null
                    // pointer constant and the composite type the member
                    // pointer's ([expr.cond]/7.3), as `c ? pm : 0` already
                    // takes; base_adjust makes the arm the null value.
                    out->type = et;
                } else if (then_e && then_e->kind == IrKind::IntConst
                           && then_e->int_value == 0 && et
                           && et->kind == TypeKind::Pointer) {
                    // The same for an object or function pointer, `c ? 0 : p`:
                    // typed `int`, the generated C cut the pointer to 32 bits.
                    then_e->kind = IrKind::NullPtrConst;
                    then_e->type = et;
                    out->type = et;
                } else if (then_e && then_e->kind == IrKind::NullPtrConst
                           && et && (et->kind == TypeKind::Pointer || et->member_of)) {
                    // #1940 — [expr.cond]/7.3 + [expr.type]/4.1: the
                    // composite pointer type of a null pointer
                    // constant and a `T*` is `T*`. The `nullptr` arm
                    // is synthesised as `void*` (NullPtrLit above), so
                    // taking the `then` arm's type made `c ? nullptr :
                    // p` a `void*` expression and every conversion
                    // keyed on the type (a variant's converting ctor
                    // for `out.payload = … ? nullptr : v.back()`)
                    // missed. The `else` spelling already took `T*`.
                    // A null pointer to member is no null address: the
                    // arm is one of that type.
                    if (et->member_of) then_e->type = et;
                    out->type = et;
                } else {
                    // Arms that are not both fundamental arithmetic
                    // types (a class with an implicit conversion, a
                    // pointer, ...) still fall back to the `then`
                    // arm's type: [expr.cond]/4-6's class conversions
                    // and composite POINTER type are not modelled yet.
                    out->type = tt;
                    if (tt && tt->member_of && else_e && else_e->kind == IrKind::NullPtrConst)
                        else_e->type = tt;   // as above
                }
            }
            out->children.push_back(std::move(cond));
            out->children.push_back(std::move(then_e));
            out->children.push_back(std::move(else_e));
            return out;
        }
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr: {
            struct RestoreUnevaluated {
                bool& slot;
                bool saved;
                ~RestoreUnevaluated() { slot = saved; }
            } restore_unevaluated{in_sizeof_operand_, in_sizeof_operand_};
            in_sizeof_operand_ = true;
            // `sizeof(T)` / `sizeof expr` — fold to an `IntConst`
            // carrying the static byte-size of the operand's
            // type. Tree-interp wouldn't have a value-of-type
            // operation otherwise, and the result is required at
            // compile time anyway (per [expr.sizeof]/1 the
            // operand is an unevaluated operand). Sized using
            // the ONE layout model (`type_byte_size` /
            // `type_byte_align`, lower_type.cpp, #785) — padded,
            // aligned class layouts included — so the folded
            // number is the one the interpreter's byte anchors use.
            if (n.children.empty()) return placeholder(n, "sizeof: empty");
            TypePtr operand_type = nullptr;
            // The mirror ambiguity: `sizeof(S::name)` folds into
            // SizeofType because a parenthesised QualifiedName reads as
            // a type-id, yet the name resolves to a VARIABLE (an
            // out-of-line `const char S::name[6]`). `lower_type` has no
            // answer for a variable — measure it as the expression it is.
            const Node* sz_op = n.children[0].get();
            const Declaration* sz_decl = sz_op ? sz_op->resolved_decl : nullptr;
            if (!sz_decl && sz_op && sz_op->kind == NodeKind::QualifiedName
                && !sz_op->children.empty() && sz_op->children.back()) {
                sz_decl = sz_op->children.back()->resolved_decl;
            }
            const bool type_names_variable =
                sz_op && (sz_op->kind == NodeKind::NameRef
                          || sz_op->kind == NodeKind::QualifiedName)
                && sz_decl && sz_decl->kind == DeclKind::Variable;
            if (n.kind == NodeKind::SizeofType && !type_names_variable) {
                operand_type = lower_type(*n.children[0]);
            } else {
                // Parser ambiguity: `sizeof(Empty)` produces
                // SizeofExpr(NameRef Empty) because `(Empty)`
                // first folds into a ParenExpr (single expr),
                // even when `Empty` resolves to a Type. Detect
                // that case here — when the operand is a
                // NameRef / QualifiedName whose `resolved_decl`
                // names a `DeclKind::Type` / `TypeAlias` — and
                // re-route through `lower_type` instead of
                // failing the expr lowering on a type name.
                const Node& op = *n.children[0];
                auto type_decl_of = [](const Node& nm) -> const Declaration* {
                    const Declaration* d = nm.resolved_decl;
                    if (!d && nm.kind == NodeKind::QualifiedName
                        && !nm.children.empty()
                        && nm.children.back()) {
                        d = nm.children.back()->resolved_decl;
                    }
                    return d;
                };
                if ((op.kind == NodeKind::NameRef
                      || op.kind == NodeKind::QualifiedName)
                    && type_decl_of(op)
                    && (type_decl_of(op)->kind == DeclKind::Type
                         || type_decl_of(op)->kind == DeclKind::TypeAlias)) {
                    operand_type = lower_type(op);
                } else if (op.kind == NodeKind::SubscriptExpr) {
                    // #785 — `sizeof(P[3])`: the array type-id
                    // parses as a SUBSCRIPT of the class name (the
                    // same parser ambiguity as `sizeof(Empty)` above,
                    // one declarator deeper). When the innermost base
                    // names a type, the operand is that array type —
                    // `P[3][2]` nests outer-extent-first.
                    std::vector<std::int64_t> extents;
                    const Node* base = &op;
                    while (base && base->kind == NodeKind::SubscriptExpr
                           && base->children.size() == 2
                           && base->children[0] && base->children[1]) {
                        std::unordered_map<std::string_view, std::int64_t> vars;
                        std::unordered_set<const Node*> active;
                        const auto v = eval_int_constexpr(
                            *base->children[1], vars, active);
                        if (!v || *v <= 0) { base = nullptr; break; }
                        extents.push_back(*v);
                        base = base->children[0].get();
                    }
                    // The base is also a type when substitution put the
                    // bound type's AST where a template parameter stood:
                    // `sizeof(S[4])` in a template body parses as the
                    // subscript `S[4]` and reaches here, for S = short,
                    // as `SubscriptExpr(BuiltinType short, 4)` — the
                    // post-substitution shapes of the arm below.
                    const bool substituted_type = base
                        && (base->kind == NodeKind::BuiltinType
                            || base->kind == NodeKind::DecltypeExpr
                            || base->kind == NodeKind::PointerType
                            || base->kind == NodeKind::MemberPointerType
                            || base->kind == NodeKind::QualifiedType
                            || base->kind == NodeKind::ArrayType
                            || (base->kind == NodeKind::TemplateId
                                && !base->children.empty() && base->children[0]
                                && type_decl_of(*base->children[0])
                                && type_decl_of(*base->children[0])->kind
                                       == DeclKind::Type));
                    if (substituted_type
                        || (base
                        && (base->kind == NodeKind::NameRef
                            || base->kind == NodeKind::QualifiedName)
                        && type_decl_of(*base)
                        && (type_decl_of(*base)->kind == DeclKind::Type
                            || type_decl_of(*base)->kind
                                   == DeclKind::TypeAlias))) {
                        TypePtr t = lower_type(*base);
                        for (std::size_t k = 0; t && k < extents.size(); ++k) {
                            t = module_->types.array_of(
                                t, static_cast<std::uint32_t>(extents[k]));
                        }
                        operand_type = t;
                    } else {
                        IrNodePtr operand_ir = lower_expr(op);
                        if (operand_ir) operand_type = operand_ir->type;
                    }
                } else if (op.kind == NodeKind::BuiltinType
                           || op.kind == NodeKind::DecltypeExpr
                           || op.kind == NodeKind::TemplateId
                           || op.kind == NodeKind::PointerType
                           || op.kind == NodeKind::MemberPointerType
                           || op.kind == NodeKind::ReferenceType
                           || op.kind == NodeKind::ArrayType
                           || op.kind == NodeKind::QualifiedType) {
                    // Post-substitution sizeof shape: `sizeof(T)`
                    // inside a template body parses as
                    // `SizeofExpr(NameRef T)`, then substitute
                    // rewrites the NameRef into the bound type's
                    // AST — BuiltinType, TemplateId, etc. The
                    // operand is a type, not an expression, so
                    // route through `lower_type` directly.
                    operand_type = lower_type(op);
                } else if (const Node* const lit = string_literal_operand(op);
                           lit && (lit == &op || infer_type(op, st_, current_scope_, &reg_))) {
                    // A string literal is an ARRAY of N+1 code units
                    // ([lex.string]/14), not the pointer it decays to
                    // everywhere else in this lowering — `sizeof` is
                    // one of the two contexts where the decay does not
                    // happen (#618). Build the array type here rather
                    // than letting `lower_expr` hand back the decayed
                    // `const char*`, which measured the pointer.
                    operand_type = module_->types.array_of(
                        character_literal_type(*lit),
                        static_cast<std::uint32_t>(
                            string_lit_units(module_->target.info, *lit) + 1));
                } else {
                    // A structured binding, or the capture of an enclosing
                    // lambda, has no declared type to read and need not have a
                    // slot here: `decltype` knows what the name is.
                    const Node& name = *ast_helpers::peel_parens(&op);
                    if (const Declaration* d = name.kind == NodeKind::NameRef ? type_decl_of(name) : nullptr;
                        d && d->kind == DeclKind::Variable && d->ast_node
                        && (d->ast_node->kind == NodeKind::StructuredBindingDecl
                            || d->ast_node->kind == NodeKind::Capture)) {
                        Node named;
                        named.kind = NodeKind::DecltypeExpr;
                        named.children.push_back(deep_copy(name));
                        operand_type = lower_type(named);
                        if (operand_type && operand_type->kind == TypeKind::Reference)
                            operand_type = operand_type->pointee;
                    }
                    IrNodePtr operand_ir = operand_type ? nullptr : lower_expr(op);
                    if (operand_ir) operand_type = operand_ir->type;
                    // #1624 — `char buf[sizeof(s)]` naming a CLASS data
                    // member the expression route cannot give a type (a
                    // static member declared but not defined has no
                    // storage): the operand is unevaluated
                    // ([expr.sizeof]/1), so the member's DECLARED type
                    // answers, read in the class's own scope where it was
                    // written ([expr.sizeof]/2: a reference's referenced
                    // type). Only when the expression route has no type —
                    // an out-of-class definition may complete the type
                    // (`static int a[]; int S::a[3];`). Before, the
                    // extent kept a silent 0.
                    //
                    // #3073 — the same for an AUTOMATIC variable of an
                    // enclosing function named in a lambda's body: the
                    // name needs no capture there ([expr.prim.lambda.
                    // capture]/7), and the closure's frame has no slot
                    // for it, so only its declared type answers.
                    const Declaration* vd = type_decl_of(op);
                    if (!operand_type
                        && (op.kind == NodeKind::NameRef
                            || op.kind == NodeKind::QualifiedName)
                        && vd && vd->kind == DeclKind::Variable
                        && vd->owning_scope
                        && (vd->owning_scope->kind == ScopeKind::Class
                            || vd->owning_scope->kind == ScopeKind::Block
                            || vd->owning_scope->kind == ScopeKind::Function)
                        && vd->ast_node
                        && (vd->ast_node->kind == NodeKind::VarDecl
                            || vd->ast_node->kind == NodeKind::ParamDecl)
                        && !vd->ast_node->children.empty()
                        && vd->ast_node->children[0]) {
                        Scope* saved_scope = current_scope_;
                        current_scope_ = vd->owning_scope;
                        // A PARAMETER's declared `T a[N]` is `T*`
                        // ([dcl.fct]/5) — the adjusted type is the one
                        // the enclosing function's slot has, and the
                        // one `sizeof` measures there.
                        operand_type =
                            vd->ast_node->kind == NodeKind::ParamDecl
                                ? lower_param_type(*vd->ast_node->children[0])
                                : lower_type(*vd->ast_node->children[0]);
                        current_scope_ = saved_scope;
                        if (operand_type
                            && operand_type->kind == TypeKind::Reference
                            && operand_type->pointee) {
                            operand_type = operand_type->pointee;
                        }
                    }
                }
            }
            if (!operand_type) return placeholder(n, "sizeof: type unresolved");
            // A class not flattened yet (a `sizeof` / `alignof` asked while
            // classes are being flattened) is flattened first — #2300 T4
            // re-review N1.
            {
                TypePtr ft = operand_type;
                while (ft && ft->kind == TypeKind::Reference) ft = ft->pointee;
                flatten_for_layout(ft);
            }
            std::int64_t bytes = sizeof_of_type(operand_type);
            // `char b[g(7)]` has the extent 0 until the backend has given its value.
            if (!unread_.empty())
                for (TypePtr t = operand_type; t && t->kind == TypeKind::Array; t = t->array.elem)
                    if (!t->array.size) bytes = -1;
            if (bytes < 0) return placeholder(n, "sizeof: type size unknown");
            if (n.keyword_id == KeywordId::Alignof) {
                // #785 — `alignof` is the layout model's ALIGNMENT, not
                // the size ([expr.alignof]/3: of a reference, the
                // referenced type's). `sizeof_of_type` above already
                // rejected an incomplete or unsized operand.
                TypePtr at = operand_type;
                while (at && at->kind == TypeKind::Reference) at = at->pointee;
                bytes = type_byte_align(module_->target, at);
                if (bytes <= 0)
                    return placeholder(n, "alignof: type alignment unknown");
                const Type* element = at;
                while (element->kind == TypeKind::Array && element->array.elem) element = element->array.elem;
                if (element->kind == TypeKind::Int || element->kind == TypeKind::Float)
                    bytes = semantics::asked_alignment(n, sizeof_of_type(element), bytes);
                bytes = semantics::alignment_of_operand(*n.children[0], bytes, st_, current_scope_, [this](const Node& paren, const Scope* s) {
                    return read_alignas_in(paren, s); }).value_or(-1);
                if (bytes < 0) return placeholder(n, "alignof: the alignment that the declaration asks for is unknown");
            }
            auto out = make_node(IrKind::IntConst, n);
            out->int_value = bytes;
            // `sizeof` yields `std::size_t` ([expr.sizeof]/6): the
            // target's `size_type` (T2).
            out->type = size_t_ir_type();
            return out;
        }
        case NodeKind::InitList: {
            // V1 brace-init: only the single-element shape
            // `T name{expr};` is honoured at the expression
            // level — equivalent to `T name = expr;`. Empty
            // `{}` falls back to default-init (no IR node;
            // caller treats absent init as zero-init).
            if (n.children.empty()) return nullptr;
            if (n.children.size() == 1 && n.children[0]) {
                return lower_expr(*n.children[0]);
            }
            return placeholder(n, "multi-element brace-init"
                                   " not yet supported");
        }
        case NodeKind::TemplateId: {
            // Concept-id used as a bool — `std::integral<T>` in
            // a static_assert / `if constexpr` / runtime
            // condition. Resolve the concept (qualified paths
            // included), then evaluate the constraint expression to
            // a BoolConst.
            //
            // The resolve-then-pin-then-evaluate ladder lives in
            // `constraint.cpp` (#876) so the `if constexpr` fold in
            // `fold_constants.cpp` reaches the SAME verdict for the
            // same node — the fold deletes a branch, and a second
            // copy of this logic that drifted would delete the branch
            // this lowering would have run. Non-concept TemplateIds
            // (class / variable template references) answer false and
            // fall through to the FuncAddr / placeholder path below.
            {
                bool satisfied = false;
                const long calls_left = semantics::calls_left_to_the_backend();
                if (evaluate_concept_id_to_bool(n, st_, current_scope_,
                                                 satisfied)) {
                    auto out = make_node(IrKind::BoolConst, n);
                    out->bool_value = satisfied;
                    out->type = module_->types.bool_t();
                    return out;
                }
                if (resolve_concept_id_decl(n, st_, current_scope_)) {
                    // `Same<Is<f(4)>, Is<4>>`: the value of `f(4)` is computed with the functions of this
                    // module, and the module that is made then has the answer.
                    const std::function<bool(const Node&)> holds_call = [&](const Node& e) {
                        return e.kind == NodeKind::CallExpr
                            || (e.kind != NodeKind::DecltypeExpr && e.kind != NodeKind::LambdaExpr
                                && std::any_of(e.children.begin(), e.children.end(),
                                               [&](const NodePtr& c) { return c && holds_call(*c); }));
                    };
                    if (holds_call(n)) return placeholder(n, "concept-id: an argument has no value");
                    if (semantics::calls_left_to_the_backend() != calls_left)
                        return placeholder(n, "concept-id: a call in the concept has no value");
                    report_lowering_error(diag_loc(n),
                        "cannot determine the value of this concept-id");
                }
            }
            // CB-181 — `&__entry<F>` for a function template:
            // resolve the TemplateId to the instantiated Function
            // and emit a FuncAddr, mirroring the function-name decay
            // path for plain NameRefs. Without this `&fn<T>` lands
            // as a Placeholder, breaking `std::thread`'s
            // type-erased entry-point hand-off.
            // CB-181 — `&__entry<F>` / `entry<int>` for a function
            // template in expression position: emit a FuncAddr to
            // the instantiated Function, mirroring the function-
            // name → FuncAddr decay path for plain NameRefs.
            // Without this `&fn<T>` lands as a Placeholder, which
            // breaks `std::thread`'s type-erased entry-point hand-
            // off (and any code that takes the address of a member
            // function template).
            auto emit_funcaddr = [&](Function* target) -> IrNodePtr {
                auto out = make_node(IrKind::FuncAddr, n);
                out->callee = target;
                out->type = module_->types.pointer_to(
                    function_type_of(module_->types, *target));
                return refuse_member_fn_qual_mismatch(n, std::move(out));
            };
            if (const Declaration* d = n.resolved_decl) {
                if (d->kind == DeclKind::Function && d->ast_node) {
                    auto it = fn_ast_to_ir_.find(NodeKey{d->ast_node});
                    if (it != fn_ast_to_ir_.end()) {
                        return emit_funcaddr(it->second);
                    }
                }
            }
            // Fall back to mangled-name lookup over the module's
            // Function list. Build `<head><arg, ...>` via
            // `canonical::spell`, then match a Function whose
            // `name` ends with that mangled form (the dump prefix
            // `cls::` lives on `owning_class`, not on `name`).
            // Mirrors CB-156's member-template fallback in
            // `lower_call.cpp`.
            if (n.children.size() >= 2 && n.children[0]
                && n.children[1]
                && n.children[1]->kind == NodeKind::TemplateArgList) {
                std::string_view head_text = n.children[0]->text;
                // #2005 — `&C::tg<int>` / `&Tm<int>::tg<int>`: a member
                // template specialisation named through its CLASS. The
                // head is a QualifiedName (no text of its own), so the
                // spelling below was `<int>` and matched nothing. Spell
                // the member's name and accept only a method of the
                // qualifier's class, where the instance lives under
                // its mangled name; the FuncAddr then carries the
                // pointer-to-member type `&C::f` has. A namespace
                // qualifier keeps the old (resolved_decl-only) answer.
                const Class* owner = nullptr;
                {
                    const Node& head = *n.children[0];
                    if (head.kind == NodeKind::QualifiedName
                        && head.children.size() >= 2 && head.children.back()
                        && head.children[head.children.size() - 2]) {
                        owner = class_for_qualifier(
                            *head.children[head.children.size() - 2]);
                        // Only a name the class declares ONCE: an
                        // overload set needs the [over.over] target to
                        // choose, and the instance found by name could
                        // be the other overload's (`tg(U)` beside
                        // `tg(U, U)`) — keep the Placeholder then.
                        if (owner && member_function_declarations(
                                         *owner, head.children.back()->text) != 1) {
                            owner = nullptr;
                        }
                        if (owner) head_text = head.children.back()->text;
                    }
                }
                std::string mangled;
                mangled.append(head_text.data(), head_text.size());
                mangled.push_back('<');
                const Node& args = *n.children[1];
                bool ok = true;
                for (std::size_t k = 0; k < args.children.size(); ++k) {
                    if (k) mangled.append(", ");
                    if (!args.children[k]
                        || !canonical::spell(*args.children[k], mangled, module_->target.info)) {
                        ok = false; break;
                    }
                }
                if (ok) {
                    mangled.push_back('>');
                    Function* match = nullptr;
                    bool ambig = false;
                    for (const auto& fp : module_->functions) {
                        Function* f = fp.get();
                        if (!f) continue;
                        if (f->is_constructor
                            || f->is_destructor) continue;
                        if (owner && f->owning_class != owner) continue;
                        std::string_view fname = f->name;
                        // Trailing-suffix match — Function names are
                        // bare-mangled or `Outer<…>::inner<…>`.
                        if (fname.size() < mangled.size()) continue;
                        if (fname.substr(fname.size()
                                          - mangled.size()) != mangled) {
                            continue;
                        }
                        // Anchor at a name-segment boundary so
                        // `reverse_iterator<int*>` doesn't suffix-
                        // match `make_reverse_iterator<int*>`.
                        const std::size_t prefix_len = fname.size()
                            - mangled.size();
                        if (prefix_len > 0) {
                            if (prefix_len < 2) continue;
                            if (fname.substr(prefix_len - 2, 2) != "::")
                                continue;
                        }
                        if (match && match != f) { ambig = true; break; }
                        match = f;
                    }
                    if (match && !ambig) return emit_funcaddr(match);
                }
            }
            return placeholder(n, "unsupported template-id expr");
        }
        case NodeKind::RequiresExpr: {
            // Inline `requires { … }` in an expression slot —
            // `if constexpr (requires { a.x(); })` etc. The
            // requires-expression has no template-param mapping
            // at use site (it stands alone, no outer concept-id
            // wraps it); evaluate against an empty mapping so
            // `eval_requires_expr` runs the body's well-
            // formedness checks against the local scope. The
            // resulting bool folds into a constant the
            // surrounding `if constexpr` can branch on.
            SubstitutionMap empty_m;
            SubstitutionPackMap empty_p;
            ConstraintResult cr = evaluate_constraint(
                n, empty_m, empty_p, st_, current_scope_);
            auto out = make_node(IrKind::BoolConst, n);
            out->bool_value = cr.satisfied;
            out->type = module_->types.bool_t();
            if (!cr.satisfied || !cr.undecided || n.children.empty() || !n.children.back()
                || n.children.back()->kind != NodeKind::Block) return out;
            // #3339 — `satisfied` is then a guess. A nested requirement
            // the constraint folder could not compute is a constant
            // expression like any other ([expr.prim.req.nested]/2): its
            // own value answers, computed where the whole expression is.
            const Node& reqs = *n.children.back();
            for (std::size_t i = 0; i + 1 < reqs.children.size(); ++i) {
                const Node* kw = reqs.children[i].get();
                const Node* stmt = reqs.children[i + 1].get();
                if (!kw || kw->kind != NodeKind::TokenKw
                    || kw->keyword_id != KeywordId::Requires || !stmt
                    || stmt->kind != NodeKind::ExprStmt || stmt->children.empty()
                    || !stmt->children[0]) continue;
                if (!evaluate_constraint(*stmt->children[0], empty_m, empty_p, st_,
                                         current_scope_).undecided) continue;
                IrNodePtr value = to_rvalue(lower_expr(*stmt->children[0]));
                if (!value || !value->type || value->type->kind != TypeKind::Bool) continue;
                auto both = make_node(IrKind::BinaryOp, n);
                both->bin_op = BinOp::LogicalAnd;
                both->type = module_->types.bool_t();
                both->children.push_back(std::move(out));
                both->children.push_back(std::move(value));
                out = std::move(both);
            }
            return out;
        }
        case NodeKind::CommaExpr: {
            // `a, b, c` — evaluate each operand left-to-right for its
            // side effects, the value of the whole expression being the
            // last ([expr.comma]). Lower to an ExprBlock: every operand
            // but the last is an ExprStmt; the last is the yielded
            // value. (The for-statement iter-clause has its own
            // CommaExpr path; this covers every other value position.)
            if (n.children.empty()) {
                return placeholder(n, "empty comma expression");
            }
            // #782 — a pair the resolver dispatched to a user-defined
            // `operator,` ([over.match.oper]/2) is an ordinary call:
            // the same target binding and the same call emitter every
            // overloaded binary operator takes (`lower_overloaded_bin_op`
            // lowers the operands left to right, P0145), never the
            // built-in sequence below.
            if (value_category::is_overloaded_comma(n)) {
                Function* target = nullptr;
                if (auto it = callsite_target_.find(NodeKey{&n});
                    it != callsite_target_.end()) {
                    target = it->second;
                } else {
                    target = resolve_binary_op_target(n);
                }
                if (target) {
                    report_inaccessible_operator(n, *target);
                    if (IrNodePtr call = lower_overloaded_bin_op(n, target)) {
                        return call;
                    }
                }
                return placeholder(n,
                    "overloaded operator, has no lowered target");
            }
            const std::size_t last = n.children.size() - 1;
            auto eb = make_node(IrKind::ExprBlock, n);
            for (std::size_t i = 0; i < last; ++i) {
                if (!n.children[i]) continue;
                auto stmt = make_node(IrKind::ExprStmt, n);
                // #1173 — every operand but the last is a DISCARDED
                // value ([expr.comma]/1), so a class prvalue among them
                // materialises a temporary destroyed at the end of the
                // enclosing full-expression. A discarded GLVALUE is not
                // loaded (#3121, [expr.context]/2: `x, 0` reads nothing,
                // as the statement `x;` does), and the funnel declines it
                // as it is; anything else goes through `to_rvalue` first.
                const std::size_t temps_before = block_locals_.empty()
                    ? 0 : block_locals_.back().size();
                IrNodePtr opnd = lower_expr(*n.children[i]);
                if (!opnd || !to_rvalue_wraps(*opnd))
                    opnd = to_rvalue(std::move(opnd));
                stmt->children.push_back(own_discarded_value(
                    std::move(opnd), *n.children[i]));
                eb->children.push_back(std::move(stmt));
                // Nothing this operand materialised can be what a
                // reference initialised by the whole expression binds
                // (`ir.h` `discarded_operand_temp`).
                if (!block_locals_.empty()) {
                    auto& frame = block_locals_.back();
                    for (std::size_t k = temps_before; k < frame.size(); ++k) {
                        if (frame[k] && frame[k]->is_temp)
                            frame[k]->discarded_operand_temp = true;
                    }
                }
            }
            auto value = lower_expr(*n.children[last]);
            if (value) {
                eb->type = value->type;
                // #1143 / #2663 — [expr.comma]/1: the result IS the right
                // operand, an lvalue when that is one. A PLACE-shaped tail
                // (a variable, a member, `*p`, an assignment) that names a
                // reference keeps the reference's declared type as a
                // label — `VarRef q` of `int& q` is `(Reference int)` and
                // designates the referent, whose value is what evaluating
                // it yields. On a block, which is no place kind, the same
                // label claims the block's VALUE is the bound address (a
                // reference-returning call's convention): `bind_ref`
                // returned `(a, q)` as that address and the interpreter
                // trapped ("bound to a value that is no address"), in
                // `int& r = (a, q)`, `return (f(), d)` and a by-value
                // class argument `take((f(), d))` alike. The block is the
                // lvalue of the referent type its tail designates, as
                // `(a, b)` over a plain `int b` already is.
                const IrNode& t = *value;
                if (t.type && t.type->kind == TypeKind::Reference
                    && t.type->pointee
                    && (is_lvalue_kind(t.kind)
                        || (t.kind == IrKind::UnaryOp
                            && t.un_op == UnOp::Deref)
                        || yields_operand_lvalue(t))) {
                    eb->type = t.type->pointee;
                }
            }
            eb->children.push_back(std::move(value));
            return eb;
        }
        default:
            // #666 / [temp.variadic]/7 — `substitute` proved that this
            // fold / pack expansion names bound packs of different
            // lengths, so no lockstep expansion exists and the program
            // is ill-formed. Without this the unexpanded node reached
            // the interpreter as a bare Placeholder ("expression kind
            // not yet supported") — or, for an instance nobody runs,
            // was accepted in silence.
            if (n.pack_length_mismatch) {
                report_lowering_error(diag_loc(n),
                    "mismatched argument pack lengths while expanding a "
                    "pack expansion");
                return placeholder(n, "mismatched argument pack lengths");
            }
            // #979 — name the AST NodeKind instead of a bare bucket.
            return placeholder(n, "unsupported expression kind: "
                + std::string(node_kind_name(n.kind)));
    }
}

bool Lowerer::decl_usable_in_constant_expr(const Declaration& d) {
    if (d.kind != DeclKind::Variable || !d.ast_node) return false;
    if (d.is_constexpr) return true;
    // A `const` variable is only reachable this way through a
    // VarDecl that spells the type — a ParamDecl (`const int n`) has
    // no initializer to chase and must never be treated as constant.
    const Node& vd = *d.ast_node;
    if (vd.kind != NodeKind::VarDecl) return false;
    if (!decl_ast_type_is_const(vd)) return false;
    // ... but NOT a `const volatile` one. [expr.const] disqualifies
    // any glvalue read of a volatile object from a constant
    // expression: the whole point of `volatile` is that the value may
    // change behind the abstract machine's back, so the initializer
    // is not a promise about what a later read yields. cv-qualifiers
    // nest as `QualifiedType(const, QualifiedType(volatile, T))` in
    // either written order, so scan the chain rather than the top
    // node.
    for (const Node* t = vd.children.empty() ? nullptr
                                              : vd.children[0].get();
         t && (t->kind == NodeKind::QualifiedType
                || t->kind == NodeKind::ReferenceType
                || t->kind == NodeKind::ArrayType);
         t = t->children.empty() ? nullptr : t->children[0].get()) {
        if (t->kind == NodeKind::QualifiedType
            && t->keyword_id == KeywordId::Volatile) {
            return false;
        }
    }
    // #2534 — `decl_ast_type_is_const` now sees a const behind a type
    // alias; its volatile must be seen the same way (`using CV = const
    // volatile int; CV n = 4;`).
    if (!vd.children.empty()
        && value_category::is_cv_qualified_type(vd.children[0].get(),
                                                KeywordId::Volatile, {})) {
        return false;
    }
    return true;
}

// Recursive AST constexpr evaluator for integral expressions.
// Used by `fold_constexpr_init` to evaluate trait-style class
// member initializers like `ratio<N, D>::num` whose substituted
// bodies mix BinaryOps, TernaryExprs, and calls into other
// constexpr functions (`std::__ratio_gcd(...)`). Returns the
// computed value, or `std::nullopt` if the expression doesn't
// reduce — caller falls back to other folds / placeholders.
//
// `vars` carries parameter bindings during function-call
// recursion (param name → bound int value).
// `active_calls` guards against runaway constexpr recursion;
// depth-capped at 64 to bound any pathological case.
std::optional<std::int64_t> Lowerer::eval_int_constexpr(
    const Node& expr,
    std::unordered_map<std::string_view, std::int64_t>& vars,
    std::unordered_set<const Node*>& active_calls,
    int depth) {
    if (depth > 64) return std::nullopt;
    // #1839 / #1833 — the ONE integer model is the AST folder's
    // (fold_constants.cpp): it types every value (`~0u > 1u` compares
    // unsigned, `char(300)` is 44, `unsigned(-1)` is 4294967295). This
    // evaluator's own arms below compute in a signed int64 with casts
    // peeled, so a whole constant expression goes to the folder first;
    // what it cannot fold (a constexpr CALL, a parameter of the frame
    // being evaluated) falls through to the arms as before. Only at the
    // outermost level outside any call frame: inside one, a name may be
    // a parameter bound in `vars`, which the folder does not see.
    if (depth == 0 && vars.empty()) {
        if (NodePtr f = semantics::try_fold_constant(expr, module_->target.info)) {
            if (f->kind == NodeKind::IntegerLit) {
                return static_cast<std::int64_t>(f->int_value);
            }
            if (f->kind == NodeKind::BoolLit) {
                return f->keyword_id == KeywordId::True ? std::int64_t{1}
                                                        : std::int64_t{0};
            }
        }
    }
    switch (expr.kind) {
        case NodeKind::IntegerLit:
            return static_cast<std::int64_t>(expr.int_value);
        case NodeKind::CharLit:
            if (!expr.ud_suffix.empty()) return std::nullopt;
            return ast_literals::character_value(expr, module_->target.info);
        case NodeKind::BoolLit:
            return expr.keyword_id == KeywordId::True
                ? std::int64_t{1} : std::int64_t{0};
        case NodeKind::ParenExpr:
            if (expr.children.empty() || !expr.children[0]) {
                return std::nullopt;
            }
            return eval_int_constexpr(*expr.children[0], vars,
                                        active_calls, depth + 1);
        case NodeKind::SizeofType:
        case NodeKind::SizeofExpr: {
            // `char buf[sizeof(S)]` — an array extent is reduced here
            // (lower_type's ArrayType case), and without a `sizeof`
            // case the bound silently stayed 0, so every subscript
            // into the buffer trapped "Subscript index out of range".
            // Delegate to the ONE sizeof implementation in
            // `lower_expr` instead of re-deriving the operand type:
            // the `sizeof(Empty)` -> `SizeofExpr(NameRef Empty)`
            // parser ambiguity and the post-substitution type-operand
            // shapes are handled there and must not drift. A
            // non-foldable operand comes back as a Placeholder, which
            // maps to "not a constant" here.
            IrNodePtr folded = lower_expr(expr);
            if (folded && folded->kind == IrKind::IntConst) {
                return folded->int_value;
            }
            return std::nullopt;
        }
        case NodeKind::UnaryOp: {
            if (expr.children.empty() || !expr.children[0]) {
                return std::nullopt;
            }
            // #1840 — `-e` provably calling a user `operator-(E)` is a
            // call: the AST folder answers it (the built-in below when it
            // cannot).
            if (semantics::operator_may_call_user_function(expr)) {
                if (auto v = semantics::nttp_value(expr, module_->target.info, {})) return v;
            }
            auto inner = eval_int_constexpr(*expr.children[0], vars,
                                              active_calls, depth + 1);
            if (!inner) return std::nullopt;
            switch (expr.punct_id) {
                case PunctuatorId::Minus:        return -*inner;
                case PunctuatorId::Plus:         return *inner;
                case PunctuatorId::Tilde:        return ~*inner;
                case PunctuatorId::LogicalNot:
                    return *inner == 0
                        ? std::int64_t{1} : std::int64_t{0};
                default: return std::nullopt;
            }
        }
        case NodeKind::BinaryOp: {
            if (expr.children.size() != 2 || !expr.children[0]
                || !expr.children[1]) return std::nullopt;
            // #1840 — an operator that provably calls a user operator
            // function (`constexpr int operator+(E, unsigned long)` over
            // an enumerator) is a CALL of it ([over.match.oper]/2): the
            // AST folder evaluates it with its operands as arguments —
            // every caller asks for a VALUE (a bound, a bit-field width,
            // a constant's initializer). When it cannot, the built-in
            // arithmetic below answers, as before #1840.
            if (semantics::operator_may_call_user_function(expr)) {
                if (auto v = semantics::nttp_value(expr, module_->target.info, {})) return v;
            }
            // Short-circuit for `&&` / `||`: don't evaluate RHS
            // unless LHS doesn't decide the result.
            if (expr.punct_id == PunctuatorId::LogicalAnd
                || expr.punct_id == PunctuatorId::LogicalOr) {
                auto lhs = eval_int_constexpr(*expr.children[0], vars,
                                                active_calls, depth + 1);
                if (!lhs) return std::nullopt;
                const bool lb = (*lhs != 0);
                if (expr.punct_id == PunctuatorId::LogicalAnd) {
                    if (!lb) return std::int64_t{0};
                } else {
                    if (lb)  return std::int64_t{1};
                }
                auto rhs = eval_int_constexpr(*expr.children[1], vars,
                                                active_calls, depth + 1);
                if (!rhs) return std::nullopt;
                return (*rhs != 0) ? std::int64_t{1} : std::int64_t{0};
            }
            auto lhs = eval_int_constexpr(*expr.children[0], vars,
                                            active_calls, depth + 1);
            std::optional<std::int64_t> rhs;
            if (lhs) {
                rhs = eval_int_constexpr(*expr.children[1], vars,
                                         active_calls, depth + 1);
            }
            if (!lhs || !rhs) {
                // #1683 — an operand that is not an integer here may be
                // a comparison-category value: `(a <=> b) > 0` is a
                // call of the category's pinned friend `operator>`.
                // The ONE model of that is the AST folder's
                // (`try_fold_constant`, fold_constants.cpp), which
                // reads the category's constants; ask it rather than
                // grow a second copy here. Anything it cannot fold
                // stays unfolded, as before.
                if (expr.resolved_decl
                    && expr.resolved_decl->kind == DeclKind::Function) {
                    if (NodePtr f = semantics::try_fold_constant(expr, module_->target.info)) {
                        if (f->kind == NodeKind::IntegerLit) {
                            return static_cast<std::int64_t>(f->int_value);
                        }
                        if (f->kind == NodeKind::BoolLit) {
                            return f->keyword_id == KeywordId::True
                                ? std::int64_t{1} : std::int64_t{0};
                        }
                    }
                }
                return std::nullopt;
            }
            switch (expr.punct_id) {
                case PunctuatorId::Plus:         return *lhs + *rhs;
                case PunctuatorId::Minus:        return *lhs - *rhs;
                case PunctuatorId::Star:         return *lhs * *rhs;
                case PunctuatorId::Slash:
                    // `INT64_MIN / -1` overflows — on the host that's
                    // a SIGFPE, not a wrapped value. Refuse to fold
                    // (the caller falls back to runtime emission)
                    // rather than execute the division.
                    if (*rhs == 0) return std::nullopt;
                    if (*lhs == INT64_MIN && *rhs == -1) return std::nullopt;
                    return *lhs / *rhs;
                case PunctuatorId::Percent:
                    if (*rhs == 0) return std::nullopt;
                    if (*lhs == INT64_MIN && *rhs == -1) return std::nullopt;
                    return *lhs % *rhs;
                case PunctuatorId::Less:
                    return (*lhs <  *rhs) ? 1 : 0;
                case PunctuatorId::Greater:
                    return (*lhs >  *rhs) ? 1 : 0;
                case PunctuatorId::LessEqual:
                    return (*lhs <= *rhs) ? 1 : 0;
                case PunctuatorId::GreaterEqual:
                    return (*lhs >= *rhs) ? 1 : 0;
                case PunctuatorId::Equal:
                    return (*lhs == *rhs) ? 1 : 0;
                case PunctuatorId::NotEqual:
                    return (*lhs != *rhs) ? 1 : 0;
                case PunctuatorId::Amp:          return *lhs & *rhs;
                case PunctuatorId::Pipe:         return *lhs | *rhs;
                case PunctuatorId::Caret:        return *lhs ^ *rhs;
                // A shift count outside [0, 64) is UB in the host
                // too, so it can't be evaluated here — don't fold.
                // The left shift itself goes through `uint64_t` so a
                // value shifted into (or past) the sign bit wraps
                // instead of being host-UB.
                case PunctuatorId::LeftShift:
                    if (*rhs < 0 || *rhs >= 64) return std::nullopt;
                    return static_cast<std::int64_t>(
                        static_cast<std::uint64_t>(*lhs) << *rhs);
                case PunctuatorId::RightShift:
                    if (*rhs < 0 || *rhs >= 64) return std::nullopt;
                    return *lhs >> *rhs;
                default: return std::nullopt;
            }
        }
        case NodeKind::TernaryExpr: {
            if (expr.children.size() != 3) return std::nullopt;
            auto cond = eval_int_constexpr(*expr.children[0], vars,
                                             active_calls, depth + 1);
            if (!cond) return std::nullopt;
            const Node& branch = *cond
                ? *expr.children[1] : *expr.children[2];
            return eval_int_constexpr(branch, vars, active_calls,
                                        depth + 1);
        }
        case NodeKind::CastExpr:
        case NodeKind::NamedCast:
            // Narrowing-aware integral cast support is overkill
            // for trait initializers; just peel the cast and
            // return the inner value.
            if (expr.children.size() < 2 || !expr.children[1]) {
                return std::nullopt;
            }
            return eval_int_constexpr(*expr.children[1], vars,
                                        active_calls, depth + 1);
        case NodeKind::NameRef: {
            // Local param binding first (from a call recursion's
            // frame): direct text match.
            if (auto it = vars.find(expr.text); it != vars.end()) {
                return it->second;
            }
            // Unqualified enumerator (`enum E { Cap = 5 }; ... Cap`)
            // — same payload the QualifiedName case reads for
            // `E::Cap`. CB-239.
            if (expr.resolved_decl
                && expr.resolved_decl->kind == DeclKind::Enumerator) {
                return semantics::enumerator_value(*expr.resolved_decl, module_->target.info);
            }
            // Bound to a Variable that is usable in a constant
            // expression (a `constexpr` one, or a `const` one — see
            // `decl_usable_in_constant_expr`)? Recurse on its init.
            if (expr.resolved_decl
                && decl_usable_in_constant_expr(*expr.resolved_decl)) {
                const Node& vd = *expr.resolved_decl->ast_node;
                if (vd.kind == NodeKind::VarDecl
                    && vd.children.size() >= 3
                    && vd.children[2]) {
                    // Fresh `vars` map for the nested init —
                    // class-scope statics aren't function params.
                    std::unordered_map<std::string_view, std::int64_t>
                        fresh;
                    return eval_int_constexpr(*vd.children[2], fresh,
                                                active_calls,
                                                depth + 1);
                }
            }
            return std::nullopt;
        }
        case NodeKind::QualifiedName: {
            // `Cls<args>::name` / `ns::name` to a constexpr static
            // var OR an Enumerator. Use the leaf's `resolved_decl`
            // (set during name-resolution) to find the underlying
            // Declaration, then either recurse on its init
            // (constexpr Variable) or return the enumerator's
            // payload value (Enumerator).
            if (expr.children.empty()) return std::nullopt;
            const Node& leaf = *expr.children.back();
            const Declaration* d = leaf.resolved_decl
                ? leaf.resolved_decl : expr.resolved_decl;
            // A static data member of an explicit specialisation the
            // resolver left unpinned (`ns::X<long>::k`, the TemplateId
            // head itself qualified): the same route that bound its
            // out-of-line definition (`collect_globals_inner`) finds it.
            if (!d && current_scope_) {
                d = explicit_spec_static_member_of(expr, current_scope_);
            }
            if (!d) return std::nullopt;
            // CB-87: `E::A` where E is an enum class. The value is
            // the one enumerator fold's (n1).
            if (d->kind == DeclKind::Enumerator) {
                return semantics::enumerator_value(*d, module_->target.info);
            }
            if (!decl_usable_in_constant_expr(*d)) return std::nullopt;
            const Node& vd = *d->ast_node;
            if (vd.kind != NodeKind::VarDecl
                || vd.children.size() < 3
                || !vd.children[2]) return std::nullopt;
            std::unordered_map<std::string_view, std::int64_t> fresh;
            return eval_int_constexpr(*vd.children[2], fresh,
                                        active_calls, depth + 1);
        }
        case NodeKind::CallExpr: {
            // `f(args)` where `f` resolves to a constexpr function
            // with a `return EXPR;` body. Substitute args by name
            // into a fresh `vars` frame and recurse on the return
            // expression.
            if (expr.children.size() != 2 || !expr.children[0]
                || !expr.children[1]) return std::nullopt;
            const Node& callee = *expr.children[0];
            const Declaration* fn = nullptr;
            if (callee.kind == NodeKind::NameRef) {
                fn = callee.resolved_decl;
            } else if (callee.kind == NodeKind::QualifiedName
                        && !callee.children.empty()
                        && callee.children.back()) {
                fn = callee.children.back()->resolved_decl;
                if (!fn) fn = callee.resolved_decl;
            }
            if (!fn || fn->kind != DeclKind::Function
                || !fn->ast_node) return std::nullopt;
            // [expr.const]/5.2; a function of std/ may lack its `constexpr`.
            if (semantics::is_not_constexpr(*fn) && !belongs_to_std(*fn)) return std::nullopt;
            const Node& fdef = *fn->ast_node;
            if (fdef.kind != NodeKind::FuncDef
                || fdef.children.size() < 4) return std::nullopt;
            // Recursion guard: at most 64 active call frames of
            // the SAME FuncDef are tolerated (gcd / Euclidean
            // chains terminate well within this), but flag a
            // loop by tracking active call sets.
            if (active_calls.count(&fdef) > 64) return std::nullopt;
            const Node& params = *fdef.children[2];
            const Node& body = *fdef.children[3];
            if (params.kind != NodeKind::ParamList
                || body.kind != NodeKind::Block) return std::nullopt;
            const Node& args = *expr.children[1];
            if (args.kind != NodeKind::ArgList) return std::nullopt;
            if (args.children.size() != params.children.size()) {
                return std::nullopt;
            }
            // Build the callee's vars frame by name.
            std::unordered_map<std::string_view, std::int64_t> frame;
            for (std::size_t i = 0; i < params.children.size(); ++i) {
                const Node& pd = *params.children[i];
                if (pd.kind != NodeKind::ParamDecl
                    || pd.children.size() < 2
                    || pd.children[1]->kind != NodeKind::NameRef) {
                    return std::nullopt;
                }
                auto av = eval_int_constexpr(*args.children[i], vars,
                                                active_calls, depth + 1);
                if (!av) return std::nullopt;
                frame[pd.children[1]->text] = *av;
            }
            // Body shape: `Block(ReturnStmt(EXPR))` — the only
            // shape we evaluate. Multi-statement bodies are out
            // of scope (would need full interp-time evaluation).
            if (body.children.size() != 1
                || !body.children[0]
                || body.children[0]->kind != NodeKind::ReturnStmt
                || body.children[0]->children.empty()
                || !body.children[0]->children[0]) {
                return std::nullopt;
            }
            active_calls.insert(&fdef);
            auto r = eval_int_constexpr(
                *body.children[0]->children[0], frame, active_calls,
                depth + 1);
            // Remove once — `unordered_set::insert` returns the
            // existing slot for repeated calls but we just want
            // the depth bound; track presence rather than count.
            active_calls.erase(&fdef);
            return r;
        }
        default:
            return std::nullopt;
    }
}

// Fold a constexpr-variable's initializer expression into an IR
// constant node, when the shape is one of a small recognised set
// of literal-or-cast-of-literal forms. Returns null if the init
// doesn't reduce to a constant via these shapes — callers fall
// back to the surrounding placeholder. Bounded by `depth` so a
// pathological self-referential init (shouldn't be legal, but
// defend) doesn't recurse forever.
//
// Shapes recognised (post-ParenExpr / post-substitute):
//   IntegerLit / CharLit / BoolLit / FloatLit     — direct
//   ParenExpr(inner)                              — peel
//   UnaryOp(`-` / `+` / `~`, IntegerLit)          — negate / etc.
//   CastExpr(BuiltinType, inner)                  — type-stamp
//   CallExpr(BuiltinType, ArgList(inner))         — functional cast
//   CallExpr(NameRef alias-to-builtin,
//            ArgList(inner))                      — `size_type(-1)`
// The functional-cast / CastExpr forms preserve `inner`'s payload
// but stamp the source-level builtin type on the resulting IR
// const so downstream comparisons see the right width / signedness.
// #1397 round 2 — does this callee node name a TYPE (a functional cast
// `T(x)`) rather than a function / variable / enumerator? A builtin type
// keyword, a QualifiedType, or a name pinned to a type-kind Declaration
// does; a name pinned to a Function / Variable / Enumerator does not; an
// UNPINNED name is left to the old reading (a dependent or not-yet-bound
// type name reaches here after substitution).
static bool callee_names_type(const Node& callee) {
    // A parenthesized callee `(twice)(21)` is still that callee (a real
    // C-style cast `(T)(x)` is a CastExpr, so nothing is lost); a
    // dereferenced function pointer `(*fp)(21)` names no type.
    if (callee.kind == NodeKind::ParenExpr) {
        return !callee.children.empty() && callee.children[0]
            && callee_names_type(*callee.children[0]);
    }
    // Nor do `x.f(5)` and `[](int n) { … }(5)`, whose value was 5.
    if (callee.kind == NodeKind::UnaryOp || callee.kind == NodeKind::MemberAccess
        || callee.kind == NodeKind::LambdaExpr || callee.kind == NodeKind::CallExpr) return false;
    switch (callee.kind) {
        case NodeKind::BuiltinType:
        case NodeKind::QualifiedType:
        case NodeKind::ReferenceType:
            return true;
        default: break;
    }
    const Declaration* d = callee.resolved_decl;
    if (!d) return true;
    switch (d->kind) {
        case DeclKind::Type:
        case DeclKind::TypeAlias:
        case DeclKind::TemplateParam:
            return true;
        default:
            return false;
    }
}

IrNodePtr Lowerer::constant_as(IrNodePtr c, const TypePtr& to, const Node& src) {
    if (!c || !to) return c;
    const bool integer = c->kind == IrKind::IntConst || c->kind == IrKind::BoolConst;
    if (!is_arithmetic_kind(to) || !is_arithmetic_kind(c->type)
        || (c->kind == IrKind::FloatConst && c->type->kind == to->kind && c->type->float_.kind == to->float_.kind)) {
        c->type = to;
        return c;
    }
    const std::int64_t value = c->kind == IrKind::BoolConst ? c->bool_value : c->int_value;
    if (integer && to->kind == TypeKind::Bool) {
        c->kind = IrKind::BoolConst;
        c->bool_value = value != 0;
        c->type = to;
        return c;
    }
    const std::size_t size = to->kind == TypeKind::Int ? module_->target.info.int_rep(to->int_.kind).size : 0;
    if (integer && size > 0 && size <= sizeof(std::int64_t)) {
        c->kind = IrKind::IntConst;
        c->int_value = wide_wrap(Wide::from_words(static_cast<std::uint64_t>(value), value < 0 ? ~std::uint64_t{0} : 0),
                                 static_cast<unsigned>(size * 8),
                                 module_->target.info.is_signed(to->int_.kind)).low_i64();
        c->type = to;
        return c;
    }
    auto out = make_node(IrKind::Convert, src);
    out->type = to;
    out->children.push_back(std::move(c));
    return out;
}

IrNodePtr Lowerer::fold_constexpr_init(const Node& init, const Node& loc_src,
                              int depth) {
    if (depth > 4) return nullptr;
    if (init.kind == NodeKind::ParenExpr) {
        if (init.children.empty() || !init.children[0]) return nullptr;
        return fold_constexpr_init(*init.children[0], loc_src, depth + 1);
    }
    if (init.kind == NodeKind::IntegerLit) {
        // The literal's own type ([lex.icon]/3, `literal_type`) — it was
        // `int` whatever the suffix and value.
        TypePtr t = literal_type(init);
        if (!t) return nullptr;
        auto out = make_node(IrKind::IntConst, loc_src);
        out->int_value = init.int_value;
        out->type = t;
        return out;
    }
    if (init.kind == NodeKind::CharLit) {
        if (!init.ud_suffix.empty()) return nullptr;
        const auto value = ast_literals::character_value(init, module_->target.info);
        if (!value) return nullptr;
        auto out = make_node(IrKind::IntConst, loc_src);
        out->int_value = *value;
        out->type = character_literal_type(init);
        return out;
    }
    if (init.kind == NodeKind::BoolLit) {
        auto out = make_node(IrKind::BoolConst, loc_src);
        out->bool_value = (init.keyword_id == KeywordId::True);
        out->type = module_->types.bool_t();
        return out;
    }
    if (init.kind == NodeKind::FloatLit) {
        TypePtr t = literal_type(init);
        if (!t) return nullptr;
        auto out = make_node(IrKind::FloatConst, loc_src);
        out->float_value = init.float_value;
        out->text = init.float_spelling();   // #2300 T5
        out->type = t;
        return out;
    }
    // #1840 — not when the operator calls a user `operator-(E)`.
    if (init.kind == NodeKind::UnaryOp
        && !init.children.empty() && init.children[0]
        && !semantics::operator_may_call_user_function(init)
        && (init.punct_id == PunctuatorId::Minus
            || init.punct_id == PunctuatorId::Plus
            || init.punct_id == PunctuatorId::Tilde)) {
        IrNodePtr inner = fold_constexpr_init(*init.children[0], loc_src,
                                                depth + 1);
        if (!inner || inner->kind != IrKind::IntConst) return nullptr;
        std::int64_t v = inner->int_value;
        switch (init.punct_id) {
            case PunctuatorId::Minus: v = -v; break;
            case PunctuatorId::Plus:           break;
            case PunctuatorId::Tilde: v = ~v; break;
            default: return nullptr;
        }
        inner->int_value = v;
        // The operand is promoted ([expr.unary.op]/8): `-(unsigned char)1` is an `int`.
        TypePtr type = inner->type;
        if (type && type->kind == TypeKind::Int && module_->target.info.int_rep(type->int_.kind).size
                < module_->target.info.int_rep(::target::IntKind::Int).size)
            type = module_->types.int_t(::target::IntKind::Int);
        return constant_as(std::move(inner), type, loc_src);
    }
    // Cast / functional-cast to a builtin type — peel and stamp.
    const Node* cast_type = nullptr;
    const Node* cast_arg = nullptr;
    if (init.kind == NodeKind::CastExpr
        && init.children.size() >= 2
        && init.children[0] && init.children[1]) {
        cast_type = init.children[0].get();
        cast_arg = init.children[1].get();
    } else if (init.kind == NodeKind::CallExpr
               && init.children.size() >= 2
               && init.children[0] && init.children[1]
               && init.children[1]->kind == NodeKind::ArgList
               && init.children[1]->children.size() == 1
               && init.children[1]->children[0]
               && callee_names_type(*init.children[0])) {
        // #1397 round 2 — a one-argument CallExpr is a functional cast
        // ONLY when its callee names a TYPE; `twice(21)` with a
        // constexpr FUNCTION callee used to fold to its ARGUMENT (21
        // for 42) and belongs to the recursive evaluator below, which
        // calls it.
        cast_type = init.children[0].get();
        cast_arg = init.children[1]->children[0].get();
    } else if (init.kind == NodeKind::NamedCast
               && init.children.size() == 2
               && init.children[0] && init.children[1]) {
        // `static_cast<T>(expr)` / `reinterpret_cast` / etc. —
        // identical fold to CastExpr / functional-cast above, just
        // a different AST shape. Required so a class-scope `static
        // constexpr T npos = static_cast<T>(-1);` folds when T is a
        // using-alias chain (`size_type = std::size_t = decltype(
        // sizeof(0))`) that lower_type can chase to `unsigned long`.
        // CB-93.
        cast_type = init.children[0].get();
        cast_arg = init.children[1].get();
    }
    if (cast_type && cast_arg) {
        IrNodePtr inner = fold_constexpr_init(*cast_arg, loc_src,
                                                depth + 1);
        TypePtr to = lower_type(*cast_type);
        // A cast to a class calls a constructor.
        if (!inner || !to || to->kind == TypeKind::Struct || to->kind == TypeKind::Array
            || to->kind == TypeKind::Reference) return nullptr;
        return constant_as(std::move(inner), to, loc_src);
    }
    // Anything else (`(N < 0 ? -N : N) * sign / gcd(N, D)`, `1u - 2`) is the
    // AST folder's, whose literal has the type of the expression. What it
    // cannot fold is lowered as the initializer of an object.
    if (NodePtr value = semantics::try_fold_constant(init, st_, current_scope_, /*enumerators=*/true);
        value && (value->kind == NodeKind::IntegerLit || value->kind == NodeKind::BoolLit)) {
        return fold_constexpr_init(*value, loc_src, depth);
    }
    return nullptr;
}

// #2201: a constant initializer does not make the variable a prvalue.
// Materialize only members reached by runtime lowering; the AST constant
// evaluator still folds unevaluated/constant-expression uses without storage.
IrNodePtr Lowerer::constexpr_member_object(const Declaration& d,
                                           const Node& src) {
    if (!d.is_constexpr || !d.is_static_member || !d.ast_node) return nullptr;
    const Node& vd = *d.ast_node;
    if (vd.kind != NodeKind::VarDecl || vd.children.size() < 3
        || !vd.children[0] || !vd.children[2]) return nullptr;
    GlobalVar* object = nullptr;
    if (auto it = global_var_map_.find(&d); it != global_var_map_.end()) {
        object = it->second;
    } else {
        Scope* saved_scope = current_scope_;
        if (d.owning_scope) current_scope_ = d.owning_scope;
        TypePtr type = lower_type(*vd.children[0]);
        if (in_sizeof_operand_) {
            current_scope_ = saved_scope;
            auto out = placeholder(src, "unevaluated constexpr member");
            out->type = type;
            return out; // sizeof discards the expression, keeping only its type.
        }
        IrNodePtr init = fold_constexpr_init(*vd.children[2], src);
        current_scope_ = saved_scope;
        if (!type || type->kind == TypeKind::Struct
            || type->kind == TypeKind::Array) return nullptr;
        // A constexpr reference denotes its referent, not an initializer
        // copy. Let the ordinary global reference-binding path initialize it.
        if (type->kind == TypeKind::Reference) init.reset();
        init = constant_as(std::move(init), type, src);
        auto gv = std::make_unique<GlobalVar>();
        std::string_view owner;
        if (d.owning_scope && d.owning_scope->ast_node) {
            auto it = class_ast_to_ir_.find(NodeKey{d.owning_scope->ast_node});
            if (it != class_ast_to_ir_.end() && it->second) owner = it->second->name;
        }
        if (owner.empty() && d.owning_scope && d.owning_scope->owning_decl)
            owner = d.owning_scope->owning_decl->name;
        gv->name = st_.intern(std::string(owner) + "::" + std::string(d.name));
        gv->type = type;
        gv->init = std::move(init);
        gv->start_loc = vd.start_loc;
        gv->ast_back = &vd;
        gv->is_constexpr = true;
        gv->definition_on_use = static_definition_on_use(d.owning_scope);
        object = gv.get();
        global_var_map_[&d] = object;
        if (!object->init) constexpr_member_scopes_[object] = d.owning_scope;
        module_->globals.push_back(std::move(gv));
    }
    auto out = make_node(IrKind::GlobalRef, src);
    out->global_ref = object;
    out->type = object->type;
    return out;
}

// #3152 — a block-scope `static` / `thread_local` variable of ANOTHER
// body, named (never captured, [expr.prim.lambda.capture]/7) in a
// closure's `operator()`: the variable's ONE Variable (the interpreter
// keys a static's storage by it, so every function naming it shares the
// cell). Lowered before its owner — a closure's body is queued before
// the function the lambda sits in, and a constructor template minted by
// a namespace-scope or member initializer (#1092) is lowered after every
// closure — the closure MAKES it and parks it in
// `unlowered_static_locals_`; the owner's `lower_var_decl` adopts it.
// Null for any other name.
IrNodePtr Lowerer::lower_named_static_local(const Declaration& d,
                                            const Node& n) {
    // A static declared in a discarded `if constexpr` statement outside a
    // template: the statement is still checked, so the closures of its
    // lambdas are lowered, but none is ever built — only code inside the
    // statement can name the static, and the lambda-expressions there are
    // never evaluated ([stmt.if]/2). An lvalue of the declared type over
    // a Placeholder keeps such a body typed. (In a template instance the
    // closures are not lowered at all: `mark_superseded_pattern_closures`.)
    if (!d.ast_node && d.kind == DeclKind::Variable && d.is_static_local
        && d.owning_scope
        && (d.owning_scope->kind == ScopeKind::Block
            || d.owning_scope->kind == ScopeKind::Function)) {
        auto freed = st_.freed_static_types.find(&d);
        if (freed == st_.freed_static_types.end() || !freed->second) {
            return nullptr;
        }
        IrNodePtr cell = static_cell_over_placeholder(
            n, d, *freed->second,
            "static local '" + std::string(n.text)
                + "' of a discarded `if constexpr` statement (#3152)");
        return cell && cell->type ? std::move(cell) : nullptr;
    }
    if (d.kind != DeclKind::Variable || !d.is_static_local
        || !d.owning_scope
        || (d.owning_scope->kind != ScopeKind::Block
            && d.owning_scope->kind != ScopeKind::Function)
        || !d.ast_node || d.ast_node->kind != NodeKind::VarDecl) {
        return nullptr;
    }
    // A static of a LAMBDA's body, named in a lambda nested in it that
    // does not capture it (a capturing one still does, through its
    // field: `bind_capture_types.cpp`): the declaration this names lies in the
    // lambda-expression's own body, and the enclosing closure's
    // `operator()` lowers a COPY of it — the object is the copy's
    // (`lambda_static_copy`). With no copy on record no lowered body
    // ever carries this node: rejected (`report_lowering_error`: when
    // the closure's unit is used, for instance code), instead of a
    // second object.
    const Node* key = d.ast_node;
    for (int hop = 0; hop < 8; ++hop) {
        auto copy = st_.lambda_static_copy.find(key);
        if (copy == st_.lambda_static_copy.end() || !copy->second
            || copy->second->kind != NodeKind::VarDecl
            || copy->second->children.size() < 2 || !copy->second->children[1]
            || key->children.size() < 2 || !key->children[1]
            || copy->second->children[1]->text != key->children[1]->text) {
            break;
        }
        key = copy->second;
    }
    for (const Scope* sc = d.owning_scope; sc && key == d.ast_node;
         sc = sc->parent) {
        if (sc->kind == ScopeKind::Block) continue;
        if (sc->kind == ScopeKind::Function && sc->ast_node
            && sc->ast_node->kind == NodeKind::LambdaExpr
            && !static_local_vars_.count(key)) {
            report_lowering_error(diag_loc(n),
                "cpplet cannot yet name the static local '"
                    + std::string(n.text)
                    + "' of an enclosing lambda's body from a nested lambda "
                      "that does not capture it (#3152)");
            std::string why = "static local '" + std::string(n.text)
                              + "' rejected above (#3152)";
            if (d.ast_node->children.empty() || !d.ast_node->children[0])
                return placeholder(n, why);
            return static_cell_over_placeholder(
                n, d, *d.ast_node->children[0], std::move(why));
        }
        break;
    }
    Variable* var = nullptr;
    if (auto it = static_local_vars_.find(key); it != static_local_vars_.end()) {
        var = it->second;
    } else {
        // Made here only for a closure's body: the owner's own uses
        // follow its declaration and find it in `var_map_`. The closure
        // test reads the LEAF (#3169): `name` carries the owner prefix,
        // `nn::__lambda_0` in a namespace, `{anonymous}::__lambda_0` in
        // an unnamed one.
        const Node& vd = *d.ast_node;
        if (static_locals_finished_ || !current_fn_ || !current_class_
            || current_class_->leaf.rfind("__lambda_", 0) != 0
            || vd.children.size() < 2 || !vd.children[0]
            || !vd.children[1] || vd.children[1]->kind != NodeKind::NameRef) {
            return nullptr;
        }
        // The declared type, read in the declaration's own scope exactly
        // as `lower_var_decl` reads it (an array bound deduced from the
        // initializer included).
        Scope* saved_scope = current_scope_;
        current_scope_ = d.owning_scope;
        TypePtr declared = lower_type(*vd.children[0]);
        if (!declared) {
            declared = deduced_array_type(
                *vd.children[0],
                (vd.children.size() >= 3 && vd.children[2])
                    ? vd.children[2].get() : nullptr);
        }
        current_scope_ = saved_scope;
        if (!declared) return nullptr;
        auto v = std::make_unique<Variable>();
        v->name = vd.children[1]->text;
        v->type = declared;
        v->start_loc = vd.start_loc;
        v->ast_back = &vd;
        // Static storage until adopted: `lower_var_decl` re-derives both
        // flags from the declaration's own specifiers.
        v->is_static = true;
        var = v.get();
        static_local_vars_[key] = var;
        unlowered_static_locals_[key] = std::move(v);
    }
    if (auto parked = unlowered_static_locals_.find(key);
        parked != unlowered_static_locals_.end() && current_fn_) {
        auto& users = unlowered_static_users_[key];
        if (std::find(users.begin(), users.end(), current_fn_) == users.end())
            users.push_back(current_fn_);
    }
    auto out = make_node(IrKind::VarRef, n);
    out->var_ref = var;
    out->type = var->type;
    return out;
}

// #3152 — an lvalue of the declared type `type` (read in `d`'s scope)
// over a Placeholder, for a use that never runs or that the lowering has
// already rejected: keeps the body typed (`++s`, `s = 5`, `&s`), so no
// untyped-operand diagnostic stacks on it. The bare Placeholder when the
// type does not lower.
IrNodePtr Lowerer::static_cell_over_placeholder(const Node& n,
                                                const Declaration& d,
                                                const Node& type,
                                                std::string why) {
    Scope* saved_scope = current_scope_;
    current_scope_ = d.owning_scope;
    TypePtr declared = lower_type(type);
    current_scope_ = saved_scope;
    auto cell = placeholder(n, why);
    if (!declared || declared->kind == TypeKind::Reference) return cell;
    cell->type = module_->types.pointer_to(declared);
    auto out = make_node(IrKind::UnaryOp, n);
    out->un_op = UnOp::Deref;
    out->type = declared;
    out->children.push_back(std::move(cell));
    return out;
}

// #3152 — after the last body drain, a parked static (above) whose
// declaration no lowered body carried. Only a closure that names it made
// it, and its lambda-expression lies in the static's own block (nothing
// else can name the static), so the closure is built only by running a
// body that was not lowered. No shape is known to reach here — the
// closure of a lambda in a template nothing instantiates, or in a
// discarded `if constexpr` arm of an instance, is not lowered
// (`mark_superseded_pattern_closures`, #3155); a static of a discarded
// statement outside a template has no declaration node left and gets the
// never-run cell above; a lambda body's static with no copy on record is
// rejected above — so this is a backstop, not a fallback: every use
// becomes a Placeholder instead of a second, silently zero-initialized
// object, and the closure's unit is rejected when it is used
// (`file_deferred`: at once for a closure of an always-instantiated
// body). The Variable joins the first user's locals (static storage:
// no frame slot).
void Lowerer::finish_unlowered_static_locals() {
    static_locals_finished_ = true;
    for (auto& [key, owned] : unlowered_static_locals_) {
        if (!owned) continue;
        Variable* var = owned.get();
        Function* user = nullptr;
        bool reported = false;
        std::string why = "static local '";
        why.append(var->name.data(), var->name.size());
        why += "' whose declaration is never lowered (#3152)";
        std::function<void(IrNodePtr&)> rewrite = [&](IrNodePtr& slot) {
            if (!slot) return;
            if (slot->kind == IrKind::VarRef && slot->var_ref == var
                && slot->ast_back) {
                const Node& at = *slot->ast_back;
                auto cell = placeholder(at, why);
                cell->type = var->type
                    ? module_->types.pointer_to(var->type) : nullptr;
                auto deref = make_node(IrKind::UnaryOp, at);
                deref->un_op = UnOp::Deref;
                deref->type = var->type;
                deref->children.push_back(std::move(cell));
                slot = std::move(deref);
                if (!reported) {
                    reported = true;
                    file_deferred(unit_of_body(user), diag_loc(at),
                                  "the declaration of static local '"
                                      + std::string(var->name)
                                      + "' is never lowered (#3152)");
                }
                return;
            }
            for (auto& c : slot->children) rewrite(c);
            for (auto& c : slot->cleanup) rewrite(c);
        };
        auto users = unlowered_static_users_.find(key);
        Function* keeper = nullptr;
        if (users != unlowered_static_users_.end()) {
            for (Function* fn : users->second) {
                if (!fn) continue;
                if (!keeper) keeper = fn;
                user = fn;
                reported = false;
                rewrite(fn->body);
            }
        }
        // Every parked Variable was made in a closure body, which is its
        // first user, so there is always a keeper.
        if (keeper) keeper->locals.push_back(std::move(owned));
    }
    unlowered_static_locals_.clear();
    unlowered_static_users_.clear();
}

IrNodePtr Lowerer::lower_name_ref(const Node& n) {
    if (diagnose_dependent_base_name(n))
        return placeholder(n, "unqualified dependent base member");
    if (!current_scope_) return placeholder(n, "no enclosing scope");
    // Phase-1 binding fast path: when `mark_dependent_names` already
    // captured a non-dependent Declaration on the NameRef, skip
    // ordinary lookup entirely. This is both a perf win and the
    // C++ [temp.res] guarantee that non-dependent names bind once
    // at template definition and don't re-resolve at instance.
    LookupResult res;
    if (n.resolved_decl) {
        res.candidates.push_back(const_cast<Declaration*>(n.resolved_decl));
    } else {
        LookupRequest req;
        req.path = {n.text};
        req.from_scope = current_scope_;
        req.kind = LookupKind::Ordinary;
        req.tu = n.tu_index;
        apply_global_qualifier(st_, n, req);
        res = lookup_declared_before(st_, req, n.tu_order);   // #2612
    }

    if (in_static_assert_ && res.candidates.size() == 1) {
        const auto it = const_local_arrays_.find(res.candidates.front());
        if (it != const_local_arrays_.end() && it->second) {
            auto ref = make_node(IrKind::GlobalRef, n);
            ref->global_ref = it->second;
            ref->type = it->second->type;
            return ref;
        }
    }

    if (res.is_ambiguous && is_global_qualified_name(n)) {
        const std::string message = "qualified lookup of '" + std::string(n.text) + "' is ambiguous";
        if (deleted_call_reported_.insert(NodeKey{&n}).second)
            report_lowering_error(diag_loc(n), message);
        return placeholder(n, message);
    }

    // A using-declaration can pin a template primary's static before
    // its base instance exists. Ask the shared class-member lookup set
    // for the entity that entry denotes now, without rebinding ordinary
    // non-dependent names at the template use site.
    if (res.candidates.size() == 1 && current_class_
        && current_class_->ast_back) {
        const Declaration* pin = res.candidates.front();
        if (pin && pin->kind == DeclKind::Variable && pin->is_static_member
            && !global_var_map_.count(pin)) {
            const Scope* cs = st_.scope_for(current_class_->ast_back);
            std::vector<Declaration*> members;
            class_own_member_set(cs, n.text, members);
            if (members.size() == 1 && global_var_map_.count(members.front()))
                res.candidates = {members.front()};
        }
    }

    // First-pass: a single ordinary-lookup hit that names a known
    // local / parameter or own class field.
    if (res.candidates.size() == 1) {
        const Declaration* d = res.candidates.front();
        if (d->kind == DeclKind::Enumerator) {
            return enumerator_constant(*d, n);
        }
        if (d->kind == DeclKind::Variable) {
            if (auto bf = bitfield_binding_map_.find(d);
                bf != bitfield_binding_map_.end()) {
                // #2300 T7c — a structured binding to a bit-field.
                auto sb = make_node(IrKind::VarRef, n);
                sb->var_ref = bf->second.sb;
                sb->type = bf->second.sb_type;
                IrNodePtr obj = bf->second.base_path.empty()
                    ? std::move(sb)
                    : build_field_chain(std::move(sb), bf->second.base_cls,
                                        bf->second.base_path, false, n);
                auto out = make_node(IrKind::FieldAccess, n);
                out->class_ref = bf->second.cls;
                out->field_index = bf->second.index;
                out->type = bf->second.type;
                out->children.push_back(std::move(obj));
                return out;
            }
            if (auto it = var_map_.find(d); it != var_map_.end()) {
                auto out = make_node(IrKind::VarRef, n);
                out->var_ref = it->second;
                out->type = it->second->type;
                return out;
            }
            if (auto it = global_var_map_.find(d);
                it != global_var_map_.end()) {
                auto out = make_node(IrKind::GlobalRef, n);
                out->global_ref = it->second;
                out->type = it->second->type;
                return out;
            }
            if (IrNodePtr cell = lower_named_static_local(*d, n)) return cell;
            if (auto object = constexpr_member_object(*d, n)) return object;
            // In a lambda that does not capture it, a constant is the variable itself
            // ([expr.prim.lambda.capture]/7), not the copy in a closure around it: a
            // member of that closure, or, in an instance, its Capture.
            {
                const Scope* const own = current_class_ && current_class_->ast_back
                    ? st_.scope_for(current_class_->ast_back) : nullptr;
                const bool copy = d->ast_node && d->ast_node->kind == NodeKind::Capture
                    ? !(own && own->lambda_enclosing && own->find_direct(n.text))
                    : d->owning_scope && d->owning_scope->kind == ScopeKind::Class
                        && d->owning_scope->lambda_enclosing && d->owning_scope != own;
                const Declaration* const v = copy ? entity_behind_capture(st_, *d, n.tu_order) : nullptr;
                if (v) d = v;
            }
            // #3136 — an AUTOMATIC variable of an enclosing function,
            // named in a lambda's body without a capture: the closure's
            // frame has no slot for it (var_map_ missed above), and the
            // lookup's capture filter (lookup.cpp `crossing_needs_capture`)
            // lets it through only where no capture is needed. In an
            // unevaluated operand (`sizeof(arr[0])`, [expr.prim.lambda.
            // capture]/7) only its DECLARED type matters: a typed
            // Placeholder that is never executed, like
            // `constexpr_member_object`'s — so the operand's whole
            // expression (`arr[0]`, `x + 1`) types, not just a bare name.
            const bool enclosing_automatic = d->owning_scope
                && (d->owning_scope->kind == ScopeKind::Block
                    || d->owning_scope->kind == ScopeKind::Function)
                && !d->is_static_local && d->ast_node
                && (d->ast_node->kind == NodeKind::VarDecl
                    || d->ast_node->kind == NodeKind::ParamDecl)
                && !d->ast_node->children.empty()
                && d->ast_node->children[0];
            if (enclosing_automatic && in_sizeof_operand_) {
                Scope* saved_scope = current_scope_;
                current_scope_ = d->owning_scope;
                // A parameter's `T a[N]` is `T*` ([dcl.fct]/5): the
                // type its slot has in the enclosing function.
                TypePtr declared =
                    d->ast_node->kind == NodeKind::ParamDecl
                        ? lower_param_type(*d->ast_node->children[0])
                        : lower_type(*d->ast_node->children[0]);
                current_scope_ = saved_scope;
                if (declared && declared->kind == TypeKind::Reference
                    && declared->pointee) {
                    declared = declared->pointee;
                }
                if (declared) {
                    auto out = placeholder(n, "unevaluated enclosing local");
                    out->type = declared;
                    return out;
                }
            }
            // `p.x` of a `constexpr` object `p` in the body of a lambda that does not capture it, or of
            // a local class ([basic.def.odr]/5): the object has one value, whichever call made it.
            if (enclosing_automatic && d->is_constexpr && d->ast_node->kind == NodeKind::VarDecl) {
                Scope* const saved_scope = std::exchange(current_scope_, d->owning_scope);
                const TypePtr type = lower_type(*d->ast_node->children[0]);
                current_scope_ = saved_scope;
                if (type && (type->kind == TypeKind::Struct || type->kind == TypeKind::Array)) {
                    auto object = std::make_unique<GlobalVar>();
                    object->name = st_.intern("__constant_" + std::string(d->name) + "_"
                                              + std::to_string(module_->globals.size()));
                    object->type = type;
                    object->start_loc = d->ast_node->start_loc;
                    object->ast_back = d->ast_node;
                    object->is_constexpr = true;
                    constexpr_member_scopes_[object.get()] = d->owning_scope;
                    auto out = make_node(IrKind::GlobalRef, n);
                    out->global_ref = global_var_map_[d] = object.get();
                    out->type = type;
                    module_->globals.push_back(std::move(object));
                    return out;
                }
            }
            // Class member found via ordinary lookup (own only).
            if (current_class_ && this_var_
                && d->ast_node
                && d->owning_scope
                && d->owning_scope->kind == ScopeKind::Class) {
                std::vector<std::size_t> path;
                bool ambiguous = false;
                if (find_field(current_class_, n.text, path, ambiguous,
                               d)) {
                    return synthesize_this_field_access(n, path);
                }
            }
            // In the body of a closure made for an instance, the initializer
            // of a nested init-capture (`[z = x]`) names the Capture of `x`
            // itself: the member that holds the same variable.
            if (current_class_ && this_var_ && d->ast_node && d->ast_node->kind == NodeKind::Capture) {
                std::vector<std::size_t> path;
                bool ambiguous = false;
                const Scope* cls = current_class_->ast_back ? st_.scope_for(current_class_->ast_back) : nullptr;
                const auto* member = cls && cls->lambda_enclosing ? cls->find_direct(n.text) : nullptr;
                const auto behind = [&](const Declaration& capture) {
                    const Declaration* v = entity_behind_capture(st_, capture, n.tu_order);
                    return v ? v : init_capture_behind(st_, capture, n.tu_order);
                };
                const Declaration* entity = member && member->size() == 1 ? behind(*member->front()) : nullptr;
                const Declaration* named = entity ? behind(*d) : nullptr;
                // An init-capture is the member itself: no other is in between.
                if (named && (entity == named || (entity == member->front() && named == d))
                    && find_field(current_class_, n.text, path, ambiguous, member->front()) && !ambiguous)
                    return synthesize_this_field_access(n, path);
            }
            // `static constexpr` (or `static const`) class member
            // referenced UNQUALIFIED from inside another member fn
            // body — `return npos;` inside `X::find()` where `X`
            // declares `static constexpr size_type npos = -1;`.
            // The variable isn't in `var_map_` (no per-instance
            // storage) or `global_var_map_` (it's class-scoped),
            // and `find_field` skips statics (they don't occupy a
            // field slot in the layout). Same literal-init fold
            // the QualifiedName path uses for `X::npos`.
            // #3136 — and the read of an enclosing `const int n = 36;`
            // folds like a constexpr one: an lvalue-to-rvalue conversion
            // of a variable usable in constant expressions is no odr-use
            // ([basic.def.odr]/5), so the lambda holds no capture of it.
            if ((d->is_constexpr
                 || (enclosing_automatic
                     && decl_usable_in_constant_expr(*d)))
                && d->ast_node) {
                const Node* vd = d->ast_node;
                const Node* init = nullptr;
                const Node* var_type = nullptr;
                if (vd->kind == NodeKind::VarDecl
                    && vd->children.size() >= 3
                    && vd->children[2]) {
                    init = vd->children[2].get();
                    var_type = vd->children[0].get();
                }
                if (init) {
                    // Anchor `current_scope_` to the declaring
                    // class's scope so `fold_constexpr_init` /
                    // `lower_type` lookups of class-scope aliases
                    // (`size_type` etc.) resolve. See the
                    // matching note in `lower_qualified_name`.
                    Scope* saved_scope = current_scope_;
                    if (d->owning_scope) current_scope_ = d->owning_scope;
                    IrNodePtr folded = fold_constexpr_init(*init, n);
                    if (folded && var_type) {
                        if (TypePtr declared = lower_type(*var_type)) {
                            folded = constant_as(std::move(folded), declared, n);
                        }
                    }
                    current_scope_ = saved_scope;
                    if (folded) return folded;
                }
            }
        }
        // Function name in expression position — function-to-
        // pointer decay per [conv.func]. Yields a `FuncAddr`
        // typed as `Pointer(Function(ret, params))`. Both
        // ordinary calls (`f(x)` — picker downstream rewrites
        // to direct `Call`) and indirect uses (`int(*fp)(int) = f;`,
        // `g(f);` where `g` takes a fn-ptr) flow through this
        // path; the lower_call_expr layer collapses the direct-
        // call case back to a known-callee `Call` so the
        // common path doesn't go indirect.
        if (d->kind == DeclKind::Function && d->ast_node) {
            if (IrNodePtr fa = lower_function_name_ref(n, res.candidates)) {
                return fa;
            }
        }
    }

    // No ad-hoc inherited-member fallback here: `walk_chain` in
    // [`lookup.cpp`](../semantics/lookup.cpp) now walks the
    // transitive `Declaration::bases` chain when entering a Class
    // scope, so the first-pass `find_field` block above already
    // handles inherited names — the resolved Declaration is a
    // base-class member, `find_field` returns its nested-subobject
    // path, and we synthesise the `this->base.field` access. The
    // ambiguity branch surfaces through `LookupResult::is_ambiguous`
    // (set by walk_chain) plus `find_field`'s own diamond detection
    // at the IR level.
    //
    // C9 (P2169) placeholder variables — a NameRef whose text is
    // `_` reaching here means two or more `_` declarations are in
    // scope (the resolver leaves `resolved_decl` null for ambiguous
    // names). Per [basic.scope.declarative]/4 in C++26, this is an
    // ill-formed lookup. Emit a compile-time diagnostic in addition
    // to the runtime placeholder.
    if (n.text == "_") {
        DiagnosticLocation loc;
        loc.line = n.start_loc.line;
        loc.column = n.start_loc.column;
        diag_.error(loc,
            "name '_' is ill-formed in expression context — multiple "
            "placeholder declarations are in scope ([basic.scope."
            "declarative]/4)");
    }
    // #690 / #1411 — [over.over] with the context's target type, then
    // the "declaration + definition are ONE entity" collapse. Both live
    // in `lower_function_name_ref` since #1447, which is also what the
    // QUALIFIED spelling `&ns::g` now reaches. Last resort, right
    // before the Placeholder, so nothing that already resolves changes
    // shape.
    if (IrNodePtr fa = lower_function_name_ref(n, res.candidates)) {
        return fa;
    }
    // #3152 — a static the lookup no longer reaches from here (its
    // declaration went with a discarded `if constexpr` statement, whose
    // scopes were unbound): the declaration the resolver pinned decides.
    if (res.candidates.empty() && n.resolved_decl) {
        if (IrNodePtr cell = lower_named_static_local(*n.resolved_decl, n)) {
            return cell;
        }
    }
    // #979 — name the identifier and whether lookup found candidates
    // it couldn't pick between, or nothing at all, instead of a bare
    // bucket.
    std::string cand_desc = res.candidates.empty()
        ? std::string("no decl")
        : (std::to_string(res.candidates.size()) + " candidate"
           + (res.candidates.size() == 1 ? "" : "s"));
    return mark_overload_set(placeholder(n, "ambiguous or unresolved name: "
        + std::string(n.text) + " (" + cand_desc + ")"), res.candidates);
}

// See lower_internal.h.
IrNodePtr Lowerer::mark_overload_set(IrNodePtr node, const std::vector<const Declaration*>& cands) {
    if (!node || cands.size() < 2) return node;
    for (const Declaration* c : cands)
        if (!c || c->kind != DeclKind::Function) return node;
    overload_sets_.push_back(cands);
    node->overload_set = static_cast<std::uint32_t>(overload_sets_.size());
    return node;
}

// See lower_internal.h.
void Lowerer::select_from_overload_set(IrNodePtr& e, TypePtr want) {
    if (!e || e->overload_set == 0 || e->overload_set > overload_sets_.size() || !e->ast_back) return;
    TypePtr fn = want;
    if (fn && fn->kind == TypeKind::Reference) fn = fn->pointee;
    if (fn && fn->kind == TypeKind::Pointer) fn = fn->pointee;
    if (!fn || fn->kind != TypeKind::Function) return;
    if (e->type && e->type->kind == TypeKind::Pointer && function_pointer_type_compatible(e->type->pointee, fn))
        return;
    IrNodePtr picked;
    {
        TargetTypeScope target(*this, want);
        picked = select_overload_by_target(*e->ast_back, overload_sets_[e->overload_set - 1]);
    }
    if (!picked) return;
    picked->tu_index = e->tu_index;
    const Function* f = picked->callee;
    if (f->owning_class && !f->is_static)
        picked->type = module_->types.member_function_pointer_to(picked->type->pointee, f->owning_class);
    e = std::move(picked);
}

// #1447 — see the contract note on the declaration in lower_internal.h.
IrNodePtr Lowerer::lower_function_name_ref(
        const Node& n, const std::vector<const Declaration*>& cands) {
    // Build the decayed pointer for a picked `ir::Function`
    // ([conv.func]). One spelling, so the three arms below cannot
    // drift in the function type they stamp.
    auto decay = [&](Function* target) -> IrNodePtr {
        // #1411 — the name may be pinned to the body-less DECLARATION
        // while the definition lives further down the TU (or, under
        // `--program`, in another TU). A direct call already redirects
        // (CB-167); the decayed pointer must too, or the indirect call
        // traps with "function 'f' has no body".
        target = prefer_definition_over_declaration(target);
        auto out = make_node(IrKind::FuncAddr, n);
        out->callee = target;
        out->type = module_->types.pointer_to(
            function_type_of(module_->types, *target));
        return refuse_member_fn_qual_mismatch(n, std::move(out));
    };
    // One candidate: plain function-to-pointer decay. Both ordinary
    // calls (`f(x)` — the picker downstream rewrites to a direct
    // `Call`) and indirect uses (`int(*fp)(int) = f;`, `g(f);` where
    // `g` takes a fn-ptr) flow through here; `lower_call_expr`
    // collapses the direct-call case back to a known-callee `Call` so
    // the common path doesn't go indirect.
    if (cands.size() == 1) {
        const Declaration* d = cands.front();
        if (d && d->kind == DeclKind::Function && d->ast_node) {
            auto it = fn_ast_to_ir_.find(NodeKey{d->ast_node});
            if (it != fn_ast_to_ir_.end() && it->second) {
                return decay(it->second);
            }
        }
        return nullptr;
    }
    // #690 — [over.over]: the name is an overload set, but the context
    // supplies a function-pointer target type that selects exactly one
    // of them (`int (*p)(double) = f;`).
    if (IrNodePtr picked = select_overload_by_target(n, cands)) {
        return picked;
    }
    // #1411 — a function DECLARED and then DEFINED is ONE entity, but
    // collection gives each spelling its own `ir::Function` (CB-167),
    // so ordinary lookup hands back one candidate per DECLARATION and
    // `resolved_decl` stays null because the resolver reads the set as
    // ambiguous. Taking the name in expression position (`&fp`,
    // `int (*p)() = fp;`) then reached the Placeholder below and
    // trapped, while a direct CALL to the same name linked fine — the
    // everyday two-TU shape under `--program`, where TU1's declaration
    // and TU2's definition are two twins of one function.
    //
    // "One entity" is PROVED here, never guessed (round 1 of this fix
    // was rejected for guessing): every candidate must be a function
    // whose IR twin is `same_signature` — which since this issue
    // compares the HOME NAMESPACE, so `a::g` and `b::g` are two
    // entities — AND carry the same return type, which `same_signature`
    // deliberately does not compare (it is not part of a C++
    // signature), AND at most one of them may be a DEFINITION, because
    // two bodies for one signature is an ODR violation, not an entity.
    // Anything short of that keeps the pre-#1411 behaviour: the
    // Placeholder below, i.e. a loud trap rather than a silent pick.
    //
    // This runs AFTER the [over.over] arm above on purpose: when the
    // context supplies a target type, [over.over] is the standard's
    // answer and it discriminates on the full function type (return
    // type included), so `int (*p)(int) = &rt;` over `a::rt`/`b::rt`
    // must reach it first.
    {
        Function* pick = nullptr;
        bool one_entity = true;
        bool saw_definition = false;
        for (const Declaration* c : cands) {
            if (!c || c->kind != DeclKind::Function || !c->ast_node) {
                one_entity = false;
                break;
            }
            auto it = fn_ast_to_ir_.find(NodeKey{c->ast_node});
            if (it == fn_ast_to_ir_.end() || !it->second) {
                one_entity = false;
                break;
            }
            Function* f = it->second;
            if (f == pick) continue;
            const bool is_def = callable_select::is_definition(*f);
            if (!pick) {
                pick = f;
                saw_definition = is_def;
                continue;
            }
            if (!callable_select::same_signature(*pick, *f)
                || pick->return_type != f->return_type
                || (is_def && saw_definition)) {
                one_entity = false;
                break;
            }
            if (is_def) {
                pick = f;
                saw_definition = true;
            }
        }
        if (one_entity && pick) return decay(pick);
    }
    return nullptr;
}

// #1447 — see the contract note on the declaration in lower_internal.h.
std::vector<const Declaration*> Lowerer::qualified_function_candidates(
        const Node& n, const Declaration* pinned) {
    std::vector<const Declaration*> out;
    auto keep = [&](const Declaration* d) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) return;
        for (const Declaration* have : out) {
            if (have == d) return;
        }
        out.push_back(d);
    };
    // Qualified lookup of the whole component path — `ns::g`,
    // `a::b::g`. Every component must be a plain NameRef: a TemplateId
    // head (`ns::t<int>`) or a decltype-qualifier is a different
    // question and stays with the existing routes.
    LookupRequest req;
    bool plain_path = !n.children.empty();
    for (const auto& c : n.children) {
        if (!c || c->kind != NodeKind::NameRef) { plain_path = false; break; }
        req.path.push_back(c->text);
    }
    if (plain_path && req.path.size() >= 2) {
        req.from_scope = current_scope_ ? current_scope_ : &st_.root();
        req.kind = LookupKind::Ordinary;
        req.tu = n.tu_index;
        LookupResult res = lookup(st_, req);
        for (const Declaration* d : res.candidates) keep(d);
    }
    // The resolver's own pin is kept in the set (and is the whole set
    // when the walk above found nothing): a name the re-lookup cannot
    // reproduce — an instantiated member, a using-declaration's target
    // — must still decay exactly as it did before this route existed.
    keep(pinned);
    // #1983 r2 — a class-template-INSTANCE qualifier (`&Tm<int>::g`)
    // is not a plain path, so the walk above never ran and the set was
    // the resolver's one pin: [over.over] then had nothing to choose
    // from and `int (Tm<int>::*p)() const = &Tm<int>::g;` decayed the
    // pinned non-const `g` SILENTLY. The name denotes every member
    // function of that name in the pinned member's own class scope
    // ([class.member.lookup]); add them, so the target type selects.
    if (pinned && pinned->kind == DeclKind::Function
        && pinned->owning_scope
        && pinned->owning_scope->kind == ScopeKind::Class) {
        if (const auto* same_name =
                pinned->owning_scope->find_direct(pinned->name)) {
            for (const Declaration* d : *same_name) keep(d);
        }
    }
    return out;
}

// #1983 r2 — [conv.mem]/2 converts a pointer to member function only
// to a pointer to member of a DERIVED class with the SAME function
// type, and [conv.fctptr] only drops `noexcept`: a member function's
// cv / ref qualifiers never convert. So when the context names a
// function-pointer target (`overload_target_`, the [over.over] datum)
// and the lone candidate's type differs from it ONLY in `fn_quals`
// (`int (M::*p)() const = &M::f;` with a non-const `f`, or the `&` /
// `&&` twins), the program is ill-formed — loud here instead of a
// FuncAddr whose type silently disagrees with its slot. Every other
// difference is left to the existing conversion paths (one-sided:
// only the qualifier bits this issue made part of the type).
IrNodePtr Lowerer::refuse_member_fn_qual_mismatch(const Node& n,
                                                  IrNodePtr fa) {
    TypePtr want = overload_target_;
    if (want && want->kind == TypeKind::Reference) want = want->pointee;
    if (want && want->kind == TypeKind::Pointer) want = want->pointee;
    if (!want || want->kind != TypeKind::Function) return fa;
    if (!fa || !fa->type || fa->type->kind != TypeKind::Pointer
        || !fa->type->pointee
        || fa->type->pointee->kind != TypeKind::Function) {
        return fa;
    }
    TypePtr have = fa->type->pointee;
    if (function_pointer_type_compatible(have, want)
        || have->fn_quals == want->fn_quals) return fa;
    TypePtr requal = module_->types.function_of(
        have->return_type, have->param_types, want->fn_quals);
    if (requal != want) return fa;
    return placeholder(n,
        "pointer to member function: the member's cv / ref qualifiers "
        "do not match the target type " + spell_ir_type_for_reason(
            module_->types.pointer_to(want))
        + " ([conv.mem]: no conversion changes them)");
}

// [over.over] — narrow an overload set with the destination type.
// See the declaration in lower_internal.h for the contract.
IrNodePtr Lowerer::select_overload_by_target(
        const Node& n, const std::vector<const Declaration*>& cands) {
    TypePtr want = overload_target_;
    // `int (&r)(double) = f;` binds a reference to the function
    // itself; `int (*p)(double) = f;` decays. Peel both spellings
    // down to the bare `Function` type we compare against.
    if (want && want->kind == TypeKind::Reference) want = want->pointee;
    if (want && want->kind == TypeKind::Pointer) want = want->pointee;
    if (!want || want->kind != TypeKind::Function) return nullptr;

    Function* pick = nullptr;
    bool saw_definition = false;
    for (const Declaration* d : cands) {
        if (!d || d->kind != DeclKind::Function || !d->ast_node) continue;
        auto it = fn_ast_to_ir_.find(NodeKey{d->ast_node});
        if (it == fn_ast_to_ir_.end()) continue;
        Function* cand = it->second;
        if (!cand) continue;
        // TypeArena is a canonical pool, so an exact signature match
        // is pointer equality on the interned `Function` type. Only
        // an exact match counts — [over.over] does no conversions.
        // #1983: a member's cv- / ref-qualifier is part of that type,
        // so `int (M::*)() const` picks `im() const`, not `im()`.
        TypePtr cand_t = function_type_of(module_->types, *cand);
        if (!function_pointer_type_compatible(cand_t, want)) {
            // `int (D::*)() const` takes `&B::f` of a base B
            // ([conv.mem]/2): the types differ in the object alone.
            const Class* own = cand->owning_class;
            const Class* object = !want->param_types.empty() && want->param_types[0]
                                      && want->param_types[0]->kind == TypeKind::Pointer
                                      && want->param_types[0]->pointee
                                      && want->param_types[0]->pointee->kind == TypeKind::Struct
                                  ? want->param_types[0]->pointee->class_def : nullptr;
            std::int64_t offset = 0;
            if (!own || cand->is_static || !object || cand_t->param_types.empty()
                || !base_subobject_offset(module_->target, object, own, offset)) continue;
            std::vector<TypePtr> ps = want->param_types;
            ps[0] = cand_t->param_types[0];
            if (!function_pointer_type_compatible(
                    cand_t, module_->types.function_of(want->return_type, std::move(ps), want->fn_quals)))
                continue;
        }
        // Two DIFFERENT functions with the same signature means the
        // target doesn't disambiguate; leave the Placeholder in place
        // rather than picking arbitrarily.
        //
        // #1411 — the parenthesised claim this used to carry ("a
        // redeclaration of the same function maps to the same
        // `Function*`") is FALSE: a declaration and its definition
        // collect into two Functions sharing one signature, which is
        // exactly what CB-167's `prefer_definition_over_declaration`
        // exists to reconcile. So `int ov(int); int ov(double);`
        // followed by both definitions made `&ov` with a target type
        // read as ambiguous — four candidates, two per signature — and
        // trapped. Twins of ONE entity are not an ambiguity; keep the
        // definition among them. Being twins is PROVED, not assumed:
        // `same_signature` compares the home namespace (so a::g and
        // b::g stay two entities), the `cand_t == want` test above has
        // already pinned the return type, and two DEFINITIONS of one
        // signature is an ODR violation rather than an entity — each
        // of those refuses and leaves the Placeholder, which is what
        // the pre-#1411 compiler did.
        if (pick && pick != cand) {
            if (!callable_select::same_signature(*pick, *cand)
                || (saw_definition
                    && callable_select::is_definition(*cand))) {
                return nullptr;
            }
            if (callable_select::is_definition(*cand)) {
                pick = cand;
                saw_definition = true;
            }
            continue;
        }
        pick = cand;
        saw_definition = callable_select::is_definition(*cand);
    }
    if (!pick) return nullptr;
    // The pick may still be the body-less declaration when the
    // definition sits later in the TU (or in another TU under
    // `--program`) — same redirect the direct-call path does.
    pick = prefer_definition_over_declaration(pick);

    auto out = make_node(IrKind::FuncAddr, n);
    out->callee = pick;
    const TypePtr own_t = function_type_of(module_->types, *pick);
    out->type = module_->types.pointer_to(function_pointer_type_compatible(own_t, want) ? want : own_t);
    return out;
}

// QualifiedName in expression position (`ns::value`, `Cls::s_count`,
// `E::Red`, `[: ^^ns :]::value` post-splicer-fold). cpplet relies on
// `mark_dependent_names` to have pinned `resolved_decl` on the
// QualifiedName (or its leaf NameRef); we route through the leaf's
// Declaration to dispatch to the right IR shape. Today only the
// common scalar-yielding kinds are wired — enumerator, builtin-typed
// constexpr variable; broader globals defer alongside cpplet's
// GlobalVar IR work.
// Breadth-first walk of `cls`'s transitive bases looking for a
// direct member named `name`. Each base contributes at most one
// answer; a constexpr Variable wins over any other declaration on
// the same base so `struct S : integral_constant<size_t, 3> {}`
// resolves `S::value` to the foldable instance member rather than
// to, say, the same-named conversion operator. `seen` dedupes
// diamond paths — the first path to reach a base wins, matching the
// non-ambiguous single-answer shape this fallback is for. CB-222.
Declaration* Lowerer::find_member_in_bases(const Class* cls,
                                           std::string_view name) {
    if (!cls) return nullptr;
    std::vector<const Class*> work{cls};
    std::unordered_set<const Class*> seen{cls};
    for (std::size_t i = 0; i < work.size(); ++i) {
        for (const Class* b : work[i]->bases) {
            if (!b || !seen.insert(b).second) continue;
            work.push_back(b);
            if (!b->ast_back) continue;
            const Scope* bs = st_.scope_for(b->ast_back);
            if (!bs) continue;
            const auto* hit = bs->find_direct(name);
            if (!hit || hit->empty()) continue;
            for (Declaration* dd : *hit) {
                if (dd && dd->kind == DeclKind::Variable
                    && dd->is_constexpr) {
                    return dd;
                }
            }
            return hit->front();
        }
    }
    return nullptr;
}

IrNodePtr Lowerer::lower_qualified_name(const Node& n) {
    const Declaration* d = n.resolved_decl;
    if (!d && !n.children.empty()) {
        const Node* leaf = n.children.back().get();
        if (leaf) d = leaf->resolved_decl;
    }
    // #1719 — a STATIC data member pinned to a declaration that owns no
    // storage: `using A = X<int>; A::n` — the resolver walks the alias
    // to the class TEMPLATE and pins the PRIMARY's `n`, while the
    // storage is the instance `X<int>`'s (`collect_static_data_members`
    // files one GlobalVar per instance). `X<int>::n` and `A::bump()`
    // were right; the data member read Placeholdered "unsupported decl
    // kind". Walk the qualifier as written (the CB-36 walk below, which
    // lowers the head through `lower_type` — aliases included) and take
    // the member it finds there; keep the pin when the walk finds
    // nothing. A constexpr member pinned to an already collected class
    // keeps that identity; walking it again can reach a decoy keyed on
    // an unevaluated argument (corpus rows v87_select2 / 3).
    // A template with user-written specialisations walks the same way:
    // the walk reaches the partial / explicit specialisation's own
    // instance, whose out-of-line static definitions the merge pass
    // binds to that specialisation's class body (H11 root 1 — the
    // decline that stood here only guarded the wrong storage).
    // #2201: a constexpr pin on a concrete collected class already
    // identifies its object. A primary-template pin still needs the
    // qualifier walk, so aliases cannot share another instance's member.
    const bool constexpr_owner_collected = d && d->is_constexpr
        && d->owning_scope && d->owning_scope->ast_node
        && class_ast_to_ir_.count(NodeKey{d->owning_scope->ast_node});
    const Declaration* pinned_member = nullptr;
    if (d && d->kind == DeclKind::Variable && d->is_static_member
        && !constexpr_owner_collected && !global_var_map_.count(d)
        && d->owning_scope && d->owning_scope->owning_decl
        && n.children.size() >= 2 && n.children.back()
        && n.children.back()->kind == NodeKind::NameRef) {
        pinned_member = d;
        d = nullptr;
    }
    // `&A::f` is pinned to the function of the pattern in the same way, which
    // is never lowered.
    if (d && d->kind == DeclKind::Function && !d->is_template && d->ast_node
        && d->owning_scope && d->owning_scope->kind == ScopeKind::Class
        && !fn_ast_to_ir_.count(NodeKey{d->ast_node})
        && n.children.size() >= 2 && n.children.back()
        && n.children.back()->kind == NodeKind::NameRef) {
        pinned_member = d;
        d = nullptr;
    }
    // Multi-step qualified-name fallback. When the resolver
    // couldn't pin `traits<int>::flag::value` end-to-end —
    // typically because the alias `flag` has a dependent body
    // (`typename test_struct<Alloc>::type`) that only grounds
    // out after substitution, AND no `traits<int>` instance
    // was materialised so `walk_chain` saw an unresolvable
    // target — peel a prefix down to a `Struct`-typed
    // `lower_type` result and look up the next component in
    // that class's scope. Mirrors CB-29's primary-template
    // fallback, but on the lower side (the resolver couldn't
    // pin, so we walk the chain ourselves). CB-36.
    if (!d && n.children.size() >= 2
        && n.children.back()
        && n.children.back()->kind == NodeKind::NameRef) {
        // Walk the QualifiedName components left-to-right.
        // Accumulate the lowered class type at each step.
        // For each non-leaf component, look it up in the
        // accumulated class scope; when it's a using-alias to
        // a class type, recurse via `lower_type` on the target
        // to ground out. The leaf gets a direct
        // `find_direct(name)` lookup so static constexpr
        // members like `value` (which `lower_type` wouldn't
        // route to — it returns a TypePtr, not a Declaration)
        // pin a `d` for the existing constexpr-fold path
        // below.
        const Scope* cur_scope = nullptr;
        // Class the walk currently stands in, parallel to
        // `cur_scope`. Kept so a leaf miss can fall back to the
        // base-class graph (CB-222).
        const Class* cur_cls = nullptr;
        // First component bootstrap: lower_type returns the
        // class for the head shape. Handles NameRef /
        // QualifiedName / TemplateId heads.
        if (n.children[0]) {
            TypePtr head_t = lower_type(*n.children[0]);
            if (head_t && head_t->kind == TypeKind::Struct
                && head_t->class_def
                && head_t->class_def->ast_back) {
                cur_scope = st_.scope_for(head_t->class_def->ast_back);
                cur_cls = head_t->class_def;
            }
        }
        // Injected-class-name head inside a class-TEMPLATE member
        // body — `D::lo_` where the enclosing class is the instance
        // `D<int>`. `lower_type` can't ground the bare `D` (the
        // registry is keyed on the spelled-out `D<int>`), so the walk
        // would bail with "qualified-name: unresolved". The spelled
        // forms `D<T>::lo_` and `Base::lo_` already work; this makes
        // the bare injected name behave the same. CB-140.
        if (!cur_scope && current_class_ && current_class_->ast_back
            && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef) {
            // #1037 — the injected class name is bare; `Class::name`
            // is the qualified registry key since A6.
            std::string_view cls_name = current_class_->leaf;
            const std::size_t lt = cls_name.find('<');
            if (lt != std::string_view::npos) cls_name = cls_name.substr(0, lt);
            if (cls_name == n.children[0]->text) {
                cur_scope = st_.scope_for(current_class_->ast_back);
                cur_cls = current_class_;
            }
        }
        // #1719 — a NAMESPACE head (`ns::B::n` with `namespace ns {
        // using B = X<char>; }`): step through the namespace
        // components by their resolver pin / direct lookup, then lower
        // the first non-namespace component as a type IN that
        // namespace — the alias / class the rest of the walk stands in.
        std::size_t mid_begin = 1;
        if (!cur_scope && n.children[0]
            && n.children[0]->kind == NodeKind::NameRef
            && n.children[0]->resolved_decl
            && n.children[0]->resolved_decl->kind == DeclKind::Namespace
            && n.children[0]->resolved_decl->introduced_scope) {
            Scope* ns = n.children[0]->resolved_decl->introduced_scope;
            for (std::size_t k = 1; ns && k + 1 < n.children.size(); ++k) {
                const Node* c = n.children[k].get();
                if (!c || c->kind != NodeKind::NameRef) break;
                const auto* hit = ns->find_direct(c->text);
                if (!hit || hit->empty() || !hit->front()) break;
                const Declaration* first = hit->front();
                if (first->kind == DeclKind::Namespace) {
                    ns = first->introduced_scope;
                    continue;
                }
                Scope* saved_scope = current_scope_;
                current_scope_ = ns;
                TypePtr t = lower_type(*c);
                current_scope_ = saved_scope;
                if (t && t->kind == TypeKind::Struct && t->class_def
                    && t->class_def->ast_back) {
                    cur_scope = st_.scope_for(t->class_def->ast_back);
                    cur_cls = t->class_def;
                    mid_begin = k + 1;
                }
                break;
            }
        }
        // Intermediate components: each must be a type-bearing
        // member of cur_scope (typedef / using-alias / nested
        // class). Substitute through the alias chain via
        // `lower_type` on the target body.
        for (std::size_t i = mid_begin;
             cur_scope && i + 1 < n.children.size(); ++i) {
            if (!n.children[i]
                || n.children[i]->kind != NodeKind::NameRef) {
                cur_scope = nullptr; break;
            }
            const auto* hit =
                cur_scope->find_direct(n.children[i]->text);
            if (!hit || hit->empty()) {
                cur_scope = nullptr; break;
            }
            const Node* target = nullptr;
            for (const Declaration* dd : *hit) {
                if (!dd || !dd->ast_node) continue;
                const Node& ad = *dd->ast_node;
                if (ad.kind == NodeKind::UsingAliasDecl
                    && ad.children.size() >= 2) {
                    target = ad.children[1].get();
                    break;
                }
                if (ad.kind == NodeKind::TypedefDecl
                    && ad.children.size() >= 2) {
                    target = ad.children[0].get();
                    break;
                }
                if (ad.kind == NodeKind::ClassDecl) {
                    // Nested class — step into its scope
                    // directly.
                    if (dd->introduced_scope) {
                        const auto made = class_ast_to_ir_.find(NodeKey{dd->ast_node});
                        cur_cls = made == class_ast_to_ir_.end() ? nullptr : made->second;
                        cur_scope = dd->introduced_scope;
                        if (cur_scope->kind != ScopeKind::Class) {
                            for (const Scope* c : cur_scope->children) {
                                if (c && c->kind == ScopeKind::Class) {
                                    cur_scope = c; break;
                                }
                            }
                        }
                    }
                    target = nullptr;
                    break;
                }
            }
            if (target) {
                TypePtr step_t = lower_type(*target);
                if (step_t && step_t->kind == TypeKind::Struct
                    && step_t->class_def
                    && step_t->class_def->ast_back) {
                    cur_scope = st_.scope_for(
                        step_t->class_def->ast_back);
                    cur_cls = step_t->class_def;
                } else {
                    cur_scope = nullptr; break;
                }
            }
        }
        // Leaf lookup: find the static member by name.
        if (cur_scope) {
            const Node& leaf_n = *n.children.back();
            std::vector<Declaration*> members;
            class_own_member_set(cur_scope, leaf_n.text, members);
            const Declaration* data_member = nullptr;
            for (Declaration* member : members) {
                if (!member || member->kind != DeclKind::Variable) continue;
                if (data_member && data_member != member)
                    return placeholder(n, "ambiguous qualified class member: "
                                          + std::string(leaf_n.text));
                data_member = member;
            }
            if (!members.empty()) {
                for (Declaration* dd : members) {
                    if (!dd) continue;
                    if (dd->kind == DeclKind::Variable
                        && dd->is_constexpr) {
                        d = dd;
                        break;
                    }
                }
                if (!d) d = members.front();
            }
            // Not an own member — try the base classes. A
            // TemplateId base spec (`struct S : IC<int, 3>`,
            // `tuple_size<tuple<T…>> : integral_constant<…>`)
            // only ever reaches `Declaration::bases` as the
            // PRIMARY template, whose `value` is still
            // initialized from a template parameter, so the
            // semantic qualified lookup leaves the name
            // unresolved. `Class::bases` points at the
            // instantiated class, whose `value` carries the
            // substituted literal. CB-222.
            if (!d) d = find_member_in_bases(cur_cls, leaf_n.text);
        }
    }
    if (!d) d = pinned_member;
    // #1447 — a QUALIFIED function name in expression position whose
    // resolver pin is EMPTY. `namespace ns { int g(int); }` plus
    // `namespace ns { int g(int v) { … } }` is one entity spelled by
    // two declarations, so ordinary resolution reads `ns::g` as
    // ambiguous and pins nothing; the class-scope chain walk above
    // never applies (the qualifier is a namespace) and `&ns::g`
    // Placeholdered with "qualified-name: unresolved" while the
    // UNQUALIFIED twin linked through #1411. Hand the set qualified
    // lookup finds to the SAME [over.over] + one-entity route.
    if (!d) {
        if (IrNodePtr fa = lower_function_name_ref(
                n, qualified_function_candidates(n, nullptr))) {
            return fa;
        }
    }
    if (!d) {
        // `C<int>::m` in an instance, of a class without a member `m`.
        if (auto missing = missing_member(n, MemberWanted::Any, st_, nullptr, reg_))
            report_lowering_error(missing->at, std::move(missing->message));
        return mark_overload_set(placeholder(n, "qualified-name: unresolved"),
                                 qualified_function_candidates(n, nullptr));
    }
    if (d->kind == DeclKind::Enumerator) {
        // `VI::e` with `using VI = V<int>;`: the pin set before there was `V<int>` is the enumerator
        // of the template, whose value may depend on its parameters.
        if (declared_in_template(*d))
            if (const Declaration* const own = member_in_instance(n, st_, nullptr); own && own->kind == DeclKind::Enumerator)
                d = own;
        return enumerator_constant(*d, n);
    }
    if (d->kind == DeclKind::Variable) {
        if (auto it = global_var_map_.find(d); it != global_var_map_.end()) {
            auto out = make_node(IrKind::GlobalRef, n);
            out->global_ref = it->second;
            out->type = it->second->type;
            return out;
        }
        if (auto object = constexpr_member_object(*d, n)) return object;
    }
    // Constexpr / const variable with a simple literal
    // initializer: fold to that literal directly. Covers the
    // common `static constexpr T value = LITERAL;` case used
    // by `bool_constant<…>::value` -style chains and by
    // namespace-scope constexpr ints. We deliberately stay
    // conservative — only `IntegerLit` / `BoolLit` /
    // `FloatLit` / `NullPtrLit` initializers fold here, so a
    // failed fold surfaces a placeholder rather than silently
    // returning a wrong value.
    if (d->kind == DeclKind::Variable && d->is_constexpr
        && d->ast_node) {
        const Node* vd = d->ast_node;
        const Node* init = nullptr;
        const Node* var_type = nullptr;
        if (vd->kind == NodeKind::VarDecl
            && vd->children.size() >= 3
            && vd->children[2]) {
            init = vd->children[2].get();
            var_type = vd->children[0].get();
        }
        if (init) {
            // The init / var_type may reference class-scope
            // aliases (`using size_type = unsigned long;` then
            // `static constexpr size_type npos = size_type(-1);`).
            // Lookups inside `fold_constexpr_init` / `lower_type`
            // resolve names via `current_scope_`; pin it to the
            // declaring class's scope while folding, then restore.
            // Without this, `X<int>::npos` accessed from `main`
            // can't see `size_type` and the fold returns null —
            // surfacing as "call target unresolved" / "qualified-
            // name: unresolved" on every `static constexpr T name
            // = T(literal);` in a class template, blocking
            // `<string_view>::npos` and the rest of CB-32.
            Scope* saved_scope = current_scope_;
            if (d->owning_scope) current_scope_ = d->owning_scope;
            IrNodePtr folded = fold_constexpr_init(*init, n);
            if (folded && var_type) {
                if (TypePtr declared = lower_type(*var_type)) {
                    folded = constant_as(std::move(folded), declared, n);
                }
            }
            current_scope_ = saved_scope;
            if (folded) return folded;
            if (init->kind == NodeKind::IntegerLit) {
                TypePtr t = literal_type(*init);
                if (!t) return nullptr;
                auto out = make_node(IrKind::IntConst, n);
                out->int_value = init->int_value;
                out->type = t;
                return out;
            }
            if (init->kind == NodeKind::BoolLit) {
                auto out = make_node(IrKind::BoolConst, n);
                out->bool_value =
                    (init->keyword_id == KeywordId::True);
                out->type = module_->types.bool_t();
                return out;
            }
            if (init->kind == NodeKind::FloatLit) {
                TypePtr t = literal_type(*init);
                if (!t) return nullptr;
                auto out = make_node(IrKind::FloatConst, n);
                out->float_value = init->float_value;
                out->text = init->float_spelling();   // #2300 T5
                out->type = t;
                return out;
            }
        }
    }
    // Namespace-scope variable — `std::cout`, `std::cerr`, user
    // globals. Emit a `GlobalRef` lvalue typed as the global's
    // declared type.
    if (d->kind == DeclKind::Variable) {
        if (auto it = global_var_map_.find(d);
            it != global_var_map_.end()) {
            auto out = make_node(IrKind::GlobalRef, n);
            out->global_ref = it->second;
            out->type = it->second->type;
            return out;
        }
        // Class-qualified NON-static data member read from inside a
        // member function body — `D::lo_` / `Base::lo_` where the
        // unqualified `lo_` would have resolved to the same field.
        // The qualifier only names the class the member is looked up
        // in; the object is still the implicit `this` ([expr.prim.id.
        // qual]/2). The NameRef path already does this via
        // `find_field` + `synthesize_this_field_access`; without the
        // same fallback here the qualified spelling Placeholdered
        // while the bare and `this->` spellings worked (CB-140).
        if (current_class_ && this_var_ && d->owning_scope
            && d->owning_scope->kind == ScopeKind::Class) {
            std::vector<std::size_t> path;
            bool ambiguous = false;
            // #627 — when the qualifier names a BASE, it selects which
            // subobject's copy is meant. `find_field` below ignores the
            // qualifier entirely, so with the same name in two bases it
            // reported an ambiguity and `B1::x` Placeholdered; with the
            // name in a base AND in the derived class it silently read
            // the derived one. Try the qualifier-scoped walk first and
            // fall back to the unqualified one on any miss.
            if (n.children.size() >= 2
                && n.children[n.children.size() - 2]
                && qualified_member_path(current_class_,
                                         *n.children[n.children.size() - 2],
                                         n.children.back()->text,
                                         path, ambiguous)) {
                return synthesize_this_field_access(n, path);
            }
            ambiguous = false;
            if (find_field(current_class_, n.children.back()->text,
                           path, ambiguous)) {
                return synthesize_this_field_access(n, path);
            }
        }
        // Constexpr Variable with a literal init handled above.
        // Any other Variable kind falls through to the placeholder.
    }
    // Function name in expression position via QualifiedName —
    // `&std::foo` / `auto fp = std::foo;`. Same function-to-pointer
    // decay as the NameRef path, just reached through QualifiedName.
    //
    // #1447 — through the SAME route since this issue, so the three
    // things the unqualified spelling has always done happen here too:
    // [over.over] against the target type, the #1411 one-entity
    // collapse, and `prefer_definition_over_declaration`. The pin here
    // is routinely the body-less DECLARATION (`namespace ns { int
    // g(int); }` + `int ns::g(int v) { … }`), which decayed to a
    // pointer that trapped "function 'g' has no body" on the call.
    if (d->kind == DeclKind::Function && d->ast_node) {
        if (IrNodePtr fa = lower_function_name_ref(
                n, qualified_function_candidates(n, d))) {
            return fa;
        }
        // The wider set answered nothing — two entities the target
        // type cannot tell apart, say. The resolver's own pin is still
        // an answer, and it is the one this arm gave before #1447;
        // never lose it to the Placeholder below.
        if (IrNodePtr fa = lower_function_name_ref(n, {d}))
            return mark_overload_set(std::move(fa), qualified_function_candidates(n, d));
    }
    // Future kinds (Type-via-conversion) plug in here. For now,
    // fall back to a placeholder so the failure is loud and
    // obviously not-an-enum.
    return placeholder(n, "qualified-name expression: unsupported decl kind");
}

namespace {

void spell_level_cv(const std::vector<unsigned>* cv, std::size_t level, std::string& out) {
    if (!cv || level >= cv->size()) return;
    if ((*cv)[level] & 1u) out += " const";
    if ((*cv)[level] & 2u) out += " volatile";
}

// The name of an enumeration with those of the classes and namespaces around it. One without a name
// and one of a function are told apart by their place.
void spell_enumeration(const Node* decl, SymbolTable& st, std::string& out) {
    const ::Declaration* d = nullptr;
    for (const auto& known : st.all_decls())
        if (known && known->ast_node == decl && known->kind == DeclKind::Type) d = known.get();
    std::string owners;
    bool local = !d || d->name.empty();
    for (const Scope* s = d ? d->owning_scope : nullptr; s; s = s->parent) {
        local = local || s->kind == ScopeKind::Function || s->kind == ScopeKind::Block;
        const std::string_view around = s->kind == ScopeKind::Namespace ? s->name
            : s->kind == ScopeKind::Class && s->owning_decl ? s->owning_decl->name : std::string_view();
        if (!around.empty()) owners.insert(0, std::string(around) + "::");
        // Those of two translation units are different.
        if (s->is_unnamed_namespace) canonical::spell_owner_class_prefix(*d, out, /*with_namespace=*/true);
    }
    out += owners;
    if (d) out += d->name;
    if (local) out += "'" + std::to_string(decl->start_loc.line) + ':' + std::to_string(decl->start_loc.column);
}

// Identity spelling for a runtime type (#626). This key must agree
// between the STATIC leg (spelled from a lowered TypePtr here) and
// the RUNTIME leg (the dynamic class's `Class::name` read by the
// interpreter) — which is why a Struct spells exactly `class_def->
// name` and nothing else. References and top-level cv never reach
// this function: [expr.typeid]/5 strips them (the caller peels
// Reference; the Type model carries no cv). #1037 (A6 of #1049) closed
// the caveat this comment used to carry: `Class::name` is now the
// QUALIFIED registry key (`ns::W::Ctx`), so same-named classes in
// different owners no longer intern one `type_info` cell between them,
// and `typeid(::Ctx) == typeid(ns::W::Ctx)` is false as [expr.typeid]
// requires. The agreement rule above is what makes that automatic: the
// static leg spells `class_def->name` and nothing else, so both legs
// moved together.
// wave-d10 — `pointee_cv` (optional): the cv of each pointee level of
// the spelled type (`Lowerer::declared_pointer_cv`), outermost first.
// The IR type carries no cv, so without it `int*` and `const int*`
// spelled alike and shared one `type_info` cell ([expr.typeid]/5 strips
// only the TOP-LEVEL cv).
void spell_runtime_type(TypePtr t, SymbolTable& st, std::string& out,
                        const std::vector<unsigned>* pointee_cv = nullptr,
                        std::size_t level = 0) {
    if (!t) { out += "<null>"; return; }
    if (t->enum_of) return spell_enumeration(static_cast<const Node*>(t->enum_of), st, out);
    if (t->is_nullptr_t) { out += "std::nullptr_t"; return; }
    switch (t->kind) {
        case TypeKind::Void:  out += "void"; return;
        case TypeKind::Bool:  out += "bool"; return;
        // #2300 T3 — the KIND, the IR type's identity (#2292: `long` and
        // `long long`, `int` and `wchar_t`, `char` and `signed char`
        // used to spell alike, so their `type_info` cells were one).
        case TypeKind::Int:
        case TypeKind::Float:
            // #2291 — a pointer to member is its own type: `int C::*`
            // and `void (C::*)()` are not `long` and `void (*)(C*)`.
            // The cv of the member is part of it, the first level's.
            if (t->member_of) {
                spell_runtime_type(t->member_type, st, out, pointee_cv, level + 1);
                spell_level_cv(pointee_cv, level, out);
                out += ' ';
                out.append(t->member_of->name.data(), t->member_of->name.size());
                out += "::*";
                return;
            }
            out += scalar_kind_spelling(t);
            return;
        case TypeKind::Pointer:
            if (t->member_of) {
                spell_runtime_type(t->pointee, st, out);
                out += ' ';
                out.append(t->member_of->name.data(), t->member_of->name.size());
                out += "::*";
                return;
            }
            spell_runtime_type(t->pointee, st, out, pointee_cv, level + 1);
            spell_level_cv(pointee_cv, level, out);
            out += '*';
            return;
        case TypeKind::Reference:
            // Shouldn't arrive (caller peels), but spell through
            // rather than inventing a distinct identity.
            spell_runtime_type(t->pointee, st, out);
            return;
        case TypeKind::Array:
            spell_runtime_type(t->array.elem, st, out);
            out += '[';
            out += std::to_string(t->array.size);
            out += ']';
            return;
        case TypeKind::Struct:
            if (t->class_def) {
                out.append(t->class_def->name.data(),
                           t->class_def->name.size());
            } else {
                out += "<struct>";
            }
            return;
        case TypeKind::Function: {
            spell_runtime_type(t->return_type, st, out);
            out += '(';
            for (std::size_t i = 0; i < t->param_types.size(); ++i) {
                if (i) out += ", ";
                spell_runtime_type(t->param_types[i], st, out);
            }
            out += ')';
            // [dcl.fct]/8: these are part of a function type.
            if (t->fn_quals & kFnQualConst) out += " const";
            if (t->fn_quals & kFnQualLRef) out += " &";
            if (t->fn_quals & kFnQualRRef) out += " &&";
            if (t->fn_quals & kFnQualNoexcept) out += " noexcept";
            return;
        }
    }
    out += "<type>";
}

// `int`, `T*`, `Z<int>`, `n::Z<int>`: the name before the arguments is resolved.
bool names_a_type(const Node& n) {
    switch (n.kind) {
        case NodeKind::BuiltinType: case NodeKind::PointerType: case NodeKind::ReferenceType:
        case NodeKind::ArrayType: case NodeKind::QualifiedType: case NodeKind::FunctionType:
        case NodeKind::MemberPointerType: case NodeKind::DecltypeExpr:
            return true;
        case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId:
            break;
        default:
            return false;
    }
    if (const ::Declaration* const d = n.resolved_decl) return d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias;
    if (n.kind == NodeKind::NameRef || n.children.empty()) return false;
    const NodePtr& name = n.kind == NodeKind::QualifiedName ? n.children.back() : n.children.front();
    return name && names_a_type(*name);
}

// `A()`, `int(A, B)` is a type where one may stand ([dcl.ambig.res]/2): that of a function.
NodePtr function_type_written_as_call(const Node& n) {
    if (n.kind != NodeKind::CallExpr || n.children.size() < 2 || !n.children[0] || !n.children[1]
        || n.children[1]->kind != NodeKind::ArgList || !names_a_type(*n.children[0])) return nullptr;
    const auto node = [&](NodeKind kind) {
        NodePtr made = std::make_unique<Node>();
        made->kind = kind;
        made->start_loc = n.start_loc;
        made->end_loc = n.end_loc;
        return made;
    };
    NodePtr params = node(NodeKind::ParamList);
    for (const NodePtr& arg : n.children[1]->children) {
        if (!arg) continue;
        NodePtr type = names_a_type(*arg) ? deep_copy(*arg) : function_type_written_as_call(*arg);
        if (!type) return nullptr;
        params->children.push_back(node(NodeKind::ParamDecl));
        params->children.back()->children.push_back(std::move(type));
    }
    NodePtr type = node(NodeKind::FunctionType);
    type->children.push_back(deep_copy(*n.children[0]));
    type->children.push_back(std::move(params));
    return type;
}

}  // namespace

IrNodePtr Lowerer::lower_typeid_expr(const Node& n) {
    if (n.children.empty() || !n.children[0]) {
        return placeholder(n, "typeid: missing operand");
    }
    const Node& op = *n.children[0];
    // The lowered std::type_info class, when <typeinfo> was included.
    // Null degrades gracefully: cells are typeless, and == falls back
    // to builtin pointer equality — still identity-correct; only
    // name()/hash_code() need the real class.
    Class* ti_cls = nullptr;
    for (const auto& c : module_->classes) {
        if (c && c->name == "std::type_info") { ti_cls = c.get(); break; }
    }
    // `typeid(...)` yields `const std::type_info&` — an LVALUE
    // reference ([expr.typeid]/1).
    TypePtr result_t = ti_cls
        ? module_->types.reference_to(module_->types.struct_of(ti_cls),
                                      RefKind::LValue)
        : nullptr;
    // `spelled_type`: the operand's type as an AST, read only for the
    // pointee cv the IR type cannot carry (`typeid(const P*)` is not
    // `typeid(P*)`, `operand_pointer_cv`); `operand_expr`, an
    // expression operand, read first by its shape
    // (`typeid_operand_pointer_cv`).
    const auto finish_static = [&](TypePtr t, const Node* spelled_type,
                                   const Node* operand_expr = nullptr) -> IrNodePtr {
        // [expr.typeid]/5 — references and top-level cv are stripped.
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        // Without a type all of them would compare equal.
        if (!t) return placeholder(n, "typeid: the type of the operand is unknown");
        std::vector<unsigned> pointee_cv;
        bool has_cv = false;
        if (t && (t->kind == TypeKind::Pointer || t->member_of)) {
            has_cv = operand_expr
                && typeid_operand_pointer_cv(*operand_expr, pointee_cv, 0);
            if (!has_cv && spelled_type) {
                has_cv = operand_pointer_cv(*spelled_type, pointee_cv);
            }
        }
        // wave-d10 r3 — a pointer whose pointee cv cannot be read keeps
        // the IR text, the identity every pointer had before wave-d10
        // (cv-merged): never a trap on valid code.
        std::string spelled;
        spell_runtime_type(t, st_, spelled, has_cv ? &pointee_cv : nullptr);
        auto out = make_node(IrKind::TypeId, n);
        out->type = result_t;
        out->class_ref = ti_cls;
        out->text = st_.intern(spelled);
        return out;
    };
    // Type-shaped operand → static form.
    if (names_a_type(op)) {
        TypePtr t = lower_type(op);
        if (!t) return placeholder(n, "typeid: type didn't lower");
        return finish_static(t, &op);
    }
    // `Z<int>::Y<int>`: the name of a member template is left without its declaration.
    if (op.kind == NodeKind::TemplateId || op.kind == NodeKind::QualifiedName)
        if (TypePtr t = lower_type(op)) return finish_static(t, &op);
    if (const NodePtr type = function_type_written_as_call(op)) return finish_static(lower_type(*type), type.get());
    // #2201: a scalar operand is unevaluated; reading its type must not
    // create storage for a constexpr member used only by typeid.
    NodePtr inferred = infer_type(op, st_, current_scope_, &reg_);
    if (inferred) {
        TypePtr t = lower_type(*inferred);
        while (t && t->kind == TypeKind::Reference) t = t->pointee;
        // The name of a function does not decay here.
        if (t && (t->kind == TypeKind::Int || t->kind == TypeKind::Bool || t->kind == TypeKind::Function
                  || t->kind == TypeKind::Float || t->kind == TypeKind::Pointer))
            return finish_static(t, inferred.get(), &op);
    }
    // Expression operand.
    IrNodePtr e = lower_expr(op);
    if (!e) return placeholder(n, "typeid: operand didn't lower");
    TypePtr et = e->type;
    while (et && et->kind == TypeKind::Reference) et = et->pointee;
    if (et && et->kind == TypeKind::Struct && et->class_def
        && !et->class_def->vtable.empty()) {
        // Polymorphic glvalue — the ONE evaluated form ([expr.
        // typeid]/3): read the pointee's dynamic class at run time.
        // Binding a GLVALUE operand to read its dynamic type: an
        // lvalue reference to the object, whatever the operand's own
        // value category was.
        // #2300 T7d-2b — `typeid(*p)`: the operand is the POINTER `p`
        // itself, so a null one reaches the TypeId node (which throws
        // std::bad_typeid, [expr.typeid]/3) instead of trapping in the
        // indirection first.
        IrNodePtr addr;
        if (e->kind == IrKind::UnaryOp && e->un_op == UnOp::Deref
            && !e->children.empty() && e->children[0] && e->children[0]->type
            && e->children[0]->type->kind == TypeKind::Pointer) {
            addr = to_rvalue(std::move(e->children[0]));
        } else {
            addr = bind_ref(std::move(e),
                            module_->types.reference_to(et, RefKind::LValue), n,
                            RefBind::Initialise, /*a class glvalue*/ nullptr);
        }
        auto out = make_node(IrKind::TypeId, n);
        out->type = result_t;
        out->class_ref = ti_cls;
        out->int_value = 1;   // runtime form
        out->children.push_back(std::move(addr));
        // #2300 T7d-2b — [expr.typeid]/3: `typeid(*p)` of a null `p` THROWS
        // std::bad_typeid (any other null glvalue is undefined, and traps):
        // the constructed throw rides as a second child, as dynamic_cast's.
        const Node* inner = &op;
        while (inner->kind == NodeKind::ParenExpr && inner->children.size() == 1
               && inner->children[0])
            inner = inner->children[0].get();
        if (inner->kind == NodeKind::UnaryOp && inner->punct_id == PunctuatorId::Star) {
            for (const auto& c : module_->classes) {
                if (c && c->name == "std::bad_typeid") {
                    if (IrNodePtr thr = throw_default_constructed(c.get(), n))
                        out->children.push_back(std::move(thr));
                    break;
                }
            }
        }
        return out;
    }
    // Non-polymorphic expression: unevaluated, identity is the
    // STATIC type ([expr.typeid]/4). The lowered operand is
    // discarded — its side effects must not run. A pointer reads its
    // pointee cv from the operand (`typeid_operand_pointer_cv`).
    return finish_static(et, inferred.get(), &op);
}

// wave-d10 r3 — the pointee cv of the pointer an EXPRESSION operand of
// `typeid` yields, by the expression's shape where its type is another
// operand's (`infer_type` has no answer for several): `++p` / `--p` /
// `p++` / `p--` and an assignment (`p = q`, `p += 1`) have their (left)
// operand's type, a comma its right operand's, a unary `+` its
// operand's decayed ([expr.unary.op]/7: `+arr`), and a conditional
// between two pointers the composite pointer type ([expr.cond]/7.3,
// [expr.type]/4: each level's cv the union of the two, `const` added
// above a level where they differed) — a null pointer constant branch
// takes the other's. Anything else reads its inferred type
// (`operand_pointer_cv`). False when unknown.
bool Lowerer::typeid_operand_pointer_cv(const Node& op,
                                        std::vector<unsigned>& out,
                                        int depth) {
    if (depth > 16) return false;
    const Node* e = &op;
    while (e->kind == NodeKind::ParenExpr && e->children.size() == 1
           && e->children[0]) {
        e = e->children[0].get();
    }
    const auto child = [&](std::size_t i) -> const Node* {
        return i < e->children.size() ? e->children[i].get() : nullptr;
    };
    const auto null_constant = [](const Node* c) {
        while (c && c->kind == NodeKind::ParenExpr && c->children.size() == 1) {
            c = c->children[0].get();
        }
        return c && (c->kind == NodeKind::NullPtrLit
                     || (c->kind == NodeKind::IntegerLit && c->int_value == 0));
    };
    switch (e->kind) {
        case NodeKind::UnaryOp:
            if ((e->punct_id == PunctuatorId::PlusPlus
                 || e->punct_id == PunctuatorId::MinusMinus
                 || e->punct_id == PunctuatorId::Plus)
                && e->children.size() == 1 && child(0)) {
                return typeid_operand_pointer_cv(*child(0), out, depth + 1);
            }
            break;
        case NodeKind::PostfixUnaryOp:
            if ((e->punct_id == PunctuatorId::PlusPlus
                 || e->punct_id == PunctuatorId::MinusMinus)
                && e->children.size() == 1 && child(0)) {
                return typeid_operand_pointer_cv(*child(0), out, depth + 1);
            }
            break;
        case NodeKind::BinaryOp:
            if (rules::is_assign_punct(e->punct_id) && e->children.size() == 2
                && child(0)) {
                return typeid_operand_pointer_cv(*child(0), out, depth + 1);
            }
            break;
        case NodeKind::CommaExpr:
            if (e->children.size() == 2 && child(1)) {
                return typeid_operand_pointer_cv(*child(1), out, depth + 1);
            }
            break;
        case NodeKind::TernaryExpr: {
            if (e->children.size() != 3 || !child(1) || !child(2)) break;
            if (null_constant(child(1))) {
                return typeid_operand_pointer_cv(*child(2), out, depth + 1);
            }
            if (null_constant(child(2))) {
                return typeid_operand_pointer_cv(*child(1), out, depth + 1);
            }
            std::vector<unsigned> a, b;
            if (!typeid_operand_pointer_cv(*child(1), a, depth + 1)
                || !typeid_operand_pointer_cv(*child(2), b, depth + 1)
                || a.size() != b.size()) {
                return false;
            }
            out.assign(a.size(), 0u);
            for (std::size_t i = 0; i < a.size(); ++i) out[i] = a[i] | b[i];
            for (std::size_t i = 0; i < a.size(); ++i) {
                if (out[i] == a[i] && out[i] == b[i]) continue;
                for (std::size_t k = 0; k < i; ++k) out[k] |= 1u;
            }
            return true;
        }
        default:
            break;
    }
    NodePtr t = infer_type(*e, st_, current_scope_, &reg_);
    return t && operand_pointer_cv(*t, out);
}

// wave-d10 r2 — the pointee cv of the POINTER an operand's type `t`
// (an AST, `infer_type`'s answer or a type-id) denotes, outermost level
// first; false when it cannot be read. Beyond `declared_pointer_cv`'s
// spellings: an alias-template id stands for its reduction, a
// `decltype` specifier for the type it denotes (`decltype(&ci) q`), and
// an ARRAY for the pointer it decays to — the
// caller asks only when the operand's IR type is a pointer, which for
// an array type means the operand is the decayed array (`+arr`, `+s.arr`,
// `+"lit"`): its element's cv, including a cv applied to the array as a
// whole ([basic.type.qualifier]/3), is the first level's.
bool Lowerer::operand_pointer_cv(const Node& t, std::vector<unsigned>& out) {
    NodePtr owned;
    const Node* cur = &t;
    unsigned array_cv = 0;
    bool reduced = false;
    for (int hop = 0; cur && hop < 16; ++hop) {
        // An alias-template spelling (`add_const_t<T>&`, std::as_const's
        // return type) read through the operand reducer, once.
        if (!reduced && operand_type_spells_alias_template(*cur)) {
            reduced = true;
            NodePtr copy = deep_copy(*cur);
            reduce_inferred_operand_type(copy, st_);
            owned = std::move(copy);
            cur = owned.get();
            continue;
        }
        if (cur->kind == NodeKind::DecltypeExpr) {
            NodePtr next = infer_decltype_type(*cur, st_, current_scope_, &reg_);
            owned = std::move(next);
            cur = owned.get();
            continue;
        }
        if (cur->kind == NodeKind::ReferenceType
            || cur->kind == NodeKind::ParenExpr) {
            cur = cur->children.empty() ? nullptr : cur->children[0].get();
            continue;
        }
        if (cur->kind == NodeKind::QualifiedType) {
            if (cur->keyword_id == KeywordId::Const) array_cv |= 1u;
            if (cur->keyword_id == KeywordId::Volatile) array_cv |= 2u;
            cur = cur->children.empty() ? nullptr : cur->children.back().get();
            continue;
        }
        if (cur->kind == NodeKind::ArrayType) {
            if (cur->children.empty() || !cur->children[0]) return false;
            // `T[N]` decays to `T*`: one pointer level over the element,
            // the array's own cv folded into the element's.
            Node ptr;
            ptr.kind = NodeKind::PointerType;
            NodePtr elem = deep_copy(*cur->children[0]);
            for (unsigned bit : {1u, 2u}) {
                if (!(array_cv & bit)) continue;
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = bit == 1u ? KeywordId::Const
                                          : KeywordId::Volatile;
                q->children.push_back(std::move(elem));
                elem = std::move(q);
            }
            ptr.children.push_back(std::move(elem));
            return declared_pointer_cv(&ptr, out);
        }
        // `T C::*`: the member's cv is the first level's, as of a `T*`.
        const Node* const named = peel_type_alias_chain(cur, st_, current_scope_, &reg_);
        if (named && named->kind == NodeKind::MemberPointerType) {
            if (named->children.empty() || !named->children[0]) return false;
            Node ptr;
            ptr.kind = NodeKind::PointerType;
            ptr.children.push_back(deep_copy(*named->children[0]));
            return declared_pointer_cv(&ptr, out);
        }
        // A top-level cv on anything else qualifies the pointer itself,
        // which [expr.typeid]/5 strips.
        return declared_pointer_cv(cur, out);
    }
    return false;
}


}  // namespace detail
}  // namespace ir
