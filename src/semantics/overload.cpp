#include "semantics/overload.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <memory>
#include <unordered_set>
#include <vector>

namespace {

// Pull the lookup-path out of a CallExpr's callee, returning empty if
// it's a shape we don't (yet) resolve overloads on — TemplateId,
// MemberAccess, ParenExpr-of-NameRef, etc.
std::vector<std::string_view> callee_path(const Node& callee) {
    if (callee.kind == NodeKind::NameRef) {
        return {callee.text};
    }
    if (callee.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> parts;
        parts.reserve(callee.children.size());
        for (const auto& c : callee.children) {
            if (c->kind != NodeKind::NameRef) return {};
            parts.push_back(c->text);
        }
        return parts;
    }
    return {};
}

// Count actual `ParamDecl`s in a function declaration. The
// declaration's AST shape for FuncDef / FuncDecl is
// `(ReturnType, Name, ParamList, …)`, so the third child holds the
// param list.
int param_count(const Declaration& decl) {
    if (!decl.ast_node) return -1;
    const Node& d = *decl.ast_node;
    if (d.kind != NodeKind::FuncDef && d.kind != NodeKind::FuncDecl) return -1;
    if (d.children.size() < 3) return -1;
    const Node& pl = *d.children[2];
    if (pl.kind != NodeKind::ParamList) return -1;
    int count = 0;
    for (const auto& c : pl.children) {
        if (c->kind == NodeKind::ParamDecl) ++count;
    }
    return count;
}

// Yield the i-th ParamDecl's declared type slot. Returns nullptr on
// shape mismatch.
const Node* param_type_at(const Declaration& decl, int i) {
    if (!decl.ast_node) return nullptr;
    const Node& d = *decl.ast_node;
    if (d.children.size() < 3) return nullptr;
    const Node& pl = *d.children[2];
    int idx = 0;
    for (const auto& c : pl.children) {
        if (c->kind != NodeKind::ParamDecl) continue;
        if (idx == i) {
            if (c->children.empty()) return nullptr;
            return c->children[0].get();
        }
        ++idx;
    }
    return nullptr;
}

// Conversion ranks. Lower = better match. Used by the overload
// picker to choose among arity-matching candidates: total rank
// across all arg positions decides the winner.
//
//   rank 0  : exact structural match (`int` vs `int`).
//   rank 1  : cv-qualification adjustment (`int` ↔ `const int`).
//   rank 2  : integer / floating *promotion* — widening within the
//             same numeric family (`char → int`, `int → long`,
//             `float → double`). Lossless.
//   rank 3  : numeric *conversion* — any other inter-numeric pair
//             (narrowing within a family, or any int↔float crossing).
//   rank 4  : user-defined conversion via `operator T()` on the
//             argument's class. Single hop only (no chains).
//   rank -1 : incompatible.
//
// The ladder is deliberately small. Standard C++ has many more sub-
// ranks (e.g. integral promotion vs floating-point promotion vs
// lvalue transformations); we don't need that fidelity yet.
constexpr int kRankExact          = 0;
constexpr int kRankCvAdjust       = 1;
constexpr int kRankPromotion      = 2;
constexpr int kRankConversion     = 3;
constexpr int kRankUserConversion = 4;
constexpr int kRankIncompat       = -1;

bool is_numeric_builtin(const Node& t) {
    if (t.kind != NodeKind::BuiltinType) return false;
    switch (t.keyword_id) {
        case KeywordId::Int:
        case KeywordId::Bool:
        case KeywordId::Char:
        case KeywordId::Float:
        case KeywordId::Double:
            return true;
        default:
            return false;
    }
}

// True iff (arg → param) is an *integral promotion* under
// [conv.prom] — the only widenings that rank as "promotion"
// in the C++ standard. Specifically: bool / char / short
// → plain `int` (no width modifier). Other widenings within
// the integer family (e.g. int → long) are integral
// *conversions*, not promotions.
bool is_integral_promotion(const Node& arg, const Node& param) {
    if (arg.kind != NodeKind::BuiltinType
        || param.kind != NodeKind::BuiltinType) return false;
    if (param.keyword_id != KeywordId::Int) return false;
    if (param.type_modifiers & (kTypeModShort | kTypeModLong
                                | kTypeModLongLong)) return false;
    switch (arg.keyword_id) {
        case KeywordId::Bool: return true;
        case KeywordId::Char: return true;       // signed/unsigned char both promote
        case KeywordId::Int:
            // `short int` promotes to plain `int`.
            return (arg.type_modifiers & kTypeModShort) != 0;
        default:
            return false;
    }
}

// True iff (arg → param) is a *floating promotion* under
// [conv.fpprom]: float → plain `double` (no `long`).
bool is_floating_promotion(const Node& arg, const Node& param) {
    if (arg.kind != NodeKind::BuiltinType
        || param.kind != NodeKind::BuiltinType) return false;
    if (arg.keyword_id != KeywordId::Float) return false;
    if (param.keyword_id != KeywordId::Double) return false;
    return (param.type_modifiers & kTypeModLong) == 0;
}

const Node& strip_const(const Node& t) {
    if (t.kind == NodeKind::QualifiedType
        && t.keyword_id == KeywordId::Const
        && !t.children.empty()) {
        return *t.children[0];
    }
    return t;
}

// Build the canonical name `operator <target-type>` for looking up
// a class's conversion operator. Returns empty if the target type
// has a shape we can't spell (pointer-to-class, ref, …) — that's
// fine, we just don't model that conversion.
std::string_view conversion_op_name(const Node& target, SymbolTable& st) {
    if (target.kind == NodeKind::BuiltinType) {
        if (target.type_modifiers == 0) {
            switch (target.keyword_id) {
                case KeywordId::Int:    return "operator int";
                case KeywordId::Bool:   return "operator bool";
                case KeywordId::Char:   return "operator char";
                case KeywordId::Float:  return "operator float";
                case KeywordId::Double: return "operator double";
                case KeywordId::Void:   return "operator void";
                default: break;
            }
        }
        std::string name = "operator ";
        const std::uint8_t m = target.type_modifiers;
        if (m & kTypeModUnsigned) name += "unsigned ";
        else if (m & kTypeModSigned) name += "signed ";
        if (m & kTypeModShort) name += "short ";
        if (m & kTypeModLongLong) name += "long long ";
        else if (m & kTypeModLong) name += "long ";
        switch (target.keyword_id) {
            case KeywordId::Int:    name += "int"; break;
            case KeywordId::Bool:   name += "bool"; break;
            case KeywordId::Char:   name += "char"; break;
            case KeywordId::Float:  name += "float"; break;
            case KeywordId::Double: name += "double"; break;
            case KeywordId::Void:   name += "void"; break;
            default: return {};
        }
        return st.intern(name);
    }
    if (target.kind == NodeKind::NameRef) {
        std::string name = "operator ";
        name.append(target.text.data(), target.text.size());
        return st.intern(name);
    }
    return {};
}

// Check whether `arg_type` (a NameRef naming a class) has a
// `operator <param-type>()` declared in its class scope. Returns
// kRankUserConversion if found, kRankIncompat otherwise.
int user_defined_conversion(const Node& arg_type,
                             const Node& param_type,
                             SymbolTable& st,
                             const Scope* scope) {
    if (arg_type.kind != NodeKind::NameRef) return kRankIncompat;
    if (!scope) return kRankIncompat;
    LookupRequest req;
    req.path = {arg_type.text};
    req.from_scope = const_cast<Scope*>(scope);
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return kRankIncompat;
    if (res.candidates.size() != 1) return kRankIncompat;
    const Declaration* cls = res.candidates.front();
    if (cls->kind != DeclKind::Type || !cls->introduced_scope) {
        return kRankIncompat;
    }
    auto op_name = conversion_op_name(strip_const(param_type), st);
    if (op_name.empty()) return kRankIncompat;
    const auto* hit = cls->introduced_scope->find_direct(op_name);
    if (!hit || hit->empty()) return kRankIncompat;
    for (const Declaration* d : *hit) {
        if (d->kind == DeclKind::Function) return kRankUserConversion;
    }
    return kRankIncompat;
}

int conversion_rank(const Node& arg_type, const Node& param_type,
                     SymbolTable& st, const Scope* scope) {
    if (types_equal(arg_type, param_type)) return kRankExact;
    const Node& a = strip_const(arg_type);
    const Node& p = strip_const(param_type);
    if ((&a != &arg_type || &p != &param_type) && types_equal(a, p)) {
        return kRankCvAdjust;
    }
    if (a.kind == NodeKind::PointerType && p.kind == NodeKind::PointerType
        && !a.children.empty() && !p.children.empty()) {
        return conversion_rank(*a.children[0], *p.children[0], st, scope);
    }
    if (p.kind == NodeKind::ReferenceType && !p.children.empty()) {
        return conversion_rank(a, *p.children[0], st, scope);
    }
    if (is_numeric_builtin(a) && is_numeric_builtin(p)) {
        if (is_integral_promotion(a, p) || is_floating_promotion(a, p)) {
            return kRankPromotion;
        }
        return kRankConversion;
    }
    // User-defined conversion via `operator <p>()` on a's class.
    int udc = user_defined_conversion(a, p, st, scope);
    if (udc != kRankIncompat) return udc;
    return kRankIncompat;
}

// Sum the per-position conversion ranks for an arg sequence against
// a candidate's declared params. Returns kRankIncompat if any
// position is incompatible; otherwise the sum. Un-inferable arg
// positions contribute 0 (and don't disqualify).
int rank_args_vec(const Declaration& cand,
                   const std::vector<const Node*>& args,
                   SymbolTable& st,
                   const Scope* scope) {
    int total = 0;
    for (std::size_t i = 0; i < args.size(); ++i) {
        NodePtr inferred = infer_type(*args[i], st, scope);
        if (!inferred) continue;
        const Node* param_type = param_type_at(cand, static_cast<int>(i));
        if (!param_type) return kRankIncompat;
        int r = conversion_rank(*inferred, *param_type, st, scope);
        if (r == kRankIncompat) return kRankIncompat;
        total += r;
    }
    return total;
}

int args_total_rank(const Declaration& cand,
                     const Node& args,
                     SymbolTable& st,
                     const Scope* scope) {
    if (args.kind != NodeKind::ArgList) return 0;
    std::vector<const Node*> v;
    v.reserve(args.children.size());
    for (const auto& c : args.children) v.push_back(c.get());
    return rank_args_vec(cand, v, st, scope);
}

// Run the slice-8 rank-and-tie-break selection over a candidate set
// and an arg vector. Returns the picked Declaration or nullptr if
// no winner (no candidates, all incompatible, or unresolved tie).
const Declaration* pick_best(const std::vector<const Declaration*>& functions,
                              const std::vector<const Node*>& args,
                              SymbolTable& st,
                              const Scope* scope) {
    if (functions.empty()) return nullptr;
    const int n_args = static_cast<int>(args.size());
    struct Candidate { const Declaration* decl; int rank; };
    std::vector<Candidate> survivors;
    for (const Declaration* d : functions) {
        if (param_count(*d) != n_args) continue;
        if (d->is_template) continue;
        int r = rank_args_vec(*d, args, st, scope);
        if (r == kRankIncompat) continue;
        survivors.push_back({d, r});
    }
    if (survivors.empty()) return nullptr;
    int best = survivors.front().rank;
    for (const Candidate& c : survivors) if (c.rank < best) best = c.rank;
    std::vector<const Declaration*> user_written;
    std::vector<const Declaration*> specializations;
    for (const Candidate& c : survivors) {
        if (c.rank != best) continue;
        if (c.decl->is_specialization) specializations.push_back(c.decl);
        else user_written.push_back(c.decl);
    }
    if (user_written.size() == 1) return user_written.front();
    if (user_written.empty() && specializations.size() == 1) {
        return specializations.front();
    }
    return nullptr;
}

// Filter a raw lookup result to function decls, deduplicating by
// `ast_node` (slice-5 dedup that handles slice-4 mangled-name +
// bare-name alias pairs).
std::vector<const Declaration*> filter_functions(const LookupResult& res) {
    std::vector<const Declaration*> out;
    std::unordered_set<const Node*> seen;
    for (const Declaration* d : res.candidates) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node && !seen.insert(d->ast_node).second) continue;
        out.push_back(d);
    }
    return out;
}

void resolve_callee(SymbolTable& st, Node& callee, Scope* scope,
                     const Node& args) {
    auto path = callee_path(callee);
    if (path.empty()) return;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return;
    auto functions = filter_functions(res);
    if (functions.empty()) return;

    std::vector<const Node*> args_v;
    if (args.kind == NodeKind::ArgList) {
        args_v.reserve(args.children.size());
        for (const auto& c : args.children) args_v.push_back(c.get());
    }
    if (const Declaration* picked = pick_best(functions, args_v, st, scope)) {
        callee.resolved_decl = picked;
    }
}

// Strip a single PointerType wrapper if present — used to map `p->m`
// (where p is `T*`) to "look up `m` in T's class scope".
const Node& strip_pointer(const Node& t) {
    if (t.kind == NodeKind::PointerType && !t.children.empty()) {
        return *t.children[0];
    }
    return t;
}

// `obj.method(args)` / `ptr->method(args)` resolution. The callee is
// a `MemberAccess(receiver, method-NameRef)`. We infer the
// receiver's type, find the class scope it points into, look up the
// method name there, and run pick_best against `args`.
//
// The picked Declaration is annotated on the method-NameRef child
// (the lowest-level name) so the dump shows `(NameRef foo -> foo@…)`.
void resolve_member_call(SymbolTable& st, Node& member_access, Scope* scope,
                          const Node& args) {
    if (member_access.kind != NodeKind::MemberAccess) return;
    if (member_access.children.size() != 2) return;
    Node& method = *member_access.children[1];
    if (method.kind != NodeKind::NameRef) return;

    NodePtr recv_type = infer_type(*member_access.children[0], st, scope);
    if (!recv_type) return;

    // `->` follows a pointer first; strip the outermost PointerType.
    const Node& base = (member_access.punct_id == PunctuatorId::Arrow)
                        ? strip_pointer(*recv_type)
                        : *recv_type;
    if (base.kind != NodeKind::NameRef) return;

    LookupRequest class_req;
    class_req.path = {base.text};
    class_req.from_scope = scope;
    class_req.kind = LookupKind::Ordinary;
    LookupResult class_res = lookup(st, class_req);
    if (!class_res.found_any() || class_res.is_ambiguous) return;
    if (class_res.candidates.size() != 1) return;
    const Declaration* class_d = class_res.candidates.front();
    if (class_d->kind != DeclKind::Type) return;
    if (!class_d->introduced_scope) return;

    const auto* hit = class_d->introduced_scope->find_direct(method.text);
    if (!hit || hit->empty()) return;
    std::vector<const Declaration*> member_fns;
    std::unordered_set<const Node*> seen;
    for (const Declaration* d : *hit) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node && !seen.insert(d->ast_node).second) continue;
        member_fns.push_back(d);
    }
    if (member_fns.empty()) return;

    std::vector<const Node*> args_v;
    if (args.kind == NodeKind::ArgList) {
        args_v.reserve(args.children.size());
        for (const auto& c : args.children) args_v.push_back(c.get());
    }
    if (const Declaration* picked = pick_best(member_fns, args_v, st, scope)) {
        method.resolved_decl = picked;
    }
}

// Punctuator → operator-function name. Returns empty for puncts
// that aren't overloadable operators (matches the slice-8 operator-
// name rule).
std::string_view op_name_for_punct(PunctuatorId p) {
    switch (p) {
        case PunctuatorId::Plus:           return "operator+";
        case PunctuatorId::Minus:          return "operator-";
        case PunctuatorId::Star:           return "operator*";
        case PunctuatorId::Slash:          return "operator/";
        case PunctuatorId::Percent:        return "operator%";
        case PunctuatorId::Amp:            return "operator&";
        case PunctuatorId::Pipe:           return "operator|";
        case PunctuatorId::Caret:          return "operator^";
        case PunctuatorId::Tilde:          return "operator~";
        case PunctuatorId::LogicalNot:     return "operator!";
        case PunctuatorId::Assign:         return "operator=";
        case PunctuatorId::Less:           return "operator<";
        case PunctuatorId::Greater:        return "operator>";
        case PunctuatorId::Equal:          return "operator==";
        case PunctuatorId::NotEqual:       return "operator!=";
        case PunctuatorId::LessEqual:      return "operator<=";
        case PunctuatorId::GreaterEqual:   return "operator>=";
        case PunctuatorId::Spaceship:      return "operator<=>";
        case PunctuatorId::LogicalAnd:     return "operator&&";
        case PunctuatorId::LogicalOr:      return "operator||";
        case PunctuatorId::LeftShift:      return "operator<<";
        case PunctuatorId::RightShift:     return "operator>>";
        case PunctuatorId::PlusAssign:     return "operator+=";
        case PunctuatorId::MinusAssign:    return "operator-=";
        case PunctuatorId::StarAssign:     return "operator*=";
        case PunctuatorId::SlashAssign:    return "operator/=";
        case PunctuatorId::PercentAssign:  return "operator%=";
        case PunctuatorId::AmpAssign:      return "operator&=";
        case PunctuatorId::PipeAssign:     return "operator|=";
        case PunctuatorId::CaretAssign:    return "operator^=";
        case PunctuatorId::LeftShiftAssign: return "operator<<=";
        case PunctuatorId::RightShiftAssign: return "operator>>=";
        case PunctuatorId::PlusPlus:       return "operator++";
        case PunctuatorId::MinusMinus:     return "operator--";
        case PunctuatorId::Arrow:          return "operator->";
        case PunctuatorId::ArrowStar:      return "operator->*";
        case PunctuatorId::Comma:          return "operator,";
        default:                           return {};
    }
}

// Try a member-operator lookup: if `args[0]` has a class type, look
// up `name` inside that class's introduced scope and run pick_best
// against args[1..] (since `this` is the implicit first argument).
// Returns the picked Declaration or nullptr.
const Declaration* try_member_operator(SymbolTable& st,
                                        const std::vector<const Node*>& args,
                                        const Scope* scope,
                                        std::string_view name) {
    if (args.empty()) return nullptr;
    NodePtr lhs_type = infer_type(*args[0], st, scope);
    if (!lhs_type || lhs_type->kind != NodeKind::NameRef) return nullptr;
    LookupRequest class_req;
    class_req.path = {lhs_type->text};
    class_req.from_scope = const_cast<Scope*>(scope);
    class_req.kind = LookupKind::Ordinary;
    LookupResult class_res = lookup(st, class_req);
    if (!class_res.found_any() || class_res.is_ambiguous) return nullptr;
    if (class_res.candidates.size() != 1) return nullptr;
    const Declaration* class_d = class_res.candidates.front();
    if (class_d->kind != DeclKind::Type) return nullptr;
    if (!class_d->introduced_scope) return nullptr;
    const auto* hit = class_d->introduced_scope->find_direct(name);
    if (!hit || hit->empty()) return nullptr;
    std::vector<const Declaration*> member_fns;
    std::unordered_set<const Node*> seen;
    for (const Declaration* d : *hit) {
        if (d->kind != DeclKind::Function) continue;
        if (d->ast_node && !seen.insert(d->ast_node).second) continue;
        member_fns.push_back(d);
    }
    if (member_fns.empty()) return nullptr;
    std::vector<const Node*> explicit_args(args.begin() + 1, args.end());
    return pick_best(member_fns, explicit_args, st, scope);
}

// Resolve an operator-shaped node (BinaryOp / UnaryOp /
// PostfixUnaryOp / SubscriptExpr) by looking up the corresponding
// `operator<X>` function and picking the best overload. Considers
// both free `operator<X>(L, R)` and member `L::operator<X>(R)`
// declarations; the member form is preferred when both yield a
// viable unique candidate (matching the C++ convention that
// member operators "own" the receiver type).
void resolve_operator(SymbolTable& st, Node& op_node, Scope* scope,
                       const std::vector<const Node*>& args,
                       std::string_view name) {
    if (name.empty()) return;

    if (const Declaration* m = try_member_operator(st, args, scope, name)) {
        op_node.resolved_decl = m;
        return;
    }

    LookupRequest req;
    req.path = {name};
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return;
    auto functions = filter_functions(res);
    if (functions.empty()) return;
    if (const Declaration* picked = pick_best(functions, args, st, scope)) {
        op_node.resolved_decl = picked;
    }
}

// `42_kg` / `"hi"_str` / `3.14_pi` resolution: the literal carries a
// `ud_suffix`; the corresponding `operator""_<suffix>` function is
// looked up and annotated on the literal node.
void resolve_udl(SymbolTable& st, Node& lit, Scope* scope) {
    if (lit.ud_suffix.empty()) return;
    std::string name = "operator\"\"";
    name.append(lit.ud_suffix.data(), lit.ud_suffix.size());
    LookupRequest req;
    req.path = {st.intern(name)};
    req.from_scope = scope;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);
    if (!res.found_any() || res.is_ambiguous) return;
    auto functions = filter_functions(res);
    if (functions.empty()) return;
    // Synthetic argument: the literal itself. The UDL operator's
    // single parameter is normally the closest builtin type for the
    // literal kind (unsigned long long, long double, const char*).
    std::vector<const Node*> args = {&lit};
    if (const Declaration* picked = pick_best(functions, args, st, scope)) {
        lit.resolved_decl = picked;
    }
}

void walk(SymbolTable& st, Node& node, Scope* current) {
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;

    // Post-order: resolve children first so chained operators
    // (`a << b << c`) and nested calls have inner `resolved_decl`
    // available when `infer_type` queries the outer's operands.
    for (auto& c : node.children) {
        walk(st, *c, here);
    }

    // UDLs: any literal kind may carry a `ud_suffix`.
    if (!node.ud_suffix.empty()
        && (node.kind == NodeKind::IntegerLit
            || node.kind == NodeKind::FloatLit
            || node.kind == NodeKind::StringLit
            || node.kind == NodeKind::CharLit)) {
        resolve_udl(st, node, here);
    }

    if (node.kind == NodeKind::CallExpr && node.children.size() >= 2) {
        Node& callee = *node.children[0];
        const Node& args = *node.children[1];
        if (callee.kind == NodeKind::MemberAccess) {
            resolve_member_call(st, callee, here, args);
            // Mirror the resolution onto the CallExpr so `infer_type`
            // reads the picked function's return type uniformly via
            // `expr.resolved_decl`. Chained calls (`a.foo().bar()`)
            // depend on this when bar()'s receiver is foo()'s result.
            if (callee.children.size() == 2
                && callee.children[1]->resolved_decl) {
                node.resolved_decl = callee.children[1]->resolved_decl;
            }
        } else {
            resolve_callee(st, callee, here, args);
            if (callee.resolved_decl) {
                node.resolved_decl = callee.resolved_decl;
            }
        }
    } else if (node.kind == NodeKind::BinaryOp && node.children.size() == 2) {
        std::vector<const Node*> args = {
            node.children[0].get(), node.children[1].get()
        };
        resolve_operator(st, node, here, args, op_name_for_punct(node.punct_id));
    } else if (node.kind == NodeKind::UnaryOp && node.children.size() == 1) {
        std::vector<const Node*> args = {node.children[0].get()};
        resolve_operator(st, node, here, args, op_name_for_punct(node.punct_id));
    } else if (node.kind == NodeKind::PostfixUnaryOp
                && node.children.size() == 1) {
        // C++ postfix `a++` / `a--` carry a dummy `int` parameter
        // that distinguishes them from the prefix form (which is
        // unary). Build a stack-local IntegerLit so the picker
        // matches against the 2-param signature.
        Node dummy;
        dummy.kind = NodeKind::IntegerLit;
        std::vector<const Node*> args = {node.children[0].get(), &dummy};
        resolve_operator(st, node, here, args, op_name_for_punct(node.punct_id));
    } else if (node.kind == NodeKind::SubscriptExpr
                && node.children.size() == 2) {
        std::vector<const Node*> args = {
            node.children[0].get(), node.children[1].get()
        };
        resolve_operator(st, node, here, args, "operator[]");
    }
}

}  // namespace

void resolve_overloads(SymbolTable& st, Node& root) {
    walk(st, root, &st.root());
}
