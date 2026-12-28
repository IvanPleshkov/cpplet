#include "semantics/lower_lambdas.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/deduce.h"
#include "semantics/symbol_table.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <unordered_map>
#include <vector>

bool lambda_call_operator_is_const(const Node& lambda) {
    if (lambda.keyword_id == KeywordId::Mutable
        || lambda.keyword_id == KeywordId::Static) return false;
    for (const auto& child : lambda.children) {
        if (child && child->kind == NodeKind::ParamList) {
            return child->children.empty() || !child->children.front()
                || child->children.front()->keyword_id != KeywordId::This;
        }
    }
    return true;
}

bool closure_object_is_const(const Scope* scope) {
    for (const Scope* s = scope; s; s = s->parent) {
        if (s->kind != ScopeKind::Function) continue;
        const Node* fn = s->ast_node;
        if (!fn) return false;
        if (fn->kind == NodeKind::LambdaExpr) {
            // See the header: a synthesized closure `this` lives only in
            // a hoisted `operator()`, never in the original lambda body.
            std::fprintf(stderr,
                         "cpplet: internal error: a closure's own object asked "
                         "for from a lambda's original body at %u:%u (#2300 "
                         "T7d-4: bind_capture_types rewrites only the hoisted "
                         "operator())\n",
                         static_cast<unsigned>(fn->start_loc.line),
                         static_cast<unsigned>(fn->start_loc.column));
            std::abort();
        }
        return fn->kind == NodeKind::FuncDef && fn->keyword_id == KeywordId::Const;
    }
    return false;
}

LambdaPointerConversion classify_lambda_pointer_conversion(const Node& lambda) {
    using Result = LambdaPointerConversion;
    if (lambda.kind != NodeKind::LambdaExpr || lambda.children.empty()
        || !lambda.children[0]
        || lambda.children[0]->kind != NodeKind::CaptureList) return Result::NotClosure;
    const Node& captures = *lambda.children[0];
    if (captures.punct_id == PunctuatorId::Assign
        || captures.punct_id == PunctuatorId::Amp) return Result::Unavailable;
    bool explicit_object = false;
    for (const auto& child : lambda.children) {
        if (!child || child->kind != NodeKind::ParamList) continue;
        for (const auto& param : child->children) {
            if (param && param->kind == NodeKind::ParamDecl
                && param->keyword_id == KeywordId::This) explicit_object = true;
        }
    }
    bool pack = false;
    for (const auto& capture : captures.children) {
        if (!capture) continue;
        if (capture->punct_id == PunctuatorId::Ellipsis
            || (!capture->children.empty() && capture->children[0]
                && capture->children[0]->kind == NodeKind::PackExpansion)) {
            pack = true;
            continue;
        }
        // Substitution can leave an empty Capture for a zero-element pack.
        if (capture->children.empty() && capture->keyword_id != KeywordId::This) continue;
        return Result::Unavailable;
    }
    // A pack beside an explicit object parameter keeps the old answer.
    if (explicit_object) {
        return pack ? Result::Unavailable : Result::ExplicitObjectNoCapture;
    }
    return pack ? Result::DependentCapturePack : Result::Available;
}

bool closure_has_lambda_capture(const Node& cls, bool has_fields) {
    switch (cls.lambda_pointer_conversion) {
        case LambdaPointerConversion::Unavailable: return true;
        case LambdaPointerConversion::Available:
        case LambdaPointerConversion::ExplicitObjectNoCapture: return false;
        // A pack capture: its instance captured something exactly when
        // it holds a field (`closure_has_function_pointer_conversion`
        // reads it the same way). An unstamped closure class keeps the
        // pre-#2904 field reading.
        case LambdaPointerConversion::DependentCapturePack:
        case LambdaPointerConversion::NotClosure: return has_fields;
    }
    return has_fields;
}

namespace {

NodePtr make_name_ref(std::string_view text, const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::NameRef;
    n->text = text;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_operator_call_name(const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::OperatorName;
    n->punct_id = PunctuatorId::LeftParen;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

NodePtr make_auto_type(const Node& src) {
    auto n = std::make_unique<Node>();
    n->kind = NodeKind::BuiltinType;
    n->keyword_id = KeywordId::Auto;
    n->start_loc = src.start_loc;
    n->end_loc = src.end_loc;
    return n;
}

// Take the LambdaExpr's children apart. After all parser additions
// the layout is:
//   children[0]            = CaptureList
//   [optional] tparam slot = TemplateParamList (C++20 `[]<typename T>`)
//   next                   = ParamList
//   [optional]             = explicit return type (Type-kind node)
//   children.back()        = body (Block or TryStmt)
struct LambdaParts {
    Node* param_list = nullptr;
    Node* body = nullptr;
    Node* explicit_ret = nullptr;
    Node* requires_clause = nullptr;
    Node* noexcept_spec = nullptr;
    Node* tparams = nullptr;
};

LambdaParts inspect_lambda(Node& le) {
    LambdaParts out;
    if (le.children.size() < 3) return out;
    std::size_t idx = 1;
    if (le.children[idx]->kind == NodeKind::TemplateParamList) {
        out.tparams = le.children[idx].get();
        ++idx;
    }
    if (idx >= le.children.size()) return out;
    out.param_list = le.children[idx].get();
    ++idx;
    out.body = le.children.back().get();
    // Optional middle slots carry the return type and trailing constraint.
    for (; idx + 1 < le.children.size(); ++idx) {
        Node* child = le.children[idx].get();
        if (child->kind == NodeKind::RequiresClause) out.requires_clause = child;
        else if (child->kind == NodeKind::NoexceptSpec) out.noexcept_spec = child;
        else out.explicit_ret = child;
    }
    return out;
}

// Build a closure-class capture field for one Capture node.
// Layout matches a VarDecl: (Type, Name [, Init]).
//
//   plain `[x]`              → (auto, x)                 — type filled
//                                                          post-build_scopes
//   by-ref `[&x]`            → (ReferenceType(auto), x)  — type filled
//                                                          post-build_scopes
//   init `[v = expr]`        → (auto, v, expr)           — M5 resolves auto
//   by-ref init `[&v = ex]`  → (ReferenceType(auto), v, ex)
//   `[this]`                 → skipped (this-capture lives implicitly)
NodePtr build_capture_field(const Node& cap, std::string_view /*class_name*/) {
    // `[this]` capture: synth a placeholder member named `__this`
    // with `auto` type. The bind-capture-types pass resolves it to
    // a pointer to the enclosing class. Body references to `this`
    // are NOT rewritten — the rewrite would require redirecting
    // every `this`-expr inside the lambda's body to `this->__this`,
    // which we defer (parse-only model). The synth member is
    // useful for AST fidelity / future expansion.
    if (cap.keyword_id == KeywordId::This) {
        auto type_node = std::make_unique<Node>();
        type_node->kind = NodeKind::BuiltinType;
        type_node->keyword_id = KeywordId::Auto;
        type_node->start_loc = cap.start_loc;
        type_node->end_loc = cap.end_loc;
        auto name = std::make_unique<Node>();
        name->kind = NodeKind::NameRef;
        name->text = "__this";
        name->int_value = cap.is_pack ? 1 : 0;   // `[*this]`: the object, not a pointer
        name->start_loc = cap.start_loc;
        name->end_loc = cap.end_loc;
        auto vd = std::make_unique<Node>();
        vd->kind = NodeKind::VarDecl;
        vd->start_loc = cap.start_loc;
        vd->end_loc = cap.end_loc;
        vd->children.push_back(std::move(type_node));
        vd->children.push_back(std::move(name));
        return vd;
    }
    if (cap.children.empty()) return nullptr;
    const Node& name_n = *cap.children[0];
    if (name_n.kind != NodeKind::NameRef) return nullptr;

    auto type_node = std::make_unique<Node>();
    type_node->kind = NodeKind::BuiltinType;
    type_node->keyword_id = KeywordId::Auto;
    type_node->start_loc = cap.start_loc;
    type_node->end_loc = cap.end_loc;

    NodePtr type_slot;
    if (cap.is_pack) {
        // by-ref capture — wrap the auto in a ReferenceType so the
        // post-resolution pass can splice the inferred outer-type
        // inside while keeping the surrounding `&`.
        auto rt = std::make_unique<Node>();
        rt->kind = NodeKind::ReferenceType;
        rt->punct_id = PunctuatorId::Amp;  // #1227 — `[&x]` is `T&`
        rt->start_loc = cap.start_loc;
        rt->end_loc = cap.end_loc;
        rt->children.push_back(std::move(type_node));
        type_slot = std::move(rt);
    } else {
        type_slot = std::move(type_node);
    }

    auto vd = std::make_unique<Node>();
    vd->kind = NodeKind::VarDecl;
    vd->start_loc = cap.start_loc;
    vd->end_loc = cap.end_loc;
    vd->children.push_back(std::move(type_slot));
    vd->children.push_back(deep_copy(name_n));
    if (cap.children.size() >= 2) {
        // init-capture — copy the init expression. M5 will resolve
        // the auto from this initialiser.
        vd->children.push_back(deep_copy(*cap.children[1]));
    }
    return vd;
}

// Replace the `auto` anchor inside `type` (a wrapper chain ending in
// BuiltinType auto) with a deep copy of a NameRef of `class_name`,
// preserving the surrounding `ReferenceType` / `QualifiedType`
// layers. Used to lower an explicit-object-parameter's deduced type
// (`this auto&& self` → `closure_class&& self`).
bool splice_closure_into_auto(Node& type, std::string_view class_name,
                                const Node& src) {
    if (type.kind == NodeKind::BuiltinType
        && type.keyword_id == KeywordId::Auto) {
        return false;   // caller handles bare-auto replacement
    }
    if (type.kind == NodeKind::ReferenceType
        || type.kind == NodeKind::QualifiedType) {
        if (type.children.empty()) return false;
        if (type.children[0]->kind == NodeKind::BuiltinType
            && type.children[0]->keyword_id == KeywordId::Auto) {
            type.children[0] = make_name_ref(class_name, src);
            return true;
        }
        return splice_closure_into_auto(*type.children[0], class_name, src);
    }
    return false;
}

// ---- the block-local names a hoisted closure leaves behind (#861) ---
//
// `lower_lambdas` parks the closure class at namespace (or Root) scope,
// so the deep-copied `operator()` body no longer sits inside the block
// that declared the enclosing function's locals. Captures rebuild the
// *variables*; nothing rebuilt the *aliases*, so a block-local
// `using Clock = ns::SC;` (or `typedef`, or `namespace fs = a::b;`)
// named from the lambda body resolved to nothing and the call fell
// through to `(Placeholder "call target unresolved")` at IR lowering.
//
// Re-declaring the alias at the head of the closure body restores what
// the escaped block scope provided — but ONLY the alias NAME is safe to
// move on its own. This pass runs at `run_pipeline` STEP 854, BEFORE
// `build_scopes` and before every resolve round, so the copied
// declaration is re-resolved FROM SCRATCH in the closure's namespace (or
// Root) scope. Its TARGET therefore travels unresolved: any name in it
// that meant a block local, a class member, a function parameter or a
// template parameter silently rebinds to whatever that spelling means at
// namespace scope — a correct program turning into a silently wrong one,
// which is strictly worse than the Placeholder trap this pass exists to
// remove. Everything below is the guard against that:
//
//   * only aliases declared BEFORE the lambda's position are eligible
//     (`BlockFrame::upto`) — one declared after it is not in scope there,
//     and replaying it in front of the lambda changes what the body sees;
//   * an alias is copied only when its target is namespace-rooted: a
//     QUALIFIED name whose head is not one of the names the closure
//     escaped, a target with no names at all, or a bare name that is
//     itself an escaped-block alias being copied along with it. A bare
//     unqualified target (`using Clock = Inner;`, `using Clock = T;`) is
//     REJECTED — that is exactly the shape whose meaning depends on the
//     scope chain the closure just left;
//   * every name the lambda itself declares — body locals, parameters
//     and its own `[]<class T>` template parameters — suppresses the
//     copy, because an injected alias sits in the body block and would
//     SHADOW them.
//
// A local *class* or *enum* is never copied under any of these rules:
// that would be a new entity, i.e. a second, distinct type.

// The single name a block-scope alias declaration introduces, or an
// empty view when `n` is not one of the three alias shapes.
std::string_view alias_decl_name(const Node& n) {
    switch (n.kind) {
    case NodeKind::UsingAliasDecl:              // (NameRef, Type)
        if (!n.children.empty()
            && n.children[0]->kind == NodeKind::NameRef) {
            return n.children[0]->text;
        }
        break;
    case NodeKind::TypedefDecl:                 // (Type, NameRef)
        if (n.children.size() >= 2
            && n.children[1]->kind == NodeKind::NameRef) {
            return n.children[1]->text;
        }
        break;
    case NodeKind::UsingDirective:
        // `namespace al = a::b;` folds to a UsingDirective carrying the
        // alias name in `text` (#840). A plain `using namespace a;`
        // leaves `text` empty and is deliberately NOT copied: it
        // nominates a whole namespace instead of introducing one name,
        // and replaying that inside the closure would change unqualified
        // lookup wholesale. (A using-directive written INSIDE the lambda
        // body travels with the body copy — that is #848's territory.)
        if (n.keyword_id == KeywordId::Namespace && !n.text.empty()) {
            return n.text;
        }
        break;
    default:
        break;
    }
    return {};
}

// The type slot of an alias declaration — the subtree whose names must
// still resolve from the closure's scope for a copy to be worth making.
const Node* alias_target(const Node& n) {
    switch (n.kind) {
    case NodeKind::UsingAliasDecl:
        return n.children.size() >= 2 ? n.children[1].get() : nullptr;
    case NodeKind::TypedefDecl:
    case NodeKind::UsingDirective:
    case NodeKind::UsingDecl:
        return n.children.empty() ? nullptr : n.children[0].get();
    default:
        return nullptr;
    }
}

bool has_name(const std::vector<std::string_view>& v, std::string_view s) {
    for (std::string_view e : v) {
        if (e == s) return true;
    }
    return false;
}

void add_name(std::vector<std::string_view>& v, std::string_view s) {
    if (!s.empty() && !has_name(v, s)) v.push_back(s);
}

// Every name `n`'s subtree mentions. NameRef is the only carrier that
// matters here; collecting `Node::text` wholesale would sweep in string
// literals and closure tags and make the reference filter useless.
void collect_name_refs(const Node& n, std::vector<std::string_view>& out) {
    if (n.kind == NodeKind::NameRef) add_name(out, n.text);
    for (const auto& c : n.children) {
        if (c) collect_name_refs(*c, out);
    }
}

// The name `n` itself declares, or empty. Only the name SLOT is read —
// a `Clock c;` VarDecl must contribute `c`, never `Clock`, or the very
// alias the body needs would be mistaken for one it already declares.
std::string_view declared_name(const Node& n) {
    switch (n.kind) {
    case NodeKind::UsingAliasDecl:
    case NodeKind::TypedefDecl:
    case NodeKind::UsingDirective:
        return alias_decl_name(n);
    case NodeKind::VarDecl:                     // (Type, NameRef[, Init])
    case NodeKind::ParamDecl:
        if (n.children.size() >= 2
            && n.children[1]->kind == NodeKind::NameRef) {
            return n.children[1]->text;
        }
        break;
    case NodeKind::ClassDecl:                   // (NameRef, …)
        if (!n.children.empty()
            && n.children[0]->kind == NodeKind::NameRef) {
            return n.children[0]->text;
        }
        break;
    case NodeKind::EnumDecl: {
        // Through the one layout reader: an unnamed `enum : u64 {…}`
        // declares no name — its first child is the enum-BASE (n1).
        const Node* nm = ast_helpers::enum_decl_parts(n).name;
        if (nm && nm->kind == NodeKind::NameRef) return nm->text;
        break;
    }
    case NodeKind::TemplateTypeParam:
        // `typename T` puts its name in children[0] as a NameRef, but
        // ast.h:249 documents it on Node::text and some shapes do carry
        // it there — read BOTH, or an injected alias silently shadows a
        // template parameter.
        if (!n.children.empty()
            && n.children[0]->kind == NodeKind::NameRef) {
            return n.children[0]->text;
        }
        return n.text;
    case NodeKind::TemplateNonTypeParam:        // (Type, NameRef[, dflt])
    case NodeKind::TemplateTemplateParam:       // (ParamList, NameRef[, …])
        if (n.children.size() >= 2
            && n.children[1]->kind == NodeKind::NameRef) {
            return n.children[1]->text;
        }
        return n.text;
    default:
        break;
    }
    return {};
}

void collect_declared_names(const Node& n,
                             std::vector<std::string_view>& out) {
    add_name(out, declared_name(n));
    for (const auto& c : n.children) {
        if (c) collect_declared_names(*c, out);
    }
}

// One escaped block, framed at the position the walk had reached in it
// when the lambda was found. Only `children[0 .. upto)` were declared
// before the lambda and are therefore in scope at it.
struct BlockFrame {
    Node* blk = nullptr;
    std::size_t upto = 0;
};

// Split an alias target into the names that decide whether it can be
// re-resolved at namespace scope.
//   heads — the leading component of a qualified name. Only this one is
//           looked up in the enclosing scope chain; every later
//           component is a member of the one before it and rides along.
//   bare  — a name reached with no qualification at all. Its meaning IS
//           the scope chain, so it must be an alias travelling too.
struct TargetNames {
    std::vector<std::string_view> heads;
    std::vector<std::string_view> bare;
};

void scan_target(const Node& n, TargetNames& out) {
    if (n.kind == NodeKind::QualifiedName && !n.children.empty()) {
        if (n.children[0]->kind == NodeKind::NameRef) {
            add_name(out.heads, n.children[0]->text);
        } else {
            scan_target(*n.children[0], out);
        }
        for (std::size_t i = 1; i < n.children.size(); ++i) {
            const Node& c = *n.children[i];
            // A plain member component needs no lookup of its own; a
            // TemplateId's arguments still name types in the enclosing
            // scope, so those are not skipped.
            if (c.kind != NodeKind::NameRef) scan_target(c, out);
        }
        return;
    }
    if (n.kind == NodeKind::NameRef) {
        add_name(out.bare, n.text);
        return;
    }
    for (const auto& c : n.children) {
        if (c) scan_target(*c, out);
    }
}

// The alias declaration for `nm` among the escaped blocks, innermost
// first (an inner block's alias shadows an outer one) and only among
// statements positioned BEFORE the lambda.
// `find_escaped_alias_at` searches as seen from a POSITION inside the
// escaped blocks: frames[0 .. fi], frame `fi` only up to statement `si`.
const Node* find_escaped_alias_at(const std::vector<BlockFrame>& frames,
                                  std::string_view nm, std::size_t fi,
                                  std::size_t si) {
    if (nm.empty() || fi >= frames.size()) return nullptr;
    for (std::size_t k = fi + 1; k-- > 0;) {
        const BlockFrame& f = frames[k];
        std::size_t n = k == fi ? si : f.upto;
        if (n > f.blk->children.size()) n = f.blk->children.size();
        for (std::size_t i = 0; i < n; ++i) {
            const auto& stmt = f.blk->children[i];
            if (stmt && alias_decl_name(*stmt) == nm) return stmt.get();
        }
    }
    return nullptr;
}

const Node* find_escaped_alias(const std::vector<BlockFrame>& frames,
                                std::string_view nm) {
    if (frames.empty()) return nullptr;
    return find_escaped_alias_at(frames, nm, frames.size() - 1,
                                 frames.back().upto);
}

// #2612 — the alias a name in `decl`'s TARGET means: the one visible at
// `decl` ([basic.scope.pdecl]), not the one visible at the lambda. In
// `using A = int; using B = A; { using A = long; [] { B b; }; }` the `A`
// of `B`'s target is the OUTER `A`; searching from the lambda picked
// the inner one, so the closure re-declared `using B = A; using A =
// long;` — `B` silently became `long` before point-of-declaration
// lookup, and named an alias declared after it once lookup honoured
// the order (an untyped `operator()` under CPPLET_UNTYPED_STRICT).
const Node* find_alias_dependency(const std::vector<BlockFrame>& frames,
                                  const Node& decl, std::string_view nm) {
    for (std::size_t k = 0; k < frames.size(); ++k) {
        const auto& kids = frames[k].blk->children;
        for (std::size_t i = 0; i < kids.size(); ++i) {
            if (kids[i].get() == &decl)
                return find_escaped_alias_at(frames, nm, k, i);
        }
    }
    return find_escaped_alias(frames, nm);
}

// Can `decl`'s target still mean the same thing once the closure is
// re-parented to namespace scope? See the allow-list at the top of this
// section. `visiting` breaks a cyclic (ill-formed) alias chain.
bool alias_is_copyable(const std::vector<BlockFrame>& frames,
                        const std::vector<std::string_view>& escaped,
                        bool opaque_scope,
                        const Node& decl,
                        std::vector<std::string_view>& visiting) {
    const Node* target = alias_target(decl);
    if (!target) return false;
    TargetNames tn;
    scan_target(*target, tn);

    // A qualified head keeps its meaning only when the escaped scopes
    // provably cannot supply it. `escaped` is a list of NAMES, so it can
    // only answer that when every escaped scope is enumerable — and two
    // ordinary shapes are not: a block-scope `using namespace ns;`
    // nominates a whole namespace, and a base class contributes its
    // members (and its own bases') by inheritance. Neither declares a
    // name `escaped` can hold, so `opaque_scope` records their presence
    // and the head is refused wholesale rather than accepted on absence
    // of evidence. If an escaped-block ALIAS supplies the head, that
    // alias travels too and the head keeps its meaning.
    for (std::string_view h : tn.heads) {
        const Node* dep = find_alias_dependency(frames, decl, h);
        if (!dep) {
            if (opaque_scope || has_name(escaped, h)) return false;
            continue;
        }
        if (has_name(visiting, h)) return false;
        visiting.push_back(h);
        const bool ok = alias_is_copyable(frames, escaped, opaque_scope,
                                           *dep, visiting);
        visiting.pop_back();
        if (!ok) return false;
    }
    // A bare name must BE such an alias — "not mentioned anywhere the
    // closure escaped" is not enough for it, because an unqualified
    // lookup consults every level of the chain that was left behind.
    for (std::string_view b : tn.bare) {
        const Node* dep = find_alias_dependency(frames, decl, b);
        if (!dep) return false;
        if (has_name(visiting, b)) return false;
        visiting.push_back(b);
        const bool ok = alias_is_copyable(frames, escaped, opaque_scope,
                                           *dep, visiting);
        visiting.pop_back();
        if (!ok) return false;
    }
    return true;
}

// Pick the alias declarations of the escaped blocks that the lambda body
// still needs and that survive re-parenting. `escaped` holds the names
// declared anywhere between the lambda and the closure's hoist target
// (block locals, class members, function and template parameters), built
// by `walk`.
void collect_escaped_aliases(const std::vector<BlockFrame>& frames,
                              const std::vector<std::string_view>& escaped,
                              bool opaque_scope,
                              const LambdaParts& parts,
                              std::vector<NodePtr>& out) {
    if (frames.empty() || !parts.body) return;

    std::vector<std::string_view> wanted;
    if (parts.param_list) collect_name_refs(*parts.param_list, wanted);
    collect_name_refs(*parts.body, wanted);
    if (wanted.empty()) return;

    // Names the lambda declares ITSELF — body locals, parameters, and
    // its own `[]<class T>` template parameters. An injected alias goes
    // into the body block, so any of these it collides with would be
    // SHADOWED: the lambda's `T` would silently start meaning the
    // enclosing block's `T`. (Shadowing, not redefinition, is the
    // failure mode that matters here — it is the silent one.)
    std::vector<std::string_view> taken;
    if (parts.tparams) collect_declared_names(*parts.tparams, taken);
    if (parts.param_list) collect_declared_names(*parts.param_list, taken);
    collect_declared_names(*parts.body, taken);

    // Worklist: an alias target may name another escaped-block alias
    // (`using A = ns::SC; using B = A;`), so taking one can want more.
    // `wanted_from[i]` is the alias whose target named `wanted[i]`
    // (null: the lambda itself) — the name is looked up from THERE
    // (`find_alias_dependency`, #2612).
    std::vector<const Node*> wanted_from(wanted.size(), nullptr);
    std::vector<const Node*> picked;
    for (std::size_t i = 0; i < wanted.size(); ++i) {
        std::string_view nm = wanted[i];
        const Node* from = wanted_from[i];
        const Node* found = from ? find_alias_dependency(frames, *from, nm)
                                 : find_escaped_alias(frames, nm);
        // Two DIFFERENT aliases of one name needed at once (the body's
        // `A` is the inner one, `B`'s target means the outer one) cannot
        // both be re-declared in one closure block: copy nothing, so a
        // name the closure cannot see stays loud instead of rebinding.
        bool clash = false;
        for (const Node* p : picked) {
            if (p != found && found && alias_decl_name(*p) == nm) clash = true;
        }
        if (clash) return;
        if (has_name(taken, nm)) continue;
        if (!found) continue;
        std::vector<std::string_view> visiting;
        visiting.push_back(nm);
        if (!alias_is_copyable(frames, escaped, opaque_scope, *found,
                                visiting)) {
            continue;
        }
        taken.push_back(nm);
        picked.push_back(found);
        // Pull the chain in: a dependency that is itself an escaped
        // alias is found on a later turn of this same loop, and has
        // already been proven copyable by the recursion above.
        if (const Node* target = alias_target(*found)) {
            TargetNames tn;
            scan_target(*target, tn);
            for (std::string_view t : tn.heads) {
                wanted.push_back(t);
                wanted_from.push_back(found);
            }
            for (std::string_view t : tn.bare) {
                wanted.push_back(t);
                wanted_from.push_back(found);
            }
        }
    }
    // Emit in SOURCE order, not worklist order: the worklist finds a
    // chain's dependency AFTER its dependent (`B` is wanted by the body,
    // `A` only by `B`'s target), and the copies are re-declared at the
    // head of the body in `out`'s order — so `using B = A;` landed
    // before `using A = ns::SC;` — a body whose `B` names an alias
    // declared AFTER it, readable only through a pin left from the
    // original block and wrong for any reader that re-looks it up. The source
    // order is the one where every alias follows what it names: the
    // escaped blocks outermost first, each top to bottom.
    for (const BlockFrame& f : frames) {
        for (const auto& stmt : f.blk->children) {
            if (!stmt) continue;
            for (const Node* p : picked) {
                if (p == stmt.get()) {
                    out.push_back(deep_copy(*stmt));
                    break;
                }
            }
        }
    }
}

}  // namespace

// #3152 — pair every `static` / `thread_local` VarDecl written directly
// in a lambda's body with its copy in the closure's `operator()`, walking
// the body and its fresh deep copy in step (`SymbolTable::
// lambda_static_copy`). A nested lambda-expression is not entered: its
// own closure copies its body.
void record_lambda_static_copies(const Node& orig, const Node& copy,
                                 SymbolTable& st) {
    if (orig.kind != copy.kind
        || orig.children.size() != copy.children.size()
        || orig.kind == NodeKind::LambdaExpr) {
        return;
    }
    bool storage_kw = false;
    for (const auto& c : orig.children) {
        if (c && c->kind == NodeKind::TokenKw
            && (c->keyword_id == KeywordId::Static
                || c->keyword_id == KeywordId::ThreadLocal)) {
            storage_kw = true;
        }
    }
    for (std::size_t i = 0; i < orig.children.size(); ++i) {
        const Node* o = orig.children[i].get();
        const Node* c = copy.children[i].get();
        if (!o || !c) continue;
        if (storage_kw && o->kind == NodeKind::VarDecl
            && c->kind == NodeKind::VarDecl) {
            st.lambda_static_copy[o] = c;
        }
        record_lambda_static_copies(*o, *c, st);
    }
}

// See lower_lambdas.h.
NodePtr take_explicit_object(Node& params, std::string_view closure, const Node& lambda, bool& const_object) {
    const_object = false;
    if (params.kind != NodeKind::ParamList || params.children.empty()
        || params.children.front()->kind != NodeKind::ParamDecl
        || params.children.front()->keyword_id != KeywordId::This) return nullptr;
    // The object can be one of a class derived from the closure, `overloaded{[](this const auto& self,
    // int n) { … self('a') … }, …}`: a parameter with `auto` stays, and what the body names of its own
    // closure is read through `closure* this = &(closure&)self;`.
    const Node& written = *params.children.front();
    if (written.children.size() > 1 && written.children[0] && written.children[1]
        && written.children[1]->kind == NodeKind::NameRef && type_contains_auto_anchor(*written.children[0])) {
        const Node* const captures = ast_helpers::child_at(lambda, 0);
        if (captures && captures->kind == NodeKind::CaptureList && captures->children.empty()
            && captures->punct_id == PunctuatorId::Invalid) return nullptr;
        const auto node = [&](NodeKind kind, PunctuatorId punct, NodePtr of) {
            auto n = std::make_unique<Node>();
            n->kind = kind;
            n->punct_id = punct;
            n->start_loc = lambda.start_loc;
            n->end_loc = lambda.end_loc;
            n->children.push_back(std::move(of));
            return n;
        };
        auto cast = node(NodeKind::CastExpr, PunctuatorId::Invalid,
                         node(NodeKind::ReferenceType, PunctuatorId::Amp, make_name_ref(closure, lambda)));
        cast->children.push_back(make_name_ref(written.children[1]->text, lambda));
        auto object = node(NodeKind::VarDecl, PunctuatorId::Invalid,
                           node(NodeKind::PointerType, PunctuatorId::Invalid, make_name_ref(closure, lambda)));
        object->keyword_id = KeywordId::This;
        object->children.push_back(make_name_ref("__closure_object", lambda));
        object->children.push_back(node(NodeKind::UnaryOp, PunctuatorId::Amp, std::move(cast)));
        return object;
    }
    NodePtr self = std::move(params.children.front());
    params.children.erase(params.children.begin());
    if (self->children.size() < 2) return nullptr;
    // `this auto&& self`: the closure in place of `auto`. Another type
    // (`this Foo& self`) stays as written.
    Node& type_slot = *self->children[0];
    if (type_slot.kind == NodeKind::BuiltinType
        && type_slot.keyword_id == KeywordId::Auto) {
        self->children[0] = make_name_ref(closure, lambda);
    } else {
        splice_closure_into_auto(type_slot, closure, lambda);
    }
    // `self = *this`: the closure that is called is an lvalue in its body, which
    // `auto&&` takes as `auto&`.
    // (The captures named in the body are those of the closure itself, so for a copy the
    // operator is const: a change of the copy's captures is refused.)
    Node& declared = *self->children[0];
    const Node* object = &declared;
    if (declared.kind == NodeKind::ReferenceType) {
        declared.punct_id = PunctuatorId::Amp;
        object = ast_helpers::child_at(declared, 0);
    }
    const_object = object == &declared
        || (object && object->kind == NodeKind::QualifiedType && object->keyword_id == KeywordId::Const);
    auto star = std::make_unique<Node>();
    star->kind = NodeKind::UnaryOp;
    star->punct_id = PunctuatorId::Star;
    star->start_loc = lambda.start_loc;
    star->end_loc = lambda.end_loc;
    auto pointer = std::make_unique<Node>();
    pointer->kind = NodeKind::ThisExpr;
    pointer->keyword_id = KeywordId::This;
    pointer->int_value = 2;   // (not the enclosing object that `[this]` captures)
    pointer->start_loc = lambda.start_loc;
    pointer->end_loc = lambda.end_loc;
    star->children.push_back(std::move(pointer));
    if (self->children.size() == 2) self->children.push_back(std::move(star));
    self->kind = NodeKind::VarDecl;
    self->keyword_id = KeywordId::Invalid;
    return self;
}

namespace {

NodePtr build_closure_class(Node& le, std::string_view class_name,
                              SymbolTable& st,
                              const std::vector<BlockFrame>& frames,
                              const std::vector<std::string_view>& escaped,
                              bool opaque_scope) {
    LambdaParts parts = inspect_lambda(le);
    if (!parts.param_list || !parts.body) return nullptr;

    NodePtr cloned_params = deep_copy(*parts.param_list);
    bool takes_const_closure = false;
    NodePtr self_decl = take_explicit_object(*cloned_params, class_name, le, takes_const_closure);

    // operator() FuncDef: (return-type, OperatorName, ParamList, Body).
    auto fd = std::make_unique<Node>();
    fd->kind = NodeKind::FuncDef;
    fd->is_noexcept = le.is_noexcept;
    // #2111 — [expr.prim.lambda.closure]: an implicit-object call
    // operator is const unless the lambda is mutable. Carry that cv
    // on the ordinary function node so lookup and lowering agree.
    if (lambda_call_operator_is_const(le) || takes_const_closure) {
        fd->keyword_id = KeywordId::Const;
    }
    fd->start_loc = le.start_loc;
    fd->end_loc = le.end_loc;
    if (parts.explicit_ret) {
        fd->children.push_back(deep_copy(*parts.explicit_ret));
    } else {
        fd->children.push_back(make_auto_type(le));
    }
    fd->children.push_back(make_operator_call_name(le));
    fd->children.push_back(std::move(cloned_params));
    NodePtr op_body = deep_copy(*parts.body);
    record_lambda_static_copies(*parts.body, *op_body, st);
    if (self_decl && op_body->kind == NodeKind::Block) {
        // Inject `self` at the head of the body block so it lives in
        // the body's scope and is visible to every statement.
        op_body->children.insert(op_body->children.begin(),
                                  std::move(self_decl));
    }
    if (op_body->kind == NodeKind::Block) {
        // Re-declare the escaped blocks' aliases at the head of the
        // body, same slot and for the same reason as `self` above
        // (#861). They go into the BODY, not the class body, so the
        // closure's member list — which capture-field pairing and the
        // IR field layout both read positionally — is untouched.
        std::vector<NodePtr> aliases;
        collect_escaped_aliases(frames, escaped, opaque_scope, parts,
                                 aliases);
        for (auto it = aliases.rbegin(); it != aliases.rend(); ++it) {
            op_body->children.insert(op_body->children.begin(),
                                      std::move(*it));
        }
    }
    fd->children.push_back(std::move(op_body));
    // The call operator's exception specification is the lambda's
    // ([expr.prim.lambda.closure]/1), condition included; after the
    // body, as func-def places it.
    if (parts.noexcept_spec) fd->children.push_back(deep_copy(*parts.noexcept_spec));
    if (parts.requires_clause) fd->children.push_back(deep_copy(*parts.requires_clause));

    // ClassBody — capture fields first so the body's lookup of a
    // captured name finds the member before the param-list (params
    // shadow captures, matching the standard).
    auto body = std::make_unique<Node>();
    body->kind = NodeKind::ClassBody;
    body->keyword_id = KeywordId::Struct;
    body->start_loc = le.start_loc;
    body->end_loc = le.end_loc;
    if (!le.children.empty()
        && le.children[0]->kind == NodeKind::CaptureList) {
        for (const auto& cap_ptr : le.children[0]->children) {
            if (NodePtr field = build_capture_field(*cap_ptr, class_name)) {
                body->children.push_back(std::move(field));
            }
        }
    }
    body->children.push_back(wrap_call_operator(std::move(fd), parts.tparams, le));

    // ClassDecl with synthesised name.
    auto cd = std::make_unique<Node>();
    cd->kind = NodeKind::ClassDecl;
    cd->lambda_pointer_conversion = classify_lambda_pointer_conversion(le);
    cd->keyword_id = KeywordId::Struct;
    cd->start_loc = le.start_loc;
    cd->end_loc = le.end_loc;
    auto name = std::make_unique<Node>();
    name->kind = NodeKind::NameRef;
    name->text = class_name;
    name->start_loc = le.start_loc;
    name->end_loc = le.end_loc;
    cd->children.push_back(std::move(name));
    cd->children.push_back(std::move(body));
    (void)st;
    return cd;
}

// Add the names a scope-introducing child declares directly, without
// descending into any body it may contain: a member function's locals
// are not in scope for its siblings, and over-collecting here would
// reject copies that are perfectly safe.
void collect_shallow_names(const Node& n,
                            std::vector<std::string_view>& out) {
    for (const auto& c : n.children) {
        if (!c) continue;
        std::string_view nm = declared_name(*c);
        if (!nm.empty()) {
            add_name(out, nm);
            continue;
        }
        // Wrappers (DeclModifierList, AccessSpec, TemplateDecl) and
        // statements that declare in a slot of their own (`for (int i…)`)
        // hide the declaration one level down.
        for (const auto& g : c->children) {
            if (g) add_name(out, declared_name(*g));
        }
    }
}

void walk(Node& n, SymbolTable& st, int& next_id, Node* current_ns,
           std::vector<BlockFrame>& block_stack,
           std::vector<std::string_view>& escaped, bool opaque_scope,
           std::vector<std::pair<Node*, NodePtr>>& synth_classes) {
    // Track the innermost enclosing NamespaceDecl: the closure class
    // is parked there rather than at Root, so the deep-copied body's
    // unqualified references to the namespace's own names (aliases
    // like `TypePtr`, enum types, sibling classes) stay resolvable
    // from the closure's scope chain. Hoisting to Root severed that
    // chain and every such name inside a namespaced lambda silently
    // failed to infer (#729's append signature: `msg.append(p, n)`
    // args never typed, callsite never pinned).
    Node* ns = (n.kind == NodeKind::NamespaceDecl) ? &n : current_ns;
    // Track the enclosing Blocks for the same reason `ns` is tracked:
    // the closure escapes them too, and the block-local *aliases* it
    // leaves behind have to be re-declared inside the closure body or
    // every reference to them dies at lookup (#861). Pushed here and
    // popped below, so by the time a LambdaExpr is handled — after its
    // own body Block has been walked and popped — the stack holds
    // exactly the blocks ENCLOSING the lambda, outermost first.
    const bool is_block = (n.kind == NodeKind::Block);
    if (is_block) block_stack.push_back(BlockFrame{&n, 0});
    // Everything declared between here and the hoist target is a name
    // the closure ESCAPES, so an alias target that mentions one of them
    // must not be replayed at namespace scope. Blocks contribute their
    // own non-alias declarations (alias names are chainable and stay
    // eligible); class bodies, parameter lists and template parameter
    // lists contribute through the child that owns them, because those
    // are SIBLINGS of the body they scope over and would already have
    // been popped by the time the walk reaches it.
    const std::size_t escaped_mark = escaped.size();
    if (is_block || n.kind == NodeKind::ClassBody) {
        for (const auto& c : n.children) {
            if (!c) continue;
            if (is_block && !alias_decl_name(*c).empty()) continue;
            std::string_view nm = declared_name(*c);
            if (!nm.empty()) {
                add_name(escaped, nm);
                continue;
            }
            for (const auto& g : c->children) {
                if (g) add_name(escaped, declared_name(*g));
            }
        }
    } else if (n.kind == NodeKind::FuncDef || n.kind == NodeKind::CtorDef
                || n.kind == NodeKind::TemplateDecl
                || n.kind == NodeKind::LambdaExpr) {
        for (const auto& c : n.children) {
            if (c && (c->kind == NodeKind::ParamList
                       || c->kind == NodeKind::TemplateParamList)) {
                collect_shallow_names(*c, escaped);
            }
        }
    }
    // Process children first so nested LambdaExprs get their synth
    // class tag (`n.text`) BEFORE we deep-copy this node's body. The
    // outer lambda's `build_closure_class` deep-copies its body into
    // the closure's `operator()`; if the inner LambdaExpr inside that
    // body still had an empty text at copy-time, the deep-copy lands
    // un-tagged and `lower_expr(LambdaExpr)` later trips on it.
    // A scope whose contents `escaped` cannot enumerate makes every
    // qualified head unprovable. Two shapes do that, and both are
    // recorded rather than listed: a base class contributes its (and its
    // own bases') members by inheritance, and a block-scope
    // `using namespace ns;` nominates a whole namespace. `opaque` is a
    // by-value copy, so it restores itself when this frame returns.
    bool opaque = opaque_scope;
    if (n.kind == NodeKind::ClassDecl) {
        for (const auto& c : n.children) {
            if (c && (c->kind == NodeKind::BaseSpec
                       || c->kind == NodeKind::BaseSpecList)) {
                opaque = true;
                break;
            }
        }
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        // Frame the block at the child about to be walked: a lambda
        // found below sees only `children[0 .. i)` as declared before
        // it. An alias declared LATER in the block is not in scope at
        // the lambda and must never be replayed in front of it.
        if (is_block) block_stack.back().upto = i;
        if (n.children[i]) {
            walk(*n.children[i], st, next_id, ns, block_stack, escaped,
                 opaque, synth_classes);
        }
        // A using-directive or using-declaration only affects what
        // FOLLOWS it, so it is recorded after its own child is walked —
        // the same before-the-lambda rule `upto` enforces. A namespace
        // ALIAS is excluded: it introduces exactly one name, which
        // `find_escaped_alias` can already chase and copy.
        //
        // #877 — and it counts only in a scope the closure ESCAPES: a
        // BLOCK or a class body. At namespace / global scope the node is
        // not left behind at all. The closure class is hoisted to the
        // front of its innermost enclosing NamespaceDecl, and
        // `apply_using_directive` files both flavours on the SCOPE, not
        // at a position in it (a directive lands in
        // `Scope::using_directives`, a declaration re-registers the
        // target's Declaration in `Scope::by_name`), so a namespace-scope
        // one is in force for the whole scope and the hoisted body sees
        // exactly what it saw in place. Firing here regardless of scope
        // made ONE `using std::stderr;` in a header turn every later
        // lambda in the TU opaque, so every block-scope alias with a
        // qualified target stopped travelling with its closure: in
        // src/compiler.cpp the `timed` lambda's `using Clock =
        // std::chrono::steady_clock;` died and `Clock::now()` lowered to
        // a Placeholder in all 88 instances.
        if ((is_block || n.kind == NodeKind::ClassBody)
            && n.children[i]
            && (n.children[i]->kind == NodeKind::UsingDirective
                || n.children[i]->kind == NodeKind::UsingDecl)
            && alias_decl_name(*n.children[i]).empty()) {
            opaque = true;
        }
    }
    escaped.resize(escaped_mark);
    if (is_block) block_stack.pop_back();
    if (n.kind == NodeKind::LambdaExpr && n.text.empty()) {
        std::string raw = "__lambda_" + std::to_string(next_id++);
        std::string_view name = st.intern(raw);
        if (NodePtr cd = build_closure_class(n, name, st, block_stack,
                                              escaped, opaque)) {
            // #1397 — remember the block the lambda was written in.
            // The closure class is about to be re-parented to namespace
            // scope, which severs its lookup chain from every enclosing
            // block; `build_scopes` re-attaches it as
            // `Scope::lambda_enclosing` once both scopes exist. The
            // INNERMOST frame is enough: its own `parent` chain covers
            // the outer blocks and the function.
            if (!block_stack.empty()) {
                st.note_closure_block(cd.get(), block_stack.back().blk);
            }
            // Tag the LambdaExpr with the synth class name so
            // infer_type can recover it via `n.text`.
            n.text = name;
            synth_classes.emplace_back(ns, std::move(cd));
        }
    }
}

// #2983 — true when `t` holds an `auto` placeholder or a `decltype`
// operand: a type the call cannot be typed from without the closure
// (deduce_members.cpp `type_needs_closure`, the reader of what is withdrawn here).
bool lambda_type_needs_closure(const Node& t) {
    if (ast_helpers::is_auto_builtin(t) || t.kind == NodeKind::DecltypeExpr) {
        return true;
    }
    for (const auto& c : t.children) {
        if (c && lambda_type_needs_closure(*c)) return true;
    }
    return false;
}

// #2983 — the WRITTEN trailing return type of lambda `lam` when an
// immediate call of it is typed by that type alone: no parameter type
// and no return type that needs the closure. Mirrors deduce_members.cpp
// `closureless_iife_written_return`, which types such a call once the
// closure is withdrawn. Null for a deduced return.
const Node* lambda_written_return(const Node& lam) {
    if (lam.children.size() < 4 || !lam.children[1]
        || lam.children[1]->kind != NodeKind::ParamList) {
        return nullptr;
    }
    for (const auto& p : lam.children[1]->children) {
        if (p && p->kind == NodeKind::ParamDecl && !p->children.empty()
            && p->children[0] && lambda_type_needs_closure(*p->children[0])) {
            return nullptr;
        }
    }
    const Node* ret = nullptr;
    for (std::size_t i = 2; i + 1 < lam.children.size(); ++i) {
        const Node* k = lam.children[i].get();
        if (!k || k->kind == NodeKind::RequiresClause
            || k->kind == NodeKind::NoexceptSpec) {
            continue;
        }
        if (ret) return nullptr;
        ret = k;
    }
    if (!ret || lambda_type_needs_closure(*ret)) return nullptr;
    return ret;
}

// #2983 — true when lambda `lam` has a DEDUCED return (no trailing
// return type) and is neither generic (`auto` / `decltype` parameter
// types, a written template-parameter list) nor `static` nor written
// with an explicit object parameter: the shape whose immediate call
// instantiate_aliases.cpp `stamp_closureless_iife_return` may type from the
// substituted copy's `return`s.
bool lambda_deduced_plain(const Node& lam) {
    if (lam.keyword_id == KeywordId::Static || lam.children.size() < 3
        || !lam.children[1]
        || lam.children[1]->kind != NodeKind::ParamList) {
        return false;
    }
    for (const auto& p : lam.children[1]->children) {
        if (!p || p->kind != NodeKind::ParamDecl
            || p->keyword_id == KeywordId::This) {
            return false;
        }
        if (!p->children.empty() && p->children[0]
            && lambda_type_needs_closure(*p->children[0])) {
            return false;
        }
    }
    for (std::size_t i = 2; i + 1 < lam.children.size(); ++i) {
        const Node* k = lam.children[i].get();
        if (k && k->kind != NodeKind::RequiresClause
            && k->kind != NodeKind::NoexceptSpec) {
            return false;
        }
    }
    return true;
}

// #2983 — every LambdaExpr in `n` that is IMMEDIATELY CALLED and has a
// written trailing return type naming one of `params` (`[]() -> T { … }()`),
// together with every lambda nested in one (its body is never lowered
// once its closure is gone). Only there does the shared closure give
// the call a WRONG type: its `T` is whatever namespace entity is
// spelled `T`, or nothing. The written return types the call from the
// substituted copy (deduce_members.cpp `closureless_iife_written_return`).
//
// A DEDUCED return that names one of `params` anywhere in the lambda
// (`[] { return T{}; }()`) is not collected: it is MARKED
// (`iife_return_per_specialization`) and keeps its closure. Each alias
// specialisation's copy has its return type written in from its own
// `return`s at the alias's definition (instantiate_aliases.cpp
// `stamp_closureless_iife_return`) and drops the closure only then;
// a copy the stamp cannot type (a capture, a `return` reading a local,
// disagreeing `return`s, …) keeps reading the closure, as before.
// A return that names no parameter, a generic lambda, or a lambda that
// is not called (`decltype([] { … })`, a closure type) keeps its shared
// closure unmarked, as before.
void collect_lambdas_naming(Node& n,
                            const std::vector<std::string_view>& params,
                            std::vector<Node*>& out) {
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]) {
        const Node* callee = ast_helpers::peel_parens(n.children[0].get());
        if (callee && callee->kind == NodeKind::LambdaExpr) {
            const Node* ret = lambda_written_return(*callee);
            const bool deduced = !ret && lambda_deduced_plain(*callee);
            if (deduced) ret = callee;
            if (ret) {
                std::vector<std::string_view> refs;
                collect_name_refs(*ret, refs);
                bool names_param = false;
                for (std::string_view r : refs) {
                    if (has_name(params, r)) { names_param = true; break; }
                }
                if (names_param && deduced) {
                    // Keeps its closure: only a copy whose `return`s
                    // the stamp can type drops it.
                    const_cast<Node&>(*callee).iife_return_per_specialization =
                        true;
                } else if (names_param) {
                    Node& lam = const_cast<Node&>(*callee);
                    std::vector<Node*> stack{&lam};
                    while (!stack.empty()) {
                        Node* x = stack.back();
                        stack.pop_back();
                        if (x->kind == NodeKind::LambdaExpr) out.push_back(x);
                        for (auto& c : x->children) {
                            if (c) stack.push_back(c.get());
                        }
                    }
                    for (std::size_t i = 1; i < n.children.size(); ++i) {
                        if (n.children[i]) {
                            collect_lambdas_naming(*n.children[i], params, out);
                        }
                    }
                    return;
                }
            }
        }
    }
    for (auto& c : n.children) {
        if (c) collect_lambdas_naming(*c, params, out);
    }
}

// #2983 — the lambdas of an ALIAS TEMPLATE's type-id that name the
// alias's own template parameters (`template<class T> using L =
// decltype([] { return T{}; }());`). Every specialization of the alias
// has its own closure type ([temp.alias]/2-3), and nothing re-lowers an
// alias expansion's copy of the lambda — unlike a function or class
// template, whose instance body gets closures of its own. The one
// closure `walk` builds from the PATTERN is parked at namespace scope,
// where the alias's `T` is out of reach, so its `T` names whatever
// namespace entity is spelled that way (a `struct T` beside the
// template) or nothing; every use of `L<long>` then read that closure's
// call operator — the struct, silently. An immediately-called lambda
// whose WRITTEN return type names a parameter gets no shared closure
// (`collect_lambdas_naming`): the call's type is what the substituted
// copy's return type says (deduce_expressions.cpp `infer_type`); a DEDUCED return
// gets the type its `return` has in the substituted copy written in
// (instantiate_aliases.cpp `stamp_closureless_iife_return`).
void collect_alias_dependent_lambdas(Node& n, std::vector<Node*>& out) {
    if (n.kind == NodeKind::TemplateDecl) {
        const Node* params = nullptr;
        Node* alias = nullptr;
        for (auto& c : n.children) {
            if (!c) continue;
            if (c->kind == NodeKind::TemplateParamList) params = c.get();
            else if (c->kind == NodeKind::UsingAliasDecl) alias = c.get();
        }
        if (params && alias && alias->children.size() >= 2
            && alias->children[1]) {
            std::vector<std::string_view> names;
            for (const auto& p : params->children) {
                if (p) add_name(names, declared_name(*p));
            }
            if (!names.empty()) {
                collect_lambdas_naming(*alias->children[1], names, out);
            }
        }
    }
    for (auto& c : n.children) {
        if (c) collect_alias_dependent_lambdas(*c, out);
    }
}

// #786 — a templated variable initialised by an immediately invoked lambda
// (`template<class T> constexpr int sz = [] { return sizeof(T); }();`, or
// `static constexpr int sz = [] { … }();` in a class template). The one
// closure `walk` builds is parked at namespace scope, where `T` and the
// members of the class are out of reach. Such a lambda captures nothing
// ([expr.prim.lambda.capture]/3: there is no block scope), so calling it is
// calling a function with its parameters and its body: that function is
// declared next to the variable, as a template over the variable's own
// parameters, and the call names it.
class TemplatedInitialiserLambdas {
public:
    explicit TemplatedInitialiserLambdas(SymbolTable& st) : st_(st) {}

    void run(Node& root) { scope(root, "", /*in_class=*/false, false); }

private:
    SymbolTable& st_;
    // How many functions a variable of this path has given already: the
    // primary and the partial specialisations share a name. The name must
    // not depend on the rest of the TU, two TUs may hold the same variable.
    std::unordered_map<std::string, int> counts_;
    bool in_expansion_ = false;

    static std::string_view name_of(const Node& decl, std::size_t slot) {
        if (decl.children.size() <= slot || !decl.children[slot]) return {};
        const Node* n = decl.children[slot].get();
        if (n->kind == NodeKind::TemplateId && !n->children.empty()
            && n->children[0]) {
            n = n->children[0].get();
        }
        return n->kind == NodeKind::NameRef ? n->text : std::string_view{};
    }

    // The declarations of a namespace or class body.
    void scope(Node& body, const std::string& path, bool in_class,
               bool in_template) {
        for (std::size_t i = 0; i < body.children.size(); ++i) {
            if (!body.children[i]) continue;
            std::vector<NodePtr> made;
            declaration(*body.children[i], path, in_class, in_template,
                        nullptr, made);
            for (auto& f : made) {
                body.children.insert(
                    body.children.begin() + static_cast<std::ptrdiff_t>(i),
                    std::move(f));
                ++i;
            }
        }
    }

    void declaration(Node& d, const std::string& path, bool in_class,
                     bool in_template, const Node* params,
                     std::vector<NodePtr>& made) {
        switch (d.kind) {
        case NodeKind::NamespaceDecl:
            for (auto& c : d.children) {
                if (c && c->kind == NodeKind::NamespaceBody) {
                    scope(*c, path + "::" + std::string(d.text)
                                  + std::string(name_of(d, 0)),
                          false, false);
                }
            }
            return;
        case NodeKind::TemplateDecl: {
            if (params) return;   // a member defined out of its class
            Node* own = nullptr;
            for (auto& c : d.children) {
                if (c && c->kind == NodeKind::TemplateParamList) own = c.get();
            }
            if (!own) return;
            closure_types(d, *own, path, made);
            for (auto& c : d.children) {
                if (c && c.get() != own) {
                    declaration(*c, path, in_class,
                                in_template || !own->children.empty(), own,
                                made);
                }
            }
            return;
        }
        case NodeKind::ClassDecl:
            for (auto& c : d.children) {
                if (c && c->kind == NodeKind::ClassBody) {
                    scope(*c, path + "::" + std::string(name_of(d, 0)),
                          true, in_template);
                }
            }
            return;
        case NodeKind::DeclModifierList: {
            bool is_static = false;
            for (auto& c : d.children) {
                if (!c) continue;
                if (c->kind == NodeKind::TokenKw) {
                    is_static = is_static || c->keyword_id == KeywordId::Static;
                } else if (c->kind == NodeKind::VarDecl) {
                    if (in_template && (!in_class || is_static)) {
                        variable(*c, path, in_class, params, made);
                    }
                } else if (c->kind == NodeKind::ClassDecl) {
                    declaration(*c, path, in_class, in_template, params, made);
                }
            }
            return;
        }
        case NodeKind::VarDecl:
            if (in_template && !in_class) {
                variable(d, path, in_class, params, made);
            }
            return;
        default:
            return;
        }
    }

    // `template <class T, class C = decltype([](T a, T b) { … })>`, `template <class T> using L = decltype([](T a) { … });`:
    // the closure is of another type for each T, and nobody gives the copy of the lambda in a type a closure
    // of its own. A class template over the parameters before it stands beside the declaration.
    void closure_types(Node& d, Node& own, const std::string& path, std::vector<NodePtr>& made) {
        for (std::size_t k = 0; k < own.children.size(); ++k) {
            if (!own.children[k] || own.children[k]->kind != NodeKind::TemplateTypeParam) continue;
            for (std::size_t i = 1; i < own.children[k]->children.size(); ++i)
                if (own.children[k]->children[i])
                    closure_type(own.children[k]->children[i], own, k, declared_name(*own.children[k]), path, made);
        }
        for (auto& c : d.children)
            if (c && c->kind == NodeKind::UsingAliasDecl && c->children.size() >= 2 && c->children[1])
                closure_type(c->children[1], own, own.children.size(), name_of(*c, 0), path, made);
    }

    void closure_type(NodePtr& type, const Node& own, std::size_t before, std::string_view name,
                      const std::string& path, std::vector<NodePtr>& made) {
        if (type->kind == NodeKind::LambdaExpr) return;
        if (type->kind != NodeKind::DecltypeExpr || type->children.size() != 1 || !type->children[0]
            || type->children[0]->kind != NodeKind::LambdaExpr) {
            for (auto& c : type->children)
                if (c) closure_type(c, own, before, name, path, made);
            return;
        }
        Node& lam = *type->children[0];
        if (!captures_nothing(lam)) return;
        std::vector<std::string_view> names;
        collect_name_refs(lam, names);
        auto params = std::make_unique<Node>();
        params->kind = NodeKind::TemplateParamList;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        bool named = false;
        for (std::size_t k = 0; k < before; ++k) {
            const Node* const p = own.children[k].get();
            const std::string_view pn = p ? declared_name(*p) : std::string_view{};
            if (!p || (p->is_pack && k + 1 != before)) return;
            if (pn.empty()) continue;
            named = named || has_name(names, pn);
            params->children.push_back(deep_copy(*p));
            args->children.push_back(argument_for(*p, pn));
        }
        if (!named) return;
        const std::string_view closure = st_.intern("__lambda_of_" + std::string(name) + "_" + std::to_string(counts_[path + "::" + std::string(name)]++));
        NodePtr cls = build_closure_class(lam, closure, st_, {}, {}, /*opaque_scope=*/false);
        if (!cls) return;
        auto td = std::make_unique<Node>();
        td->kind = NodeKind::TemplateDecl;
        td->start_loc = lam.start_loc;
        td->end_loc = lam.end_loc;
        td->children.push_back(std::move(params));
        td->children.push_back(std::move(cls));
        made.push_back(std::move(td));
        type = with_arguments(closure, lam, *args);
    }

    // The argument that hands the parameter `p` on: `T`, `Ts...`.
    static NodePtr argument_for(const Node& p, std::string_view name) {
        NodePtr arg = make_name_ref(name, p);
        if (!p.is_pack) return arg;
        auto expansion = std::make_unique<Node>();
        expansion->kind = NodeKind::PackExpansion;
        expansion->children.push_back(std::move(arg));
        return expansion;
    }

    void variable(Node& vd, const std::string& path, bool in_class,
                  const Node* params, std::vector<NodePtr>& made) {
        const std::string_view name = name_of(vd, 1);
        if (name.empty()) return;
        // The template arguments of the call: the variable's parameters.
        // One without a name is named by nothing, and is left out.
        auto own = std::make_unique<Node>();
        own->kind = NodeKind::TemplateParamList;
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        if (params) {
            bool pack = false;
            for (const auto& p : params->children) {
                if (!p || pack) return;   // a pack is deduced to the last one
                const std::string_view pn = declared_name(*p);
                pack = p->is_pack;
                if (pn.empty()) continue;
                own->children.push_back(deep_copy(*p));
                args->children.push_back(argument_for(*p, pn));
            }
        }
        // `constexpr auto f = [](T x) { … };` — the closure object: the
        // function returns it, with a closure type of its own per instance.
        if (vd.children.size() >= 3 && vd.children[2]) {
            const Node* lam = ast_helpers::peel_parens(vd.children[2].get());
            if (lam->kind == NodeKind::LambdaExpr && captures_nothing(*lam)) {
                vd.children[2] = closure_from_function(*lam, path + "::" + std::string(name), name,
                                                       in_class, *own, *args, made);
                return;
            }
        }
        for (std::size_t i = 2; i < vd.children.size(); ++i) {
            if (vd.children[i]) {
                calls(*vd.children[i], path + "::" + std::string(name), name,
                      in_class, *own, *args, made);
            }
        }
    }

    // `f<T>()`, where `f` is a new function that returns the closure of `lam`.
    NodePtr closure_from_function(const Node& lam, const std::string& path, std::string_view name,
                                  bool in_class, const Node& own, const Node& args,
                                  std::vector<NodePtr>& made) {
        auto ret = std::make_unique<Node>();
        ret->kind = NodeKind::ReturnStmt;
        ret->start_loc = lam.start_loc;
        ret->end_loc = lam.end_loc;
        ret->children.push_back(deep_copy(lam));
        auto body = std::make_unique<Node>();
        body->kind = NodeKind::Block;
        body->start_loc = lam.start_loc;
        body->end_loc = lam.end_loc;
        body->children.push_back(std::move(ret));
        auto none = std::make_unique<Node>();
        none->kind = NodeKind::ParamList;
        auto call = std::make_unique<Node>();
        call->kind = NodeKind::CallExpr;
        call->start_loc = lam.start_loc;
        call->end_loc = lam.end_loc;
        auto list = std::make_unique<Node>();
        list->kind = NodeKind::ArgList;
        const std::string_view fn = next_name(path, name);
        call->children.push_back(callee(fn, lam, own, args));
        call->children.push_back(std::move(list));
        made.push_back(declare(fn, lam, make_auto_type(lam), std::move(none),
                               std::move(body), in_class, own));
        return call;
    }

    void calls(Node& n, const std::string& path, std::string_view name,
               bool in_class, const Node& own, const Node& args,
               std::vector<NodePtr>& made) {
        if (n.kind == NodeKind::LambdaExpr) return;
        for (std::size_t i = 0; i < n.children.size(); ++i) {
            if (!n.children[i]) continue;
            // `constexpr VTable vt{[](void* p) { delete static_cast<T*>(p); }};`: a clause of the
            // initialiser of a variable template, whose copy nobody gives a closure of its own.
            // One in a pack expansion is one for each element, and is left alone.
            if (!own.children.empty() && !in_expansion_ && n.kind != NodeKind::PackExpansion
                && (i > 0 || n.kind != NodeKind::CallExpr)) {
                const Node* lam = ast_helpers::peel_parens(n.children[i].get());
                if (lam->kind == NodeKind::LambdaExpr && captures_nothing(*lam)) {
                    n.children[i] = closure_from_function(*lam, path, name, in_class, own, args, made);
                    continue;
                }
            }
            if (i == 0 && n.kind == NodeKind::CallExpr) {
                Node* lam = const_cast<Node*>(
                    ast_helpers::peel_parens(n.children[0].get()));
                if (lam && lam->kind == NodeKind::LambdaExpr) {
                    if (!is_plain(*lam)) {
                        // `[](auto a) { return T(a); }(21)`: the call of the closure that such a function returns.
                        if (captures_nothing(*lam))
                            n.children[0] = closure_from_function(*lam, path, name, in_class, own, args, made);
                        continue;
                    }
                    const LambdaParts parts = inspect_lambda(*lam);
                    const std::string_view fn = next_name(path, name);
                    made.push_back(declare(
                        fn, *lam,
                        parts.explicit_ret ? deep_copy(*parts.explicit_ret)
                                           : make_auto_type(*lam),
                        deep_copy(*parts.param_list), deep_copy(*parts.body),
                        in_class, own));
                    NodePtr named = callee(fn, *lam, own, args);
                    n.children[0] = std::move(named);
                    continue;
                }
            }
            const bool outer = std::exchange(in_expansion_, in_expansion_ || n.kind == NodeKind::PackExpansion);
            calls(*n.children[i], path, name, in_class, own, args, made);
            in_expansion_ = outer;
        }
    }

    static bool captures_nothing(const Node& lam) {
        return !lam.children.empty() && lam.children[0]
            && lam.children[0]->children.empty()
            && lam.children[0]->punct_id == PunctuatorId::Invalid;
    }

    // A plain function stands for a call of `lam`.
    static bool is_plain(Node& lam) {
        const LambdaParts parts = inspect_lambda(lam);
        if (!captures_nothing(lam) || !parts.param_list || !parts.body
            || parts.tparams || parts.requires_clause || parts.noexcept_spec
            || parts.body->kind != NodeKind::Block) {
            return false;
        }
        for (const auto& p : parts.param_list->children) {
            if (!p || p->keyword_id == KeywordId::This || p->children.empty()
                || !p->children[0]
                || lambda_type_needs_closure(*p->children[0])) {
                return false;
            }
        }
        return true;
    }

    std::string_view next_name(const std::string& path, std::string_view name) {
        return st_.intern("__iife_" + std::string(name) + "_"
                          + std::to_string(counts_[path]++));
    }

    static NodePtr callee(std::string_view fn, const Node& lam, const Node& own,
                          const Node& args) {
        return own.children.empty() ? make_name_ref(fn, lam) : with_arguments(fn, lam, args);
    }

    // `name<args>`
    static NodePtr with_arguments(std::string_view fn, const Node& lam, const Node& args) {
        NodePtr name = make_name_ref(fn, lam);
        auto tid = std::make_unique<Node>();
        tid->kind = NodeKind::TemplateId;
        tid->start_loc = lam.start_loc;
        tid->end_loc = lam.end_loc;
        tid->children.push_back(std::move(name));
        tid->children.push_back(deep_copy(args));
        return tid;
    }

    // `[static] constexpr <return type> name(<parameters>) <body>`, a template
    // over `own` when it has parameters.
    static NodePtr declare(std::string_view name, const Node& lam, NodePtr ret,
                           NodePtr params, NodePtr body, bool in_class,
                           const Node& own) {
        auto fd = std::make_unique<Node>();
        fd->kind = NodeKind::FuncDef;
        fd->start_loc = lam.start_loc;
        fd->end_loc = lam.end_loc;
        fd->children.push_back(std::move(ret));
        fd->children.push_back(make_name_ref(name, lam));
        fd->children.push_back(std::move(params));
        fd->children.push_back(std::move(body));
        fd->is_noexcept = lam.is_noexcept;
        auto mods = std::make_unique<Node>();
        mods->kind = NodeKind::DeclModifierList;
        mods->start_loc = lam.start_loc;
        mods->end_loc = lam.end_loc;
        auto keyword = [&](KeywordId k) {
            auto kw = std::make_unique<Node>();
            kw->kind = NodeKind::TokenKw;
            kw->keyword_id = k;
            kw->start_loc = lam.start_loc;
            kw->end_loc = lam.start_loc;
            mods->children.push_back(std::move(kw));
        };
        if (in_class) keyword(KeywordId::Static);
        keyword(KeywordId::Constexpr);
        mods->children.push_back(std::move(fd));
        if (own.children.empty()) return mods;
        auto td = std::make_unique<Node>();
        td->kind = NodeKind::TemplateDecl;
        td->start_loc = lam.start_loc;
        td->end_loc = lam.end_loc;
        td->children.push_back(deep_copy(own));
        td->children.push_back(std::move(mods));
        return td;
    }
};

}  // namespace

// `freeze<[] { return 5; }>()`: an argument of a function template is identified by its value, and the
// value of a closure expression has no spelling. The closure gets a constant of its own,
// `constexpr __lambda_0 __lambda_0_value{};` beside its class, and the argument names it, as in
// `constexpr auto f = [] { return 5; }; freeze<f>()`. (In a template the closure is made again for each
// specialization.) `named`: the closures that need such a constant, with a place in the source.
static void name_closure_arguments(Node& n, SymbolTable& st, std::vector<std::pair<std::string_view, NodePtr>>& named) {
    if (n.kind == NodeKind::TemplateDecl) return;
    if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]) {
        Node* callee = n.children[0].get();
        if (callee->kind == NodeKind::MemberAccess && callee->children.size() == 2 && callee->children[1])
            callee = callee->children[1].get();
        if (callee->kind == NodeKind::TemplateId && callee->children.size() == 2 && callee->children[1]
            && callee->children[1]->kind == NodeKind::TemplateArgList) {
            for (NodePtr& arg : callee->children[1]->children) {
                if (!arg || arg->kind != NodeKind::LambdaExpr || arg->text.empty() || arg->children.empty()
                    || !arg->children[0] || arg->children[0]->kind != NodeKind::CaptureList
                    || !arg->children[0]->children.empty()) continue;
                const std::string_view closure = arg->text;
                NodePtr name = make_name_ref(st.intern(std::string(closure) + "_value"), *arg);
                auto made = std::make_unique<Node>();
                made->kind = NodeKind::DeclModifierList;
                auto keyword = std::make_unique<Node>();
                keyword->kind = NodeKind::TokenKw;
                keyword->keyword_id = KeywordId::Constexpr;
                auto var = std::make_unique<Node>();
                var->kind = NodeKind::VarDecl;
                auto init = std::make_unique<Node>();
                init->kind = NodeKind::InitList;
                for (Node* m : {made.get(), keyword.get(), var.get(), init.get()}) {
                    m->start_loc = arg->start_loc;
                    m->end_loc = arg->end_loc;
                    m->tu_index = arg->tu_index;
                    m->tu_order = arg->tu_order;
                }
                var->children.push_back(make_name_ref(closure, *arg));
                var->children.push_back(make_name_ref(name->text, *arg));
                var->children.push_back(std::move(init));
                made->children.push_back(std::move(keyword));
                made->children.push_back(std::move(var));
                named.emplace_back(closure, std::move(made));
                arg = std::move(name);
            }
        }
    }
    for (const NodePtr& c : n.children)
        if (c) name_closure_arguments(*c, st, named);
}

void lower_lambdas(SymbolTable& st, Node& root) {
    TemplatedInitialiserLambdas(st).run(root);
    int next_id = 0;
    std::vector<std::pair<Node*, NodePtr>> synth_classes;
    std::vector<BlockFrame> block_stack;
    std::vector<std::string_view> escaped;
    walk(root, st, next_id, /*current_ns=*/nullptr, block_stack, escaped,
         /*opaque_scope=*/false, synth_classes);
    // #2983 — withdraw the shared closure of an alias template's
    // dependent lambda (see `collect_alias_dependent_lambdas`).
    std::vector<Node*> alias_dependent;
    collect_alias_dependent_lambdas(root, alias_dependent);
    for (Node* le : alias_dependent) {
        if (le->text.empty()) continue;
        for (auto it = synth_classes.begin(); it != synth_classes.end();
             ++it) {
            const Node* cd = it->second.get();
            if (cd && !cd->children.empty() && cd->children[0]
                && cd->children[0]->text == le->text) {
                synth_classes.erase(it);
                break;
            }
        }
        le->text = {};
    }
    // Hoist each synth'd closure class to the front of its innermost
    // enclosing namespace (Root when there is none) so it dominates
    // every later use while keeping the namespace's names visible
    // from the closure body. (Order within a prefix doesn't matter —
    // the closures are independent types.)
    if (synth_classes.empty()) return;
    std::vector<std::pair<std::string_view, NodePtr>> named;
    name_closure_arguments(root, st, named);
    // Its constant stands after the class of the closure.
    const auto park = [&](Node& where, NodePtr closure) {
        const std::string_view name = closure->children.empty() || !closure->children[0]
            ? std::string_view() : closure->children[0]->text;
        for (auto& [of, constant] : named)
            if (constant && of == name) where.children.insert(where.children.begin(), std::move(constant));
        where.children.insert(where.children.begin(), std::move(closure));
    };
    // Iterate in REVERSE: each closure is inserted at the FRONT of
    // its target, so reverse iteration reconstructs the collection
    // order — the nested-default-capture expansion pass relies on
    // outermost-first order among the hoisted classes.
    for (auto it = synth_classes.rbegin(); it != synth_classes.rend();
         ++it) {
        auto& [ns, cd] = *it;
        if (!ns) {
            park(root, std::move(cd));
            continue;
        }
        // NamespaceDecl wraps its declarations in a NamespaceBody
        // child — the closure goes at the FRONT of that body. A
        // namespace without one (shouldn't happen post-parse) falls
        // back to Root parking.
        Node* body = nullptr;
        for (auto& c : ns->children) {
            if (c && c->kind == NodeKind::NamespaceBody) {
                body = c.get();
                break;
            }
        }
        if (!body) {
            park(root, std::move(cd));
            continue;
        }
        park(*body, std::move(cd));
    }
}

NodePtr wrap_call_operator(NodePtr op, const Node* tparams, const Node& le) {
    // C++23 `static` call operator (P1169): wrap operator() in a
    // DeclModifierList carrying `static` so scope-builder registers it
    // as a static member. The modifier list sits INSIDE any template
    // head — TemplateDecl(DeclModifierList(static, FuncDef)), the shape
    // the parser gives a spelled-out `template<class T> static R
    // operator()(T)` and the abbreviation pass gives `(auto) static`:
    // the scope builder stamps `static` only on the modifier list's
    // direct child, so the old DeclModifierList(static, TemplateDecl)
    // order left a generic static call operator with a `this`
    // parameter (wave d08).
    if (le.keyword_id == KeywordId::Static) {
        auto mod_list = std::make_unique<Node>();
        mod_list->kind = NodeKind::DeclModifierList;
        mod_list->start_loc = le.start_loc;
        mod_list->end_loc = le.end_loc;
        auto kw = std::make_unique<Node>();
        kw->kind = NodeKind::TokenKw;
        kw->keyword_id = KeywordId::Static;
        kw->start_loc = le.start_loc;
        kw->end_loc = le.end_loc;
        mod_list->children.push_back(std::move(kw));
        mod_list->children.push_back(std::move(op));
        op = std::move(mod_list);
    }
    if (!tparams) return op;
    auto td = std::make_unique<Node>();
    td->kind = NodeKind::TemplateDecl;
    td->start_loc = le.start_loc;
    td->end_loc = le.end_loc;
    td->children.push_back(deep_copy(*tparams));
    td->children.push_back(std::move(op));
    return td;
}
