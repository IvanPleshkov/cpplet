#include "semantics/operand_validity.h"

#include "lexer/token.h"
#include "parser/ast.h"
#include "semantics/aggregate.h"
#include "semantics/apply_ctad.h"
#include "semantics/ast_helpers.h"
#include "semantics/ast_layout.h"
#include "semantics/bind_capture_types.h"
#include "semantics/builtin_kinds.h"
#include "semantics/constraint.h"
#include "semantics/deduce.h"
#include "semantics/instantiate.h"
#include "semantics/intrinsics.h"
#include "semantics/lookup.h"
#include "semantics/overload.h"
#include "semantics/overload_internal.h"
#include "semantics/scope.h"
#include "semantics/specialize.h"
#include "semantics/symbol_table.h"
#include "semantics/validate_member_access.h"

#include <algorithm>
#include <array>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace {

enum class Kind {
    Unknown, None, Void, Arithmetic, Enum, Null, Pointer, Member, Class, Array, Function,
    // What the conversion function templates `operator U()` and `operator U*()`, and the one of a
    // generic closure, give an operation: what it asks for.
    Any, AnyPointer, AnyFunctionPointer
};

// A type, its aliases followed and its references collapsed ([dcl.ref]/6).
struct TypeView {
    Kind kind = Kind::Unknown;
    const Node* core = nullptr;
    const Declaration* named = nullptr;   // the class, complete, or the enumeration
    bool incomplete = false;     // a class that is only declared; its kind is Unknown
    bool is_const = false;
    bool is_volatile = false;
    bool floating = false;
    bool boolean = false;
    enum { None, LValue, RValue } ref = None;
    const Declaration* by = nullptr;      // the conversion function that gives it
};

struct Operand {
    NodePtr type;                // `T&` or `T&&`; null when it is not known
    TypeView view;
    const Node* zero = nullptr;  // `0`: a null pointer constant too
    bool literal = false;
    bool string = false;         // a string literal, which initialises an array too
    bool prvalue = false;
    bool function_set = false;   // the name of several functions or of a function template
};

class OperandChecks {
public:
    OperandChecks(SymbolTable& st, const Scope* scope, const Node* definition_point, bool& waits,
                  const Scope* access_scope = nullptr)
        : st_(st), registry_(st.instance_registry()), scope_(scope), access_scope_(access_scope ? access_scope : scope),
          definition_point_(definition_point), waits_(waits) {}

    // Contract in operand_validity.h.
    bool converts_for_built_in(const Node& e, const std::vector<NodePtr*>& types) {
        using P = PunctuatorId;
        const std::size_t n = types.size();
        if (n == 0 || n > 2 || e.children.size() != n || e.resolved_decl) return false;
        TypeView of[2];
        std::vector<const Node*> operands;
        for (std::size_t i = 0; i < n; ++i) {
            if (!*types[i] || !e.children[i]) return false;
            of[i] = view(**types[i]);
            if (of[i].kind == Kind::Unknown) return false;
            operands.push_back(e.children[i].get());
        }
        const bool subscript = e.kind == NodeKind::SubscriptExpr;
        const bool step = e.punct_id == P::PlusPlus || e.punct_id == P::MinusMinus;
        BuiltInOperand x[2];
        for (std::size_t i = 0; i < n; ++i) {
            x[i].of_class = of[i].kind == Kind::Class;
            x[i].zero = !x[i].of_class && ast_helpers::is_zero_literal(*operands[i]);
            if (!offers(of[i], false, x[i].given, false, nullptr, &x[i].uneven)) return false;
            if (x[i].uneven) keep_better_for_the_object(x[i].given);
        }
        if (x[0].of_class && (step || (n == 2 && compound_assignment(e.punct_id))))
            keep(x[0].given, [](const TypeView& v) { return v.ref == TypeView::LValue && !v.is_const; });
        if (n == 1 && e.punct_id == P::Star)
            keep(x[0].given, [](const TypeView& v) {
                return v.kind != Kind::Arithmetic && v.kind != Kind::Enum && v.kind != Kind::Null; });
        else if (n == 1 && !step && e.punct_id != P::Plus)
            keep(x[0].given, [](const TypeView& v) { return v.kind != Kind::Pointer && v.kind != Kind::Null; });
        if (n == 2 && !choose_operands(subscript ? P::Invalid : e.punct_id, subscript, x[0], x[1])) return false;
        NodePtr yields[2];
        for (std::size_t i = 0; i < n; ++i) {
            const std::vector<TypeView>& given = x[i].given;
            if (!x[i].of_class) continue;
            if (given.empty() || !all_alike(given) || !given[0].core
                || (given[0].kind != Kind::Arithmetic && given[0].kind != Kind::Enum && given[0].kind != Kind::Pointer))
                return false;
            yields[i] = deep_copy(*given[0].core);
            const auto wrap = [&](NodeKind kind) {
                auto w = std::make_unique<Node>();
                w->kind = kind;
                w->start_loc = e.start_loc;
                w->end_loc = e.end_loc;
                w->children.push_back(std::move(yields[i]));
                yields[i] = std::move(w);
            };
            if (given[0].is_const) { wrap(NodeKind::QualifiedType); yields[i]->keyword_id = KeywordId::Const; }
            if (given[0].ref != TypeView::None) {
                wrap(NodeKind::ReferenceType);
                yields[i]->punct_id = given[0].ref == TypeView::LValue ? P::Amp : P::LogicalAnd;
            }
        }
        if ((!yields[0] && !yields[1])
            || !no_operator_function(operands, of[0], n == 2 ? &of[1] : nullptr,
                                     subscript ? "operator[]" : "operator" + std::string(punct_spelling(e.punct_id)))) return false;
        for (std::size_t i = 0; i < n; ++i) if (yields[i]) *types[i] = std::move(yields[i]);
        return true;
    }

    // Contract in operand_validity.h.
    std::optional<std::vector<std::vector<NodePtr>>> candidate_types(const Node& e, const std::vector<NodePtr>& types) {
        using P = PunctuatorId;
        const std::size_t n = types.size();
        std::vector<std::vector<NodePtr>> out;
        if (n == 0 || n > 2 || e.children.size() != n || (e.kind != NodeKind::BinaryOp && e.kind != NodeKind::UnaryOp
                                                          && e.kind != NodeKind::SubscriptExpr)) return std::nullopt;
        const auto add = [&](NodePtr first, NodePtr second) {
            out.emplace_back().push_back(std::move(first));
            if (second) out.back().push_back(std::move(second));
        };
        const auto boolean = [&] {
            auto b = std::make_unique<Node>();
            b->kind = NodeKind::BuiltinType;
            b->keyword_id = KeywordId::Bool;
            return b;
        };
        if (e.punct_id == P::LogicalNot || e.punct_id == P::LogicalAnd || e.punct_id == P::LogicalOr) {
            add(boolean(), n == 2 ? boolean() : nullptr);
            return out;
        }
        TypeView of[2];
        BuiltInOperand x[2];
        for (std::size_t i = 0; i < n; ++i) {
            if (!types[i]) return std::nullopt;
            of[i] = view(*types[i]);
            x[i].of_class = of[i].kind == Kind::Class;
            x[i].zero = !x[i].of_class && e.children[i] && ast_helpers::is_zero_literal(*e.children[i]);
            if (!offers(of[i], false, x[i].given)) return std::nullopt;
        }
        if (n == 1) {
            const Use use = e.punct_id == P::Star ? Use::Dereference : e.punct_id == P::Plus ? Use::Plus
                : e.punct_id == P::Minus ? Use::Minus : e.punct_id == P::Tilde ? Use::Complement : Use::Step;
            if (use == Use::Step) return std::nullopt;
            std::vector<BuiltInCandidate> candidates;
            for (const TypeView& v : x[0].given) {
                if (!takes(v, use)) continue;
                const std::optional<BuiltInParameter> p = promoted(v);
                if (!p) return std::nullopt;
                add_candidate(candidates, {*p, {}});
            }
            for (const BuiltInCandidate& c : candidates) {
                NodePtr type = type_of(c[0]);
                if (!type) return std::nullopt;
                add(std::move(type), nullptr);
            }
            return out;
        }
        const bool assigns = compound_assignment(e.punct_id);
        // The left operand of an assignment is taken as the lvalue that it is, or that a conversion function gives
        // ([over.built]/18, /19, /22).
        if (assigns && x[0].of_class) {
            for (const TypeView& v : x[0].given) {
                if (v.ref != TypeView::LValue || v.is_const || v.is_volatile) continue;
                BuiltInOperand left;
                left.given = {v};
                const auto candidates = candidates_for(e.punct_id, false, left, x[1]);
                if (!candidates) return std::nullopt;
                for (const BuiltInCandidate& c : *candidates) {
                    NodePtr second = type_of(c[1]);
                    if (!second) return std::nullopt;
                    auto first = std::make_unique<Node>();
                    first->kind = NodeKind::ReferenceType;
                    first->punct_id = P::Amp;
                    first->children.push_back(deep_copy(*v.core));
                    add(std::move(first), std::move(second));
                }
            }
            return out;
        }
        if (assigns && (of[0].ref != TypeView::LValue || of[0].is_const || of[0].is_volatile)) return std::nullopt;
        const auto candidates = candidates_for(e.punct_id, e.kind == NodeKind::SubscriptExpr, x[0], x[1]);
        if (!candidates) return std::nullopt;
        for (const BuiltInCandidate& c : *candidates) {
            NodePtr first = assigns ? deep_copy(*types[0]) : type_of(c[0]), second = type_of(c[1]);
            if (!first || !second) return std::nullopt;
            add(std::move(first), std::move(second));
        }
        return out;
    }

    // Contract in operand_validity.h.
    std::optional<std::array<NodePtr, 2>> conditional_conversions(const Node& e) {
        if (e.kind != NodeKind::TernaryExpr || e.children.size() != 3 || !e.children[1] || !e.children[2]
            || tree_has_dependent_name_ref(*e.children[1]) || tree_has_dependent_name_ref(*e.children[2])) return std::nullopt;
        for (std::size_t i = 1; i < 3; ++i)
            if (ast_helpers::peel_parens(e.children[i].get())->kind == NodeKind::ThrowExpr) return std::nullopt;
        const auto converts = [&](const TypeView& l, const TypeView& r) {
            const bool classes = l.kind == Kind::Class && r.kind == Kind::Class;
            return classes ? !same_named(l, r) && !related(l, r) : l.kind == Kind::Class || r.kind == Kind::Class;
        };
        // By the types alone first: what category an arm has is asked down the whole chain of conditionals.
        const NodePtr types[2] = {infer_operand_type(*e.children[1], st_, scope_, registry_),
                                  infer_operand_type(*e.children[2], st_, scope_, registry_)};
        if (!converts(types[0] ? view(*types[0]) : TypeView{}, types[1] ? view(*types[1]) : TypeView{})) return std::nullopt;
        const Operand arms[2] = {operand(*e.children[1]), operand(*e.children[2])};
        const TypeView &l = arms[0].view, &r = arms[1].view;
        if (!converts(l, r)) return std::nullopt;
        // /4.1, /4.2: a function gives a reference that binds directly, and the conditional names the object.
        std::optional<bool> first = bound_by_function(arms[0], arms[1]), second = bound_by_function(arms[1], arms[0]);
        if (!first || !second || (*first && *second)) return std::nullopt;
        std::array<NodePtr, 2> to;
        if (*first || *second) {
            const std::size_t from = *first ? 0 : 1;
            if (arm_converts(arms[1 - from], arms[from].view) == false) to[from] = reference_to(arms[1 - from].view);
            return to[from] ? std::optional(std::move(to)) : std::nullopt;
        }
        BuiltInOperand x[2];
        for (std::size_t i = 0; i < 2; ++i) {
            x[i].of_class = arms[i].view.kind == Kind::Class;
            x[i].zero = arms[i].zero;
            if (arms[i].view.kind == Kind::Void || !offers(arms[i].view, false, x[i].given, false, nullptr, &x[i].uneven))
                return std::nullopt;
            if (x[i].uneven) keep_better_for_the_object(x[i].given);
            if (x[i].given.empty()) return std::nullopt;
            if (all_alike(x[i].given)) x[i].given.resize(1);
        }
        first = arm_converts(arms[0], r), second = arm_converts(arms[1], l);
        if (!first || !second || (*first && *second)) return std::nullopt;
        if (*first || *second) {   // /4.3
            const std::size_t from = *first ? 0 : 1;
            if ((l.kind == Kind::Class && r.kind == Kind::Class) || !x[from].of_class) return std::nullopt;
            to[from] = decayed(arms[1 - from].view);
            return to;
        }
        if (!weighable(x[0]) || !weighable(x[1])) return std::nullopt;
        std::vector<BuiltInCandidate> candidates;
        for (const TypeView& a : x[0].given)
            for (const TypeView& b : x[1].given) {
                if (made_to_ask(a) || made_to_ask(b)) return std::nullopt;
                if (a.kind == Kind::Member || b.kind == Kind::Member) {
                    // Of one type, or beside a null pointer.
                    const TypeView &member = a.kind == Kind::Member ? a : b, &other = a.kind == Kind::Member ? b : a;
                    if (x[0].given.size() != 1 || x[1].given.size() != 1
                        || (other.kind != Kind::Null && !x[a.kind == Kind::Member].zero
                            && !(other.kind == Kind::Member && same_canonical_type(*a.core, *b.core, st_.target_info()))))
                        return std::nullopt;
                    for (NodePtr& t : to) t = deep_copy(*member.core);
                    return to;
                }
                if (a.kind == Kind::Enum && b.kind == Kind::Enum && scoped(a) && same_named(a, b)) {
                    BuiltInParameter one;
                    one.enumeration = a;
                    add_candidate(candidates, {one, one});
                    continue;
                }
                const std::optional<BuiltInParameter> p = promoted(a), q = promoted(b);
                if (p && q && p->is_number() && q->is_number()) {
                    add_candidate(candidates, {*p, *q});
                } else if (p && q && p->pointer && q->pointer) {
                    if (const auto both = composite_pointer(a, b)) add_candidate(candidates, {*both, *both});
                } else if (p && p->pointer && (b.kind == Kind::Null || x[1].zero)) {
                    add_candidate(candidates, {*p, *p});
                } else if (q && q->pointer && (a.kind == Kind::Null || x[0].zero)) {
                    add_candidate(candidates, {*q, *q});
                }
            }
        const std::optional<BestBuiltIn> best = best_built_in({x[0], x[1]}, candidates);
        if (!best) return std::nullopt;
        for (std::size_t i = 0; i < 2; ++i)
            if (!(to[i] = type_of(best->candidate[i]))) return std::nullopt;
        return to;
    }

    // [class.virtual]/2: one name, parameter-type-list, cv- and ref-qualifier.
    bool overrides(const Node& by, const Scope* scope, const Node& virtual_fn, const Scope* virtual_scope) {
        return by.keyword_id == virtual_fn.keyword_id && by.is_volatile_method == virtual_fn.is_volatile_method
            && by.punct_id == virtual_fn.punct_id
            && same_parameters(by, scope, virtual_fn, virtual_scope, /*qualifiers=*/true);
    }

    bool refused(const Node& e) {
        if (e.is_dependent || e.children.empty() || !e.children[0]) return false;
        if (e.kind == NodeKind::CallExpr || e.kind == NodeKind::NewExpr) {
            NodePtr with_class;
            if (const std::optional<bool> answer = without_a_class(e, with_class)) return *answer;
            if (with_class) return refused(*with_class);
        }
        if (e.kind == NodeKind::CallExpr && (passes_void(e) || calls_what_has_no_type(e))) return true;
        if (e.resolved_decl) {   // `f(x)` for a variable `f`, `A()` and `E(x)` for a type
            if (e.kind != NodeKind::CallExpr || tree_has_dependent_name_ref(e)) return false;
            const DeclKind kind = e.resolved_decl->kind;
            return kind == DeclKind::Variable ? object_call_refused(e)
                : (kind == DeclKind::Type || kind == DeclKind::TypeAlias) && conversion_refused(e);
        }
        if (operand_names_no_one_function(e)) return true;
        switch (e.kind) {
        case NodeKind::CallExpr:
            return !tree_has_dependent_name_ref(e) && (conversion_refused(e) || object_call_refused(e));
        case NodeKind::NewExpr: return !tree_has_dependent_name_ref(e) && new_refused(e);
        case NodeKind::ThrowExpr: return !tree_has_dependent_name_ref(e) && throw_refused(e);
        case NodeKind::DeleteExpr: return !tree_has_dependent_name_ref(e) && delete_refused(e);
        case NodeKind::MemberAccess: return !tree_has_dependent_name_ref(e) && member_refused(e);
        case NodeKind::NamedCast:
            return e.children.size() == 2 && e.children[1] && !tree_has_dependent_name_ref(e)
                && named_cast_refused(e);
        case NodeKind::CastExpr:
            return e.children.size() == 2 && e.children[1] && !tree_has_dependent_name_ref(e)
                && cast_refused(*e.children[0], operand(*e.children[1]));
        case NodeKind::UnaryOp: case NodeKind::PostfixUnaryOp:
            return e.children.size() == 1 && !tree_has_dependent_name_ref(e) && unary_refused(e);
        case NodeKind::BinaryOp:
            return e.children.size() == 2 && e.children[1] && !tree_has_dependent_name_ref(e)
                && binary_refused(e);
        case NodeKind::SubscriptExpr:
            return e.children.size() == 2 && e.children[1] && !tree_has_dependent_name_ref(e)
                && subscript_refused(e);
        case NodeKind::TernaryExpr:
            return e.children.size() == 3 && e.children[1] && e.children[2]
                && !tree_has_dependent_name_ref(e) && conditional_refused(e);
        default: return false;
        }
    }

    // `f(x.reset())` with a `void reset();`: an expression of type `void` initializes no parameter of any `f`
    // ([conv.general]/6). `void(x.reset())` is a cast.
    bool passes_void(const Node& e) {
        if (e.children.size() != 2 || !e.children[1] || e.children[1]->kind != NodeKind::ArgList
            || tree_has_dependent_name_ref(e)) return false;
        const auto& args = e.children[1]->children;
        return std::any_of(args.begin(), args.end(), [&](const NodePtr& a) {
                   const Node* const bare = a ? ast_helpers::peel_parens(a.get()) : nullptr;
                   return bare && (bare->kind == NodeKind::CallExpr || bare->kind == NodeKind::CastExpr
                                   || bare->kind == NodeKind::NamedCast)
                       && operand(*bare).view.kind == Kind::Void;
               }) && !(names_a_type(*e.children[0]) && view(*e.children[0]).kind == Kind::Void);
    }

    // Is some function that `callee` may name declared with `auto` for its return type? Few are, and to choose the
    // one that is called costs far more. What is no name of functions alone is an object, called by its `operator()`.
    bool may_call_deduced_type(const Node& callee) {
        const Node* name = ast_helpers::peel_parens(&callee);
        if (name->kind == NodeKind::TemplateId && !name->children.empty() && name->children[0]) name = name->children[0].get();
        std::vector<std::string_view> path;
        if (name->kind == NodeKind::QualifiedName || name->kind == NodeKind::MemberAccess) {
            for (const NodePtr& c : name->children) {
                const Node* part = c.get();
                if (part && part->kind == NodeKind::TemplateId && !part->children.empty()) part = part->children[0].get();
                path.push_back(part && part->kind == NodeKind::NameRef ? part->text : std::string_view{});
            }
        } else if (name->kind == NodeKind::NameRef) {
            path.push_back(name->text);
        }
        if (path.empty() || path.back().empty() || st_.has_function_of_deduced_type(path.back())) return true;
        if (!st_.has_function_of_deduced_type("operator()")) return false;
        if (name->kind == NodeKind::MemberAccess || std::any_of(path.begin(), path.end(), [](std::string_view p) { return p.empty(); }))
            return true;
        const std::vector<const Declaration*> found = declared_as(path);
        return (found.empty() && path.size() > 1) || std::any_of(found.begin(), found.end(), [](const Declaration* d) {
                   return !d || d->kind != DeclKind::Function; });
    }

    // `auto f();` has no return type where no definition follows ([dcl.spec.auto.general]/13).
    bool calls_what_has_no_type(const Node& e) {
        if (e.children.size() != 2 || !e.children[1] || e.children[1]->kind != NodeKind::ArgList
            || !may_call_deduced_type(*e.children[0]) || tree_has_dependent_name_ref(e)) return false;
        UnevaluatedOperandScope unevaluated(scope_);
        const Declaration* const f = pick_unevaluated_callee(st_, e, const_cast<Scope*>(scope_)).decl;
        const Node* const type = f && f->ast_node && f->ast_node->kind == NodeKind::FuncDecl && !f->ast_node->children.empty()
            ? f->ast_node->children[0].get() : nullptr;
        return type && return_type_not_known_yet(e, *type);
    }

    bool names_what_is_only_declared(const Node& type) { return view(type).incomplete; }

    // `f` with several functions or a template, `x.f` that is not called, `T::f` of a member function
    // that is not static: no operand, and no expression on its own ([over.over], [expr.ref]/7.3).
    // `alone`: so is `&f`.
    bool names_no_one_function(const Node& e, bool alone = false, bool address = false) {
        const Node& bare = *ast_helpers::peel_parens(&e);
        if (tree_has_dependent_name_ref(bare)) return false;
        const auto several = [&](const std::vector<const Declaration*>& found) {
            // A template stays one when an instance of it is filed beside it.
            const bool has_template = std::any_of(found.begin(), found.end(), [](const Declaration* d) {
                return d && d->is_template; });
            if (found.empty() || std::any_of(found.begin(), found.end(), [&](const Declaration* d) {
                    return !d || d->kind != DeclKind::Function || !d->ast_node
                        || (d->is_specialization && !has_template); })) return false;
            return has_template || std::any_of(found.begin(), found.end(), [&](const Declaration* d) {
                return d != found.front() && !same_parameters(*d, *found.front()); });
        };
        // `operator T`, `operator new`: not looked up by this spelling, as `operator()` and `operator+` are.
        const auto other_operator = [](std::string_view name) {
            return name.substr(0, 8) == "operator"
                && (name.size() == 8 || std::string_view("([+-*/%^&|~!=<>,").find(name[8]) == std::string_view::npos);
        };
        const auto member = [&](const TypeView& cls, const Node& written, bool object) {
            const bool one = written.kind == NodeKind::TemplateId && !written.children.empty() && written.children[0];
            const Node& name = one ? *written.children[0] : written;
            if (cls.kind != Kind::Class || name.kind != NodeKind::NameRef || name.text.empty()
                || name.text[0] == '~' || other_operator(name.text)) return false;
            const ClassMembers members = class_member_lookup(*cls.named, name, st_);
            if (!members.found || members.unknown) return false;
            const std::vector<const Declaration*> found(members.found->begin(), members.found->end());
            return (!one && several(found))
                || (object && std::all_of(found.begin(), found.end(), [](const Declaration* d) {
                       return d && d->kind == DeclKind::Function && d->ast_node && !d->is_static_member; }));
        };
        switch (bare.kind) {
        case NodeKind::NameRef: {
            const auto found = declared_as({bare.text});
            return several(found);
        }
        case NodeKind::QualifiedName: {
            if (bare.children.size() < 2 || !bare.children.back()) return false;
            Node prefix;
            prefix.kind = NodeKind::QualifiedName;
            std::vector<std::string_view> path;
            for (const NodePtr& c : bare.children) {
                if (!c) return false;
                path.push_back(c->kind == NodeKind::NameRef ? c->text : std::string_view{});
                if (&c != &bare.children.back()) prefix.children.push_back(deep_copy(*c));
            }
            const TypeView cls = view(prefix.children.size() == 1 ? *prefix.children[0] : prefix);
            if (cls.kind == Kind::Class) return member(cls, *bare.children.back(), !address && !in_class());
            return cls.kind == Kind::Unknown
                && std::none_of(path.begin(), path.end(), [](std::string_view p) { return p.empty(); })
                && several(declared_as(path));
        }
        case NodeKind::MemberAccess: {
            if (bare.children.size() != 2 || !bare.children[0] || !bare.children[1] || bare.is_destructor_name)
                return false;
            TypeView object = value_type(*bare.children[0]);
            if (bare.punct_id == PunctuatorId::Arrow) {
                if (object.kind != Kind::Pointer) return false;
                object = under(object);
            }
            return member(object, *bare.children[1], true);
        }
        case NodeKind::CastExpr:   // `(void)&C::f`: no target chooses one
            return alone && bare.children.size() == 2 && bare.children[0] && bare.children[1]
                && bare.children[0]->kind == NodeKind::BuiltinType && bare.children[0]->keyword_id == KeywordId::Void
                && names_no_one_function(*bare.children[1], alone, address);
        case NodeKind::UnaryOp:
            return alone && bare.punct_id == PunctuatorId::Amp && bare.children.size() == 1 && bare.children[0]
                && (bare.children[0]->kind == NodeKind::NameRef || bare.children[0]->kind == NodeKind::QualifiedName
                    || bare.children[0]->kind == NodeKind::TemplateId)
                && names_no_one_function(*bare.children[0], /*alone=*/false, /*address=*/true);
        case NodeKind::TemplateId: {   // `f<int>` of a template with a second parameter, or refused by constraints
            const Node* const args = bare.children.size() == 2 ? bare.children[1].get() : nullptr;
            const Node* const name = args ? bare.children[0].get() : nullptr;
            if (!name || (name->kind != NodeKind::NameRef && name->kind != NodeKind::QualifiedName)) return false;
            std::vector<const Declaration*> found;
            if (name->kind == NodeKind::NameRef) {
                found = declared_as({name->text});
            } else if (name->children.size() == 2 && name->children[0] && name->children[1]
                       && name->children[1]->kind == NodeKind::NameRef) {
                const TypeView cls = view(*name->children[0]);
                if (cls.kind == Kind::Class) {
                    const ClassMembers members = class_member_lookup(*cls.named, *name->children[1], st_);
                    if (members.found && !members.unknown) found.assign(members.found->begin(), members.found->end());
                } else if (name->children[0]->kind == NodeKind::NameRef) {
                    found = declared_as({name->children[0]->text, name->children[1]->text});
                }
            }
            return !found.empty() && std::all_of(found.begin(), found.end(), [&](const Declaration* d) {
                if (!d || !d->is_template || d->kind != DeclKind::Function || !d->template_decl_node
                    || d->template_decl_node->children.empty() || !d->template_decl_node->children[0]) return false;
                if (template_constraints_fail(*d, *args, st_, scope_)) return true;
                const auto& params = d->template_decl_node->children[0]->children;
                return params.size() > args->children.size()
                    && std::none_of(args->children.begin(), args->children.end(), [](const NodePtr& a) {
                           return !a || a->kind == NodeKind::PackExpansion; })
                    && std::any_of(params.begin() + static_cast<std::ptrdiff_t>(args->children.size()), params.end(),
                                   [](const NodePtr& p) {
                                       return p && p->kind == NodeKind::TemplateTypeParam && !p->is_pack
                                           && p->children.size() == 1; })
                    && std::none_of(params.begin(), params.end(), [](const NodePtr& p) { return !p || p->is_pack; });
            });
        }
        case NodeKind::CommaExpr:
            return std::any_of(bare.children.begin(), bare.children.end(), [&](const NodePtr& c) {
                return c && names_no_one_function(*c); });
        default: return false;
        }
    }

private:
    static std::vector<const Node*> parameter_types(const Declaration& function) {
        return parameter_types(*function.ast_node);
    }
    static std::vector<const Node*> parameter_types(const Node& fn) {
        std::vector<const Node*> out;
        const Node* const list = (fn.kind == NodeKind::FuncDef || fn.kind == NodeKind::FuncDecl) && fn.children.size() > 2
            ? fn.children[2].get() : nullptr;
        for (std::size_t i = 0; list && i < list->children.size(); ++i) {
            const Node* const p = list->children[i].get();
            out.push_back(p && p->kind == NodeKind::ParamDecl && !p->is_pack && !p->children.empty()
                              ? p->children[0].get() : nullptr);
        }
        return out;
    }
    bool same_parameters(const Declaration& a, const Declaration& b) {   // `true` where that is not read
        return same_parameters(*a.ast_node, a.owning_scope, *b.ast_node, b.owning_scope, /*qualifiers=*/false);
    }
    bool same_parameters(const Node& a, const Scope* in_a, const Node& b, const Scope* in_b, bool qualifiers) {
        const std::vector<const Node*> x = parameter_types(a), y = parameter_types(b);
        if (x.size() != y.size()) {   // `(void)`
            const Node* const one = x.size() + y.size() == 1 ? (x.empty() ? y[0] : x[0]) : nullptr;
            return one && view(*one, in_a).kind == Kind::Void;
        }
        for (std::size_t i = 0; i < x.size(); ++i) {
            if (!x[i] || !y[i]) continue;
            const TypeView v = view(*x[i], in_a), w = view(*y[i], in_b);
            if (similar(v, w) == false) return false;
            if (qualifiers && v.kind != Kind::Unknown && w.kind != Kind::Unknown
                && (v.ref != w.ref || (v.ref != TypeView::None && v.is_const != w.is_const))) return false;
        }
        return true;
    }

    std::vector<const Declaration*> declared_as(const std::vector<std::string_view>& path) {
        const auto found_from = [&](const Scope* from) {
            LookupRequest req;
            for (const std::string_view p : path) req.path.push_back(p);
            req.from_scope = const_cast<Scope*>(from);
            req.kind = LookupKind::Ordinary;
            const LookupResult found = lookup(st_, req);
            return std::vector<const Declaration*>(found.candidates.begin(), found.candidates.end());
        };
        std::vector<const Declaration*> found = found_from(scope_);
        // A name that is no parameter is looked up where the requirement is written: `swap(a, b)` in a
        // concept is not the variable `swap` that the use sees ([temp.res.general]/1).
        const Scope* const written = scope_->ast_node && scope_->ast_node->kind == NodeKind::RequiresExpr
            ? scope_->ast_node->requires_definition_scope : nullptr;
        const Scope* const owner = found.empty() ? nullptr : found[0]->owning_scope;
        if (path.size() == 1 && written && owner
            && !(owner->ast_node && owner->ast_node->kind == NodeKind::RequiresExpr)
            && (owner->kind == ScopeKind::Global || owner->kind == ScopeKind::Namespace || scope_of_a_concept(written))) {
            std::vector<const Declaration*> there = found_from(written);
            if (!there.empty()) return there;
        }
        return found;
    }

    // The variable, parameter or static data member of the name, if it names one.
    const Declaration* variable_named(const Node& name) {
        const auto variable = [](const Declaration* d) { return d && d->kind == DeclKind::Variable ? d : nullptr; };
        if (name.resolved_decl && name.resolved_decl->kind != DeclKind::Function) return variable(name.resolved_decl);
        if (name.kind == NodeKind::NameRef) {
            const auto found = declared_as({name.text});
            return found.size() == 1 ? variable(found[0]) : nullptr;
        }
        const Node* const leaf = name.children.empty() ? nullptr : name.children.back().get();
        if (name.kind != NodeKind::QualifiedName || !leaf || leaf->kind != NodeKind::NameRef) return nullptr;
        if (leaf->resolved_decl) return variable(leaf->resolved_decl);
        const TypeView cls = name.children.size() == 2 && name.children[0] ? view(*name.children[0]) : TypeView{};
        if (cls.kind != Kind::Class) return nullptr;
        const ClassMembers members = class_member_lookup(*cls.named, *leaf, st_);
        return members.found && !members.unknown && members.found->size() == 1 ? variable(members.found->front()) : nullptr;
    }

    bool in_class() const {   // where more is accessible, and `this` may be the object
        for (const Scope* s = scope_; s; s = s->parent)
            if (s->kind == ScopeKind::Class) return true;
        return false;
    }

    // Such a name as an operand: only an operator function could take it.
    bool operand_names_no_one_function(const Node& e) {
        const auto named = [&](std::size_t i) {
            return i < e.children.size() && e.children[i] && names_no_one_function(*e.children[i]); };
        switch (e.kind) {
        case NodeKind::SizeofExpr: case NodeKind::ThrowExpr: case NodeKind::PostfixUnaryOp: return named(0);
        case NodeKind::UnaryOp: return e.punct_id != PunctuatorId::Amp && e.punct_id != PunctuatorId::Star && named(0);
        case NodeKind::BinaryOp: case NodeKind::SubscriptExpr: {
            if (e.punct_id == PunctuatorId::DotStar || e.punct_id == PunctuatorId::ArrowStar
                || e.children.size() != 2) return false;
            const bool first = named(0), second = named(1);
            if (!first && !second) return false;
            if (first && second) return true;
            const Node* const other = e.children[first].get();
            const TypeView t = value_type(*other);
            if (t.kind == Kind::Unknown || target_of(t).kind == Kind::Function || t.kind == Kind::Member) return false;
            if (e.kind == NodeKind::BinaryOp && e.punct_id == PunctuatorId::Assign && second && t.kind == Kind::Class)
                return false;
            if (!user_type(t)) return true;
            const OperatorCandidates c = operator_candidates(st_, {other, other}, scope_, e.kind == NodeKind::SubscriptExpr
                ? "operator[]" : "operator" + std::string(punct_spelling(e.punct_id)), registry_, definition_point_);
            return c.complete && !c.any();
        }
        default: return false;
        }
    }

    SymbolTable& st_;
    const InstanceRegistry* const registry_;
    const Scope* const scope_;
    const Scope* const access_scope_;
    const Node* const definition_point_;
    bool& waits_;
    std::vector<NodePtr> kept_;   // the types that views point into

    static bool spelled_alike(const Node& a, const Node& b) {
        return a.kind == b.kind && a.text == b.text && a.keyword_id == b.keyword_id && a.punct_id == b.punct_id
            && a.int_value == b.int_value
            && std::equal(a.children.begin(), a.children.end(), b.children.begin(), b.children.end(),
                          [](const NodePtr& x, const NodePtr& y) { return x && y ? spelled_alike(*x, *y) : !x && !y; });
    }
    TypeView view(const Node& type) { return view(type, scope_); }
    TypeView view(const Node& type, const Scope* scope) {
        TypeView v;
        const Node* n = &type;
        for (int hop = 0; n && hop < 32; ++hop) {
            switch (n->kind) {
            case NodeKind::QualifiedType:
                (n->keyword_id == KeywordId::Const ? v.is_const : v.is_volatile) = true;
                n = n->children.empty() ? nullptr : n->children[0].get();
                continue;
            case NodeKind::ReferenceType:
                if (n->punct_id != PunctuatorId::Amp && n->punct_id != PunctuatorId::LogicalAnd) return {};
                v.is_const = v.is_volatile = false;   // cv of a reference is ignored
                if (v.ref != TypeView::LValue)
                    v.ref = n->punct_id == PunctuatorId::Amp ? TypeView::LValue : TypeView::RValue;
                n = n->children.empty() ? nullptr : n->children[0].get();
                continue;
            case NodeKind::BuiltinType:
                if (n->keyword_id == KeywordId::Auto || n->keyword_id == KeywordId::Decltype) return {};
                v.core = n;
                v.kind = n->keyword_id == KeywordId::Void ? Kind::Void
                    : n->keyword_id == KeywordId::Nullptr ? Kind::Null : Kind::Arithmetic;
                v.boolean = n->keyword_id == KeywordId::Bool;
                v.floating = v.kind == Kind::Arithmetic && !v.boolean && !semantics::int_kind_of(*n);
                return v;
            case NodeKind::DecltypeExpr:
                if (n->children.size() != 1 || !n->children[0]
                    || n->children[0]->kind != NodeKind::NullPtrLit) return {};
                v.core = n;
                v.kind = Kind::Null;
                return v;
            case NodeKind::PointerType: case NodeKind::MemberPointerType:
            case NodeKind::ArrayType: case NodeKind::FunctionType:
                if (n->children.empty() || !n->children[0]) return {};
                v.core = n;
                v.kind = n->kind == NodeKind::PointerType ? Kind::Pointer
                    : n->kind == NodeKind::MemberPointerType ? Kind::Member
                    : n->kind == NodeKind::ArrayType ? Kind::Array : Kind::Function;
                if (v.kind == Kind::Array) {
                    const TypeView element = view(*n->children[0], scope);
                    v.is_const |= element.is_const;
                    v.is_volatile |= element.is_volatile;
                }
                return v;
            case NodeKind::NameRef: case NodeKind::QualifiedName: case NodeKind::TemplateId: {
                const Node* const next = peel_type_alias_chain(n, st_, scope, registry_);
                if (next && next != n) {
                    n = next;
                    continue;
                }
                // `ref_t<T>` with `template <class T> using ref_t = typename X<T>::type;`.
                if (n->kind != NodeKind::NameRef && !tree_has_dependent_name_ref(*n)) {
                    NodePtr named = deep_copy(*n);
                    reduce_inferred_alias_ids(named, st_);
                    if (named && !spelled_alike(*named, *n)) {
                        kept_.push_back(std::move(named));
                        n = kept_.back().get();
                        continue;
                    }
                }
                const Declaration* const d = class_instance_for_type(*n, st_, scope, registry_);
                // `N::It` with `using N = Range<int>;` is a member of the template until that instance is made.
                if (n->kind == NodeKind::QualifiedName && (!d || d->is_dependent) && request_qualifying_classes(*n, st_)) {
                    waits_ = true;
                    return v;
                }
                if (d && d->ast_node && d->ast_node->kind == NodeKind::EnumDecl) {
                    v.kind = Kind::Enum;
                } else if (d && d->ast_node && d->ast_node->kind == NodeKind::ClassDecl
                           && !d->is_template && !d->template_decl_node && semantics::class_body_of(d)) {
                    v.kind = Kind::Class;
                } else {
                    v.incomplete = only_declared(*n, d);
                    if (n->kind == NodeKind::TemplateId && !v.incomplete && request_class_instance(*n, st_)) waits_ = true;
                    return v;
                }
                v.core = n;
                v.named = d;
                return v;
            }
            default: return {};
            }
        }
        return {};
    }

    // Is the class `d`, or the class template of the id `type`, declared and nowhere defined?
    bool only_declared(const Node& type, const Declaration* d) {
        if (!d && type.kind == NodeKind::TemplateId && !type.children.empty() && type.children[0]) {
            const Node& head = *type.children[0];
            d = head.resolved_decl ? head.resolved_decl
                : head.kind == NodeKind::QualifiedName && !head.children.empty() && head.children.back()
                    ? head.children.back()->resolved_decl : nullptr;
            if (!d || !d->is_template || !st_.specializations_of(d).empty()) return false;
        }
        if (!d) d = type.resolved_decl;
        const Node* cls = d && d->kind == DeclKind::Type ? d->ast_node.get() : nullptr;
        if (cls && cls->kind == NodeKind::TemplateDecl && !cls->children.empty()) cls = cls->children.back().get();
        return cls && cls->kind == NodeKind::ClassDecl
            && std::none_of(cls->children.begin(), cls->children.end(), [](const NodePtr& c) {
                   return c && c->kind == NodeKind::ClassBody; });
    }
    static bool makes_what_is_only_declared(const TypeView& t) { return t.incomplete && t.ref == TypeView::None; }

    // What a pointer, an array or a pointer to member is made of.
    TypeView under(const TypeView& v) { return view(*v.core->children[0]); }

    static bool same_named(const TypeView& a, const TypeView& b) {
        return a.named == b.named || a.named->ast_node == b.named->ast_node;
    }
    bool related(const TypeView& a, const TypeView& b) {
        return same_named(a, b) || concrete_base_relation(a.named, b.named, st_) != BaseRelation::None
            || concrete_base_relation(b.named, a.named, st_) != BaseRelation::None
            || !bases_read(a) || !bases_read(b);
    }
    // No conversion from `cls` to its base `base`, and none back ([expr.static.cast]/11).
    bool base_refused(const TypeView& cls, const TypeView& base) {
        return base_conversion_refused(cls.named, base.named, st_, access_scope_);
    }
    bool no_way_back(const TypeView& base, const TypeView& cls) {
        return base_refused(cls, base) || semantics::base_provably_virtual(cls.named, base.named);
    }
    bool is_base(const TypeView& base, const TypeView& cls) {
        return !same_named(base, cls) && concrete_base_relation(cls.named, base.named, st_) != BaseRelation::None;
    }
    // A static_cast between pointers or references to the two classes, whatever their cv.
    bool class_cast_refused(const TypeView& from, const TypeView& to) {
        return is_base(to, from) ? base_refused(from, to) : is_base(from, to) ? no_way_back(from, to) : !related(from, to);
    }
    // ... to pointers to members of them ([conv.mem]/2, [expr.static.cast]/12).
    bool member_owner_refused(const TypeView& from, const TypeView& to) {
        if (from.kind != Kind::Class || to.kind != Kind::Class) return false;
        return is_base(from, to) ? no_way_back(from, to) : is_base(to, from) ? no_way_back(to, from) : !related(from, to);
    }
    bool bases_read(const TypeView& cls) {
        Node nothing;
        nothing.kind = NodeKind::NameRef;
        return !class_member_lookup(*cls.named, nothing, st_).unknown;
    }

    // [conv.qual]/2: one type but for cv, at whatever level.
    std::optional<bool> similar(const TypeView& a, const TypeView& b) {
        if (a.kind == Kind::Unknown || b.kind == Kind::Unknown) return std::nullopt;
        if (a.kind != b.kind) return false;
        if (a.kind != Kind::Class && same_canonical_type(*a.core, *b.core, st_.target_info())) return true;
        switch (a.kind) {
        case Kind::Enum: case Kind::Class: return same_named(a, b);
        case Kind::Arithmetic: return false;
        case Kind::Pointer: return similar(under(a), under(b));
        case Kind::Array: {
            const std::optional<bool> elements = similar(under(a), under(b));
            if (elements != true) return elements;
            const auto bound = [](const TypeView& v) {
                const Node* const n = v.core->children.size() > 1 ? v.core->children[1].get() : nullptr;
                return n && n->kind == NodeKind::IntegerLit ? n->int_value : 0;
            };
            if (bound(a) == 0 || bound(b) == 0) return std::nullopt;
            return bound(a) == bound(b);
        }
        case Kind::Member: {
            const std::optional<bool> members = similar(under(a), under(b));
            const TypeView x = owner(a), y = owner(b);
            const bool one_class = x.kind == Kind::Class && y.kind == Kind::Class && same_named(x, y);
            return members == false || one_class || types_equal(*a.core, *b.core) ? members : std::nullopt;
        }
        case Kind::Function: {
            if (types_equal(*a.core, *b.core)) return true;
            const auto parts = [](const Node& function) {   // the result, then the parameters
                std::vector<const Node*> types{function.children[0].get()};
                const Node* const list = function.children.size() > 1 ? function.children[1].get() : nullptr;
                if (!list || list->kind != NodeKind::ParamList) return std::vector<const Node*>{};
                for (const auto& p : list->children) {
                    if (!p || p->kind != NodeKind::ParamDecl || p->is_pack || p->children.empty() || !p->children[0])
                        return std::vector<const Node*>{};
                    types.push_back(p->children[0].get());
                }
                return types;
            };
            const auto x = parts(*a.core), y = parts(*b.core);
            if (x.empty() || y.empty()) return std::nullopt;
            if (x.size() != y.size())   // `(void)` is a list of none
                return x.size() + y.size() == 3 ? std::nullopt : std::optional<bool>(false);
            for (std::size_t i = 0; i < x.size(); ++i) {
                const TypeView v = view(*x[i]), w = view(*y[i]);
                if (v.ref != w.ref || similar(v, w) == false) return false;
            }
            return std::nullopt;
        }
        default: return true;
        }
    }

    static bool drops_cv(const TypeView& from, const TypeView& to) {
        return (from.is_const && !to.is_const) || (from.is_volatile && !to.is_volatile);
    }

    // `x.end()` of a function declared `auto end()`: nobody has read its body yet.
    static bool return_type_not_known_yet(const Node& call, const Node& type) {
        if (call.kind != NodeKind::CallExpr || call.children.empty() || !call.children[0]
            || ast_helpers::is_auto_builtin(*call.children[0])) return false;
        return ast_helpers::is_deduced_return_type(type);
    }

    Operand operand(const Node& e) {
        Operand out;
        const Node& bare = *ast_helpers::peel_parens(&e);
        out.literal = bare.kind == NodeKind::IntegerLit || bare.kind == NodeKind::FloatLit
            || bare.kind == NodeKind::CharLit || bare.kind == NodeKind::BoolLit
            || bare.kind == NodeKind::NullPtrLit;
        out.zero = ast_helpers::is_zero_literal(bare) ? &bare : nullptr;
        if (out.zero) {
            NodePtr type = infer_type(bare, st_, scope_, registry_);
            if (!type || type->kind == NodeKind::ReferenceType) return out;
            out.type = reference_to(std::move(type));
        } else if (NodePtr string = string_literal_lvalue_type(bare)) {
            out.type = std::move(string);
            out.string = true;
        } else if (const Declaration* const d = bare.kind == NodeKind::QualifiedName && !bare.children.empty()
                       && bare.children.back() && !bare.children.back()->resolved_decl ? variable_named(bare) : nullptr) {
            const NodePtr pinned = deep_copy(bare);
            pinned->children.back()->resolved_decl = d;
            out.type = probed_operand_type(*pinned, st_, scope_, &out.prvalue);
        } else {
            out.type = probed_operand_type(e, st_, scope_, &out.prvalue);
        }
        if (out.type) {
            if (return_type_not_known_yet(bare, *out.type)) waits_ = true;
            out.view = view(*out.type);
        } else if (bare.kind == NodeKind::NameRef || bare.kind == NodeKind::QualifiedName) {
            out.function_set = names_no_one_function(bare);
        }
        return out;
    }

    static NodePtr reference_to(NodePtr type) {
        auto ref = std::make_unique<Node>();
        ref->kind = NodeKind::ReferenceType;
        ref->punct_id = PunctuatorId::LogicalAnd;
        ref->start_loc = type->start_loc;
        ref->end_loc = type->end_loc;
        ref->children.push_back(std::move(type));
        return ref;
    }

    // Every declaration of the class whose name begins with one of `names`, "~" for the destructor, is
    // public or cannot be used from here: a friend or a member may use another one too.
    bool access_known(const Declaration& cls, std::initializer_list<std::string_view> names) {
        if (!cls.introduced_scope) return false;
        for (const auto& bucket : cls.introduced_scope->by_name) {
            const std::string_view name = bucket.first;
            const auto asked = [&](const Declaration& d) {   // the scope has a destructor by the name of the class
                const bool destructor = d.ast_node
                    && (d.ast_node->kind == NodeKind::DtorDef || d.ast_node->kind == NodeKind::DtorDecl);
                return std::any_of(names.begin(), names.end(), [&](std::string_view n) {
                    return destructor ? n == "~" : name.substr(0, n.size()) == n; });
            };
            for (const Declaration* d : bucket.second)
                if (d && asked(*d) && (d->access == Declaration::Access::Private || d->access == Declaration::Access::Protected)
                    && !(access_scope_ && selected_conversion_provably_inaccessible(*d, access_scope_))) return false;
        }
        return true;
    }
    bool construction_access_known(const Declaration& cls) {
        std::string_view name = cls.name;
        name = name.substr(0, name.find('<'));
        if (const std::size_t at = name.rfind("::"); at != std::string_view::npos) name.remove_prefix(at + 2);
        return access_known(cls, {name, "~"});
    }

    // The parser has read each operator function of the class and of its bases: `operator int V::*()`
    // is left in pieces.
    bool operators_read(const Declaration& cls) {
        std::vector<const Declaration*> todo{&cls};
        for (std::size_t i = 0; i < todo.size(); ++i) {
            if (!todo[i] || todo.size() > 64 || class_has_unfolded_operator_member(todo[i])) return false;
            for (const Declaration* base : concrete_member_bases(todo[i], st_, registry_)) todo.push_back(base);
        }
        return true;
    }

    static bool holds_no_name(const Node& type) {
        return type.kind == NodeKind::BuiltinType
            || ((type.kind == NodeKind::PointerType || type.kind == NodeKind::QualifiedType) && type.children.size() == 1
                && type.children[0] && holds_no_name(*type.children[0]));
    }

    // The type `written` with the class or enumeration behind its aliases by its own name, bound:
    // `V::in` of `struct V { struct in0 {}; using in = in0; }` leads to a name of the scope of `V`.
    // And a scalar type that holds no name, `long` for `difference_type`: a name is found in its own scope only.
    static NodePtr with_bound_name(const Node& written, const TypeView& v) {
        const bool scalar = v.core && (v.kind == Kind::Arithmetic || v.kind == Kind::Pointer) && holds_no_name(*v.core);
        if (!scalar && (!v.named || !v.core
                        || (v.core->kind != NodeKind::NameRef && v.core->kind != NodeKind::QualifiedName)))
            return deep_copy(written);
        NodePtr type = scalar ? deep_copy(*v.core) : std::make_unique<Node>();
        if (!scalar) {
            type->kind = NodeKind::NameRef;
            type->text = v.named->name;
            type->resolved_decl = const_cast<Declaration*>(v.named);
        }
        const auto wrap = [&](NodeKind kind) -> Node& {
            auto outer = std::make_unique<Node>();
            outer->kind = kind;
            outer->children.push_back(std::move(type));
            type = std::move(outer);
            return *type;
        };
        if (v.is_volatile) wrap(NodeKind::QualifiedType).keyword_id = KeywordId::Volatile;
        if (v.is_const) wrap(NodeKind::QualifiedType).keyword_id = KeywordId::Const;
        if (v.ref != TypeView::None)
            wrap(NodeKind::ReferenceType).punct_id =
                v.ref == TypeView::LValue ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
        return type;
    }

    // Could the operand initialise an object or a reference of the type `target`, directly or
    // with `copy` as `=` does? No value when that is not known.
    std::optional<bool> initialises(const Node& target, const TypeView& to, const Operand& from, bool copy = false) {
        if (!from.type || to.kind == Kind::Unknown || from.view.kind == Kind::Unknown
            || (to.kind == Kind::Array && (from.view.kind == Kind::Array || from.view.kind == Kind::Class))
            || (to.kind == Kind::Class && !construction_access_known(*to.named))
            || (from.view.kind == Kind::Class
                && (!access_known(*from.view.named, {"operator "}) || !operators_read(*from.view.named))))
            return std::nullopt;
        // The object that the operand makes ([dcl.init.general]/16.6.1).
        if (to.kind == Kind::Class && to.ref == TypeView::None && from.prvalue && from.view.kind == Kind::Class
            && same_named(to, from.view)) return true;
        const NodePtr bound = with_bound_name(target, to);
        const auto made_from = [&](const Node& source) -> std::optional<bool> {
            bool undecided = false;
            const bool made = can_construct_type(*bound, {&source}, st_, scope_, false, false, copy, &undecided)
                || (!undecided && from.prvalue && from.view.kind == Kind::Class && to.kind == Kind::Class
                    && (to.ref != TypeView::LValue || (to.is_const && !to.is_volatile))
                    && constructs_of_prvalues(overload_internal::strip_cv_ref(*bound), *to.named, {&source}, {true}, st_, scope_,
                                              copy || to.ref != TypeView::None));
            return undecided ? std::nullopt : std::optional<bool>(made);
        };
        if (from.zero && to.kind == Kind::Class && !(to.ref == TypeView::LValue && !to.is_const)) {
            // (A reference is bound to an object that no `explicit` constructor makes, [over.match.ref].)
            const std::optional<bool> made = constructs_of_zero(*bound, *to.named, *from.zero, st_, scope_,
                                                                copy || to.ref != TypeView::None);
            // An aggregate takes it for its first element, `static_cast<P>(0)` ([dcl.init.general]/16.6.2.2).
            if (made && (*made || copy || to.ref != TypeView::None || !semantics::is_aggregate_class(to.named))) return made;
        }
        const std::optional<bool> made = made_from(*with_bound_name(*from.type, from.view));
        if (made != false || !from.zero) return made;
        auto null = std::make_unique<Node>();
        null->kind = NodeKind::BuiltinType;
        null->keyword_id = KeywordId::Nullptr;
        return made_from(*reference_to(std::move(null)));
    }

    // `int[2](x)`: `x` initialises the first element, the others are initialised from nothing
    // ([dcl.init.general]/16.5).
    bool array_refuses(const TypeView& to, const Operand& from) {
        const TypeView element = under(to);
        if (from.function_set || from.view.kind == Kind::Void) return true;
        if (from.string) return false;
        if (element.kind == Kind::Array) return from.view.kind != Kind::Unknown;
        const Node* const bound = to.core->children.size() > 1 ? to.core->children[1].get() : nullptr;
        if (element.kind == Kind::Class && bound && bound->kind == NodeKind::IntegerLit && bound->int_value > 1
            && default_refused(element, /*braced=*/true)) return true;
        return initialises(*element.core, element, from, /*copy=*/true) == false;
    }

    // [conv.qual]/3 for the pointers to two similar types: no level loses a qualifier, and above one that
    // gains some every level is `const`.
    bool gains_qualifiers(const TypeView& from, const TypeView& to) {
        TypeView f = from, t = to;
        for (bool all_const = true;; f = under(f), t = under(t)) {
            if (drops_cv(f, t)) return false;
            if (!all_const && (f.is_const != t.is_const || f.is_volatile != t.is_volatile)) return false;
            all_const = all_const && t.is_const;
            if (f.kind != t.kind || (f.kind != Kind::Pointer && f.kind != Kind::Member)) return true;
        }
    }

    // [expr.static.cast]
    bool static_cast_refused(const Node& target, const Operand& from) {
        const TypeView to = view(target);
        const TypeView& f = from.view;
        // A reference to an array is bound to the array itself, an rvalue reference to an lvalue too (/3), or to none.
        if (to.ref != TypeView::None && to.kind == Kind::Array && f.kind == Kind::Array && from.type
            && from.type->kind == NodeKind::ReferenceType) {
            const NodePtr given = deep_copy(*from.type);
            if (to.ref == TypeView::RValue) given->punct_id = PunctuatorId::LogicalAnd;
            return !can_construct_type(target, {given.get()}, st_, scope_, false, false);
        }
        if (to.ref != TypeView::None && to.kind == Kind::Array && f.kind == Kind::Class && from.type) {
            const Declaration* const cls = class_decl_for_type(*f.core, st_, scope_, st_.instance_registry());
            bool undecided = !cls || class_may_convert_by_template(*cls, st_);
            if (!undecided && !can_construct_type(target, {from.type.get()}, st_, scope_, false, false, false, &undecided)
                && !undecided) return true;
        }
        // A reference to a type similar to that of the operand, which is no class: to the object itself or to
        // none (/2, /3 and [dcl.init.ref]/5). A value of such a type has no cv ([expr.type]/2).
        if (to.ref != TypeView::None && (to.kind == Kind::Arithmetic || to.kind == Kind::Enum || to.kind == Kind::Pointer
                                         || to.kind == Kind::Member) && !from.function_set && !from.zero
            && similar(to, f) == true) {
            if (to.ref == TypeView::LValue && f.ref != TypeView::LValue && (!to.is_const || to.is_volatile)) return true;
            if (!from.prvalue && !from.literal) return !gains_qualifiers(f, to);
            TypeView value = f, made = to;   // It is converted to the type of a new object.
            value.is_const = value.is_volatile = made.is_volatile = false;
            made.is_const = true;
            return !gains_qualifiers(value, made);
        }
        // A reference to an array or to a class that is only declared: a conversion function has to give it.
        if (to.ref != TypeView::None && (to.kind == Kind::Array ? f.kind == Kind::Class : to.incomplete)) {
            std::vector<TypeView> given;
            bool to_a_class = false;
            if (!from.function_set && offers(f, false, given, /*direct=*/true, &to_a_class)
                && (to.kind == Kind::Array || !to_a_class)
                && std::none_of(given.begin(), given.end(), [&](const TypeView& g) {
                       return made_to_ask(g) || (g.kind == Kind::Array && g.kind == to.kind); })) return true;
        }
        if (to.kind == Kind::Unknown || (to.kind == Kind::Void && to.ref == TypeView::None)) return makes_what_is_only_declared(to);
        if (to.ref == TypeView::None && to.kind == Kind::Function) return true;
        if (to.ref == TypeView::None && to.kind == Kind::Array) return array_refuses(to, from);
        if (to.ref == TypeView::None && to.kind == Kind::Class && semantics::class_is_abstract(*to.named, st_, waits_)) return true;
        if (from.function_set)
            return to.kind == Kind::Arithmetic || to.kind == Kind::Enum || to.kind == Kind::Null
                || (to.kind == Kind::Pointer && under(to).kind != Kind::Function && under(to).kind != Kind::Unknown);
        if (f.kind == Kind::Void) return true;
        if (to.boolean && to.ref == TypeView::None && f.kind == Kind::Class && f.named->ast_node
            && is_closure_class_decl(*f.named->ast_node)) return !converts_to_function_pointer(*f.named);
        // No aggregate is made in parentheses for a reference, and what a class converts to makes no other
        // object for it: that is copy-initialized ([dcl.init.ref]/5.4).
        if (to.ref != TypeView::None && to.kind == Kind::Class && f.kind != Kind::Unknown
            && (semantics::is_aggregate_class(to.named)
                || (f.kind == Kind::Class && initialises(target, to, from, /*copy=*/true) == false))) {
            std::vector<TypeView> given;
            bool to_a_class = false;
            if (f.kind != Kind::Class) return true;
            if (!same_named(to, f) && !is_base(to, f) && offers(f, false, given, /*direct=*/true, &to_a_class) && !to_a_class)
                return !related(to, f) || reference_cast_refused(to, f);
        }
        if (!(to.kind == Kind::Array && f.kind == Kind::Array) && initialises(target, to, from) != false) return false;
        if (to.ref != TypeView::None) return reference_cast_refused(to, f);
        const bool pointer = f.kind == Kind::Pointer || f.kind == Kind::Array || f.kind == Kind::Function;
        switch (to.kind) {
        case Kind::Class: return true;
        case Kind::Arithmetic:
            if (f.kind == Kind::Arithmetic || f.kind == Kind::Enum) return false;
            return f.kind == Kind::Class || !to.boolean;
        case Kind::Enum: {
            if (f.kind == Kind::Arithmetic || f.kind == Kind::Enum) return false;
            std::vector<TypeView> given;   // A number that a class converts to is no enumeration.
            return f.kind != Kind::Class
                || (offers(f, false, given, /*direct=*/true)
                    && std::none_of(given.begin(), given.end(), [&](const TypeView& t) {
                           return made_to_ask(t) || similar(t, to) != false; }));
        }
        case Kind::Null: return !from.zero && f.kind != Kind::Null;
        case Kind::Member: {
            if (from.zero || f.kind == Kind::Null) return false;
            if (f.kind != Kind::Member) return true;
            const TypeView p = under(to), q = under(f);
            return similar(p, q) == false || (q.kind != Kind::Function && q.kind != Kind::Unknown && drops_cv(q, p))
                || member_owner_refused(owner(f), owner(to));
        }
        case Kind::Pointer: {
            if (from.zero || f.kind == Kind::Null) return false;
            if (!pointer) return true;
            const TypeView p = under(to);
            const TypeView q = f.kind == Kind::Function ? f : under(f);
            if (p.kind == Kind::Unknown || q.kind == Kind::Unknown) return false;
            if (q.kind != Kind::Function && drops_cv(q, p)) return true;
            if (q.kind == Kind::Void) return p.kind == Kind::Function;
            if (p.kind == Kind::Class && q.kind == Kind::Class) return class_cast_refused(q, p);
            return similar(p, q) == false;
        }
        default: return false;
        }
    }

    // The class that a pointer to member is for.
    TypeView owner(const TypeView& member) {
        return member.core->children.size() == 2 && member.core->children[1] ? view(*member.core->children[1]) : TypeView{};
    }

    // /2 and /3 where the reference `to` is not initialised by `f`.
    bool reference_cast_refused(const TypeView& to, const TypeView& f) {
        const bool to_lvalue = to.ref == TypeView::LValue, lvalue = f.ref == TypeView::LValue;
        if (to.kind == Kind::Class && f.kind == Kind::Class && related(to, f))
            return drops_cv(f, to) || (to_lvalue && !lvalue) || class_cast_refused(f, to);
        const std::optional<bool> one = similar(to, f);
        if (!one) {   // No conversion adds `noexcept` ([conv.fctptr]).
            const auto quiet = [&](const TypeView& v) -> std::optional<bool> {
                const TypeView p = v.kind == Kind::Pointer || v.kind == Kind::Member ? under(v) : v;
                if (p.kind != Kind::Function || semantics::exception_spec_of(*p.core)) return std::nullopt;
                return p.core->is_noexcept;
            };
            return quiet(to) == true && quiet(f) == false;
        }
        if (!*one) return true;
        // A value of a type that is no class has no cv ([expr.type]/2).
        // `const int (&)[3]` binds an xvalue ([dcl.init.ref]/5.3).
        const bool binds_an_xvalue = to.kind == Kind::Array && to.is_const && !to.is_volatile;
        return to_lvalue ? (!lvalue && !binds_an_xvalue) || drops_cv(f, to) : lvalue && drops_cv(f, to);
    }

    // [expr.const.cast]
    bool const_cast_refused(const Node& target, const Operand& from) {
        const TypeView to = view(target);
        const TypeView& f = from.view;
        if (to.kind == Kind::Unknown || !from.type || f.kind == Kind::Unknown) return false;
        if (to.ref != TypeView::None) {
            return to.kind == Kind::Function || (to.ref == TypeView::LValue && f.ref == TypeView::RValue)
                || similar(to, f) == false;
        }
        if (to.kind == Kind::Member) return f.kind != Kind::Member;
        if (to.kind != Kind::Pointer) return true;
        if (f.kind != Kind::Pointer && f.kind != Kind::Array) return true;
        const TypeView p = under(to);
        return p.kind == Kind::Function || similar(p, under(f)) == false;
    }

    // [expr.reinterpret.cast]; the one of a cast `(T)x` may cast away constness too
    // ([expr.cast]/4).
    bool narrower_than_a_pointer(const TypeView& t) {   // /4: "large enough to hold all values of its type"
        const std::optional<target::IntKind> kind = semantics::int_kind_of(*t.core);
        const target::TargetInfo& on = st_.target_info();
        return kind && on.int_rep(*kind).width_bits < on.pointer_rep(target::AddressSpace::Data).width_bits;
    }

    bool reinterpret_cast_refused(const Node& target, const Operand& from, bool c_style) {
        const TypeView to = view(target);
        const TypeView& f = from.view;
        if (to.kind == Kind::Unknown || !from.type || f.kind == Kind::Unknown) return false;
        if (f.kind == Kind::Void) return true;
        // A function type has no cv-qualifiers: `const T&` is `T&`.
        if (to.ref != TypeView::None)
            return from.literal || from.prvalue || (!c_style && f.kind != Kind::Function && drops_cv(f, to));
        const bool null = from.zero || f.kind == Kind::Null;
        const bool pointer = f.kind == Kind::Pointer || f.kind == Kind::Array || f.kind == Kind::Function;
        switch (to.kind) {
        case Kind::Arithmetic:
            if (f.kind == Kind::Arithmetic) return to.floating || similar(to, f) == false;
            return to.floating || to.boolean || (!pointer && f.kind != Kind::Null) || narrower_than_a_pointer(to);
        case Kind::Enum: return f.kind != Kind::Enum || similar(to, f) == false;
        case Kind::Null: return !null;
        case Kind::Member: return f.kind != Kind::Member && !(null && c_style);
        case Kind::Pointer: {
            if (f.kind == Kind::Arithmetic) return f.floating;
            if (f.kind == Kind::Enum) return false;
            if (f.kind == Kind::Null) return !c_style;
            if (!pointer) return true;
            if (c_style || f.kind == Kind::Function) return false;
            const TypeView p = under(to), q = under(f);
            return p.kind != Kind::Unknown && p.kind != Kind::Function && q.kind != Kind::Unknown
                && q.kind != Kind::Function && drops_cv(q, p);
        }
        default: return true;
        }
    }

    // [expr.dynamic.cast]
    bool dynamic_cast_refused(const Node& target, const Operand& from) {
        const TypeView to = view(target);
        const TypeView& f = from.view;
        if (to.kind == Kind::Unknown || !from.type || f.kind == Kind::Unknown) return false;
        const bool reference = to.ref != TypeView::None;
        if (reference ? to.kind != Kind::Class : to.kind != Kind::Pointer) return true;
        if (!reference && f.kind != Kind::Pointer && f.kind != Kind::Array) return true;
        const TypeView t = reference ? to : under(to);
        const TypeView s = reference ? f : under(f);
        if (t.kind == Kind::Unknown || s.kind == Kind::Unknown) return false;
        if ((t.kind != Kind::Class && (reference || t.kind != Kind::Void)) || s.kind != Kind::Class) return true;
        if (drops_cv(s, t) || (reference && to.ref == TypeView::LValue && f.ref == TypeView::RValue)) return true;
        if (t.kind == Kind::Class && (same_named(s, t) || is_base(t, s))) return !same_named(s, t) && base_refused(s, t);   // /5
        return bases_read(s) && !semantics::class_is_polymorphic(*s.named, st_, waits_);
    }

    // `__builtin_bit_cast(target, from)` ([bit.cast]/1): two trivially copyable types of one size.
    bool bit_cast_refused(const Node& target, const TypeView& from) {
        if (view(target).kind == Kind::Unknown || from.kind == Kind::Unknown || !from.core) return false;
        const std::int64_t to_size = semantics::ast_sizeof(target, st_, scope_);
        const std::int64_t size = semantics::ast_sizeof(*from.core, st_, scope_);
        return (to_size > 0 && size > 0 && to_size != size)
            || semantics::type_trivially_copyable(target, st_, scope_) == false
            || semantics::type_trivially_copyable(*from.core, st_, scope_) == false;
    }

    bool named_cast_refused(const Node& e) {
        const Operand from = operand(*e.children[1]);
        if (e.int_value == 1) return from.type && bit_cast_refused(*e.children[0], from.view);   // intrinsics.cpp
        switch (e.keyword_id) {
        case KeywordId::StaticCast: return static_cast_refused(*e.children[0], from);
        case KeywordId::ConstCast: return const_cast_refused(*e.children[0], from);
        case KeywordId::ReinterpretCast: return reinterpret_cast_refused(*e.children[0], from, false);
        case KeywordId::DynamicCast: return dynamic_cast_refused(*e.children[0], from);
        default: return false;
        }
    }

    // The class before the cast `(T)x` and the one after it, of pointers, references or pointers to
    // members, where one is a base of the other: a static_cast ([expr.cast]/4), also to an inaccessible
    // base, is it. None from or to an ambiguous one, nor back from a virtual one.
    bool cast_between_bases_refused(const TypeView& to, const TypeView& f) {
        TypeView a, b;
        if (to.ref != TypeView::None) {
            a = f;
            b = to;
        } else if (to.kind == Kind::Pointer && (f.kind == Kind::Pointer || f.kind == Kind::Array)) {
            a = under(f);
            b = under(to);
        } else if (to.kind == Kind::Member && f.kind == Kind::Member && similar(under(to), under(f)) == true) {
            a = owner(f);
            b = owner(to);
        }
        if (a.kind != Kind::Class || b.kind != Kind::Class) return false;
        const bool up = is_base(b, a);
        if (!up && !is_base(a, b)) return false;
        const Declaration* const cls = up ? a.named : b.named;
        const Declaration* const base = up ? b.named : a.named;
        return concrete_base_relation(cls, base, st_) == BaseRelation::Ambiguous
            || ((!up || to.kind == Kind::Member) && semantics::base_provably_virtual(cls, base));
    }

    // `(T)x` and `T(x)` ([expr.cast]/4).
    bool cast_refused(const Node& target, const Operand& from) {
        if (from.type && !from.function_set && cast_between_bases_refused(view(target), from.view)) return true;
        return static_cast_refused(target, from)
            && (from.function_set || makes_what_is_only_declared(view(target)) || (from.type && const_cast_refused(target, from)
                                      && reinterpret_cast_refused(target, from, true)));
    }

    // `X(args)` or `X{args}`
    bool construction_refused(const Node& target, NodePtr args) {
        Node made;
        made.kind = NodeKind::CallExpr;
        made.children.push_back(deep_copy(target));
        made.children.push_back(std::move(args));
        return construction_provably_ill_formed(st_, made, scope_)
            || (made.children[1]->kind == NodeKind::InitList
                && call_braced_initialization_error(st_, made, const_cast<Scope*>(scope_)));
    }

    // An object of the type `t` has no destructor that can be called from here ([class.dtor]/14).
    bool destructor_refused(TypeView t) {
        for (int depth = 0; t.kind == Kind::Array && t.ref == TypeView::None && depth < 16; ++depth) t = under(t);
        return t.kind == Kind::Class && t.ref == TypeView::None && access_known(*t.named, {"~"})
            && semantics::destructor_callable(*t.core, st_, scope_, false, &waits_) == false;
    }

    // `T()`, `T{}`, `new T`: not from nothing.
    bool default_refused(const TypeView& cls, bool braced) {
        if (semantics::class_is_abstract(*cls.named, st_, waits_)) return true;
        const bool closure = cls.named->ast_node && is_closure_class_decl(*cls.named->ast_node);   // no aggregate
        if (!construction_access_known(*cls.named)
            || (braced && !closure && (semantics::is_aggregate_class(cls.named) || class_may_take_a_list(*cls.named, st_))))
            return false;
        bool undecided = false;
        if (!can_construct_type(*cls.core, {}, st_, scope_, false, false, false, &undecided)) return !undecided;
        return semantics::class_lacks_default_init(*cls.core, st_, scope_, waits_);
    }

    // The name `n`, not bound yet, is of a class or an enumeration that nothing hides.
    bool finds_a_type(const Node& n) {
        if (n.kind != NodeKind::NameRef || !view(n).named) return false;
        LookupRequest req;
        req.path = {n.text};
        req.from_scope = const_cast<Scope*>(scope_);
        req.kind = LookupKind::Ordinary;
        const LookupResult found = lookup(st_, req);
        return found.found_any() && std::all_of(found.candidates.begin(), found.candidates.end(), [](const Declaration* d) {
            return d && (d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias); });
    }

    bool names_a_type(const Node& n) {
        switch (n.kind) {
        case NodeKind::BuiltinType: case NodeKind::PointerType: case NodeKind::MemberPointerType:
        case NodeKind::ArrayType: case NodeKind::FunctionType: case NodeKind::ReferenceType:
        case NodeKind::QualifiedType:
            return true;
        case NodeKind::DecltypeExpr: return true;
        case NodeKind::TemplateId:
            return !n.children.empty() && n.children[0] && n.children[0]->kind == NodeKind::NameRef
                && names_a_type(*n.children[0]);
        case NodeKind::NameRef: case NodeKind::QualifiedName: {
            const Declaration* const d = n.resolved_decl;
            return d ? d->kind == DeclKind::Type || d->kind == DeclKind::TypeAlias : finds_a_type(n);
        }
        default: return false;
        }
    }

    // `T()`, `T{}`, `T(x)`, `T{x}` ([expr.type.conv]).
    bool conversion_refused(const Node& e) {
        if (e.children.size() != 2 || !e.children[1] || !names_a_type(*e.children[0])) return false;
        const bool braced = e.children[1]->kind == NodeKind::InitList;
        if (!braced && e.children[1]->kind != NodeKind::ArgList) return false;
        const Node& target = *e.children[0];
        const TypeView to = view(target);
        const auto& args = e.children[1]->children;
        if (makes_what_is_only_declared(to) || (to.ref == TypeView::None && to.kind == Kind::Function)
            || destructor_refused(to)) return true;
        if (args.empty()) {
            if (to.ref != TypeView::None)
                return !braced || (to.ref == TypeView::LValue && !to.is_const && to.kind != Kind::Unknown)
                    || (to.kind == Kind::Class && default_refused(to, braced));
            return (!braced && to.kind == Kind::Array) || (to.kind == Kind::Class && default_refused(to, braced));
        }
        // `T(1, 2)` makes no reference and no `void`.
        if (args.size() > 1 && (to.kind == Kind::Void || (!braced && to.ref != TypeView::None))
            && std::none_of(args.begin(), args.end(), [](const NodePtr& a) {
                   return !a || a->is_pack || a->kind == NodeKind::PackExpansion; })) return true;
        if (args.size() != 1 || !args[0] || args[0]->is_pack || args[0]->kind == NodeKind::PackExpansion
            || args[0]->kind == NodeKind::InitList) return false;
        if (to.ref == TypeView::None && to.kind == Kind::Class && semantics::class_is_abstract(*to.named, st_, waits_)) return true;
        const Operand from = operand(*args[0]);
        if (!braced) return to.kind != Kind::Class || to.ref != TypeView::None ? cast_refused(target, from) : false;
        if (to.kind == Kind::Void) return true;
        if (to.kind == Kind::Array && to.ref == TypeView::None) {   // braces around a row may be left out
            TypeView element = to;
            for (int depth = 0; element.kind == Kind::Array && depth < 16; ++depth) element = under(element);
            return args[0]->kind != NodeKind::StringLit && scalar_refuses(*element.core, element, from, true);
        }
        if (to.ref == TypeView::LValue && from.literal && !to.is_const && to.kind != Kind::Unknown) return true;
        return scalar_refuses(target, to, from, /*braced=*/true);
    }

    // A call through a pointer or a reference to a function of the type `function`, or through a pointer to a member
    // function: each argument initializes its parameter ([expr.call]/6), and none has a default argument.
    bool arguments_refused(const TypeView& function, const Node& given) {
        const auto& args = given.children;
        const Node* const list = function.core && function.core->kind == NodeKind::FunctionType
            && function.core->children.size() > 1 ? function.core->children[1].get() : nullptr;
        if (function.kind != Kind::Function || !list || list->kind != NodeKind::ParamList) return false;
        std::vector<const Node*> types;
        bool ellipsis = false;
        for (const NodePtr& p : list->children) {
            ellipsis |= p && p->kind == NodeKind::VariadicEllipsis;
            if (!p || p->is_pack) return false;
            if (p->kind != NodeKind::ParamDecl) continue;
            if (p->children.empty() || !p->children[0]) return false;
            types.push_back(p->children[0].get());
        }
        if (types.size() == 1 && view(*types[0]).kind == Kind::Void) types.clear();   // `int(void)`
        for (const NodePtr& a : args)
            if (!a || a->is_pack || a->kind == NodeKind::PackExpansion) return false;
        if (args.size() < types.size() || (args.size() > types.size() && !ellipsis)) return true;
        for (std::size_t i = 0; i < types.size(); ++i) {
            if (args[i]->kind == NodeKind::InitList) {
                if (list_provably_unconvertible(*args[i], *types[i], st_, scope_, scope_)) return true;
                continue;
            }
            if (parameter_refuses(*types[i], scope_, *args[i])) return true;
        }
        return false;
    }

    // Is `type` the name of a template parameter of the function template `d`?
    static bool names_type_parameter_of(const Declaration& d, const Node& type) {
        const Node* const heading = d.template_decl_node && !d.template_decl_node->children.empty()
            ? d.template_decl_node->children[0].get() : nullptr;
        return heading && type.kind == NodeKind::NameRef
            && std::any_of(heading->children.begin(), heading->children.end(), [&](const NodePtr& p) {
                   return p && !p->is_pack && ast_helpers::template_param_name(*p) == type.text; });
    }

    // Does copy-initialization make no parameter of the type `type`, written in the scope `at`, from `arg`?
    bool parameter_refuses(const Node& type, const Scope* at, const Node& arg) {
        const Operand from = operand(arg);
        const bool closure = from.view.kind == Kind::Class && from.view.named->ast_node
            && is_closure_class_decl(*from.view.named->ast_node);
        return !closure && initialises(type, view(type, at), from, /*copy=*/true) == false;
    }

    // `x(a)` for an object `x` ([expr.call]/1, [over.call.object]).
    bool object_call_refused(const Node& e) {
        if (e.children.size() != 2 || !e.children[1] || e.children[1]->kind != NodeKind::ArgList) return false;
        const Node& callee = *ast_helpers::peel_parens(e.children[0].get());
        if (callee.kind == NodeKind::BinaryOp && callee.children.size() == 2 && callee.children[1]
            && (callee.punct_id == PunctuatorId::DotStar || callee.punct_id == PunctuatorId::ArrowStar)) {
            const Operand member = operand(*callee.children[1]);
            return member.view.kind == Kind::Member && !callee.resolved_decl && !member.view.core->children.empty()
                && member.view.core->children[0]
                && arguments_refused(view(*member.view.core->children[0]), *e.children[1]);
        }
        switch (callee.kind) {
        case NodeKind::CallExpr: case NodeKind::NamedCast: case NodeKind::CastExpr: case NodeKind::SubscriptExpr:
        case NodeKind::CommaExpr: case NodeKind::TernaryExpr: break;
        case NodeKind::MemberAccess:
            if (!member_access_field_decl(callee, st_, scope_, registry_)) return false;
            break;
        case NodeKind::UnaryOp:
            if (callee.punct_id != PunctuatorId::Star) return false;
            break;
        case NodeKind::NameRef: case NodeKind::QualifiedName:
            if (!variable_named(callee)) return false;
            break;
        default: return false;
        }
        const Operand object = operand(callee);
        if (!object.type || object.view.kind == Kind::Unknown) return object.view.incomplete;
        if (object.view.kind != Kind::Class) {
            const TypeView function = target_of(object.view);
            return function.kind == Kind::Function ? arguments_refused(function, *e.children[1])
                                                   : function.kind != Kind::Unknown;
        }
        std::vector<Operand> given;
        std::vector<const Node*> types;
        for (const NodePtr& a : e.children[1]->children) {
            if (!a || a->kind == NodeKind::PackExpansion || a->kind == NodeKind::InitList) return false;
            given.push_back(operand(*a));
            if (!given.back().type || given.back().zero || given.back().view.kind == Kind::Unknown) return false;
            types.push_back(given.back().type.get());
        }
        // A closure without a capture is const for its conversion to a pointer to function, which takes
        // the same arguments ([expr.prim.lambda.closure]/11).
        const bool converts = is_closure_class_decl(*object.view.named->ast_node)
            && closure_converts(*object.view.named);
        const CallOperatorPick pick = pick_call_operator_of_type(converts ? *object.view.core : *object.type, types, st_, scope_);
        if (pick.kind == CallOperatorPick::Undecided && object.view.core->kind == NodeKind::TemplateId) waits_ = true;
        // The best function may be one whose parameter cannot be made: by a deleted function, or in two ways.
        if (pick.kind == CallOperatorPick::Winner)
            for (std::size_t i = 0; i < given.size() && i < pick.params.size(); ++i)
                if (pick.params[i] && parameter_refuses(*pick.params[i], scope_, *e.children[1]->children[i])) return true;
        return (pick.kind == CallOperatorPick::NoOperator || (pick.kind == CallOperatorPick::None && (!pick.barred || !in_class())))
            && operators_read(*object.view.named)
            && std::all_of(pick.conversions.begin(), pick.conversions.end(), [&](const auto& c) {
                   if (c.is_template) return true;   // no surrogate ([over.call.object]/2)
                   const TypeView to = c.type ? view(*c.type, object.view.named->introduced_scope) : TypeView{};
                   if (to.kind == Kind::Unknown || target_of(to).kind == Kind::Unknown) return false;
                   if (target_of(to).kind != Kind::Function) return true;
                   std::vector<const Node*> args;
                   std::vector<NodePtr> args_types;
                   for (std::size_t i = 0; i < given.size(); ++i) {
                       args.push_back(e.children[1]->children[i].get());
                       args_types.push_back(deep_copy(*given[i].type));
                   }
                   return function_type_refuses(*c.type, args, args_types, st_, scope_, object.view.named->introduced_scope); });
    }

    // Has it no capture, and one `operator()` that is no template?
    static bool closure_converts(const Declaration& closure) {
        const Scope* const body = closure.introduced_scope;
        return body && std::all_of(body->by_name.begin(), body->by_name.end(), [](const auto& members) {
            return std::all_of(members.second.begin(), members.second.end(), [&](const Declaration* d) {
                return d && d->kind != DeclKind::Variable && !(d->is_template && members.first == "operator()"); }); });
    }

    // Is `to` a scalar type that the operand does not initialise?
    bool scalar_refuses(const Node& target, const TypeView& to, const Operand& from, bool braced) {
        const TypeView& f = from.view;
        if (to.kind != Kind::Arithmetic && to.kind != Kind::Enum && to.kind != Kind::Null
            && to.kind != Kind::Pointer && to.kind != Kind::Member) return false;
        if (from.function_set)
            return to.kind == Kind::Arithmetic || to.kind == Kind::Enum || to.kind == Kind::Null;
        // `E{1}` of an enumeration with a fixed underlying type ([dcl.init.list]/3.8).
        const bool other = f.kind == Kind::Enum && to.kind == Kind::Enum && !same_named(f, to);
        if (braced && to.kind == Kind::Enum && (f.kind == Kind::Arithmetic || (other && !scoped(f)))) {
            const Node& declared = *to.named->ast_node;
            return !ast_helpers::enum_decl_parts(declared).base && declared.keyword_id != KeywordId::Class
                && declared.keyword_id != KeywordId::Struct;
        }
        if (to.boolean && f.kind == Kind::Null) return false;   // [conv.bool]/1
        return initialises(target, to, from) == false;
    }

    // `C(x)`, `C{x}`, `new C(x)` for the name of a class template `C` ([dcl.type.class.deduct]/2): refused or not where
    // `e` tells it, else `made` is the same with the class that is deduced. Empty and null: `e` is none of them.
    std::optional<bool> without_a_class(const Node& e, NodePtr& made) {
        const std::size_t at = e.kind == NodeKind::NewExpr && e.is_pack ? 1 : 0;
        if (e.children.size() <= at || !e.children[at] || tree_has_dependent_name_ref(e)) return std::nullopt;
        const Node& named = *ast_helpers::peel_cv(e.children[at].get());
        if ((named.kind != NodeKind::NameRef && named.kind != NodeKind::QualifiedName)
            || !semantics::is_undeduced_class(named, scope_)) return std::nullopt;
        const Declaration* const primary = class_template_primary(named);
        const Node* const init = e.children.size() > at + 1 ? e.children[at + 1].get() : nullptr;
        const bool braced = init && init->kind == NodeKind::InitList;
        if (primary && init && (braced || init->kind == NodeKind::ArgList) && !init->children.empty()) {
            DeducedClass chosen = deduce_class(st_, *primary, *init, braced, ClassInit::Direct, scope_);
            if (chosen.known && !chosen.type) return true;
            if (chosen.known) {
                // (`Q(T)` of a `Q<int()>` takes a pointer, which is not read.)
                if (chosen.type->kind == NodeKind::TemplateId && !chosen.type->children.empty())
                    for (const NodePtr& of : chosen.type->children.back()->children)
                        if (of && of->kind == NodeKind::FunctionType) return false;
                made = deep_copy(e);
                made->resolved_decl = nullptr;
                NodePtr* slot = &made->children[at];
                while ((*slot)->kind == NodeKind::QualifiedType) slot = &(*slot)->children[0];
                *slot = std::move(chosen.type);
                return std::nullopt;
            }
        }
        auto args = init ? deep_copy(*init) : std::make_unique<Node>();
        if (!init) args->kind = NodeKind::ArgList;
        return (args->kind == NodeKind::ArgList || args->kind == NodeKind::InitList)
            && construction_refused(named, std::move(args));
    }

    // [expr.new]
    bool new_refused(const Node& e) {
        const std::size_t at = e.is_pack ? 1 : 0;   // the placement arguments
        if (e.children.size() <= at || !e.children[at]) return false;
        const Node& target = *e.children[at];
        const Node* const init = e.children.size() > at + 1 ? e.children[at + 1].get() : nullptr;
        const TypeView to = view(target);
        if (to.ref != TypeView::None || to.kind == Kind::Function || to.kind == Kind::Void) return true;
        // The bound is converted to `std::size_t` ([expr.new]/8).
        if (to.kind == Kind::Array && to.core->children.size() > 1 && to.core->children[1]
            && to.core->children[1]->kind != NodeKind::IntegerLit) {
            kept_.push_back(semantics::size_t_type_node(e, st_.target_info()));
            const Node& bound = *kept_.back();
            if (initialises(bound, view(bound), operand(*to.core->children[1]), /*copy=*/true) == false) return true;
        }
        TypeView element = to;
        for (int depth = 0; element.kind == Kind::Array && depth < 16; ++depth) element = under(element);
        if (element.kind == Kind::Unknown) return makes_what_is_only_declared(element);
        const bool braced = init && init->kind != NodeKind::ArgList;
        if (to.kind == Kind::Array && destructor_refused(element)) return true;   // [expr.new]/24
        if (element.kind == Kind::Class) {
            if (semantics::class_is_abstract(*element.named, st_, waits_)) return true;
            // A constructor alone is called; the traits ask for the destructor too.
            const std::optional<bool> destroyed = semantics::destructor_callable(*element.core, st_, scope_, false);
            if (destroyed != true)
                return destroyed == false && !braced && (!init || init->children.empty())
                    && construction_access_known(*element.named)
                    && semantics::class_lacks_default_init(init ? *element.core : target, st_, scope_, waits_);
        }
        if (!init || init->children.empty()) {
            if (element.kind == Kind::Class)   // `const` counts without an initializer
                return default_refused(element, braced)
                    || (!init && construction_access_known(*element.named)
                        && semantics::class_lacks_default_init(target, st_, scope_, waits_));
            return !init && (to.is_const || element.is_const);   // [dcl.init.general]/7.4
        }
        if (std::any_of(init->children.begin(), init->children.end(), [&](const NodePtr& c) {
                return !c || c->is_pack || c->kind == NodeKind::PackExpansion
                    || (c->kind == NodeKind::InitList && to.kind != Kind::Class); })) return false;
        if (init->children.size() != 1 && to.kind != Kind::Class) return to.kind != Kind::Array;
        const Operand from = to.kind == Kind::Class ? Operand{} : operand(*init->children[0]);
        if (to.kind == Kind::Array)
            return init->children[0]->kind != NodeKind::StringLit
                && (braced ? scalar_refuses(*element.core, element, from, true) : array_refuses(to, from));
        if (to.kind == Kind::Class) {
            NodePtr args = deep_copy(*init);
            if (braced) args->kind = NodeKind::InitList;
            return construction_refused(target, std::move(args));
        }
        return scalar_refuses(target, to, from, braced);
    }

    // [except.throw]/3: the exception object is initialised from the operand.
    bool throw_refused(const Node& e) {
        const Operand from = operand(*e.children[0]);
        const TypeView& f = from.view;
        if (f.kind == Kind::Void) return true;
        if (f.kind != Kind::Class) return false;
        // [except.throw]/3: the destructor is potentially invoked.
        const std::optional<bool> destroyed = semantics::destructor_callable(*f.core, st_, scope_, false);
        return semantics::class_is_abstract(*f.named, st_, waits_) || destroyed == false
            || (destroyed == true && initialises(*f.core, view(*f.core), from) == false);
    }

    // [expr.delete]/1
    bool delete_refused(const Node& e) {
        const Operand from = operand(*e.children[0]);
        const TypeView& f = from.view;
        switch (f.kind) {
        case Kind::Unknown: return false;
        case Kind::Pointer: {
            const Kind object = under(f).kind;
            return object == Kind::Function || object == Kind::Void || destructor_refused(under(f));
        }
        case Kind::Class: {   // [conv.general]/5: by the functions that are not `explicit`, and to one type
            std::vector<TypeView> given;
            if (!offers(f, false, given)) return class_provably_converts_to_no_object_pointer(*f.named, st_);
            if (std::any_of(given.begin(), given.end(), [](const TypeView& v) { return v.kind == Kind::Any; })) return false;
            keep(given, [&](const TypeView& v) {
                return v.kind == Kind::Pointer && under(v).kind != Kind::Function && under(v).kind != Kind::Void; });
            if (given.empty() || destructor_refused(under(given[0]))
                || std::any_of(given.begin(), given.end(), [&](const TypeView& v) {
                       return !same_canonical_type(*v.core, *given[0].core, st_.target_info()); })) return true;
            TypeView to = given[0];
            to.ref = TypeView::None;
            to.is_const = to.is_volatile = false;
            return initialises(*to.core, to, from, /*copy=*/true) == false;
        }
        default: return true;
        }
    }

    TypeView value_type(const Node& e) {
        UnevaluatedOperandScope unevaluated(scope_);
        NodePtr type = infer_operand_type(e, st_, scope_, registry_);
        if (!type || tree_has_dependent_name_ref(*type)) return {};
        if (return_type_not_known_yet(*ast_helpers::peel_parens(&e), *type)) waits_ = true;
        kept_.push_back(std::move(type));
        TypeView out = view(*kept_.back());
        // Which of the conversion functions can be called.
        if (out.kind == Kind::Class) out.ref = operand(e).view.ref;   // a named `T&&` is an lvalue
        return out;
    }

    bool lacks_member(const TypeView& cls, const Node& name) {
        const ClassMembers members = class_member_lookup(*cls.named, name, st_);
        return !members.found && !members.unknown;
    }

    // Is `d` no member function that can be called for an object of the type `t`
    // ([over.match.funcs.general]/4-5)?
    static bool refuses_object(const Declaration& d, const TypeView& t) {
        if (d.kind != DeclKind::Function || !d.ast_node || ast_helpers::has_explicit_object_parameter(*d.ast_node)) return false;
        const auto refuses = [&](bool rvalue) { return member_refuses_object(d, t.is_const, t.is_volatile, rvalue); };
        return (t.ref == TypeView::RValue || refuses(false)) && (t.ref == TypeView::LValue || refuses(true));
    }

    // Is every `operator->` of the class a function that cannot be called for the object or from here, or one
    // whose constraints are not satisfied? Or does each of two bases have one ([class.member.lookup]/6)?
    bool arrow_refused(const TypeView& cls, const Node& arrow) {
        const ClassMembers members = class_member_lookup(*cls.named, arrow, st_);
        if (!members.found) return false;
        if (members.holder != cls.named) {
            std::vector<Declaration*> inherited;
            bool ambiguous = false, undecided = false;
            collect_class_base_members(cls.named, arrow.text, inherited, ambiguous, &undecided);
            if (ambiguous && !undecided) return true;
        }
        return std::all_of(members.found->begin(), members.found->end(), [&](const Declaration* d) {
            return d && d->kind == DeclKind::Function && !d->is_template && d->ast_node
                && (d->is_deleted || refuses_object(*d, cls) || constraints_refuse(*d, {}, st_, scope_)
                    || class_member_provably_inaccessible(*cls.named, members, *d, access_scope_));
        });
    }

    // [expr.ref]; the name of a destructor or of a conversion function is not looked up here.
    bool member_refused(const Node& e) {
        if (e.children.size() != 2 || !e.children[1]) return false;
        const Node& name = *e.children[1];
        if (e.is_destructor_name) return false;
        TypeView object = value_type(*e.children[0]);
        if (e.punct_id == PunctuatorId::Arrow) {
            Node arrow;
            arrow.kind = NodeKind::NameRef;
            arrow.text = "operator->";
            NodePtr pointer;
            for (int hop = 0; object.kind == Kind::Class; ++hop) {
                if (lacks_member(object, arrow) || arrow_refused(object, arrow)) return true;
                if (hop == 16) return false;
                pointer = class_arrow_call(e, pointer ? std::move(pointer) : deep_copy(*e.children[0]));
                object = value_type(*pointer);
            }
            if (object.kind == Kind::Unknown) return false;
            if (object.kind != Kind::Pointer && object.kind != Kind::Array) return true;
            object = under(object);
            if (object.kind == Kind::Unknown) return false;
        }
        if (object.kind != Kind::Class) return object.kind != Kind::Unknown;
        return name.kind == NodeKind::NameRef && !name.text.empty() && name.text[0] != '~'
            && name.text.substr(0, 8) != "operator" && lacks_member(object, name);
    }

    static bool scoped(const TypeView& t) {
        const KeywordId key = t.named->ast_node->keyword_id;
        return key == KeywordId::Class || key == KeywordId::Struct;
    }
    static bool number(const TypeView& t) {
        return t.kind == Kind::Arithmetic || (t.kind == Kind::Enum && !scoped(t));
    }
    static bool integral(const TypeView& t) { return number(t) && !t.floating; }

    // What the pointer that `t` is or becomes points to: `Unknown` with `known` false where
    // that is not read, `t` no pointer at all where it is `None`.
    TypeView target_of(const TypeView& t) {
        if (t.kind == Kind::Function) return t;
        if (t.kind == Kind::Pointer || t.kind == Kind::Array) return under(t);
        TypeView none;
        none.kind = Kind::None;
        return none;
    }
    // A pointer that can be moved ([expr.add]/1).
    bool steps(const TypeView& t) {
        const TypeView to = target_of(t);
        return to.kind != Kind::None && to.kind != Kind::Void && to.kind != Kind::Function && !to.incomplete;
    }

    // The composite type of two pointers, of two pointers to members or of one and a null pointer
    // ([expr.type]/3, /4): none?
    bool no_composite(const TypeView& l, const TypeView& r) {
        const auto null_or = [](const TypeView& t) {
            return t.kind == Kind::Null || t.kind == Kind::Pointer || t.kind == Kind::Array
                || t.kind == Kind::Function || t.kind == Kind::Member;
        };
        if (!null_or(l) || !null_or(r)) return true;
        if (l.kind == Kind::Null || r.kind == Kind::Null) return false;
        if ((l.kind == Kind::Member) != (r.kind == Kind::Member)) return true;
        if (l.kind == Kind::Member)
            return similar(under(l), under(r)) == false || member_owner_refused(owner(l), owner(r));
        const TypeView p = target_of(l), q = target_of(r);
        if (p.kind == Kind::Unknown || q.kind == Kind::Unknown) return false;
        if ((p.kind == Kind::Function) != (q.kind == Kind::Function)) return true;
        if (p.kind == Kind::Void || q.kind == Kind::Void) return false;
        if (p.kind != Kind::Class || q.kind != Kind::Class) return similar(p, q) == false;
        return is_base(p, q) ? base_refused(q, p) : is_base(q, p) ? base_refused(p, q) : !related(p, q);
    }

    enum class Use { Dereference, Plus, Minus, Complement, Step, Condition, Not };
    static bool made_to_ask(const TypeView& t) {
        return t.kind == Kind::Any || t.kind == Kind::AnyPointer || t.kind == Kind::AnyFunctionPointer;
    }

    // Does the built-in operation take an operand of the type `t`, which is no class?
    bool takes(const TypeView& t, Use use) {
        if (t.kind == Kind::Unknown) return true;
        const bool condition = use == Use::Condition || use == Use::Not;
        if (made_to_ask(t)) return condition && t.kind == Kind::Any;
        switch (use) {
        case Use::Dereference:
            return target_of(t).kind != Kind::None && target_of(t).kind != Kind::Void;
        case Use::Plus: return number(t) || target_of(t).kind != Kind::None;
        case Use::Minus: return number(t);
        case Use::Complement: return integral(t);
        case Use::Step:
            return !t.is_const && ((t.kind == Kind::Arithmetic && !t.boolean)
                                   || (t.kind == Kind::Pointer && steps(t)));
        case Use::Condition: case Use::Not: return t.kind != Kind::Void && !(t.kind == Kind::Enum && scoped(t));
        }
        return true;
    }

    // `template <class U> operator U()`, `operator const U&()` or `operator U*()`; the kind is
    // `Unknown` where a constraint or another parameter chooses what `U` can be.
    static TypeView conversion_template_gives(const Declaration& d) {
        TypeView out;
        const Node* const head = d.template_decl_node;
        if (!head || head->children.size() != 2 || !head->children[0] || d.ast_node->children.size() < 3
            || head->children[0]->kind != NodeKind::TemplateParamList || head->children[0]->children.size() != 1
            || std::any_of(d.ast_node->children.begin(), d.ast_node->children.end(), [](const NodePtr& c) {
                   return c && c->kind == NodeKind::RequiresClause; })) return out;
        const Node* const parameter = head->children[0]->children[0].get();
        if (!parameter || parameter->kind != NodeKind::TemplateTypeParam || parameter->is_pack
            || parameter->children.empty() || !parameter->children[0]
            || parameter->children[0]->kind != NodeKind::NameRef) return out;
        const Node* given = d.ast_node->children[0].get();
        Kind kind = Kind::Any;
        for (int depth = 0; given && !given->children.empty() && depth < 8; ++depth) {
            if (given->kind == NodeKind::ReferenceType && depth == 0) {
                out.ref = given->punct_id == PunctuatorId::Amp ? TypeView::LValue : TypeView::RValue;
            } else if (given->kind == NodeKind::PointerType && kind == Kind::Any) {
                kind = Kind::AnyPointer;
            } else if (given->kind != NodeKind::QualifiedType) {
                return out;
            }
            given = given->children[0].get();
        }
        if (given && given->kind == NodeKind::NameRef && given->text == parameter->children[0]->text) out.kind = kind;
        return out;
    }

    // The type of a conversion function, `operator decltype(p - q)()` and one to an alias of that included.
    TypeView given_by_conversion(const Node& type, const Scope* scope) {
        const TypeView given = view(type, scope);
        TypeView around;   // the cv and the reference in front of the `decltype`
        const Node* t = &type;
        for (int hop = 0; given.kind == Kind::Unknown && t && hop < 32; ++hop) {
            if (t->kind == NodeKind::DecltypeExpr) {
                if (t->is_dependent) break;
                NodePtr denoted = infer_decltype_type(*t, st_, scope);
                if (!denoted || denoted->kind == NodeKind::DecltypeExpr || decltype_answer_not_yet_a_value(*t, denoted.get())) break;
                kept_.push_back(std::move(denoted));
                TypeView v = view(*kept_.back(), scope);
                if (v.ref == TypeView::None) {   // cv of a reference is ignored, and `T& &&` is `T&`
                    v.is_const |= around.is_const;
                    v.is_volatile |= around.is_volatile;
                }
                if (v.ref != TypeView::LValue && around.ref != TypeView::None) v.ref = around.ref;
                return v;
            }
            if (t->kind == NodeKind::QualifiedType) {
                (t->keyword_id == KeywordId::Const ? around.is_const : around.is_volatile) = true;
                t = ast_helpers::child_at(*t, 0);
                continue;
            }
            if (t->kind == NodeKind::ReferenceType) {
                around.is_const = around.is_volatile = false;
                if (around.ref != TypeView::LValue)
                    around.ref = t->punct_id == PunctuatorId::Amp ? TypeView::LValue : TypeView::RValue;
                t = ast_helpers::child_at(*t, 0);
                continue;
            }
            const Declaration* const alias = t->kind == NodeKind::NameRef ? t->resolved_decl : nullptr;
            t = alias && alias->ast_node ? ast_helpers::alias_target_of(*alias->ast_node) : nullptr;
            if (t && alias->owning_scope) scope = alias->owning_scope;
        }
        return given;
    }

    // A class, or a specialization of a class template that nobody has made yet.
    bool names_some_class(const Node& type, const Scope* scope) {
        const Node* t = &type;
        for (int hops = 0; t && hops < 32; ++hops) {
            t = peel_type_alias_chain(t, st_, scope, registry_);
            if (!t || (t->kind != NodeKind::QualifiedType && t->kind != NodeKind::ReferenceType)
                || t->children.empty()) break;
            t = t->children[0].get();
        }
        const Declaration* const c = t ? class_decl_for_type(*t, st_, scope, registry_) : nullptr;
        return c && c->kind == DeclKind::Type && c->ast_node && c->ast_node->kind == NodeKind::ClassDecl;
    }

    // Are the two one type, the cv and the reference included?
    bool same_type(const TypeView& a, const TypeView& b) {
        return a.kind == b.kind && a.ref == b.ref && a.is_const == b.is_const && a.is_volatile == b.is_volatile
            && (a.kind == Kind::Class || a.kind == Kind::Enum
                    ? same_named(a, b) : a.core && b.core && same_canonical_type(*a.core, *b.core, st_.target_info()));
    }
    // What an operand of the type `t` can be to a built-in operation: itself, or what the
    // conversion functions of a class give that can be called for it ([over.match.oper]/3.3,
    // [over.match.conv]/1.1), the `explicit` ones for a `direct` initialisation. False where one of
    // them is not known. `to_a_class`: there is one to a class, which `out` does not have. `uneven`: they
    // differ in how they take the object, so that this decides first which one is better.
    bool offers(const TypeView& t, bool condition, std::vector<TypeView>& out, bool direct = false,
                bool* to_a_class = nullptr, bool* uneven = nullptr) {
        if (t.kind == Kind::Unknown) return false;
        if (t.kind != Kind::Class) {
            out.push_back(t);
            return true;
        }
        std::vector<const Declaration*> todo{t.named}, seen;
        std::vector<std::pair<const Declaration*, const Declaration*>> met;   // the functions, each with its class
        const Declaration* first = nullptr;
        // [class.conv.fct]/5: the function of a class hides that of its base to the same type, whatever object each takes.
        const auto hidden = [&](const Declaration& d, const Declaration& base) {
            if (&base == t.named || d.is_template) return false;
            const TypeView given = given_by_conversion(*d.ast_node->children[0], base.introduced_scope);
            return given.core && std::any_of(met.begin(), met.end(), [&](const auto& m) {
                if (m.second == &base || m.first->is_template || !class_derives(m.second, &base, st_)) return false;
                const TypeView own = given_by_conversion(*m.first->ast_node->children[0], m.second->introduced_scope);
                return own.core && same_type(own, given);
            });
        };
        while (!todo.empty()) {
            const Declaration* const c = todo.back();
            todo.pop_back();
            if (std::find(seen.begin(), seen.end(), c) != seen.end()) continue;
            if (!c || !c->introduced_scope || c->is_template || seen.size() >= 64
                || class_has_unfolded_operator_member(c)) return false;
            seen.push_back(c);
            if (c->ast_node && is_closure_class_decl(*c->ast_node)) {   // [expr.prim.lambda.closure]/8
                if (c != t.named) return false;
                if (c->ast_node->lambda_pointer_conversion != LambdaPointerConversion::Available || t.is_volatile) continue;
                if (!converts_to_function_pointer(*c)) {
                    out.emplace_back().kind = Kind::AnyFunctionPointer;
                    continue;
                }
                NodePtr function = closure_pointer_type(*t.core, *t.core, st_, scope_, registry_);
                if (!function || tree_has_dependent_name_ref(*function) || type_contains_auto_anchor(*function)) return false;
                kept_.push_back(std::move(function));
                out.push_back(view(*kept_.back()));
                continue;
            }
            for (const auto& [name, decls] : c->introduced_scope->by_name) {
                if (name.substr(0, 9) != "operator " || name.substr(9, 3) == "new"
                    || name.substr(9, 6) == "delete") continue;
                for (const Declaration* d : decls) {
                    if (!d || d->kind != DeclKind::Function || !d->ast_node) continue;
                    if (d->ast_node->children.empty() || !d->ast_node->children[0]) return false;
                    met.emplace_back(d, c);
                    if (::conversion_refused(*d, st_)) continue;
                    if (refuses_object(*d, t) || hidden(*d, *c)) continue;
                    const PunctuatorId ref = d->ast_node->punct_id;
                    if (!first) first = d;
                    if (uneven && (d->is_const_method != first->is_const_method || ref != first->ast_node->punct_id
                                   || d->ast_node->is_volatile_method != first->ast_node->is_volatile_method
                                   || d->ast_node->keyword_id != first->ast_node->keyword_id
                                   || ast_helpers::has_explicit_object_parameter(*d->ast_node))) *uneven = true;
                    TypeView given = d->is_template ? conversion_template_gives(*d)
                        : given_by_conversion(*d->ast_node->children[0], c->introduced_scope);
                    if (given.kind == Kind::Unknown) {
                        if (d->is_template || !names_some_class(*d->ast_node->children[0], c->introduced_scope)) return false;
                        if (to_a_class) *to_a_class = true;
                        continue;
                    }
                    if (to_a_class && (given.kind == Kind::Class || given.kind == Kind::Any)) *to_a_class = true;
                    // One user-defined conversion only ([over.best.ics]/4).
                    if (given.kind == Kind::Class
                        || (d->is_explicit && !direct && !(condition && (given.boolean || given.kind == Kind::Any)))) continue;
                    given.by = d;
                    out.push_back(given);
                }
            }
            for (const Declaration* base : concrete_member_bases(c, st_, registry_)) todo.push_back(base);
        }
        return true;
    }

    // `operator int*()` beside `operator const int*() const`, for an object that is not const: the first is the better one
    // for `const int*` too, by its object parameter, so the second converts nothing ([over.match.conv], [over.ics.rank]/3.3).
    void keep_better_for_the_object(std::vector<TypeView>& given) {
        const std::vector<TypeView> all = given;
        const auto pointee = [&](const TypeView& v) {
            return v.kind == Kind::Pointer && v.core && v.core->kind == NodeKind::PointerType && !v.core->children.empty()
                    && v.core->children[0] ? view(*v.core->children[0]) : TypeView{}; };
        keep(given, [&](const TypeView& v) {
            if (!v.by || !v.by->is_const_method || ast_helpers::has_explicit_object_parameter(*v.by->ast_node)) return true;
            const TypeView to = pointee(v);
            return !to.core || !to.is_const || std::none_of(all.begin(), all.end(), [&](const TypeView& o) {
                const TypeView other = pointee(o);
                return o.by && !o.by->is_const_method && !ast_helpers::has_explicit_object_parameter(*o.by->ast_node)
                    && o.by->ast_node->punct_id == v.by->ast_node->punct_id
                    && o.by->ast_node->is_volatile_method == v.by->ast_node->is_volatile_method
                    && other.core && !other.is_const && other.is_volatile == to.is_volatile
                    && same_canonical_type(*other.core, *to.core, st_.target_info());
            });
        });
    }

    // There is a built-in candidate for every promoted arithmetic type ([over.built]). Of the numbers
    // `given` by the conversion functions of an operand no one is the best where two of them promote
    // to two types, for each function is the better one for its own, nor where two convert to one type
    // and neither has it ([over.ics.rank]/3.3, [over.best.ics.general]/10).
    // `beside_a_pointer`: the candidate takes a `std::ptrdiff_t` alone.
    bool no_best_number(const std::vector<TypeView>& given, bool to_integral, bool beside_a_pointer = false) {
        const auto object_alike = [](const Declaration& a, const Declaration& b) {
            return a.is_const_method == b.is_const_method
                && a.ast_node->is_volatile_method == b.ast_node->is_volatile_method
                && a.ast_node->punct_id == b.ast_node->punct_id;
        };
        std::vector<const TypeView*> numbers;
        for (const TypeView& t : given) {
            if (t.kind == Kind::Any || !t.by) return false;
            if (t.kind == Kind::Enum && scoped(t)) continue;
            if ((t.kind != Kind::Arithmetic && t.kind != Kind::Enum) || (to_integral && t.floating)) continue;
            // The better object parameter comes first.
            if (ast_helpers::has_explicit_object_parameter(*t.by->ast_node)
                || (!numbers.empty() && !object_alike(*numbers[0]->by, *t.by))) return false;
            // The function of a base for the same type is hidden.
            if (std::none_of(numbers.begin(), numbers.end(), [&](const TypeView* x) {
                    return x->kind == t.kind && (t.kind == Kind::Enum ? same_named(*x, t)
                        : same_canonical_type(*x->core, *t.core, st_.target_info())); })) numbers.push_back(&t);
        }
        if (numbers.size() < 2) return false;
        const target::TargetInfo& ti = st_.target_info();
        std::optional<target::IntKind> one;
        bool exact = false;
        for (const TypeView* t : numbers) {
            if (t->kind == Kind::Enum) continue;   // it promotes, and is never the type itself
            const std::optional<target::IntKind> kind = t->floating ? std::nullopt : semantics::int_kind_of(*t->core);
            if (!t->floating && !kind) return false;
            if (beside_a_pointer) {
                exact |= kind == ti.ptrdiff_type;
                continue;
            }
            if (t->floating) return true;   // it promotes to no type but itself
            const target::IntKind to = semantics::promoted_int_kind(*kind, ti);
            if (one && *one != to) return true;
            one = to;
            exact |= to == *kind;
        }
        return !exact;
    }
    // The numbers `given` by the class of one operand of `op`, the other one is of the type `beside`.
    bool no_best_number_beside(PunctuatorId op, const TypeView& of, const std::vector<TypeView>& given,
                               const TypeView& beside, bool on_the_left) {
        using P = PunctuatorId;
        if (of.kind != Kind::Class || (on_the_left && compound_assignment(op))) return false;
        if (steps(beside))
            return (op == P::Plus || op == P::PlusAssign || (!on_the_left && (op == P::Minus || op == P::MinusAssign)))
                && std::none_of(given.begin(), given.end(), [](const TypeView& t) { return t.kind == Kind::Pointer; })
                && no_best_number(given, false, true);
        const bool compares = op == P::Equal || op == P::NotEqual || op == P::Less || op == P::Greater
            || op == P::LessEqual || op == P::GreaterEqual || op == P::Spaceship;
        if (beside.kind != Kind::Arithmetic
            && (compares || beside.kind != Kind::Enum || scoped(beside))) return false;
        const bool to_integral = op == P::Percent || op == P::Amp || op == P::Pipe || op == P::Caret
            || op == P::LeftShift || op == P::RightShift || op == P::PercentAssign || op == P::AmpAssign
            || op == P::PipeAssign || op == P::CaretAssign || op == P::LeftShiftAssign || op == P::RightShiftAssign;
        return no_best_number(given, to_integral);
    }

    bool built_in_unary_refuses(const TypeView& t, Use use) {
        BuiltInOperand x;
        x.of_class = t.kind == Kind::Class;
        if (!offers(t, use == Use::Condition || use == Use::Not, x.given, false, nullptr, &x.uneven)) return false;
        if (x.of_class && (use == Use::Plus || use == Use::Minus || use == Use::Complement)
            && no_best_number(x.given, use == Use::Complement)) return true;
        const auto fits = [&](const TypeView& v) {
            // `++` needs the lvalue that a reference is, and the parameter of `operator!(bool)` takes
            // no `std::nullptr_t` ([conv.bool]/1: in a direct initialisation only).
            return !(t.kind == Kind::Class && ((use == Use::Step && v.ref == TypeView::None)
                                               || (use == Use::Not && v.kind == Kind::Null))) && takes(v, use);
        };
        if (std::none_of(x.given.begin(), x.given.end(), fits)) return true;
        if (use == Use::Step || use == Use::Condition || use == Use::Not || !weighable(x)
            || (!x.several() && std::none_of(x.given.begin(), x.given.end(), is_deleted_conversion))) return false;
        std::vector<BuiltInCandidate> candidates;
        for (const TypeView& v : x.given)
            if (fits(v) && promoted(v)) add_candidate(candidates, {*promoted(v), {}});
        return refuses_the_best({x}, candidates, [&](const auto& best) { return fits(x.given[best[0]]); });
    }

    // A condition is the initialisation of a `bool` ([conv.general]/4): of the functions that
    // convert an object of a class one has to be the best, and usable.
    bool condition_refused(const Node& e, const TypeView& t, Use use = Use::Condition) {
        if (built_in_unary_refuses(t, use)) return true;
        return t.kind == Kind::Class && boolean_refused(operand(e));
    }
    bool boolean_refused(const Operand& from) {
        if (from.view.kind != Kind::Class) return false;
        if (from.view.named->ast_node && is_closure_class_decl(*from.view.named->ast_node))
            return !converts_to_function_pointer(*from.view.named);
        Node boolean;
        boolean.kind = NodeKind::BuiltinType;
        boolean.keyword_id = KeywordId::Bool;
        return initialises(boolean, view(boolean), from) == false;
    }
    // [expr.prim.lambda.closure]/8; a generic closure has a template for it, which no `bool` deduces.
    static bool converts_to_function_pointer(const Declaration& closure) {
        if (closure.ast_node->lambda_pointer_conversion != LambdaPointerConversion::Available
            || !closure.introduced_scope) return false;
        const auto* const calls = closure.introduced_scope->find_direct(std::string_view("operator()"));
        return calls && std::none_of(calls->begin(), calls->end(), [](const Declaration* d) { return d && d->is_template; });
    }

    // ... where one of the two is what a conversion function template makes. The built-in
    // candidates are there for every arithmetic type ([over.built]/12) - more than one, and none
    // is the best - and for the enumerations and the pointers that the operands have themselves.
    bool built_in_refuses_a_made_one(PunctuatorId op, const TypeView& l, const TypeView& r) {
        using P = PunctuatorId;
        const TypeView& made = made_to_ask(l) ? l : r;
        const TypeView& other = made_to_ask(l) ? r : l;
        const bool any = made.kind == Kind::Any;
        if (made.kind == Kind::AnyFunctionPointer && op == P::Spaceship) return true;   // no order of functions
        const bool pointer = made.kind == Kind::AnyFunctionPointer ? target_of(other).kind == Kind::Function
            : other.kind == Kind::Pointer || other.kind == Kind::Array;
        switch (op) {
        case P::Plus: return !any || !steps(other);
        case P::Minus: return !steps(other) || (any && made_to_ask(r));   // `p - n` or `p - q`
        case P::PlusAssign: case P::MinusAssign: return !any || made_to_ask(l) || l.kind != Kind::Pointer
            || l.is_const || !steps(l);
        case P::Equal: case P::NotEqual:
            return !pointer && (!any || (other.kind != Kind::Enum && other.kind != Kind::Member
                                         && other.kind != Kind::Null));
        case P::Less: case P::Greater: case P::LessEqual: case P::GreaterEqual: case P::Spaceship:
            return !pointer && (!any || other.kind != Kind::Enum);
        default: return true;
        }
    }

    // Two operands that become any type: no candidate is better than the others.
    static bool two_templates(const std::vector<TypeView>& l, const std::vector<TypeView>& r) {
        const auto any = [](const TypeView& t) { return t.kind == Kind::Any; };
        return std::any_of(l.begin(), l.end(), any) && std::any_of(r.begin(), r.end(), any);
    }

    // Does the built-in `l @ r` refuse operands of these two types, neither a class? `zero`:
    // the operand is a null pointer constant.
    bool built_in_refuses(PunctuatorId op, const TypeView& l, const TypeView& r, bool zero_l, bool zero_r) {
        using P = PunctuatorId;
        if (l.kind == Kind::Void || r.kind == Kind::Void) return true;
        if (made_to_ask(l) || made_to_ask(r)) return built_in_refuses_a_made_one(op, l, r);
        const bool numbers = number(l) && number(r);
        // The left side of a compound assignment ([expr.assign]/7).
        const bool assigns = l.kind == Kind::Arithmetic && !l.is_const;
        switch (op) {
        case P::Plus: return !numbers && !(steps(l) && integral(r)) && !(integral(l) && steps(r));
        case P::Minus:
            return !numbers && !(steps(l) && (integral(r)
                                              || (steps(r) && similar(target_of(l), target_of(r)) != false)));
        case P::Star: case P::Slash: return !numbers;
        case P::Percent: case P::Amp: case P::Pipe: case P::Caret: case P::LeftShift: case P::RightShift:
            return !integral(l) || !integral(r);
        case P::PlusAssign: case P::MinusAssign:
            if (l.kind == Kind::Pointer) return l.is_const || !steps(l) || !integral(r);
            // `b += p` is `b = b + p`, a pointer converted to `bool`.
            return !assigns || !(number(r) || (l.boolean && op == P::PlusAssign && steps(r)));
        case P::StarAssign: case P::SlashAssign: return !assigns || !number(r);
        case P::PercentAssign: case P::AmpAssign: case P::PipeAssign: case P::CaretAssign:
        case P::LeftShiftAssign: case P::RightShiftAssign: return !assigns || l.floating || !integral(r);
        case P::Equal: case P::NotEqual: case P::Less: case P::Greater:
        case P::LessEqual: case P::GreaterEqual: case P::Spaceship: break;
        default: return false;
        }
        const bool equality = op == P::Equal || op == P::NotEqual, three_way = op == P::Spaceship;
        const bool enums = l.kind == Kind::Enum && r.kind == Kind::Enum;
        if (enums && same_named(l, r)) return false;
        if (three_way
            && (enums || l.boolean != r.boolean || (l.kind == Kind::Enum && r.floating)
                || (r.kind == Kind::Enum && l.floating) || (l.kind == Kind::Array && r.kind == Kind::Array)
                || target_of(l).kind == Kind::Function || target_of(r).kind == Kind::Function)) return true;
        if (numbers) return false;
        if (number(l)) return !(equality && zero_l && !number(r) && r.kind != Kind::Enum);
        if (number(r)) return !(equality && zero_r && l.kind != Kind::Enum);
        if (!equality && (l.kind == Kind::Null || r.kind == Kind::Null || l.kind == Kind::Member)) return true;
        return no_composite(l, r);
    }

    // The parameter of a built-in candidate ([over.built]): a promoted number, a pointer, or an enumeration or
    // `std::nullptr_t` in a comparison.
    struct BuiltInParameter {
        std::optional<target::IntKind> integer;
        std::optional<target::FloatKind> floating;
        std::optional<TypeView> pointer, enumeration;
        bool null = false;

        bool is_number() const { return integer || floating; }
    };
    using BuiltInCandidate = std::array<BuiltInParameter, 2>;
    static bool points(const TypeView& t) {
        return t.kind == Kind::Pointer || t.kind == Kind::Array || t.kind == Kind::Function;
    }
    std::optional<BuiltInParameter> promoted(const TypeView& t) {
        BuiltInParameter p;
        if (points(t)) {
            p.pointer = t;
            return p;
        }
        p.null = t.kind == Kind::Null;
        if (p.null) return p;
        const Node* number = t.kind == Kind::Arithmetic ? t.core : nullptr;
        NodePtr storage;
        if (t.kind == Kind::Enum && !scoped(t)) {
            number = semantics::enum_promotion_type(*t.named->ast_node, storage, st_.target_info());
            number = number ? peel_type_alias_chain(number, st_, t.named->owning_scope, registry_) : nullptr;
        }
        if (!number) return std::nullopt;
        if (t.floating) p.floating = semantics::float_kind_of(*number, st_.target_info());
        else p.integer = semantics::int_kind_of(*number);
        if (p.integer) p.integer = semantics::promoted_int_kind(*p.integer, st_.target_info());
        if (!p.integer && !p.floating) return std::nullopt;
        return p;
    }
    // The type that `p` stands for. Null: not known.
    static NodePtr type_of(const BuiltInParameter& p) {
        const Node at;
        if (p.integer) return semantics::int_kind_type_node(*p.integer, at);
        if (p.floating) return semantics::float_kind_type_node(*p.floating, at);
        if (p.enumeration) return deep_copy(*p.enumeration->core);
        if (!p.pointer) return nullptr;
        if (p.pointer->kind == Kind::Pointer) return deep_copy(*p.pointer->core);
        auto pointer = std::make_unique<Node>();
        pointer->kind = NodeKind::PointerType;
        pointer->children.push_back(deep_copy(p.pointer->kind == Kind::Array ? *p.pointer->core->children[0] : *p.pointer->core));
        return pointer;
    }
    bool same_parameter(const BuiltInParameter& a, const BuiltInParameter& b) {
        if (a.enumeration || b.enumeration)
            return a.enumeration && b.enumeration && same_named(*a.enumeration, *b.enumeration);
        if (a.null || b.null) return a.null && b.null;
        if (!a.pointer || !b.pointer)
            return !a.pointer && !b.pointer && a.integer == b.integer && a.floating == b.floating;
        const TypeView x = target_of(*a.pointer), y = target_of(*b.pointer);
        return x.kind == y.kind && x.is_const == y.is_const && x.is_volatile == y.is_volatile
            && (x.kind == Kind::Class || x.kind == Kind::Enum ? same_named(x, y)
                                                              : same_canonical_type(*x.core, *y.core, st_.target_info()));
    }
    // How `t` becomes a parameter ([over.ics.rank]/3, /4): the smaller the better.
    enum Rank { Identity, Promotion, Qualification, Conversion, QualifiedConversion, Impossible };
    Rank conversion_rank(const TypeView& t, bool zero, const BuiltInParameter& to) {
        if (to.enumeration) return t.kind == Kind::Enum && same_named(t, *to.enumeration) ? Identity : Impossible;
        const std::optional<BuiltInParameter> from = promoted(t);
        if (from && same_parameter(*from, to))
            return to.integer && (t.kind == Kind::Enum || semantics::int_kind_of(*t.core) != to.integer) ? Promotion : Identity;
        if (to.null) return zero ? Conversion : Impossible;
        if (!to.pointer) return from && from->is_number() ? Conversion : Impossible;
        if (zero || t.kind == Kind::Null) return Conversion;
        if (!from || !from->pointer) return Impossible;
        const TypeView x = target_of(t), y = target_of(*to.pointer);
        if ((x.is_const && !y.is_const) || (x.is_volatile && !y.is_volatile)) return Impossible;
        if (similar(x, y) == true) return Qualification;
        return (y.kind == Kind::Void && x.kind != Kind::Function)
                || (x.kind == Kind::Class && y.kind == Kind::Class && is_base(y, x))
            ? (x.is_const == y.is_const && x.is_volatile == y.is_volatile ? Conversion : QualifiedConversion) : Impossible;
    }
    // The type of the operand after the conversions of [expr.cond]/4.3.3.
    NodePtr decayed(const TypeView& t) {
        const std::optional<BuiltInParameter> p = points(t) ? promoted(t) : std::nullopt;
        return p ? type_of(*p) : deep_copy(*t.core);
    }
    NodePtr reference_to(const TypeView& t) {
        NodePtr type = deep_copy(*t.core);
        const auto around = [&](NodeKind kind) {
            auto n = std::make_unique<Node>();
            n->kind = kind;
            n->children.push_back(std::move(type));
            type = std::move(n);
        };
        for (const KeywordId keyword : {KeywordId::Const, KeywordId::Volatile}) {
            if (!(keyword == KeywordId::Const ? t.is_const : t.is_volatile)) continue;
            around(NodeKind::QualifiedType);
            type->keyword_id = keyword;
        }
        around(NodeKind::ReferenceType);
        type->punct_id = t.ref == TypeView::LValue ? PunctuatorId::Amp : PunctuatorId::LogicalAnd;
        return type;
    }
    // [expr.cond]/4.3.3: is the operand `from`, or what is made of it, converted to the type of the other one, `to`?
    std::optional<bool> arm_converts(const Operand& from, const TypeView& to) {
        const TypeView& f = from.view;
        if (f.is_volatile || !f.core || !to.core) return std::nullopt;
        const NodePtr source = decayed(f), target = decayed(to), null = from.zero ? std::make_unique<Node>() : nullptr;
        if (!source || !target) return std::nullopt;
        if (null) {
            null->kind = NodeKind::BuiltinType;
            null->keyword_id = KeywordId::Nullptr;
        }
        for (const Node* const type : {source.get(), null.get()}) {
            bool undecided = false;
            if (!type) break;
            if (user_conversion_exists(*type, f.kind == Kind::Class ? f.named : nullptr, *target,
                                       to.kind == Kind::Class ? to.named : nullptr, st_, scope_,
                                       !from.prvalue && f.ref == TypeView::LValue, f.is_const, /*to_lvalue_ref=*/false,
                                       /*allow_explicit=*/false, nullptr, /*ranking=*/false, nullptr, nullptr, nullptr,
                                       &undecided)) return true;
            if (undecided) return std::nullopt;
        }
        return false;
    }
    // The composite type of two pointers ([expr.type]/3).
    std::optional<BuiltInParameter> composite_pointer(const TypeView& l, const TypeView& r) {
        if (auto one = pointer_for_both(l, r)) return one;
        const NodePtr a = decayed(l), b = decayed(r);
        NodePtr both = a && b ? composite_pointer_type(*a, *b, st_, scope_, registry_) : nullptr;
        if (!both) return std::nullopt;
        kept_.push_back(std::move(both));
        BuiltInParameter p;
        p.pointer = view(*kept_.back());
        return p;
    }
    // The one parameter type of a candidate for two pointers, where it is the type of one of them ([expr.type]/3).
    std::optional<BuiltInParameter> pointer_for_both(const TypeView& l, const TypeView& r) {
        const std::optional<BuiltInParameter> p = promoted(l), q = promoted(r);
        return conversion_rank(r, false, *p) != Impossible ? p : conversion_rank(l, false, *q) != Impossible ? q : std::nullopt;
    }

    // An operand of a built-in operator: what it is, or what the conversion functions of its class give.
    struct BuiltInOperand {
        std::vector<TypeView> given;
        bool of_class = false, uneven = false, zero = false;

        bool several() const { return of_class && given.size() > 1; }
    };
    // Which of two conversion functions takes the object better, whatever they give ([over.match.best.general]/2.1)?
    // 1: the one of `a`, which is not `const` as that of `b` is; 0: both alike. None: not known.
    static std::optional<int> better_for_the_object(const TypeView& a, const TypeView& b) {
        if (!a.by || !b.by) return a.by || b.by ? std::nullopt : std::optional<int>(0);
        const Node &f = *a.by->ast_node, &g = *b.by->ast_node;
        if (ast_helpers::has_explicit_object_parameter(f) || ast_helpers::has_explicit_object_parameter(g)
            || f.punct_id != g.punct_id || f.is_volatile_method != g.is_volatile_method) return std::nullopt;
        return int(b.by->is_const_method) - int(a.by->is_const_method);
    }
    // Is a set of conversion functions one that `best_built_in` can weigh?
    bool weighable(const BuiltInOperand& o) {
        if (!o.several()) return true;
        for (std::size_t i = 0; i < o.given.size(); ++i) {
            const TypeView& t = o.given[i];
            const std::optional<BuiltInParameter> p = promoted(t);
            if (!p && t.kind != Kind::Enum) return false;
            for (std::size_t j = 0; j < i; ++j)
                if (!better_for_the_object(t, o.given[j])) return false;
        }
        return true;
    }
    // Is none of the built-in candidates the best, or is the conversion that it needs ambiguous
    // ([over.match.oper]/3.3, [over.best.ics]/10)? They are those for the promoted types of the operands, as g++
    // has them; the other ones of [over.built] can only add a tie. Or does the best one convert an operand by a deleted
    // function, which takes part in the choice like any other, or by one that gives what the operator does not take
    // (`fits`), the `double` of `p[a]`: the conversion to the type of the parameter is not made ([over.match.oper]/7).
    template <class Fits>
    bool refuses_the_best(const std::vector<BuiltInOperand>& operands, const std::vector<BuiltInCandidate>& candidates, Fits fits) {
        const auto best = best_built_in(operands, candidates);
        if (!best) return !candidates.empty();
        for (std::size_t i = 0; i < operands.size(); ++i)
            if (operands[i].of_class && is_deleted_conversion(operands[i].given[best->functions[i]])) return true;
        return !fits(best->functions);
    }
    static bool is_deleted_conversion(const TypeView& t) { return t.by && t.by->is_deleted; }
    // The best candidate, and the conversion function of each operand for it.
    struct BestBuiltIn {
        std::array<std::size_t, 2> functions{};
        BuiltInCandidate candidate;
    };
    std::optional<BestBuiltIn> best_built_in(const std::vector<BuiltInOperand>& operands,
                                                            const std::vector<BuiltInCandidate>& candidates) {
        struct Sequence { std::size_t function = 0; Rank rank = Impossible; bool ambiguous = false; };
        const auto sequence = [&](std::size_t i, const BuiltInCandidate& c) {
            Sequence best;
            for (std::size_t f = 0; f < operands[i].given.size(); ++f) {
                const TypeView& t = operands[i].given[f];
                const Rank rank = conversion_rank(t, operands[i].zero, c[i]);
                if (rank == Impossible) continue;
                const int object = best.rank == Impossible ? 1
                    : better_for_the_object(t, operands[i].given[best.function]).value_or(0);
                if (object < 0 || (object == 0 && rank > best.rank)) continue;
                if (object > 0) {
                    best = {f, rank, false};
                    continue;
                }
                // `Base*` is nearer to `void*` than `Derived*` ([over.ics.rank]/4.2).
                const bool ordered = rank == best.rank && points(t) && points(operands[i].given[best.function])
                    && target_of(t).kind == Kind::Class && target_of(operands[i].given[best.function]).kind == Kind::Class
                    && related(target_of(t), target_of(operands[i].given[best.function]));
                best = {f, rank, rank == best.rank && !ordered};
            }
            return best;
        };
        // Of two conversions by one function the second standard conversion decides ([over.ics.rank]/3.3).
        const auto order = [&](std::size_t i, const Sequence& a, const Sequence& b) {
            return operands[i].of_class && (a.ambiguous || b.ambiguous || a.function != b.function) ? 0 : b.rank - a.rank;
        };
        for (const BuiltInCandidate& c : candidates) {
            const bool best = std::all_of(candidates.begin(), candidates.end(), [&](const BuiltInCandidate& other) {
                bool better = &c == &other;
                for (std::size_t i = 0; i < operands.size(); ++i) {
                    const int by = order(i, sequence(i, c), sequence(i, other));
                    if (by < 0) return false;
                    better |= by > 0;
                }
                return better;
            });
            if (!best) continue;
            BestBuiltIn out;
            out.candidate = c;
            for (std::size_t i = 0; i < operands.size(); ++i) {
                const Sequence by = sequence(i, c);
                if (operands[i].of_class && by.ambiguous) return std::nullopt;
                out.functions[i] = by.function;
            }
            return out;
        }
        return std::nullopt;
    }
    void add_candidate(std::vector<BuiltInCandidate>& to, BuiltInCandidate c) {
        for (const BuiltInCandidate& known : to)
            if (same_parameter(known[0], c[0]) && same_parameter(known[1], c[1])) return;
        to.push_back(std::move(c));
    }
    // ... for the operands of `l @ r`, or of `l[r]`. None: not known.
    std::optional<std::vector<BuiltInCandidate>> built_in_candidates(PunctuatorId op, bool subscript,
                                                                     const BuiltInOperand& l, const BuiltInOperand& r) {
        return weighable(l) && weighable(r) ? candidates_for(op, subscript, l, r) : std::nullopt;
    }
    std::optional<std::vector<BuiltInCandidate>> candidates_for(PunctuatorId op, bool subscript,
                                                                const BuiltInOperand& l, const BuiltInOperand& r) {
        using P = PunctuatorId;
        const bool moves = subscript || op == P::Plus || op == P::Minus || op == P::PlusAssign || op == P::MinusAssign;
        const bool compares = op == P::Equal || op == P::NotEqual || op == P::Less || op == P::Greater
            || op == P::LessEqual || op == P::GreaterEqual || op == P::Spaceship;
        BuiltInParameter distance;
        distance.integer = st_.target_info().ptrdiff_type;
        std::vector<BuiltInCandidate> candidates;
        for (const TypeView& x : l.given)
            for (const TypeView& y : r.given) {
                const std::optional<BuiltInParameter> p = promoted(x), q = promoted(y);
                if (subscript) {
                    if (steps(x) && integral(y)) add_candidate(candidates, {*p, distance});
                    if (integral(x) && steps(y)) add_candidate(candidates, {distance, *q});
                    continue;
                }
                if (built_in_refuses(op, x, y, l.zero, r.zero)) continue;
                const bool enumeration = compares && x.kind == Kind::Enum && y.kind == Kind::Enum && same_named(x, y);
                if (enumeration) {
                    BuiltInParameter e;
                    e.enumeration = x;
                    add_candidate(candidates, {e, e});
                }
                if (p && q && ((p->null && (q->null || r.zero)) || (q->null && l.zero))) {
                    BuiltInParameter null;
                    null.null = true;
                    add_candidate(candidates, {null, null});
                } else if (p && q && p->is_number() && q->is_number()) {
                    add_candidate(candidates, {*p, *q});
                } else if (enumeration) {
                    continue;
                } else if (moves && p && q && p->pointer.has_value() != q->pointer.has_value()) {
                    if (!steps(x) && !steps(y)) return std::nullopt;
                    add_candidate(candidates, p->pointer ? BuiltInCandidate{*p, distance} : BuiltInCandidate{distance, *q});
                } else if (p && q && p->pointer && q->pointer) {
                    const std::optional<BuiltInParameter> both = pointer_for_both(x, y);
                    if (!both) return std::nullopt;
                    add_candidate(candidates, {*both, *both});
                } else if (p && p->pointer && (y.kind == Kind::Null || r.zero)) {
                    add_candidate(candidates, {*p, *p});
                } else if (q && q->pointer && (x.kind == Kind::Null || l.zero)) {
                    add_candidate(candidates, {*q, *q});
                } else {
                    return std::nullopt;
                }
            }
        return candidates;
    }
    // ... or does the best one convert an operand by a deleted function?
    bool built_in_binary_tie(PunctuatorId op, bool subscript, const BuiltInOperand& l, const BuiltInOperand& r) {
        const auto deleted = [](const BuiltInOperand& o) {
            return std::any_of(o.given.begin(), o.given.end(), is_deleted_conversion); };
        if ((!l.several() && !r.several() && !deleted(l) && !deleted(r)) || (compound_assignment(op) && l.of_class)) return false;
        const auto candidates = built_in_candidates(op, subscript, l, r);
        return candidates && refuses_the_best({l, r}, *candidates, [&](const auto& best) {
            return fit_together(op, subscript, l, l.given[best[0]], r, r.given[best[1]]); });
    }
    // Does `l @ r` or `l[r]` take `x` and `y`, which the operands give?
    bool fit_together(PunctuatorId op, bool subscript, const BuiltInOperand& l, const TypeView& x, const BuiltInOperand& r,
                      const TypeView& y) {
        return subscript ? (steps(x) && integral(y)) || (integral(x) && steps(y)) : !built_in_refuses(op, x, y, l.zero, r.zero);
    }

    template <class Keeps>
    static void keep(std::vector<TypeView>& given, Keeps keeps) {
        given.erase(std::remove_if(given.begin(), given.end(), [&](const TypeView& v) { return !keeps(v); }), given.end());
    }
    bool all_alike(const std::vector<TypeView>& given) {
        return std::all_of(given.begin(), given.end(), [&](const TypeView& v) {
            return v.kind == given[0].kind && v.core && given[0].core
                && (v.kind == Kind::Enum ? same_named(v, given[0])
                                         : same_canonical_type(*v.core, *given[0].core, st_.target_info())); });
    }
    // Of what the conversion functions of the operands of `l @ r` or `l[r]` give, leaves what the best built-in
    // candidate takes ([over.match.oper]/3.3): what no candidate takes is out first. False: none is the best, or
    // it is not known.
    bool choose_operands(PunctuatorId op, bool subscript, BuiltInOperand& l, BuiltInOperand& r) {
        // A `double` is no distance, but converts to the `std::ptrdiff_t` that a candidate takes.
        const bool either_way = subscript || op == PunctuatorId::Plus;
        const bool moving = either_way || op == PunctuatorId::Minus || op == PunctuatorId::PlusAssign
            || op == PunctuatorId::MinusAssign;
        const auto moves = [&](const TypeView& x, const TypeView& y) {
            return moving && steps(x) && y.kind == Kind::Arithmetic; };
        const auto fits = [&](const TypeView& x, const TypeView& y) {
            return fit_together(op, subscript, l, x, r, y); };
        const auto taken = [&](const TypeView& x, const TypeView& y) {
            return fits(x, y) || moves(x, y) || (either_way && moves(y, x)); };
        const std::vector<TypeView> left = l.given, right = r.given;
        keep(l.given, [&](const TypeView& x) {
            return std::any_of(right.begin(), right.end(), [&](const TypeView& y) { return taken(x, y); }); });
        keep(r.given, [&](const TypeView& y) {
            return std::any_of(left.begin(), left.end(), [&](const TypeView& x) { return taken(x, y); }); });
        if (l.given.empty() || r.given.empty()) return false;
        if (all_alike(l.given) && all_alike(r.given)) return fits(l.given[0], r.given[0]);
        if (compound_assignment(op) && l.of_class) return false;
        const auto candidates = built_in_candidates(op, subscript, l, r);
        const std::optional<BestBuiltIn> best = candidates ? best_built_in({l, r}, *candidates) : std::nullopt;
        if (!best) return false;
        l.given = {l.given[best->functions[0]]};
        r.given = {r.given[best->functions[1]]};
        return fits(l.given[0], r.given[0]);
    }

    static bool user_type(const TypeView& t) { return t.kind == Kind::Class || t.kind == Kind::Enum; }

    // Is no operator function `name` callable as `args[0] @ args[1]`, operands of the types
    // `first` and `second`? The member functions of `first` take part.
    // `rewritten`: it is asked for another expression, `y == x` or `x != y`.
    bool no_operator_function(const std::vector<const Node*>& args, const TypeView& first, const TypeView* second,
                              const std::string& name, bool rewritten = false) {
        if (!user_type(first) && !(second && user_type(*second))) return true;   // [over.match.oper]/1
        OperatorCandidates c = operator_candidates(st_, args, scope_, name, registry_, definition_point_);
        if (!c.complete) return false;
        if (rewritten && name == "operator==") keep_rewrite_targets(c, *args[0], st_, scope_, registry_);
        // Each one has a parameter that its operand cannot initialize, the object's included.
        const auto takes_no_operand = [&](const Declaration* d, std::size_t object) {
            if (!d || !d->ast_node || ast_helpers::has_explicit_object_parameter(*d->ast_node)) return false;
            if (object && refuses_object(*d, first)) return true;
            const std::vector<const Node*> types = parameter_types(*d);
            for (std::size_t i = 0; i < types.size() && i + object < args.size(); ++i) {
                const Node& arg = *args[i + object];
                if (!types[i] || arg.kind == NodeKind::InitList) continue;
                if (!d->is_template || !tree_has_dependent_name_ref(*types[i])) {
                    if (parameter_refuses(*types[i], d->owning_scope, arg)) return true;
                    continue;
                }
                // `operator+(T)` copies an operand that is an object of a class.
                const Operand given = operand(arg);
                if (given.view.kind == Kind::Class && names_type_parameter_of(*d, *types[i])
                    && parameter_refuses(*given.view.core, scope_, arg)) return true;
            }
            return false;
        };
        const auto refuses = [&](const Declaration* d, bool member) {
            return d && operator_template_refuses(st_, *d, member, args, scope_); };
        if (c.any()
            && std::all_of(c.members.begin(), c.members.end(),
                           [&](const Declaration* d) { return takes_no_operand(d, 1) || refuses(d, true); })
            && std::all_of(c.non_members.begin(), c.non_members.end(),
                           [&](const Declaration* d) { return takes_no_operand(d, 0) || refuses(d, false); })) return true;
        // A constructor template of a parameter's class could convert an operand;
        // the ranking does not deduce it from the operand's cv and value category.
        const auto converts_by_template = [&](const Declaration* d) {
            const Node* const fn = d ? d->ast_node.get() : nullptr;
            if (!second || (d && d->is_template)) return false;   // deduced, never converted to
            if (!fn || (fn->kind != NodeKind::FuncDef && fn->kind != NodeKind::FuncDecl)
                || fn->children.size() < 3 || !fn->children[2]) return false;
            return std::any_of(fn->children[2]->children.begin(), fn->children[2]->children.end(),
                [&](const NodePtr& p) {
                    if (!p || p->kind != NodeKind::ParamDecl || p->children.empty() || !p->children[0])
                        return false;
                    const TypeView t = view(*p->children[0], d->owning_scope);
                    return t.kind == Kind::Class && !(t.named == first.named && t.named == second->named)
                        && class_has_converting_constructor_template(*t.named, st_);
                });
        };
        if (std::any_of(c.members.begin(), c.members.end(), converts_by_template)
            || std::any_of(c.non_members.begin(), c.non_members.end(), converts_by_template)) return false;
        if (!c.any_viable) return true;
        if (c.any_non_member_viable && !operator_non_members_provably_unviable(st_, c, args, scope_, registry_)
            && !std::all_of(c.non_members.begin(), c.non_members.end(), [&](const Declaration* d) {
                   return refuses(d, false) || !operator_candidate_may_be_viable(st_, d, false, args, scope_); }))
            return false;
        // Members alone, each deleted, one that cannot be called for the first operand, or one
        // the other operand does not convert to.
        return std::all_of(c.members.begin(), c.members.end(), [&](const Declaration* d) {
            return d->is_deleted || (!d->is_template && !operator_candidate_may_be_viable(st_, d, true, args, scope_))
                || refuses(d, true)
                || takes_no_operand(d, 1);
        });
    }

    bool unary_refused(const Node& e) {
        using P = PunctuatorId;
        Use use = Use::Step;
        std::vector<const Node*> args{e.children[0].get()};
        auto zero = std::make_unique<Node>();   // the second operand of `x++`
        zero->kind = NodeKind::IntegerLit;
        zero->start_loc = e.start_loc;
        zero->end_loc = e.end_loc;
        if (e.kind == NodeKind::PostfixUnaryOp) {
            if (e.punct_id != P::PlusPlus && e.punct_id != P::MinusMinus) return false;
            args.push_back(zero.get());
        } else {
            switch (e.punct_id) {
            case P::Star: use = Use::Dereference; break;
            case P::Plus: use = Use::Plus; break;
            case P::Minus: use = Use::Minus; break;
            case P::Tilde: use = Use::Complement; break;
            case P::LogicalNot: use = Use::Not; break;
            case P::PlusPlus: case P::MinusMinus: break;
            case P::Amp: return address_refused(e);
            default: return false;
            }
        }
        if (use == Use::Step && names_what_is_const(*e.children[0])) return true;
        const TypeView t = value_type(*e.children[0]);
        return (use == Use::Not ? condition_refused(*e.children[0], t, use) : built_in_unary_refuses(t, use))
            && no_operator_function(args, t, nullptr, "operator" + std::string(punct_spelling(e.punct_id)));
    }

    // `&x` takes an lvalue or names a member ([expr.unary.op]/3).
    bool address_refused(const Node& e) {
        if (e.children[0]->kind == NodeKind::QualifiedName) return false;
        const Operand from = operand(*e.children[0]);
        return from.view.ref == TypeView::RValue && from.view.kind != Kind::Unknown
            && from.view.kind != Kind::Function
            && no_operator_function({e.children[0].get()}, from.view, nullptr, "operator&");
    }

    // `t[{2}]`: only an operator function takes a list ([expr.sub]/2).
    bool list_subscript_refused(const Node& e) {
        const TypeView t = value_type(*e.children[0]);
        if (t.kind == Kind::Unknown) return false;
        if (!user_type(t)) return true;
        return functions_refuse_list(e, "operator[]");
    }

    // Does no operator function `name` take the list in `x[{…}]`, `x += {…}`? A list has no type ([over.ics.list]): the
    // operator is judged as the calls `x.operator+=({…})` and `operator+=(x, {…})`.
    bool functions_refuse_list(const Node& e, const std::string& name) {
        const Node* const x = e.children[0].get();
        const OperatorCandidates c = operator_candidates(st_, {x, x}, scope_, name, registry_, definition_point_);
        if (!c.complete) return false;
        const auto refuses = [&](const Node& call) {
            return call_provably_has_no_viable_candidate(st_, call, const_cast<Scope*>(scope_), scope_)
                || call_braced_initialization_error(st_, call, const_cast<Scope*>(scope_)); };   // (it narrows)
        const NodePtr call = member_operator_call(e, deep_copy(*x), name, e.children[1].get());
        if (!c.members.empty() && !refuses(*call)) return false;
        if (c.non_members.empty()) return true;
        const NodePtr access = std::move(call->children[0]);
        call->children[0] = std::move(access->children[1]);
        call->children[1]->children.insert(call->children[1]->children.begin(), std::move(access->children[0]));
        return refuses(*call);
    }

    bool subscript_refused(const Node& e) {
        if (e.children[1]->kind == NodeKind::InitList) return list_subscript_refused(e);
        const TypeView t[2] = {value_type(*e.children[0]), value_type(*e.children[1])};
        BuiltInOperand operands[2];
        std::vector<TypeView> &base = operands[0].given, &index = operands[1].given;
        const bool base_read = offers(t[0], false, base, false, nullptr, &operands[0].uneven),
                   index_read = offers(t[1], false, index, false, nullptr, &operands[1].uneven);
        for (int i = 0; i < 2; ++i) operands[i].of_class = t[i].kind == Kind::Class;
        if (!(base_read && base.empty()) && !(index_read && index.empty())) {
            if (!base_read || !index_read) return false;
            if (two_templates(base, index)
                || (steps(t[0]) && t[1].kind == Kind::Class && no_best_number(index, false, true))
                || (steps(t[1]) && t[0].kind == Kind::Class && no_best_number(base, false, true))) base.clear();
            const auto counts = [](const TypeView& i) { return integral(i) || i.kind == Kind::Any; };
            bool fits = false;
            for (const TypeView& b : base)   // `a[i]` is `i[a]` ([expr.sub]/2)
                for (const TypeView& i : index)
                    fits |= (steps(b) && counts(i)) || (counts(b) && steps(i));
            if (fits && !built_in_binary_tie(PunctuatorId::Invalid, /*subscript=*/true, operands[0], operands[1])) return false;
        }
        return t[0].kind != Kind::Class
            || no_operator_function({e.children[0].get(), e.children[1].get()}, t[0], &t[1], "operator[]");
    }

    bool binary_refused(const Node& e) {
        using P = PunctuatorId;
        if ((e.punct_id == P::Assign || compound_assignment(e.punct_id)) && names_what_is_const(*e.children[0])) return true;
        switch (e.punct_id) {
        case P::DotStar: case P::ArrowStar: return pointer_to_member_refused(e);
        case P::Assign:
            if (value_type(*e.children[0]).incomplete || ast_helpers::is_zero_literal(*e.children[0])) return true;
            return e.children[1]->kind == NodeKind::InitList ? list_assignment_refused(e) : zero_assignment_refused(e);
        case P::Comma: return false;
        default: break;
        }
        if (e.children[1]->kind == NodeKind::InitList) return list_compound_assignment_refused(e);
        const Node* const operands[2] = {e.children[0].get(), e.children[1].get()};
        const TypeView t[2] = {value_type(*operands[0]), value_type(*operands[1])};
        if (t[0].kind == Kind::Unknown || t[1].kind == Kind::Unknown) return false;
        // The comma aside, no operator takes an operand of type `void`.
        if (t[0].kind == Kind::Void || t[1].kind == Kind::Void) return true;
        if (e.punct_id == P::LogicalAnd || e.punct_id == P::LogicalOr) {
            if (!condition_refused(*operands[0], t[0]) && !condition_refused(*operands[1], t[1]))
                return false;
        } else if (!built_in_binary_refused(e, t[0], t[1])) {
            return false;
        }
        const std::string written = "operator" + std::string(punct_spelling(e.punct_id));
        const auto none = [&](bool reversed, const std::string& name) {
            return no_operator_function({operands[reversed], operands[!reversed]}, t[reversed], &t[!reversed], name,
                                        reversed || name != written);
        };
        if (!none(false, written)) return false;
        // The rewritten candidates ([over.match.oper]/3.4).
        switch (e.punct_id) {
        case P::Equal: return none(true, written);
        case P::NotEqual: return none(false, "operator==") && none(true, "operator==");
        case P::Spaceship: return none(true, written);
        case P::Less: case P::Greater: case P::LessEqual: case P::GreaterEqual:
            return none(false, "operator<=>") && none(true, "operator<=>");
        default: return true;
        }
    }

    // `*a` or `a[i]` where the class of `a` converts to pointers to const alone.
    bool names_what_is_const(const Node& e) {
        const Node& x = *ast_helpers::peel_parens(&e);
        const bool star = x.kind == NodeKind::UnaryOp && x.punct_id == PunctuatorId::Star && x.children.size() == 1;
        if ((!star && x.kind != NodeKind::SubscriptExpr) || !x.children[0]) return false;
        const TypeView a = value_type(*x.children[0]);
        std::vector<TypeView> given;
        if (a.kind != Kind::Class || !offers(a, false, given)) return false;
        given.erase(std::remove_if(given.begin(), given.end(),
                                   [&](const TypeView& t) { return target_of(t).kind == Kind::None && !made_to_ask(t); }),
                    given.end());
        std::vector<const Node*> args{x.children[0].get()};
        if (!star) args.push_back(x.children[1].get());
        const TypeView index = star ? TypeView{} : value_type(*x.children[1]);
        return !given.empty() && (star || index.kind == Kind::Arithmetic)
            && std::all_of(given.begin(), given.end(), [&](const TypeView& t) {
                   const TypeView to = target_of(t);
                   return to.is_const && to.kind != Kind::Class && to.kind != Kind::Unknown && to.kind != Kind::None; })
            && no_operator_function(args, a, star ? nullptr : &index, star ? "operator*" : "operator[]");
    }

    static bool compound_assignment(PunctuatorId op) {
        using P = PunctuatorId;
        return op == P::PlusAssign || op == P::MinusAssign || op == P::StarAssign || op == P::SlashAssign
            || op == P::PercentAssign || op == P::AmpAssign || op == P::PipeAssign || op == P::CaretAssign
            || op == P::LeftShiftAssign || op == P::RightShiftAssign;
    }

    // `i <=> u` ([expr.spaceship]/4): the conversion of a signed operand to the common type
    // is a narrowing one where that is unsigned, unless its value is known and not negative.
    bool three_way_narrows(const Node& e) {
        std::optional<target::IntKind> kind[2];
        for (int i = 0; i < 2; ++i) {
            const TypeView t = value_type(*e.children[i]);
            if (t.kind != Kind::Arithmetic || t.floating || !(kind[i] = semantics::int_kind_of(*t.core))) return false;
        }
        const target::TargetInfo& ti = st_.target_info();
        if (ti.is_signed(semantics::usual_arithmetic_int_kind(*kind[0], *kind[1], ti))) return false;
        for (int i = 0; i < 2; ++i) {
            if (!ti.is_signed(*kind[i])) continue;
            const auto value = semantics::nttp_value(*e.children[i], ti);
            if (!value || *value < 0) return true;
        }
        return false;
    }

    bool built_in_binary_refused(const Node& e, const TypeView& l, const TypeView& r) {
        if (compound_assignment(e.punct_id)) {
            if (l.kind != Kind::Class && operand(*e.children[0]).view.ref == TypeView::RValue) return true;
        } else if (e.punct_id == PunctuatorId::Spaceship && !std_comparison_category_type(st_, false, e)) {
            return true;   // `<compare>` is not included ([expr.spaceship]/8)
        } else if (e.punct_id == PunctuatorId::Spaceship && three_way_narrows(e)) {
            return true;
        }
        BuiltInOperand operands[2];
        std::vector<TypeView> &left = operands[0].given, &right = operands[1].given;
        const bool left_read = offers(l, false, left, false, nullptr, &operands[0].uneven),
                   right_read = offers(r, false, right, false, nullptr, &operands[1].uneven);
        // A built-in assignment takes no temporary for its left side ([over.match.oper]/4).
        if (l.kind == Kind::Class && compound_assignment(e.punct_id))
            left.erase(std::remove_if(left.begin(), left.end(),
                                      [](const TypeView& x) { return x.ref != TypeView::LValue; }), left.end());
        // A class that converts to nothing is no operand, whatever the other one is.
        if ((left_read && left.empty()) || (right_read && right.empty())) return true;
        if (!left_read || !right_read) return false;
        if (two_templates(left, right)
            || no_best_number_beside(e.punct_id, l, left, r, true)
            || no_best_number_beside(e.punct_id, r, right, l, false)) return true;
        for (int i = 0; i < 2; ++i) {
            operands[i].of_class = (i == 0 ? l : r).kind == Kind::Class;
            operands[i].zero = !operands[i].of_class && ast_helpers::is_zero_literal(*e.children[i]);
        }
        const bool fits = std::any_of(left.begin(), left.end(), [&](const TypeView& x) {
            return std::any_of(right.begin(), right.end(), [&](const TypeView& y) {
                return !built_in_refuses(e.punct_id, x, y, operands[0].zero, operands[1].zero)
                    // No built-in candidate takes a `bool&` and a pointer ([over.built]).
                    && !(x.boolean && compound_assignment(e.punct_id) && steps(y)
                         && (l.kind == Kind::Class || r.kind == Kind::Class));
            });
        });
        return !fits || built_in_binary_tie(e.punct_id, /*subscript=*/false, operands[0], operands[1]);
    }

    // `x = {v}` ([expr.assign]/8): `x = T{v}` for a scalar, `x.operator=({v})` for a class.
    bool list_assignment_refused(const Node& e) {
        const Operand to = operand(*e.children[0]);
        const Node& list = *e.children[1];
        const TypeView& t = to.view;
        if (!to.type || t.kind == Kind::Unknown) return false;
        if (t.kind == Kind::Void || t.kind == Kind::Array || t.kind == Kind::Function) return true;
        if (t.kind != Kind::Class) {
            if (t.ref == TypeView::RValue || t.is_const || list.children.size() > 1) return true;
            const Node* const one = list.children.empty() ? nullptr : list.children[0].get();
            return one && one->kind != NodeKind::InitList && one->kind != NodeKind::PackExpansion
                && one->kind != NodeKind::DesignatedInit && scalar_refuses(*t.core, view(*t.core), operand(*one), true);
        }
        const Scope* const body = t.named->introduced_scope;
        if (!body || !access_known(*t.named, {"operator=", t.named->name})) return false;
        std::vector<Declaration*> declared;
        class_own_member_set(body, "operator=", declared);
        const bool each_refused = std::all_of(declared.begin(), declared.end(), [&](const Declaration* d) {
            if (!d || d->kind != DeclKind::Function || !d->ast_node || d->is_template
                || ast_helpers::has_explicit_object_parameter(*d->ast_node)) return false;
            if (d->is_deleted || refuses_object(*d, t)) return true;
            const std::vector<const Node*> types = parameter_types(*d);
            const Node* const p = types.size() == 1 ? types[0] : nullptr;
            return p && list_provably_unconvertible(list, *p, st_, scope_, d->owning_scope); });
        if (!each_refused) {
            const NodePtr call = member_operator_call(e, deep_copy(*e.children[0]), "operator=", &list);
            if (!call_provably_has_no_viable_candidate(st_, *call, const_cast<Scope*>(scope_), scope_)) return false;
        }
        if (t.is_const) return true;
        const semantics::AssignmentOperatorFacts facts = semantics::assignment_operator_facts(t.named, st_);
        if (!facts.known || facts.pending) return false;
        if (!facts.implicit_move_usable && (!facts.implicit_copy_declared || facts.implicit_copy_deleted)) return true;
        return list_provably_unconvertible(list, *t.core, st_, scope_, scope_, /*ill_formed=*/declared.empty());
    }

    // `x += {}`: only an operator function takes a list; g++ and clang++ differ about a number.
    bool list_compound_assignment_refused(const Node& e) {
        const TypeView t = value_type(*e.children[0]);
        if (!compound_assignment(e.punct_id) || t.kind == Kind::Unknown) return false;
        if (t.kind == Kind::Arithmetic) return t.is_const || e.children[1]->children.size() > 1;
        if (!user_type(t)) return true;
        return functions_refuse_list(e, "operator" + std::string(punct_spelling(e.punct_id)));
    }

    // `x = 0`: a null pointer constant is more than its type.
    bool zero_assignment_refused(const Node& e) {
        if (!ast_helpers::is_zero_literal(*e.children[1])) return false;
        const Operand to = operand(*e.children[0]), from = operand(*e.children[1]);
        if (!to.type || !from.type || to.view.kind == Kind::Unknown) return false;
        if (to.view.kind == Kind::Array || to.view.kind == Kind::Function) return true;
        if (to.view.kind == Kind::Class && !access_known(*to.view.named, {"operator=", to.view.named->name}))
            return false;
        auto null = std::make_unique<Node>();
        null->kind = NodeKind::BuiltinType;
        null->keyword_id = KeywordId::Nullptr;
        const NodePtr pointer = reference_to(std::move(null));
        for (const Node* source : {from.type.get(), pointer.get()}) {
            bool undecided = false;
            if (can_assign_type(*to.type, *source, st_, scope_, false, false, &undecided) || undecided) return false;
        }
        return true;
    }

    // [expr.cond]/4.1, /4.2: does a reference to the type of `to`, of the category of `to`, bind directly to what a
    // conversion function of `from` returns? No object is made then, and none is copied.
    std::optional<bool> bound_by_function(const Operand& from, const Operand& to) {
        if (from.view.kind != Kind::Class || to.prvalue || !from.type || !to.view.core || to.view.ref == TypeView::None) return false;
        const Node* object = from.type.get();
        if (object->kind == NodeKind::ReferenceType && !object->children.empty()) object = object->children[0].get();
        const NodePtr reference = reference_to(to.view);
        const Declaration* by = nullptr;
        bool undecided = false;
        const bool lvalue = to.view.ref == TypeView::LValue;
        const bool found = user_conversion_exists(*object, from.view.named, *reference,
            to.view.kind == Kind::Class ? to.view.named : nullptr, st_, scope_, from.view.ref == TypeView::LValue,
            from.view.is_const, /*to_lvalue_ref=*/lvalue, /*allow_explicit=*/false, &by, false, nullptr, nullptr, nullptr, &undecided);
        if (undecided) return std::nullopt;
        // An object that a function gives is a value, whatever binds to it.
        return found && (lvalue || (by && by->ast_node && !by->ast_node->children.empty() && by->ast_node->children[0]
                                    && value_category::return_type_category(by->ast_node->children[0].get())
                                           == value_category::OpCallCategory::XValue));
    }

    // [expr.cond]/4: is the conditional of `from` and `other`, one of them of a class, ill-formed because each is
    // converted to the type of the other, or because `from` is so in two ways? Or is `from` made an object of the
    // class of `other`, and `other` no operand to copy? `given`, `uneven`: what `offers` tells about `from`.
    bool operand_conversions_refused(const Operand& from, const std::vector<TypeView>& given, bool uneven,
                                     const Operand& other, bool to_a_class) {
        const TypeView& t = other.view;
        if (t.kind == Kind::Array || t.kind == Kind::Function || from.view.kind == Kind::Array
            || from.view.kind == Kind::Function) return false;
        const auto made = [&](const TypeView& to, const Operand& x) { return initialises(*to.core, view(*to.core), x, /*copy=*/true); };
        const std::optional<bool> converted = made(t, from), bound = bound_by_function(from, other);
        if ((converted == true || bound == true) && made(from.view, other) == true) return true;
        if (bound == true) return false;
        // `operator int&()` gives the object itself, no copy is made.
        if (from.view.kind == Kind::Class && t.kind != Kind::Class
            && std::any_of(given.begin(), given.end(), [](const TypeView& g) { return g.ref != TypeView::None; })) return false;
        if (to_a_class && t.kind == Kind::Class && (converted != true || !bound)) return false;
        if (converted == true) return t.kind == Kind::Class && made(t, other) == false;
        if (converted != false || from.view.kind != Kind::Class || uneven
            || (t.kind == Kind::Class && made(from.view, other) != false)) return false;
        // Two functions give two types that a built-in operator takes as well as each other ([over.built]/26, /27).
        const auto fits = [&](const TypeView& g) {
            return t.kind == Kind::Null ? g.kind == Kind::Pointer
                : t.kind == Kind::Class ? g.kind == Kind::Arithmetic : number(t) && number(g);
        };
        // Of functions to `int` and to types that are promoted to it g++ takes the first one beside a class or an
        // enumeration; clang++ sees a tie for the operators that take another type.
        bool one_is_int = false, all_promote = t.kind == Kind::Class || t.kind == Kind::Enum;
        for (const TypeView& g : given) {
            const std::optional<target::IntKind> kind = g.kind == Kind::Arithmetic && !g.floating
                ? semantics::int_kind_of(*g.core) : std::nullopt;
            one_is_int |= kind == target::IntKind::Int;
            all_promote &= kind && semantics::promoted_int_kind(*kind, st_.target_info()) == target::IntKind::Int;
        }
        return !(one_is_int && all_promote) && std::all_of(given.begin(), given.end(), fits)
            && std::any_of(given.begin(), given.end(), [&](const TypeView& g) { return similar(g, given[0]) == false; });
    }

    // [expr.cond]
    bool conditional_refused(const Node& e) {
        if (condition_refused(*e.children[0], value_type(*e.children[0]))) return true;
        for (std::size_t i = 1; i < 3; ++i)
            if (ast_helpers::peel_parens(e.children[i].get())->kind == NodeKind::ThrowExpr) return false;
        const Operand a = operand(*e.children[1]), b = operand(*e.children[2]);
        const TypeView &l = a.view, &r = b.view;
        if (l.kind == Kind::Unknown || r.kind == Kind::Unknown) return false;
        if (l.kind == Kind::Void || r.kind == Kind::Void) return l.kind != r.kind;
        if (l.kind == Kind::Class && r.kind == Kind::Class && related(l, r)) {
            if (!is_base(l, r) && !is_base(r, l)) return false;
            const Operand &base = is_base(l, r) ? a : b, &derived = is_base(l, r) ? b : a;
            const TypeView &to = base.view, &of = derived.view;
            // The base is less cv-qualified than the derived class, which nothing makes of a base.
            const bool drops = (of.is_const && !to.is_const) || (of.is_volatile && !to.is_volatile);
            return base_refused(of, to) || (drops && initialises(*of.core, of, base, /*copy=*/true) == false);
        }
        // One is converted to the type of the other, if either is a class; not each to that of the other (/4).
        const auto converts = [&](const Operand& from, const TypeView& to) -> std::optional<bool> {
            if (to.boolean && from.view.kind == Kind::Class && from.view.named->ast_node
                && is_closure_class_decl(*from.view.named->ast_node)) return converts_to_function_pointer(*from.view.named);
            return to.kind == Kind::Array ? std::optional<bool>(false)
                : initialises(*to.core, view(*to.core), from, /*copy=*/true);
        };
        const bool class_operand = l.kind == Kind::Class || r.kind == Kind::Class;
        if (class_operand && converts(a, r) == true && converts(b, l) == true) return true;
        std::vector<TypeView> left, right;
        bool to_a_class = false, uneven[2] = {false, false};
        if (!offers(l, false, left, false, &to_a_class, &uneven[0])
            || !offers(r, false, right, false, &to_a_class, &uneven[1])) return false;
        if ((l.kind == Kind::Class || r.kind == Kind::Class)
            && (operand_conversions_refused(a, left, uneven[0], b, to_a_class)
                || operand_conversions_refused(b, right, uneven[1], a, to_a_class)))
            return true;
        // A conversion function template is asked for the type of the other operand, or for one that
        // a conversion function of the other makes ([over.built]/27).
        const auto made = [&](const TypeView& x, const TypeView& y) {
            const bool pointer = x.kind == Kind::AnyFunctionPointer ? target_of(y).kind == Kind::Function
                : y.kind == Kind::Pointer || y.kind == Kind::Array || y.kind == Kind::Function;
            return made_to_ask(x) && !made_to_ask(y)
                && (x.kind == Kind::Any ? y.kind != Kind::Arithmetic : pointer);
        };
        for (const TypeView& x : left)
            for (const TypeView& y : right)
                if ((number(x) && number(y)) || made(x, y) || made(y, x)
                    || (x.kind == Kind::Enum && y.kind == Kind::Enum && same_named(x, y))
                    || (x.kind == Kind::Array && y.kind == Kind::Array && similar(x, y) != false)
                    || (number(x) ? a.zero && !number(y) && y.kind != Kind::Enum && y.kind != Kind::AnyFunctionPointer
                                  : number(y) ? b.zero && x.kind != Kind::Enum && x.kind != Kind::AnyFunctionPointer
                                              : !no_composite(x, y))) return false;
        return !class_operand || (converts(a, r) == false && converts(b, l) == false
                                  && bound_by_function(a, b) == false && bound_by_function(b, a) == false);
    }

    // [expr.mptr.oper]
    bool pointer_to_member_refused(const Node& e) {
        const bool arrow = e.punct_id == PunctuatorId::ArrowStar;
        const Operand right = operand(*e.children[1]);
        TypeView object = value_type(*e.children[0]);
        const TypeView& member = right.view;
        if (object.kind == Kind::Unknown || (member.kind == Kind::Unknown && !right.function_set)) return false;
        if (arrow && (user_type(object) || user_type(member))
            && (right.function_set
                || !no_operator_function({e.children[0].get(), e.children[1].get()}, object, &member, "operator->*")))
            return false;
        if (arrow && object.kind == Kind::Class) {
            std::vector<TypeView> given;
            if (offers(object, false, given) && given.empty()) return true;
        }
        if (member.kind == Kind::Class) {
            std::vector<TypeView> given;
            return offers(member, false, given)
                && std::none_of(given.begin(), given.end(), [](const TypeView& t) { return t.kind == Kind::Member; });
        }
        if (member.kind != Kind::Member) return true;
        if (arrow) {
            if (object.kind == Kind::Class) {
                std::vector<TypeView> given;
                return offers(object, false, given)
                    && std::none_of(given.begin(), given.end(), [&](const TypeView& t) {
                           return target_of(t).kind == Kind::Class || target_of(t).kind == Kind::Unknown;
                       });
            }
            if (object.kind != Kind::Pointer && object.kind != Kind::Array) return true;
            object = under(object);
            if (object.kind == Kind::Unknown) return false;
        }
        if (object.kind != Kind::Class) return true;
        if (member.kind != Kind::Member || member.core->children.size() != 2 || !member.core->children[1]) return false;
        // /6: the qualifiers of the function are those of its object parameter.
        if (const Node* const called = member.core->children[0].get(); called && called->kind == NodeKind::FunctionType) {
            Declaration function;
            function.kind = DeclKind::Function;
            function.ast_node = const_cast<Node*>(called);
            function.is_const_method = called->keyword_id == KeywordId::Const;
            if (arrow) object.ref = TypeView::LValue;
            if (refuses_object(function, object)) return true;
        }
        const TypeView of = view(*member.core->children[1]);
        return of.kind == Kind::Class && bases_read(object) && !same_named(of, object)
            && concrete_base_relation(object.named, of.named, st_) == BaseRelation::None;
    }
};

}  // namespace

bool type_is_only_declared(const Node& type, SymbolTable& st, const Scope* scope) {
    bool waits = false;
    return OperandChecks(st, scope, nullptr, waits).names_what_is_only_declared(type);
}

bool may_override(const Node& by, const Scope* scope, const Node& virtual_fn, const Scope* virtual_scope,
                  SymbolTable& st) {
    bool waits = false;
    return OperandChecks(st, scope, nullptr, waits).overrides(by, scope, virtual_fn, virtual_scope);
}

bool converted_for_built_in_operator(const Node& e, const std::vector<NodePtr*>& types, SymbolTable& st,
                                     const Scope* scope) {
    bool waits = false;
    return scope && OperandChecks(st, scope, &e, waits).converts_for_built_in(e, types);
}

NodePtr conditional_with_converted_operands(const Node& e, SymbolTable& st, const Scope* scope) {
    const Scope* at = scope ? scope : scope_of_named_variable(e);
    if (!at) at = &st.root();
    ArmConversions arms = arm_conversions_once(e, st, at, [&] {
        ArmConversions out;
        if (auto to = OperandChecks(st, at, nullptr, out.waits).conditional_conversions(e)) out.to = std::move(*to);
        return out;
    });
    if (arms.waits || (!arms.to[0] && !arms.to[1])) return nullptr;
    NodePtr out = deep_copy(e);
    for (std::size_t i = 0; i < 2; ++i) {
        if (!arms.to[i]) continue;
        auto cast = std::make_unique<Node>();
        cast->kind = NodeKind::NamedCast;   // without a keyword: an implicit conversion
        cast->start_loc = e.children[i + 1]->start_loc;
        cast->end_loc = e.children[i + 1]->end_loc;
        cast->tu_index = e.tu_index;
        cast->children.push_back(std::move(arms.to[i]));
        cast->children.push_back(std::move(out->children[i + 1]));
        out->children[i + 1] = std::move(cast);
    }
    return out;
}

refbind::Category category_of_converted_conditional(const Node& e, SymbolTable& st, const Scope* scope) {
    const NodePtr converted = conditional_with_converted_operands(e, st, scope);
    if (!converted) return refbind::Category::Unknown;
    for (std::size_t i = 1; i < 3; ++i) {
        const Node& arm = *converted->children[i];
        if (arm.kind == NodeKind::NamedCast && arm.keyword_id == KeywordId::Invalid && arm.children[0]->kind == NodeKind::ReferenceType)
            return arm.children[0]->punct_id == PunctuatorId::Amp ? refbind::Category::LValue : refbind::Category::XValue;
    }
    return refbind::Category::PRValue;
}

bool names_no_one_function(const Node& e, SymbolTable& st, const Scope* scope) {
    bool waits = false;
    return scope && OperandChecks(st, scope, nullptr, waits).names_no_one_function(e, /*alone=*/true);
}

bool operands_provably_refused(const Node& e, SymbolTable& st, const Scope* scope, const Scope* access_scope,
                               const Node* definition_point, bool& waits) {
    return scope && OperandChecks(st, scope, definition_point, waits, access_scope).refused(e);
}

std::optional<std::vector<std::vector<NodePtr>>> built_in_candidate_types(
        const Node& e, const std::vector<NodePtr>& types, SymbolTable& st, const Scope* scope) {
    bool waits = false;
    auto out = scope ? OperandChecks(st, scope, &e, waits).candidate_types(e, types) : std::nullopt;
    return waits ? std::nullopt : std::move(out);
}
