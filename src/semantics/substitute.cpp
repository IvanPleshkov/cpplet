#include "semantics/substitute.h"

#include "parser/ast.h"
#include "semantics/ast_helpers.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/builtin_kinds.h"
#include "semantics/fold_constants.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/value_category.h"

namespace {

// c6f4b r2 — how many `decltype` operands the current `walk` is inside
// (an UNEVALUATED operand, [dcl.type.decltype]/1). Read only by the
// Function-pin carry in `walk`.
thread_local int g_unevaluated_depth = 0;
// The name an argument-less call calls, for the walk below that name.
thread_local const Node* g_argumentless_callee = nullptr;

// Is `d` all that the qualified name `name` finds, `n::gcd`? The arguments of a call add nothing to a
// qualified name ([basic.lookup.argdep]), so every copy of it calls that function.
bool is_the_only_function_of_the_name(const Node& name, const Declaration& d) {
    if (name.children.size() < 2 || d.is_template || d.is_deleted || !d.owning_scope) return false;
    const Node* const last = name.children.back().get();
    const Node* const in = name.children[name.children.size() - 2].get();
    if (!last || last->kind != NodeKind::NameRef || !in || !in->resolved_decl
        || in->resolved_decl->kind != DeclKind::Namespace
        || in->resolved_decl->introduced_scope != d.owning_scope) return false;
    const auto* const found = d.owning_scope->find_direct(last->text);
    return found && found->size() == 1 && found->front() == &d;
}

// Find the pack-name referenced inside a `PackExpansion` pattern.
// Returns the first dependent NameRef whose text is in
// `pack_mapping`. Most patterns reference a single pack (`args...`,
// `Ts*...`); patterns referencing multiple packs are legal but
// require equal lengths — for MVP we expand against the first.
const Node* find_pack_name_in_pattern(
    const Node& pattern,
    const SubstitutionPackMap& pack_mapping) {
    // Pack lookup accepts both *template* packs (which appear in
    // patterns as `is_dependent` NameRefs to a TemplateParam) and
    // *function* packs (NameRefs to a ParamDecl with `is_pack`).
    // The latter aren't flagged dependent, so we key purely on the
    // text matching a bound pack name.
    if (pattern.kind == NodeKind::NameRef
        && pack_mapping.count(pattern.text)) {
        return &pattern;
    }
    for (const auto& c : pattern.children) {
        if (const Node* found =
                find_pack_name_in_pattern(*c, pack_mapping)) {
            return found;
        }
    }
    return nullptr;
}

// The name of a member that the child `i` of `n` is or begins with, `x.a`, `x.template a<T>`, `T::a`,
// `.a = v`, where a pack has the same name. It is looked up in the class ([basic.lookup.qual]): it is not
// the pack. Null where the child is something else.
const Node* member_named_as_a_pack(const Node& n, std::size_t i, const SubstitutionPackMap& packs) {
    const bool member = (n.kind == NodeKind::MemberAccess && i == 1 && !n.is_destructor_name)
        || (n.kind == NodeKind::QualifiedName && i > 0) || (n.kind == NodeKind::DesignatedInit && i == 0);
    const Node* name = member ? n.children[i].get() : nullptr;
    if (name && name->kind == NodeKind::TemplateId && !name->children.empty()) name = name->children[0].get();
    return name && name->kind == NodeKind::NameRef && !name->is_destructor_name && packs.count(name->text) ? name : nullptr;
}

// Calls `f` with each name that the lambda `le` declares for its body, the parameters and the captures with an
// initializer: `[](auto... a) { return sizeof...(a); }` in a function with a pack `a` has its own ([basic.scope.param]).
template <class F>
void for_each_name_of_lambda(const Node& le, const F& f) {
    for (const auto& list : le.children) {
        if (!list || (list->kind != NodeKind::CaptureList && list->kind != NodeKind::ParamList)) continue;
        for (const auto& n : list->children) {
            if (!n || n->children.size() < 2) continue;
            const Node* const name = n->children[list->kind == NodeKind::CaptureList ? 0 : 1].get();
            if (name && name->kind == NodeKind::NameRef && !name->text.empty()) f(name->text);
        }
    }
}

// Gather every distinct pack name referenced in the pattern. Used
// to drive parallel-expansion of patterns like
// `static_cast<Args&&>(args)...` where Args and args are sibling
// packs of equal length and must expand together.
// A pack within a nested expansion, `ys...`, `(0 + ... + ys)` or
// `sizeof...(ys)`, is expanded by that one ([temp.variadic]/5).
void collect_pack_names_in_pattern(
    const Node& pattern,
    const SubstitutionPackMap& pack_mapping,
    std::vector<std::string_view>& out) {
    if (pattern.kind == NodeKind::NameRef
        && pack_mapping.count(pattern.text)) {
        for (std::string_view existing : out) {
            if (existing == pattern.text) return;
        }
        out.push_back(pattern.text);
        return;
    }
    if (pattern.kind == NodeKind::PackExpansion || pattern.kind == NodeKind::FoldExpr
        || pattern.kind == NodeKind::SizeofPack || (pattern.kind == NodeKind::ParamDecl && pattern.is_pack)) {
        return;
    }
    if (pattern.kind == NodeKind::LambdaExpr) {
        SubstitutionPackMap in_body = pack_mapping;
        for_each_name_of_lambda(pattern, [&](std::string_view name) { in_body.erase(name); });
        for (const auto& c : pattern.children)
            if (c) collect_pack_names_in_pattern(*c, c->kind == NodeKind::CaptureList ? pack_mapping : in_body, out);
        return;
    }
    for (std::size_t i = 0; i < pattern.children.size(); ++i) {
        const Node* const c = pattern.children[i].get();
        if (!c) continue;
        const Node* const member = member_named_as_a_pack(pattern, i, pack_mapping);
        if (!member) {
            collect_pack_names_in_pattern(*c, pack_mapping, out);
            continue;
        }
        for (const auto& argument : c->children)   // of `a<T>`
            if (argument && argument.get() != member) collect_pack_names_in_pattern(*argument, pack_mapping, out);
    }
}

// Does `n` declare a pack? The `is_pack` of a capture is its `&`.
bool declares_pack(const Node& n) {
    return n.kind == NodeKind::Capture ? n.punct_id == PunctuatorId::Ellipsis : n.is_pack;
}

// A nested member template may mention both the enclosing class pack
// and its own, still unbound pack. Partial binding cannot expand their
// lockstep pattern; materialization later supplies the combined mapping.
bool has_unbound_pack(const Node& n, const SubstitutionMap& mapping,
                      const SubstitutionPackMap& packs, bool skip_nested) {
    if (skip_nested && (n.kind == NodeKind::PackExpansion
                        || n.kind == NodeKind::FoldExpr)) return false;
    if (n.kind == NodeKind::NameRef && !mapping.count(n.text)
        && !packs.count(n.text)
        && (n.is_parameter_pack_ref || (n.resolved_decl
            && n.resolved_decl->ast_node && declares_pack(*n.resolved_decl->ast_node))))
        return true;
    for (const auto& c : n.children)
        if (c && has_unbound_pack(*c, mapping, packs, skip_nested)) return true;
    return false;
}

// Does a pattern name a pack without a value yet, outside a nested expansion?
bool names_unbound_pack(const Node& n, const SubstitutionMap& mapping, const SubstitutionPackMap& packs) {
    if (n.kind == NodeKind::PackExpansion || n.kind == NodeKind::FoldExpr || n.kind == NodeKind::SizeofPack) return false;
    if (n.kind == NodeKind::NameRef) return has_unbound_pack(n, mapping, packs, true);
    return std::any_of(n.children.begin(), n.children.end(),
                       [&](const NodePtr& c) { return c && names_unbound_pack(*c, mapping, packs); });
}

// `A` of `f(static_cast<A&&>(a)...)` in a generic lambda with a pack `a`, in a function template with a pack `A`:
// the expansion stays until `a` has elements, and nobody binds `A` then. So the name in the kept pattern has the
// elements of the pack in a list as its child. A name within an argument, `class A`, is not the pack.
void keep_elements_of_known_packs(Node& pattern, const SubstitutionPackMap& packs) {
    if (pattern.kind == NodeKind::NameRef) {
        const auto pack = packs.find(pattern.text);
        if (pack == packs.end() || !pattern.children.empty() || pattern.replaces_template_param) return;
        auto elements = std::make_unique<Node>();
        elements->kind = NodeKind::TemplateArgList;
        elements->start_loc = pattern.start_loc;
        elements->end_loc = pattern.end_loc;
        for (const Node* element : pack->second)
            if (element) elements->children.push_back(deep_copy(*element));
        pattern.children.push_back(std::move(elements));
        pattern.is_parameter_pack_ref = true;
        return;
    }
    if (pattern.kind == NodeKind::PackExpansion || pattern.kind == NodeKind::FoldExpr
        || pattern.kind == NodeKind::SizeofPack || pattern.kind == NodeKind::LambdaExpr) return;
    for (std::size_t i = 0; i < pattern.children.size(); ++i)
        if (pattern.children[i] && !member_named_as_a_pack(pattern, i, packs))
            keep_elements_of_known_packs(*pattern.children[i], packs);
}

bool keeps_elements(const Node& pattern) {
    if (pattern.kind == NodeKind::NameRef)
        return pattern.is_parameter_pack_ref && pattern.children.size() == 1 && pattern.children[0];
    if (pattern.kind == NodeKind::PackExpansion || pattern.kind == NodeKind::FoldExpr) return false;
    return std::any_of(pattern.children.begin(), pattern.children.end(),
                       [](const NodePtr& c) { return c && keeps_elements(*c); });
}

// Adds to `packs` what `keep_elements_of_known_packs` has left in the pattern.
void collect_kept_elements(const Node& pattern, SubstitutionPackMap& packs) {
    if (pattern.kind == NodeKind::NameRef) {
        if (!keeps_elements(pattern) || packs.count(pattern.text)) return;
        std::vector<const Node*>& elements = packs[pattern.text];
        for (const NodePtr& element : pattern.children[0]->children) elements.push_back(element.get());
        return;
    }
    if (pattern.kind == NodeKind::PackExpansion || pattern.kind == NodeKind::FoldExpr) return;
    for (const NodePtr& c : pattern.children)
        if (c) collect_kept_elements(*c, packs);
}

// #3043 — [basic.type.qualifier]/3, [dcl.array]/6: a cv-qualifier
// applied to an ARRAY type applies to its element type. `q` is a
// QualifiedType (const / volatile) over an ArrayType; the result is that
// array with the qualifier moved onto its element, recursively for an
// array of arrays (`const (int[2][3])` is `const int[2][3]`).
NodePtr push_cv_into_array_element(NodePtr q) {
    NodePtr arr = std::move(q->children[0]);
    q->children[0] = std::move(arr->children[0]);
    if (q->children[0]->kind == NodeKind::ArrayType
        && !q->children[0]->children.empty() && q->children[0]->children[0]) {
        q = push_cv_into_array_element(std::move(q));
    }
    arr->children[0] = std::move(q);
    return arr;
}

// `R::id` of `typename Q::template id<int>` with the class `R` for `Q`: the template that `R` or a base of it declares.
void pin_member_template_of_class(Node& path) {
    if (path.kind != NodeKind::QualifiedName || path.resolved_decl || path.children.size() != 2
        || !path.children[0] || path.children[0]->kind != NodeKind::NameRef || path.children[0]->is_dependent
        || !path.children[1] || path.children[1]->kind != NodeKind::NameRef || path.children[1]->resolved_decl) return;
    const Node* name = path.children[0].get();
    for (int hop = 0; hop < 16; ++hop) {
        const Node* const target = value_category::alias_hop_through_pin(name);
        if (!target) break;
        name = target;
    }
    const Declaration* const cls = name->kind == NodeKind::NameRef || name->kind == NodeKind::QualifiedName
        ? name->resolved_decl : nullptr;
    if (!cls || cls->kind != DeclKind::Type || cls->is_template || !cls->introduced_scope) return;
    std::vector<Declaration*> found;
    bool ambiguous = false;
    if (const auto* const own = cls->introduced_scope->find_direct(path.children[1]->text)) found = *own;
    else collect_class_base_members(cls, path.children[1]->text, found, ambiguous);
    if (found.size() == 1 && !ambiguous && found[0]->is_template
        && (found[0]->kind == DeclKind::Type || found[0]->kind == DeclKind::TypeAlias))
        path.resolved_decl = found[0];   // as the resolver pins `R::id`
}

// Walker returns a NodePtr and flips `ok` when it detects an ill-
// formed shape produced by substitution. Two detectors active:
//   - `QualifiedName` whose first child is not name-like.
//   - `PackExpansion` referencing a pack name with no binding.
NodePtr walk(const Node& subtree,
             const SubstitutionMap& mapping,
             const SubstitutionPackMap& pack_mapping,
             const InjectedClassNameMap& injected,
             const target::TargetInfo& ti,
             bool in_template_id_head,
             bool parent_is_type_shape,
             bool& ok, const Node* argument_params = nullptr);

// Type-shape AST node kinds whose children are themselves types
// (or, in the type-or-name slot variants like `VarDecl::children[0]`,
// type-or-name leaves). Used by the injected-class-name fallback to
// gate the name-based rewrite to type contexts.
bool is_type_shape_parent(NodeKind k) {
    switch (k) {
        case NodeKind::ReferenceType:
        case NodeKind::PointerType:
        case NodeKind::QualifiedType:
        case NodeKind::ArrayType:
        case NodeKind::MemberPointerType:
        case NodeKind::FunctionType:
        case NodeKind::TemplateArgList:
            return true;
        default:
            return false;
    }
}

// Walk a PackExpansion's parent children-vector slot, emitting N
// copies of the pattern with the pack-name substituted in turn.
// Returns the expanded children list; the caller splices it into
// the output. When the expansion's pattern doesn't reference a
// bound pack, returns a single deep-copy of the pattern (preserves
// the unexpanded shape for later passes).
std::vector<NodePtr> expand_pack(
    const Node& expansion,
    const SubstitutionMap& mapping,
    const SubstitutionPackMap& pack_mapping,
    const InjectedClassNameMap& injected,
             const target::TargetInfo& ti,
    bool& ok) {
    std::vector<NodePtr> out;
    if (expansion.children.empty()) return out;
    const Node& pattern = *expansion.children[0];
    if (keeps_elements(pattern)) {
        SubstitutionPackMap with_kept = pack_mapping;
        collect_kept_elements(pattern, with_kept);
        if (with_kept.size() != pack_mapping.size())
            return expand_pack(expansion, mapping, with_kept, injected, ti, ok);
    }

    // Patterns may reference more than one pack at once
    // (`static_cast<Args&&>(args)...`). They must all expand in
    // parallel with equal lengths — gather every distinct pack
    // name first, then bind each pack's i-th element on iteration i.
    std::vector<std::string_view> pack_names;
    collect_pack_names_in_pattern(pattern, pack_mapping, pack_names);
    if (pack_names.empty() || names_unbound_pack(pattern, mapping, pack_mapping)) {
        // Pack not bound — keep the original PackExpansion shape
        // (a later substitute() pass with a wider mapping may bind
        // it). So too where one pack of several is the class's and is
        // known, and another a member template's that is not:
        // `f(static_cast<U>(get<I>(t))...)`. Walk the pattern with what we have so non-pack
        // substitutions inside still take effect.
        auto kept = std::make_unique<Node>();
        kept->kind = NodeKind::PackExpansion;
        kept->start_loc = expansion.start_loc;
        kept->end_loc = expansion.end_loc;
        kept->children.push_back(walk(pattern, mapping, pack_mapping,
                                       injected, ti, /*in_template_id_head=*/false,
                                       /*parent_is_type_shape=*/false, ok));
        if (!pack_names.empty() && kept->children[0])
            keep_elements_of_known_packs(*kept->children[0], pack_mapping);
        out.push_back(std::move(kept));
        return out;
    }

    // Validate equal lengths across all packs referenced in the
    // pattern. Mismatch is an ill-formed program per [temp.variadic]/8;
    // bail out and let the caller surface the broken shape.
    std::size_t pack_size = 0;
    bool first_size = true;
    for (std::string_view pn : pack_names) {
        auto pit = pack_mapping.find(pn);
        if (pit == pack_mapping.end()) return out;
        const std::size_t sz = pit->second.size();
        if (first_size) {
            pack_size = sz;
            first_size = false;
        } else if (sz != pack_size) {
            // Ill-formed per [temp.variadic]/7. Keep the expansion
            // shape and MARK it so the lowerer reports the mismatch —
            // dropping the child silently made the whole expansion
            // disappear from the instance (#666).
            auto kept = std::make_unique<Node>();
            kept->kind = NodeKind::PackExpansion;
            kept->start_loc = expansion.start_loc;
            kept->end_loc = expansion.end_loc;
            kept->pack_length_mismatch = true;
            kept->children.push_back(deep_copy(pattern));
            out.clear();
            out.push_back(std::move(kept));
            return out;
        }
    }

    // Emit one copy of the pattern per pack position, binding ALL
    // pack names to their i-th element via a per-iter mapping.
    out.reserve(pack_size);
    for (std::size_t i = 0; i < pack_size; ++i) {
        SubstitutionMap per_iter = mapping;
        for (std::string_view pn : pack_names) {
            const auto& pack = pack_mapping.find(pn)->second;
            per_iter[pn] = pack[i];
        }
        out.push_back(walk(pattern, per_iter, pack_mapping, injected, ti,
                            /*in_template_id_head=*/false,
                            /*parent_is_type_shape=*/false, ok));
    }
    return out;
}

NodePtr walk(const Node& subtree,
             const SubstitutionMap& mapping,
             const SubstitutionPackMap& pack_mapping,
             const InjectedClassNameMap& injected,
             const target::TargetInfo& ti,
             bool in_template_id_head,
             bool parent_is_type_shape,
             bool& ok, const Node* argument_params);

// True when `child_kind` occupies the *body* slot of the function
// definition `parent_kind` (a plain Block, or a TryStmt for the
// function-try-block form).
//
// [temp.deduct]/8 scopes SFINAE to the immediate context — the
// signature. An ill-formed construct that only appears in a function
// BODY is a hard error at the point of use, never a deduction
// failure, so it must not prune the enclosing instance: a class
// template with one member that cannot substitute for this `T` still
// has a perfectly good class instance for every other member (#363).
bool is_function_body_slot(NodeKind parent_kind, NodeKind child_kind) {
    if (child_kind != NodeKind::Block
        && child_kind != NodeKind::TryStmt) {
        return false;
    }
    switch (parent_kind) {
        case NodeKind::FuncDef:
        case NodeKind::CtorDef:
        case NodeKind::DtorDef:
        case NodeKind::OutOfLineDtorDef:
            return true;
        default:
            return false;
    }
}

// Marks the names of a template argument: they are looked up where they were written, and who
// wrote them has access to what they name, the template need not ([temp.deduct.general]/8 is about
// the names of the template).
void mark_names_of_argument(Node& n) {
    if (n.kind == NodeKind::NameRef) n.replaces_template_param = true;
    if (n.kind == NodeKind::QualifiedName) {
        n.replaces_template_param = true;
        for (NodePtr& c : n.children) if (c && c->kind != NodeKind::IntegerLit) c->replaces_template_param = true;
    }
    for (NodePtr& c : n.children) if (c) mark_names_of_argument(*c);
}

// The copy of a template argument that takes a parameter's place. The
// parameter was WRITTEN there, so the argument is not one appended from
// a default (`is_default_filled_arg` is a fact about a slot of the list
// it came from, #1571): `X<T, U>` with `U` left to its default `char` is
// `X<int, char>` as written. Marks inside the argument describe its own
// template-ids and stay.
NodePtr written_copy(const Node& argument) {
    NodePtr copy = deep_copy(argument);
    if (copy) mark_names_of_argument(*copy);
    if (copy) copy->is_default_filled_arg = false;
    if (copy && copy->kind == NodeKind::IntegerLit) copy->replaces_template_param = true;
    return copy;
}

bool names_a_function_template(const Node& n) {
    const Node* const leaf = n.kind == NodeKind::QualifiedName && !n.children.empty() ? n.children.back().get() : &n;
    const Declaration* const d = leaf && leaf->resolved_decl ? leaf->resolved_decl : n.resolved_decl;
    return leaf && leaf->kind == NodeKind::NameRef && d && d->kind == DeclKind::Function && d->is_template;
}

// Local deep-copy that replaces every NameRef whose text matches
// `var_name` with a deep-copy of `replacement`. Used by the
// template-for pack-unroll path to splice the per-iteration
// element into the body BEFORE running the regular substitute
// walk — substitute's NameRef path gates on `is_dependent` which
// isn't set on the loop variable (it's not a template parameter),
// so we side-channel the replacement here.
NodePtr clone_with_namesubst(const Node& subtree,
                              std::string_view var_name,
                              const Node& replacement) {
    if (subtree.kind == NodeKind::NameRef && subtree.text == var_name) {
        return deep_copy(replacement);
    }
    auto out = std::make_unique<Node>();
    // #472 site 3. Phase-1 bindings stay pinned here (unlike `walk`'s
    // [E1] filter): this clone runs BEFORE the regular substitute walk,
    // on a body that has not changed scope, so there is nothing to
    // re-resolve against.
    copy_node_payload(*out, subtree, CopyResolvedDecl::Yes);
    out->children.reserve(subtree.children.size());
    for (const auto& c : subtree.children) {
        if (!c) {
            out->children.push_back(nullptr);
        } else {
            out->children.push_back(
                clone_with_namesubst(*c, var_name, replacement));
        }
    }
    return out;
}

// C5 / P1306 — `template for (auto x : pack...)`: when the pack
// is bound in `pack_mapping`, unroll the TemplateForStmt at
// substitute time into a Block of per-element iteration sub-
// Blocks. Each sub-Block's body has the loop variable replaced
// by the i-th pack element via `clone_with_namesubst`, then runs
// through the regular substitute walk to apply the outer mapping.
NodePtr try_unroll_template_for_pack(
        const Node& tfor,
        const SubstitutionMap& mapping,
        const SubstitutionPackMap& pack_mapping,
        const InjectedClassNameMap& injected,
             const target::TargetInfo& ti,
        bool& ok) {
    if (tfor.kind != NodeKind::TemplateForStmt) return nullptr;
    if (tfor.children.size() != 4) return nullptr;
    const Node& name_slot = *tfor.children[1];
    const Node& range = *tfor.children[2];
    const Node& body = *tfor.children[3];
    if (name_slot.kind != NodeKind::NameRef) return nullptr;
    if (range.kind != NodeKind::PackExpansion) return nullptr;
    if (range.children.empty() || !range.children[0]) return nullptr;
    const Node& pattern = *range.children[0];
    // For MVP only recognise a bare-NameRef pack pattern
    // (`args...`). Patterns like `cast<T>(args)...` defer.
    if (pattern.kind != NodeKind::NameRef) return nullptr;
    auto pack_it = pack_mapping.find(pattern.text);
    if (pack_it == pack_mapping.end()) return nullptr;

    const std::string_view var_name = name_slot.text;
    auto out_block = std::make_unique<Node>();
    out_block->kind = NodeKind::Block;
    out_block->start_loc = tfor.start_loc;
    out_block->end_loc = tfor.end_loc;
    for (const Node* elem : pack_it->second) {
        if (!elem) continue;
        // Step 1: splice the element into the body's `x` slots.
        NodePtr replaced = clone_with_namesubst(body, var_name, *elem);
        // Step 2: run the regular substitute walk so template
        // params / other packs still resolve.
        NodePtr substituted = walk(*replaced, mapping, pack_mapping,
                                     injected, ti, /*in_template_id_head=*/false,
                                     /*parent_is_type_shape=*/false, ok);
        auto iter_block = std::make_unique<Node>();
        iter_block->kind = NodeKind::Block;
        iter_block->start_loc = body.start_loc;
        iter_block->end_loc = body.end_loc;
        if (substituted->kind == NodeKind::Block) {
            for (auto& c : substituted->children) {
                if (c) iter_block->children.push_back(std::move(c));
            }
        } else {
            iter_block->children.push_back(std::move(substituted));
        }
        out_block->children.push_back(std::move(iter_block));
    }
    return out_block;
}

NodePtr copy_without_children(const Node& n) {
    auto out = std::make_unique<Node>();
    copy_node_payload(*out, n, CopyResolvedDecl::No);
    return out;
}

// The name of the element `i` of the pack `name`, which no program can spell.
std::string_view element_name(std::string_view name, std::size_t i) {
    static std::unordered_set<std::string> spelled;   // the text of a name lives as long as the tree
    return *spelled.insert(std::string(name) + '#' + std::to_string(i)).first;
}

// The pattern of the pack that the parameter `p` declares, `A&&` of `A&&... a`.
const Node* pattern_of_parameter(const Node& p) {
    if (p.kind != NodeKind::ParamDecl || p.children.empty() || !p.children[0]) return nullptr;
    const Node& type = *p.children[0];
    if (type.kind == NodeKind::PackExpansion) return type.children.empty() ? nullptr : type.children[0].get();
    return p.is_pack ? &type : nullptr;
}

// Appends to `list` a parameter for each element of the pack that `p` declares, `int a#0, char a#1` for `A... a` with
// `int, char` for `A` ([temp.variadic]/5), and maps the name to them in `named`. `names` keeps the names alive.
// False where the elements are not known.
bool expand_parameter_pack(const Node& p, Node& list, const SubstitutionMap& mapping, SubstitutionPackMap& named,
                           std::vector<NodePtr>& names, const InjectedClassNameMap& injected,
                           const target::TargetInfo& ti, bool& ok) {
    Node expansion;
    expansion.kind = NodeKind::PackExpansion;
    expansion.start_loc = p.start_loc;
    expansion.end_loc = p.end_loc;
    expansion.children.push_back(deep_copy(*pattern_of_parameter(p)));
    const Node* const name = p.children.size() > 1 && p.children[1] && p.children[1]->kind == NodeKind::NameRef
        && !p.children[1]->text.empty() ? p.children[1].get() : nullptr;
    std::vector<const Node*> elements;
    for (NodePtr& type : expand_pack(expansion, mapping, named, injected, ti, ok)) {
        if (!type || type->kind == NodeKind::PackExpansion) return false;
        NodePtr element = copy_without_children(p);
        element->is_pack = false;
        element->children.push_back(std::move(type));
        if (name) {
            NodePtr own = copy_without_children(*name);
            own->text = element_name(name->text, elements.size());
            names.push_back(deep_copy(*own));
            elements.push_back(names.back().get());
            element->children.push_back(std::move(own));
        }
        list.children.push_back(std::move(element));
    }
    if (name) named[name->text] = std::move(elements);
    return true;
}

// `requires(A... a) { f(a...); }` with `int, char` for `A` is `requires(int a#0, char a#1) { f(a#0, a#1); }`
// ([temp.variadic]/5). Null without a parameter pack, or where its elements are not known.
NodePtr walk_requires_with_packs(const Node& re, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                                 const InjectedClassNameMap& injected, const target::TargetInfo& ti, bool& ok) {
    if (re.children.size() != 2 || !re.children[0] || !re.children[1] || re.children[0]->kind != NodeKind::ParenGroup
        || re.children[0]->children.size() != 1 || !re.children[0]->children[0]
        || re.children[0]->children[0]->kind != NodeKind::ParamList) return nullptr;
    const Node& written = *re.children[0]->children[0];
    if (std::none_of(written.children.begin(), written.children.end(),
                     [&](const NodePtr& p) { return p && pattern_of_parameter(*p); })) return nullptr;
    SubstitutionPackMap named = packs;
    std::vector<NodePtr> names;
    NodePtr list = copy_without_children(written);
    for (const NodePtr& p : written.children) {
        if (!p || !pattern_of_parameter(*p))
            list->children.push_back(p ? walk(*p, mapping, named, injected, ti, false, false, ok) : nullptr);
        else if (!expand_parameter_pack(*p, *list, mapping, named, names, injected, ti, ok)) return nullptr;
    }
    NodePtr out = copy_without_children(re);
    out->children.push_back(copy_without_children(*re.children[0]));
    out->children[0]->children.push_back(std::move(list));
    out->children.push_back(walk(*re.children[1], mapping, named, injected, ti, false, false, ok));
    return out;
}

// `[&a..., ... b = f(a)](A... c) { g(b..., c...); }` with two elements in `a` and `A` is
// `[&a_0, &a_1, b#0 = f(a_0), b#1 = f(a_1)](int c#0, char c#1) { g(b#0, b#1, c#0, c#1); }`: a capture that is a
// pack expansion is one capture per element ([expr.prim.lambda.capture]/17), and so is a parameter. A name that
// the lambda declares hides a pack of the function. Null where the lambda has nothing of that.
NodePtr walk_lambda_with_packs(const Node& le, const SubstitutionMap& mapping, const SubstitutionPackMap& packs,
                               const InjectedClassNameMap& injected, const target::TargetInfo& ti, bool& ok) {
    const auto bound = [&](const Node& pattern) {
        std::vector<std::string_view> names;
        collect_pack_names_in_pattern(pattern, packs, names);
        return !names.empty() && !has_unbound_pack(pattern, mapping, packs, false);
    };
    const auto expansion_of = [&](const NodePtr& cap) -> const Node* {
        if (!cap || cap->punct_id != PunctuatorId::Ellipsis || cap->children.empty()) return nullptr;
        const Node* const last = cap->children.back().get();
        if (!last || last->kind != NodeKind::PackExpansion || last->children.empty()) return nullptr;
        std::vector<std::string_view> names;
        collect_pack_names_in_pattern(*last->children[0], packs, names);
        return names.empty() ? nullptr : last;
    };
    const auto pack_parameter = [&](const NodePtr& p) {
        const Node* const pattern = p ? pattern_of_parameter(*p) : nullptr;
        return pattern && bound(*pattern);
    };
    bool any = false;
    for (const NodePtr& list : le.children) {
        if (!list || (list->kind != NodeKind::CaptureList && list->kind != NodeKind::ParamList)) continue;
        for (const NodePtr& n : list->children)
            any = any || (list->kind == NodeKind::CaptureList ? expansion_of(n) != nullptr : pack_parameter(n));
    }
    SubstitutionMap own = mapping;
    SubstitutionPackMap named = packs;
    for_each_name_of_lambda(le, [&](std::string_view name) { any = own.erase(name) + named.erase(name) != 0 || any; });
    if (!any) return nullptr;
    std::vector<NodePtr> names;
    NodePtr out = copy_without_children(le);
    for (const NodePtr& part : le.children) {
        if (part && part->kind == NodeKind::ParamList) {
            NodePtr list = copy_without_children(*part);
            for (const NodePtr& p : part->children) {
                if (!pack_parameter(p))
                    list->children.push_back(p ? walk(*p, own, named, injected, ti, false, false, ok) : nullptr);
                else if (!expand_parameter_pack(*p, *list, own, named, names, injected, ti, ok)) return nullptr;
            }
            out->children.push_back(std::move(list));
            continue;
        }
        if (!part || part->kind != NodeKind::CaptureList) {
            out->children.push_back(part ? walk(*part, own, named, injected, ti, false, false, ok) : nullptr);
            continue;
        }
        NodePtr list = copy_without_children(*part);
        for (const NodePtr& cap : part->children) {
            const Node* const expansion = expansion_of(cap);
            if (!expansion) {
                list->children.push_back(cap ? walk(*cap, mapping, packs, injected, ti, false, false, ok) : nullptr);
                if (cap && cap->children.size() > 1 && list->children.back()->children.size() > 1)
                    list->children.back()->children[0] = deep_copy(*cap->children[0]);   // `[a = a + 1]`
                continue;
            }
            const Node* const name = cap->children.size() > 1 ? cap->children[0].get() : nullptr;
            std::vector<const Node*> elements;
            std::vector<NodePtr> values = expand_pack(*expansion, mapping, packs, injected, ti, ok);
            if (values.size() == 1 && values[0] && values[0]->kind == NodeKind::PackExpansion) return nullptr;
            for (NodePtr& value : values) {
                NodePtr element = copy_without_children(*cap);
                element->punct_id = PunctuatorId::Invalid;
                element->text = {};
                if (name) {
                    NodePtr element_own = copy_without_children(*name);
                    element_own->text = element_name(name->text, elements.size());
                    names.push_back(deep_copy(*element_own));
                    elements.push_back(names.back().get());
                    element->children.push_back(std::move(element_own));
                }
                element->children.push_back(std::move(value));
                list->children.push_back(std::move(element));
            }
            if (values.empty()) {   // It says still that the closure of the template is not this one.
                list->children.push_back(copy_without_children(*cap));
                list->children.back()->text = {};
            }
            if (name) named[name->text] = std::move(elements);
        }
        out->children.push_back(std::move(list));
    }
    return out;
}

// Does the statement `n` declare a type of the name `name`, `struct C { ... };`, `enum C { ... };`, `using C = long;`?
bool declares_local_type(const Node& n, std::string_view name) {
    const Node* const declared = n.kind == NodeKind::ClassDecl || n.kind == NodeKind::EnumDecl
        ? (n.children.empty() ? nullptr : n.children[0].get())
        : n.kind == NodeKind::UsingAliasDecl || n.kind == NodeKind::TypedefDecl ? ast_helpers::alias_name_of(n) : nullptr;
    return declared && declared->kind == NodeKind::NameRef && declared->text == name;
}

NodePtr walk(const Node& subtree,
             const SubstitutionMap& mapping,
             const SubstitutionPackMap& pack_mapping,
             const InjectedClassNameMap& injected,
             const target::TargetInfo& ti,
             bool in_template_id_head,
             bool parent_is_type_shape,
             bool& ok, const Node* argument_params) {
    if (subtree.kind == NodeKind::LambdaExpr) {
        if (NodePtr expanded = walk_lambda_with_packs(subtree, mapping, pack_mapping, injected, ti, ok)) return expanded;
    }
    if (subtree.kind == NodeKind::RequiresExpr) {
        if (NodePtr expanded = walk_requires_with_packs(subtree, mapping, pack_mapping, injected, ti, ok)) return expanded;
    }
    // [temp.variadic]/5: the fold in `f((v + ...) * v...)` takes the whole of
    // `v`, not the element that the expansion around it is at.
    if (subtree.kind == NodeKind::FoldExpr) {
        const auto keeps = [](const NodePtr& c) { return c && keeps_elements(*c); };
        if (std::any_of(subtree.children.begin(), subtree.children.end(), keeps)) {
            SubstitutionPackMap with_kept = pack_mapping;
            for (const auto& c : subtree.children)
                if (c) collect_kept_elements(*c, with_kept);
            if (with_kept.size() != pack_mapping.size())
                return walk(subtree, mapping, with_kept, injected, ti, in_template_id_head, parent_is_type_shape, ok,
                            argument_params);
        }
        std::vector<std::string_view> own;
        for (const auto& c : subtree.children)
            if (c) collect_pack_names_in_pattern(*c, pack_mapping, own);
        SubstitutionMap outside = mapping;
        for (std::string_view name : own) outside.erase(name);
        if (outside.size() != mapping.size())
            return walk(subtree, outside, pack_mapping, injected, ti, in_template_id_head, parent_is_type_shape, ok,
                        argument_params);
    }
    // C5 / P1306 — `template for (auto x : pack...)` over a bound
    // pack unrolls in place to a Block of iteration sub-Blocks.
    if (subtree.kind == NodeKind::TemplateForStmt) {
        if (NodePtr unrolled =
                try_unroll_template_for_pack(subtree, mapping,
                                              pack_mapping, injected, ti, ok)) {
            return unrolled;
        }
    }
    // NameRef substitution. Triggered when:
    //   (a) a dependent NameRef matches a key in `mapping` (the
    //       classical template-param substitution path), OR
    //   (b) a NameRef matches a key in `pack_mapping` and is also
    //       in `mapping` — this fires from inside `expand_pack`'s
    //       per-iteration binding where the pack-name has been
    //       added to `mapping`. The is_dependent gate is skipped
    //       because function-parameter packs aren't flagged
    //       dependent at scope-build time but still need expansion.
    if (subtree.kind == NodeKind::NameRef) {
        auto it = mapping.find(subtree.text);
        if (it != mapping.end() && it->second) {
            if (subtree.is_dependent || pack_mapping.count(subtree.text)) {
                return written_copy(*it->second);
            }
            // CB-211: rerouted-friend bodies. A friend declared
            // inside a class template body is moved to the
            // enclosing namespace by `scope_builder`, so name
            // lookup from inside the friend's body walks the
            // namespace scope and misses the class's template
            // params — `D` doesn't get flagged `is_dependent`.
            // Substitution would then leave the enclosing
            // template's `D` references intact in the instance.
            // Fire only when the NameRef has NO `resolved_decl`
            // pin AND it appears in a type-shape parent
            // (`Reference`, `Pointer`, `QualifiedType`, etc.) —
            // a genuine semantic use that gets caught by ordinary
            // name lookup would always have a pin by this point;
            // a bare argument-name with no pin (e.g. the `r` /
            // `c` ParamDecl name slots) sits in a Param-name
            // shape, not a type-shape, so the gate skips it.
            if (!subtree.resolved_decl && parent_is_type_shape) {
                return written_copy(*it->second);
            }
        }
        // Injected class name: when the NameRef's `resolved_decl`
        // points at a class-template's primary Declaration that's
        // currently being instantiated, splice the substituted
        // TemplateId (`Box<P>` for `Box<T>` with `T=P`). Suppressed
        // for the head slot of a TemplateId so an explicit `Box<U>`
        // reference inside the body doesn't expand to `Box<P><U>`.
        // Ctor / dtor name slots leave the NameRef's `resolved_decl`
        // unset, so they pass through unchanged.
        // #1882 — `::W` (a NameRef stamped `is_global_qualified`) is no
        // injected-class-name: only the UNQUALIFIED name is injected
        // ([temp.local]/1); the qualified one names the template, and
        // CTAD decides its arguments.
        if (!in_template_id_head && injected.synth_template_id
            && !subtree.is_global_qualified) {
            // Pinned-decl path: covers the common case where the
            // resolver bound the NameRef to either the class type
            // Decl or one of its ctor Decls.
            if (subtree.resolved_decl) {
                auto iit = injected.decls.find(subtree.resolved_decl);
                if (iit != injected.decls.end() && iit->second) {
                    return deep_copy(*iit->second);
                }
            }
            // Name-based fallback: classes with multiple ctors
            // (the common std-container shape) make the resolver
            // see a multi-candidate set and leave `resolved_decl`
            // null on bare class-name references inside the body.
            // Gate this on a type-shape parent (`Reference`,
            // `Pointer`, `QualifiedType`, `TemplateArgList`, …)
            // so VarDecl / ParamDecl name slots, member-access
            // member-names, ctor name slots, etc. don't get
            // accidentally rewritten.
            if ((!subtree.resolved_decl || injected.heads_by_name)
                && parent_is_type_shape
                && !injected.name.empty()
                && subtree.text == injected.name) {
                return deep_copy(*injected.synth_template_id);
            }
        }
    }

    auto out = std::make_unique<Node>();
    // #472 site 2. The whole scalar payload travels through
    // substitution — notably:
    //  * BuiltinType modifiers (`unsigned`, `long`, `short`, …), since
    //    losing them silently downgrades `unsigned char` to plain
    //    `char` (signed) in any cast or type slot inside a template
    //    body, breaking `char_traits<char>::lt`'s `(unsigned char)c1 <
    //    (unsigned char)c2` and similar standard unsigned-byte idioms
    //    inside instances;
    //  * the declaration markers, since dropping them makes a
    //    `= delete` member callable in instances, disables noexcept
    //    terminate semantics, and hides `= default` operators from
    //    derive_comparison_ops (issues #343, #473).
    // `resolved_decl` is the ONE exception ([E1]) — cleared here, then
    // selectively re-pinned by the policy block just below.
    copy_node_payload(*out, subtree, CopyResolvedDecl::No);
    // A requirement outside a template is evaluated as a copy too, with nothing to replace.
    if ((out->kind == NodeKind::BinaryOp || out->kind == NodeKind::UnaryOp || out->kind == NodeKind::PostfixUnaryOp
         || out->kind == NodeKind::CommaExpr) && (!mapping.empty() || !pack_mapping.empty())) out->in_instance = true;
    // Phase-1 binding for stable lookups — propagate `resolved_decl`
    // when the original binding is to a Type / Namespace / Concept /
    // TypeAlias / Enumerator declaration. Variables, functions, and
    // template params get re-resolved at the instance scope, so
    // copying their pin would re-point references at the template's
    // ParamDecl after instantiation. Concept evaluation relies on
    // this: intrinsics like `__is_base_of(B, B)` consult
    // `resolved_decl` on the substituted arg to look the class up
    // without a follow-up scope walk.
    // C-2 (docs/design/consolidation/instance-aliases.md): NO PIN
    // SURVIVES THE TEMPLATE BOUNDARY. A pin to a DEPENDENT declaration,
    // or to any declaration owned by a scope inside a template's own
    // scope chain, names something whose identity is per-instance;
    // carrying it points the post-substitution body at the PRIMARY's
    // declaration, whose target still mentions the template parameter.
    // Everything dropped here is re-resolved against the instance's own
    // grafted scopes by the ONE re-resolution at instantiate_materialize.cpp
    // (`resolve_ambiguous` + `mark_dependent_names(st, *inst->tree)`),
    // where the same name is a concrete declaration — or dependent
    // again, for a nested template, and then the rule repeats.
    //
    // This subsumes CB-75, which applied the identical reasoning to
    // exactly ONE scope, the primary's class body: `struct outer<T> {
    // struct nested { … }; };`'s `nested` Declaration is reachable from
    // the primary's class scope only, and downstream type lookup /
    // member access failed because `outer<int>`'s `nested` is a
    // different Declaration. The evidence was right; the scope was one
    // of many. A nested class's alias and a function template's
    // block-scope `using D = …` (cb74's `push_heap`) are the same shape
    // one scope deeper, and were carried until now.
    //
    // ONE predicate — does this pin stay inside its own template? — and
    // ONE switch saying which kinds are worth carrying when it does.
    const Declaration* rd = subtree.resolved_decl;
    // `ranges::end(x)` that chose an `operator()`: the copy chooses again, and what it calls is still
    // the object that the last name is.
    if (subtree.kind == NodeKind::QualifiedName && rd && rd->kind == DeclKind::Function && rd->name == "operator()"
        && !subtree.children.empty() && subtree.children.back()
        && subtree.children.back()->kind == NodeKind::NameRef && subtree.children.back()->resolved_decl
        && subtree.children.back()->resolved_decl->kind == DeclKind::Variable) {
        rd = subtree.children.back()->resolved_decl;
    }
    const bool pin_survives_boundary =
        rd && !rd->is_dependent && !scope_inside_template(rd->owning_scope);
    if (pin_survives_boundary) {
        switch (rd->kind) {
            case DeclKind::Type:
            case DeclKind::TypeAlias:
            case DeclKind::Namespace:
            case DeclKind::Concept:
            case DeclKind::Enumerator:
                out->resolved_decl = rd;
                break;
            case DeclKind::Variable:
                // Namespace-scope inline-constexpr variables —
                // customization point objects (`std::ranges::begin`,
                // `std::ranges::end`, …) live in this category. The
                // constraint evaluator dispatches CPO calls
                // structurally via the callee's `resolved_decl`, so
                // pinning it through substitute lets the substituted
                // concept body retain that handle.
                //
                // #1283 gap 4h: the old comment here claimed "local
                // variables and function parameters never reach this
                // code path with `resolved_decl` set (they're re-bound
                // at instance scope)", and restricted the carry to
                // Namespace / Global owning scopes on that basis. They
                // DO reach it, and they are re-bound at instance scope
                // only when the instance scope can SEE them — which is
                // exactly what a `decltype(i)` template argument
                // cannot rely on. `traits<alloc<decltype(i)>>` with a
                // function-local `i` splices the argument node (pin
                // intact, `deep_copy`, [E1]-exempt) into the class
                // instance; the class instance's MEMBER TEMPLATE then
                // goes through this walk to bind its own `T` / `Args`,
                // the already-concrete `decltype(i)` inside the
                // `Alloc&` parameter is copied node by node, the pin on
                // `i` is dropped here, and the instance-scope
                // re-resolution looks `i` up from inside
                // `allocator_traits<…>` where no `i` exists. The type
                // never lowers again: `(Param a (Reference ?))` in
                // `allocator_traits<allocator<int>>::construct<int,
                // int>` while the class's NON-template `allocate`
                // keeps `(Reference (Struct allocator<int>))`.
                //
                // `pin_survives_boundary` above is the whole test and
                // it is already the right one: the declaration is not
                // dependent and its owning scope is not inside ANY
                // template, so it names ONE entity for every instance
                // — the primary's own locals and parameters, the case
                // the restriction was defending against, live in a
                // scope inside the template and are refused there.
                // Re-binding such a name at the instance scope can
                // only find a DIFFERENT entity or nothing at all, so
                // carrying the pin is strictly better than dropping
                // it, at namespace, class (static data member) and
                // block scope alike.
                out->resolved_decl = rd;
                break;
            case DeclKind::Function:
                // A namespace function's name retains the ordinary-lookup
                // context when an initializer is lifted out of its class.
                // This pins the name, not the call: overload resolution
                // still ranks the definition's set plus ADL candidates.
                // Unevaluated calls have a separate deduction path; it
                // cannot yet distinguish this anchor from a selected
                // overload when ADL must participate (#2141). ADL adds
                // nothing to a call without arguments, `dv<const T&>()`.
                if ((subtree.kind == NodeKind::NameRef
                         ? g_unevaluated_depth == 0 || &subtree == g_argumentless_callee
                         : subtree.kind == NodeKind::QualifiedName
                             && (&subtree == g_argumentless_callee
                                 || (g_unevaluated_depth == 0 && is_the_only_function_of_the_name(subtree, *rd))))
                    && rd->owning_scope
                    && (rd->owning_scope->kind == ScopeKind::Namespace
                        || rd->owning_scope->kind == ScopeKind::Global)) {
                    out->resolved_decl = rd;
                }
                // `limit()`, a static member of a class that is no template, in the declaration of a member template: where
                // that is judged, the name finds nothing. No argument selects another function.
                if (subtree.kind == NodeKind::NameRef && rd->is_static_member && !rd->is_template
                    && rd->owning_scope && rd->owning_scope->kind == ScopeKind::Class) {
                    const auto* const named = rd->owning_scope->find_direct(rd->name);
                    if (named && named->size() == 1) out->resolved_decl = rd;
                }
                // c6f4b r2 — an ARGUMENT-LESS non-member call inside a
                // `decltype` operand: `declval<T&>()` in `decltype(
                // ranges::begin(declval<T&>()))`. Its callee is fixed at
                // the DEFINITION context — with no arguments ADL adds
                // nothing ([temp.dep.candidate], [basic.lookup.argdep]
                // /2), which is why `bind_zero_arg_calls_at_definition`
                // pins it there — and an instance scope cannot redo
                // that lookup: a class template outside `std` naming
                // `std::iter_difference_t<std::ranges::iterator_t<V>>`
                // got the expanded `decltype(ranges::begin(declval<
                // V&>()))` copied into its instance with the pin
                // dropped here, and re-resolution from the instance
                // could not see `std::declval` (every
                // `range_difference_t<V>` member of a view lowered
                // untyped). Carried for exactly that shape:
                // unevaluated, no arguments, a name callee (never a
                // member call), and — the predicate above — a
                // non-dependent entity owned outside every template.
                // An EVALUATED call is still re-resolved at the
                // instance, whose picker must choose and materialise
                // the specialization it calls.
                if (g_unevaluated_depth > 0
                    && subtree.kind == NodeKind::CallExpr
                    && subtree.children.size() >= 2
                    && subtree.children[0] && subtree.children[1]
                    && subtree.children[1]->kind == NodeKind::ArgList
                    && subtree.children[1]->children.empty()
                    && (subtree.children[0]->kind == NodeKind::NameRef
                        || subtree.children[0]->kind == NodeKind::TemplateId
                        || subtree.children[0]->kind
                               == NodeKind::QualifiedName)) {
                    out->resolved_decl = subtree.resolved_decl;
                }
                break;
            default:
                break;
        }
    }
    if (subtree.kind == NodeKind::CallExpr && subtree.children.size() == 2
        && subtree.children[0] && subtree.children[1]
        && subtree.children[1]->kind == NodeKind::ArgList
        && subtree.children[1]->children.empty()) {
        const Node* name = subtree.children[0].get();
        if (name->kind == NodeKind::TemplateId && !name->children.empty())
            name = name->children[0].get();
        g_argumentless_callee = name;
    }
    struct UnevaluatedDepthGuard {
        bool on;
        explicit UnevaluatedDepthGuard(bool o) : on(o) {
            if (on) ++g_unevaluated_depth;
        }
        ~UnevaluatedDepthGuard() {
            if (on) --g_unevaluated_depth;
        }
    } unevaluated_guard(subtree.kind == NodeKind::DecltypeExpr);
    out->children.reserve(subtree.children.size());
    const bool subtree_is_template_id = (subtree.kind == NodeKind::TemplateId);
    const bool subtree_is_type_shape = is_type_shape_parent(subtree.kind);
    // VarDecl / ParamDecl / FieldDecl / FuncDef / FuncDecl: the
    // first child is the type (return type for FuncDef / FuncDecl
    // — even for static class-member functions whose source body
    // says `static X make()` and the substitute pass needs to
    // rewrite the injected class name `X` to its TemplateId). The
    // rest are name / params / body etc. CB-110 — when the class
    // has user-declared ctors, the resolver leaves `NameRef X` in
    // the return slot with `resolved_decl == nullptr` (multi-
    // candidate ambiguity between the class type and its ctors),
    // and the name-based fallback at the bottom only fires under
    // `parent_is_type_shape`.
    const bool subtree_is_decl_type_slot =
        (subtree.kind == NodeKind::VarDecl
         || subtree.kind == NodeKind::ParamDecl
         || subtree.kind == NodeKind::FieldDecl
         || subtree.kind == NodeKind::FuncDef
         || subtree.kind == NodeKind::FuncDecl);
    // From a local type of the class's own name on, that name is the local type's ([basic.scope.block]).
    const InjectedClassNameMap* names = &injected;
    InjectedClassNameMap hidden;
    for (std::size_t i = 0; i < subtree.children.size(); ++i) {
        if (subtree.kind == NodeKind::Block && names == &injected && !injected.name.empty() && subtree.children[i]
            && declares_local_type(*subtree.children[i], injected.name)) {
            hidden = injected;
            hidden.name = {};
            names = &hidden;
        }
        // CB-212 / null-safety: skip tombstones in the children
        // vector. The parser-recovery path leaves nullptr slots in
        // some AST nodes (consumed-but-not-replaced spike-rule
        // children, etc.); existing walkers in other passes guard
        // against null on the entry into the loop. Without this,
        // any caller substituting a tree that has been through
        // parse-recovery (or whose subtree was assembled by a
        // mid-pipeline mutation) hits `*null` on the next line.
        if (!subtree.children[i]) {
            out->children.push_back(nullptr);
            continue;
        }
        const Node& c = *subtree.children[i];
        if (const Node* const member = member_named_as_a_pack(subtree, i, pack_mapping)) {
            SubstitutionMap single = mapping;
            SubstitutionPackMap packs = pack_mapping;
            single.erase(member->text);
            packs.erase(member->text);
            NodePtr name = walk(*member, single, packs, injected, ti, member != &c, false, ok);
            if (member != &c) {
                NodePtr id = walk(c, mapping, pack_mapping, injected, ti, false, false, ok);
                if (id && id->kind == NodeKind::TemplateId && !id->children.empty()) id->children[0] = std::move(name);
                name = std::move(id);
            }
            out->children.push_back(std::move(name));
            continue;
        }
        // The parameter list of a function TYPE (`R(*)(As...)`,
        // `R(*)(As..., ...)`): a parameter whose type is a pack
        // pattern expands into ONE ParamDecl per pack element
        // ([temp.variadic]/5), wherever the `...` sits. The parser
        // spells it two ways — `ParamDecl(PackExpansion(P))` and,
        // when the list also carries a C-style `...`, param-list's
        // `ParamDecl{is_pack}(P)` — and the generic arm below
        // expanded only a PackExpansion CHILD of the list, so the
        // first shape became ONE ParamDecl holding every element
        // (`int(*)(int, long)` read as `int(*)(int)`) and the second
        // was never expanded at all (the trailing `VariadicEllipsis`
        // is copied as is).
        if (subtree.kind == NodeKind::FunctionType
            && c.kind == NodeKind::ParamList) {
            auto pl = std::make_unique<Node>();
            copy_node_payload(*pl, c, CopyResolvedDecl::No);
            for (const auto& pc : c.children) {
                if (!pc) continue;
                const Node* pattern = nullptr;
                if (pc->kind == NodeKind::ParamDecl
                    && !pc->children.empty() && pc->children[0]) {
                    const Node& t0 = *pc->children[0];
                    if (t0.kind == NodeKind::PackExpansion
                        && !t0.children.empty() && t0.children[0]) {
                        pattern = t0.children[0].get();
                    } else if (pc->is_pack) {
                        pattern = &t0;
                    }
                }
                std::vector<std::string_view> names;
                if (pattern) {
                    collect_pack_names_in_pattern(*pattern, pack_mapping,
                                                  names);
                }
                if (names.empty()) {
                    pl->children.push_back(walk(*pc, mapping, pack_mapping,
                                                injected, ti, false, false, ok));
                    continue;
                }
                Node expansion;
                expansion.kind = NodeKind::PackExpansion;
                expansion.start_loc = pc->start_loc;
                expansion.end_loc = pc->end_loc;
                expansion.children.push_back(deep_copy(*pattern));
                for (auto& e : expand_pack(expansion, mapping, pack_mapping,
                                           injected, ti, ok)) {
                    if (e && e->kind == NodeKind::PackExpansion) {
                        // Unequal pack lengths — keep the pattern
                        // shape for the lowerer to report.
                        pl->children.push_back(walk(*pc, mapping,
                                                    pack_mapping, injected, ti,
                                                    false, false, ok));
                        break;
                    }
                    auto pd = std::make_unique<Node>();
                    pd->kind = NodeKind::ParamDecl;
                    pd->start_loc = pc->start_loc;
                    pd->end_loc = pc->end_loc;
                    pd->children.push_back(std::move(e));
                    pl->children.push_back(std::move(pd));
                }
            }
            out->children.push_back(std::move(pl));
            semantics::adjust_function_type_parameters(*out);
            continue;
        }
        // PackExpansion children expand in place: replace one
        // PackExpansion slot with N substituted pattern copies.
        if (c.kind == NodeKind::PackExpansion) {
            auto expanded = expand_pack(c, mapping, pack_mapping, injected, ti, ok);
            for (auto& e : expanded) out->children.push_back(std::move(e));
            continue;
        }
        // Suppress injected-class-name expansion in the head slot
        // of a TemplateId (`Box<…>` already names the class; we
        // must not expand the leading `Box` into another
        // TemplateId). Other children get the normal recursion.
        bool template_template_argument = false;
        if (argument_params && !argument_params->children.empty()) {
            const std::size_t last = argument_params->children.size() - 1;
            const Node* param = argument_params->children[i <= last ? i : last].get();
            template_template_argument = param
                && (i <= last || param->is_pack)
                && param->kind == NodeKind::TemplateTemplateParam;
        }
        // #1882 — nor is a QUALIFIED component (`ns::W`, the `W` after
        // the first `::`) the injected-class-name: [temp.local]/1
        // injects only the unqualified name, and `ns::W(1.5)` in
        // `W<T>`'s own member is a CTAD context whose deduced
        // `ns::W<double>` must not grow a second argument list.
        const bool child_in_id_head =
            (subtree_is_template_id && i == 0) || template_template_argument
            || (subtree.kind == NodeKind::QualifiedName && i > 0);
        // [temp.local]/1: in a template-template argument the injected
        // name denotes the template, not the current specialization.
        const Node* child_argument_params = nullptr;
        if (subtree_is_template_id && i == 1 && !out->children.empty()
            && out->children[0]) {
            const Node* head = out->children[0].get();
            if (head->kind == NodeKind::QualifiedName && !head->children.empty())
                head = head->children.back().get();
            const Declaration* decl = head ? head->resolved_decl : nullptr;
            const Node* td = decl ? decl->template_decl_node.get() : nullptr;
            if (td && !td->children.empty()) child_argument_params = td->children[0].get();
        }
        const bool child_parent_is_type_shape =
            subtree_is_type_shape
            || (subtree_is_decl_type_slot && i == 0)
            || (injected.heads_by_name && subtree.kind == NodeKind::QualifiedName && i == 0);
        // Route a function body through a throwaway `ok` so its
        // shape detectors can't SFINAE-prune the whole entity —
        // see `is_function_body_slot`.
        // The initialiser of a static data member's out-of-line
        // definition, spliced into its class by
        // merge_out_of_line_template_members.cpp, gets the same
        // throwaway: [temp.inst]/3 instantiates that definition only
        // when the member is used, so an initialiser ill-formed for
        // this instance (`T::value`, T = int) is no failure of the
        // class (the out-of-line form never pruned it before the
        // splice).
        bool body_ok = true;
        const bool deferred_slot =
            is_function_body_slot(subtree.kind, c.kind)
            || c.kind == NodeKind::NoexceptSpec // [temp.inst]: instantiate on use
            // What a constraint or a requirement makes of `T` is its value, false where it names
            // nothing ([temp.constr.atomic]/3, [expr.prim.req.general]/5), in a class too.
            || c.kind == NodeKind::RequiresClause || c.kind == NodeKind::RequiresExpr
            || subtree.kind == NodeKind::RequiresExpr
            || (subtree.kind == NodeKind::VarDecl
                && subtree.is_out_of_line_static_def && i == 2);
        bool& child_ok = deferred_slot ? body_ok : ok;
        out->children.push_back(walk(c, mapping, pack_mapping, *names, ti,
                                      child_in_id_head,
                                      child_parent_is_type_shape,
                                      child_ok, child_argument_params));
    }

    // Fold constant arithmetic NTTP arguments after substitution. A
    // dependent arg like `Box<I - 1>` becomes `Box<4 - 1>` once `I` is
    // bound; fold it to `Box<3>` so the instance is REQUESTED and keyed
    // under its real value. Without this a recursive `X<I-1>` chain
    // (`std::tuple`'s get<I>, `integer_sequence` helpers, `Sum<I-1>`)
    // never materialises its intermediate instances — `scan_for_requests`
    // and the canonical-name keying both see an unfolded `I-1` /
    // `<expr>` and collapse them.
    if (out->kind == NodeKind::TemplateId
        && out->children.size() >= 2
        && out->children[1]
        && out->children[1]->kind == NodeKind::TemplateArgList) {
        const Node* const written = subtree.kind == NodeKind::TemplateId && subtree.children.size() >= 2
            ? subtree.children[1].get() : nullptr;
        const bool one_by_one = written && written->children.size() == out->children[1]->children.size();
        for (std::size_t i = 0; i < out->children[1]->children.size(); ++i) {
            NodePtr& arg = out->children[1]->children[i];
            if (!arg) continue;
            // `S<V>` with `V` = `static_cast<int (*)(int)>(f)`, a template `f`, is `S<f>`.
            if (one_by_one && written->children[i] && written->children[i]->kind == NodeKind::NameRef
                && arg->kind == NodeKind::NamedCast && arg->children.size() == 2 && arg->children[1]
                && names_a_function_template(*arg->children[1]))
                arg = NodePtr(std::move(arg->children[1]));
            if (arg->kind != NodeKind::BinaryOp
                && arg->kind != NodeKind::UnaryOp
                && arg->kind != NodeKind::ParenExpr) {
                continue;
            }
            // `S<R>` with `R` = `(c)` names the object for `template <const int& Q>`: which
            // parameter it is for is not known here.
            if (arg->kind == NodeKind::ParenExpr && semantics::names_a_variable(*arg)) continue;
            if (NodePtr folded = semantics::fold_template_arg(*arg, ti);
                folded && folded->kind == NodeKind::IntegerLit) {
                arg = std::move(folded);
            }
        }
    }

    // #3014 — [dcl.ref]/1: cv-qualifiers applied to a reference type
    // through a template type argument are ignored, so `const T` with
    // T = `B&` is `B&`. Without this the `const T&` of a constructor
    // (`tuple(const Types&...)`) became `const B&` for T = `B&` and
    // accepted a `const B` argument it cannot bind:
    // `is_constructible_v<tuple<B&>, const B&>` was true. Done before
    // the collapse below, which then folds `B& &` to `B&`. A cv on a
    // function type is ignored as well ([dcl.fct]/7).
    if (out->kind == NodeKind::QualifiedType
        && (out->keyword_id == KeywordId::Const
            || out->keyword_id == KeywordId::Volatile)
        && out->children.size() == 1
        && out->children[0]
        && (out->children[0]->kind == NodeKind::ReferenceType
            || out->children[0]->kind == NodeKind::FunctionType)) {
        out = std::move(out->children[0]);
    }

    // #3043 — [basic.type.qualifier]/3: a cv-qualifier applied to an
    // array type through a template type argument attaches to the
    // element type, so `const C` with C = `int[4]` is `const int[4]`,
    // the very shape a declared `const int a[4]` has. Left as
    // `const (int[4])`, `const C&` deduced `T (&)[N]` by stripping the
    // `const` (the reference arm's outer-`const` peel) and asked for an
    // `int (&)[4]` no `const` array binds: `n(c)` was "call target
    // unresolved". Type identity does not move: the canonical speller
    // already spells cv on an array as its element's
    // (`apply_cv_to_spelling`).
    if (out->kind == NodeKind::QualifiedType
        && (out->keyword_id == KeywordId::Const
            || out->keyword_id == KeywordId::Volatile)
        && out->children.size() == 1
        && out->children[0]
        && out->children[0]->kind == NodeKind::ArrayType
        && !out->children[0]->children.empty()
        && out->children[0]->children[0]) {
        out = push_cv_into_array_element(std::move(out));
    }

    // Reference collapsing per [dcl.ref]/6: substituting a reference
    // type into a reference pattern (forwarding-ref deduction's
    // canonical path) yields `T& &` / `T& &&` / `T&& &` / `T&& &&`.
    // Rules:
    //   T&  &   → T&
    //   T&  &&  → T&
    //   T&& &   → T&
    //   T&& &&  → T&&
    // (any side being `&` makes the result `&`; only `&& &&` stays
    // `&&`.) Apply right after the children walk so the post-
    // substitution tree carries the collapsed shape.
    if (out->kind == NodeKind::ReferenceType
        && !out->children.empty()
        && out->children[0]
        && out->children[0]->kind == NodeKind::ReferenceType) {
        const bool outer_lv = out->punct_id == PunctuatorId::Amp;
        const bool inner_lv =
            out->children[0]->punct_id == PunctuatorId::Amp;
        // Promote the inner reference to the outer level — i.e.
        // drop our wrapping ReferenceType and adopt the inner one's
        // payload, picking the new punct per the collapse rules.
        auto inner = std::move(out->children[0]);
        inner->punct_id = (outer_lv || inner_lv)
            ? PunctuatorId::Amp
            : PunctuatorId::LogicalAnd;
        out = std::move(inner);
    }

    // `sizeof...(pack)` evaluates to the pack's size as a concrete
    // IntegerLit when the pack is bound. Leave unbound forms intact
    // for re-pass. The name is the one that was written: `f(sizeof...(v) + v...)`
    // has replaced the child by one element of `v`.
    if (out->kind == NodeKind::SizeofPack
        && !subtree.children.empty()
        && subtree.children[0]->kind == NodeKind::NameRef) {
        auto it = pack_mapping.find(subtree.children[0]->text);
        if (it != pack_mapping.end()) {
            auto lit = std::make_unique<Node>();
            lit->kind = NodeKind::IntegerLit;
            lit->int_value = static_cast<std::int64_t>(it->second.size());
            // [expr.sizeof]/6 (via [temp.variadic]): a `std::size_t` —
            // the target's `size_type`, stated exactly (T2 B2; it was
            // an `int` literal).
            semantics::stamp_int_literal_kind(*lit, ti.size_type);
            lit->start_loc = out->start_loc;
            lit->end_loc = out->end_loc;
            return lit;
        }
    }

    // `pack...[N]` selects the N-th element of a parameter pack
    // ([temp.variadic], P2662 / C++26). When the pack is bound in
    // `pack_mapping` and the index folds to an IntegerLit (the
    // index child was walked above; substituting an NTTP /
    // `sizeof...(pack)` produces an IntegerLit directly, and a
    // wider arithmetic shape like `sizeof...(Ts) - 1` folds
    // through `try_fold_constant`), replace the PackIndex node
    // with a deep-copy of the selected element. Unbound packs /
    // non-constant indices stay as a PackIndex for a later pass.
    if (out->kind == NodeKind::PackIndex
        && out->children.size() == 2
        && subtree.children[0]
        && subtree.children[0]->kind == NodeKind::NameRef
        && out->children[1]) {
        auto it = pack_mapping.find(subtree.children[0]->text);
        if (it != pack_mapping.end()) {
            std::int64_t n = -1;
            bool n_ok = false;
            if (out->children[1]->kind == NodeKind::IntegerLit) {
                n = out->children[1]->int_value;
                n_ok = true;
            } else if (NodePtr folded =
                            semantics::try_fold_constant(*out->children[1], ti);
                       folded && folded->kind == NodeKind::IntegerLit) {
                n = folded->int_value;
                n_ok = true;
            }
            if (n_ok
                && n >= 0
                && static_cast<std::size_t>(n) < it->second.size()) {
                const Node* elem = it->second[static_cast<std::size_t>(n)];
                if (elem) {
                    NodePtr picked = written_copy(*elem);
                    picked->start_loc = out->start_loc;
                    picked->end_loc = out->end_loc;
                    return picked;
                }
            }
        }
    }

    // FoldExpr expansion. With function-pack bindings in
    // `pack_mapping` (populated by materialize_one's pre-pass), we
    // can now expand `(pack op ... [op init])` into the appropriate
    // chain of BinaryOps. Layout per `int_value`:
    //   0 = unary right `(pack op ...)`        children = [pack]
    //   1 = unary left  `(... op pack)`         children = [pack]
    //   2 = binary right `(pack op ... op init)` children = [pack, init]
    //   3 = binary left  `(init op ... op pack)` children = [init, pack]
    if (out->kind == NodeKind::FoldExpr && !out->children.empty()) {
        for (const auto& c : subtree.children) {
            if (!c || !has_unbound_pack(*c, mapping, pack_mapping, true)) continue;
            for (const auto& kept : out->children)
                if (kept) keep_elements_of_known_packs(*kept, pack_mapping);
            return out;
        }
        const int form = static_cast<int>(out->int_value);
        bool is_left = (form == 1 || form == 3);
        // The pattern as it is written, each parameter is replaced once: in
        // `out`, `(__is_same(T, U) && ...)` has for `T` = `class U` the name
        // of the pack.
        const auto& written = subtree.children;
        const Node* pack_side = nullptr;
        const Node* init_side = nullptr;
        if (form == 0 || form == 1) {
            // Unary fold — single child is the pack pattern. `is_left`
            // already reflects the parser's tag.
            pack_side = written[0].get();
        } else if (out->children.size() >= 2) {
            // Binary fold — both 5-token shapes (`pack op ... op init`
            // and `init op ... op pack`) parse identically. The
            // parser tags binary-right by default; we re-check here
            // by asking which side contains a pack reference. If
            // children[1] holds the pack, it's actually a binary
            // left fold; flip `is_left` accordingly.
            // A pack within an expansion of its own does not count, `(f(a...) + ... + a)`.
            const auto unexpanded = [&](const Node& side) {
                std::vector<std::string_view> names;
                collect_pack_names_in_pattern(side, pack_mapping, names);
                return !names.empty();
            };
            const bool right_has_pack = unexpanded(*written[1]);
            const bool left_has_pack = unexpanded(*written[0])
                || (!right_has_pack && find_pack_name_in_pattern(*written[0], pack_mapping));
            if (left_has_pack) {
                pack_side = written[0].get();
                init_side = out->children[1].get();
                is_left = false;
            } else if (right_has_pack) {
                pack_side = written[1].get();
                init_side = out->children[0].get();
                is_left = true;
            }
        }

        if (pack_side) {
            // #614 — a fold pattern may reference SEVERAL packs at once
            // (`(s.add(static_cast<Xs&&>(xs)), ...)` names both the type
            // pack `Xs` and the value pack `xs`). They expand in
            // lockstep, so every one of them has to be rebound per
            // position; binding only the first left the others as bare
            // unsubstituted NameRefs, which lowered to a Placeholder.
            // Same rule `expand_pack` already applies to `...` patterns.
            std::vector<std::string_view> pack_names;
            collect_pack_names_in_pattern(*pack_side, pack_mapping, pack_names);
            if (pack_names.empty()) {
                // Every pack reference sat under a nested `...`, so the
                // fold itself has no pack to iterate. Keep the old
                // single-pack behaviour for that (ill-formed) shape
                // rather than silently leaving the FoldExpr unexpanded.
                if (const Node* pack_ref =
                        find_pack_name_in_pattern(*pack_side,
                                                   pack_mapping)) {
                    pack_names.push_back(pack_ref->text);
                }
            }
            // [temp.variadic]/8 — lockstep packs must be equally long.
            // On a mismatch fall through unexpanded rather than emit a
            // truncated chain, and MARK the node: the program is
            // ill-formed, so the lowerer reports it instead of quietly
            // emitting a Placeholder for the surviving fold (#666).
            bool lengths_ok = true;
            for (std::size_t i = 1; i < pack_names.size(); ++i) {
                if (pack_mapping.find(pack_names[i])->second.size()
                    != pack_mapping.find(pack_names[0])->second.size()) {
                    lengths_ok = false;
                    out->pack_length_mismatch = true;
                    break;
                }
            }
            if (!pack_names.empty() && lengths_ok) {
                {
                    const auto& elements =
                        pack_mapping.find(pack_names[0])->second;
                    // CB-153 — empty-pack unary fold. Per
                    // [expr.prim.fold]/3, only `&&` / `||` / `,`
                    // admit empty unary folds with respective
                    // identities `true` / `false` / `void()`.
                    // Without this branch the fold falls through
                    // unexpanded and downstream trips on the raw
                    // `FoldExpr` node. Binary empty folds are
                    // already handled by the existing code (acc
                    // starts as `init_side`'s copy).
                    if (elements.empty() && !init_side) {
                        const PunctuatorId op = out->punct_id;
                        if (op == PunctuatorId::LogicalAnd) {
                            auto lit = std::make_unique<Node>();
                            lit->kind = NodeKind::BoolLit;
                            lit->keyword_id = KeywordId::True;
                            lit->start_loc = out->start_loc;
                            lit->end_loc = out->end_loc;
                            return lit;
                        }
                        if (op == PunctuatorId::LogicalOr) {
                            auto lit = std::make_unique<Node>();
                            lit->kind = NodeKind::BoolLit;
                            lit->keyword_id = KeywordId::False;
                            lit->start_loc = out->start_loc;
                            lit->end_loc = out->end_loc;
                            return lit;
                        }
                        // `,` over empty pack yields `void()`. cpplet
                        // doesn't have a clean `void` expression
                        // representation; emit `(void)0` as the
                        // canonical placeholder.
                        if (op == PunctuatorId::Comma) {
                            auto zero = std::make_unique<Node>();
                            zero->kind = NodeKind::IntegerLit;
                            zero->int_value = 0;
                            zero->start_loc = out->start_loc;
                            zero->end_loc = out->end_loc;
                            return zero;
                        }
                        // Empty unary fold of any other operator is
                        // ill-formed — fall through and let the
                        // downstream error path surface it.
                    }
                    std::vector<NodePtr> expanded;
                    expanded.reserve(elements.size());
                    // `(0 + ... + is_same_v<U, O>)` with `O...` for `O`, in the class that `O` is a
                    // parameter of: a fold over that pack stays.
                    std::vector<bool> stays_a_fold(elements.size());
                    for (std::size_t i = 0; i < elements.size(); ++i) {
                        SubstitutionMap per_iter = mapping;
                        std::size_t packs_in_i = 0;
                        for (std::string_view pn : pack_names) {
                            const Node* element = pack_mapping.find(pn)->second[i];
                            if (element && element->kind == NodeKind::PackExpansion && !element->children.empty()) {
                                element = element->children[0].get();
                                ++packs_in_i;
                            }
                            per_iter[pn] = element;
                        }
                        if (packs_in_i != 0 && packs_in_i != pack_names.size()) return out;
                        stays_a_fold[i] = packs_in_i != 0;
                        expanded.push_back(
                            walk(*pack_side, per_iter, pack_mapping,
                                  injected, ti,
                                  /*in_template_id_head=*/false,
                                  /*parent_is_type_shape=*/false, ok));
                    }
                    const PunctuatorId op = out->punct_id;
                    // A comma fold expands to `CommaExpr` nodes, not
                    // `BinaryOp` with a Comma punct — the lowerer models
                    // the comma operator only via `CommaExpr`
                    // (evaluate-left-for-effect, yield-right). CB-220.
                    auto mk_fold = [&](NodePtr l, NodePtr r) -> NodePtr {
                        auto bop = std::make_unique<Node>();
                        bop->kind = (op == PunctuatorId::Comma)
                            ? NodeKind::CommaExpr : NodeKind::BinaryOp;
                        bop->punct_id = op;
                        bop->start_loc = out->start_loc;
                        bop->end_loc = out->end_loc;
                        bop->children.push_back(std::move(l));
                        bop->children.push_back(std::move(r));
                        return bop;
                    };
                    const auto mk_inner_fold = [&](NodePtr l, NodePtr r, int inner_form) {
                        auto fold = std::make_unique<Node>();
                        fold->kind = NodeKind::FoldExpr;
                        fold->punct_id = op;
                        fold->int_value = inner_form;
                        fold->start_loc = out->start_loc;
                        fold->end_loc = out->end_loc;
                        if (l) fold->children.push_back(std::move(l));
                        if (r) fold->children.push_back(std::move(r));
                        return fold;
                    };
                    NodePtr acc;
                    if (init_side) acc = deep_copy(*init_side);
                    if (is_left) {
                        for (std::size_t i = 0; i < expanded.size(); ++i) {
                            NodePtr& e = expanded[i];
                            if (stays_a_fold[i]) {
                                const int inner_form = acc ? 3 : 1;
                                acc = mk_inner_fold(std::move(acc), std::move(e), inner_form);
                                continue;
                            }
                            if (!acc) { acc = std::move(e); continue; }
                            acc = mk_fold(std::move(acc), std::move(e));
                        }
                    } else {
                        // Right fold — iterate elements in reverse.
                        for (std::size_t i = expanded.size(); i-- > 0;) {
                            NodePtr& e = expanded[i];
                            if (stays_a_fold[i]) {
                                const int inner_form = acc ? 2 : 0;
                                acc = mk_inner_fold(std::move(e), std::move(acc), inner_form);
                                continue;
                            }
                            if (!acc) { acc = std::move(e); continue; }
                            acc = mk_fold(std::move(e), std::move(acc));
                        }
                    }
                    if (acc) return acc;
                }
            }
        }
    }

    // #2729 — a `decltype` the pattern's `mark_dependent_names`
    // stamped type-dependent ([temp.dep.type]/10) is copied with the
    // stamp (#472); re-decide it from the substituted operand, the way
    // a substituted template-parameter name loses its flag by being
    // replaced. An alias-template target (`decltype(declval<T&>()
    // .begin())` for T = Vec) is never re-marked, so a stale stamp
    // there kept a concrete type dependent for good. An operand that
    // is dependent through a VARIABLE keeps the stamp: substitution may
    // drop or keep the pattern's pin on it, and only the instance's
    // re-mark can answer.
    if (out->kind == NodeKind::DecltypeExpr && out->is_dependent
        && !decltype_dependent_through_variable(subtree)) {
        out->is_dependent = decltype_is_type_dependent(*out);
    }

    // `__underlying_type<E>` whose argument substitution just made
    // concrete: reduce it here, so no instance body, member alias or
    // key ever carries the intrinsic past the substitution that gave
    // it its enum (fold_constants.h).
    if (const Node* arg = semantics::underlying_type_intrinsic_arg(*out)) {
        if (NodePtr u = semantics::underlying_type_for(*arg, ti)) return u;
    }

    // `int[L - 1]` with a value for `L` (#2664).
    if (out->kind == NodeKind::ArrayType) semantics::fold_array_bounds(*out, ti);

    // `x.~T()` with a reference for `T`, or an alias that may name one: ill-formed
    // ([expr.prim.id.dtor]/2). Another name after `~` stays the parameter's.
    if (subtree.kind == NodeKind::MemberAccess && subtree.is_destructor_name && out->children.size() == 2
        && out->children[1] && out->children[1]->kind == NodeKind::NameRef) {
        const auto argument = mapping.find(out->children[1]->text);
        const Node* const type = argument == mapping.end() ? nullptr : argument->second;
        const bool alias = type && (type->kind == NodeKind::NameRef || type->kind == NodeKind::QualifiedName)
            && !(type->resolved_decl && type->resolved_decl->ast_node
                 && (type->resolved_decl->ast_node->kind == NodeKind::ClassDecl
                     || type->resolved_decl->ast_node->kind == NodeKind::EnumDecl));
        if (type && (alias || type->kind == NodeKind::ReferenceType)) out->children[1] = deep_copy(*type);
    }

    // `P::num` with `P` = `typename T::period`: that `typename` is not in front of the whole name.
    if (out->kind == NodeKind::QualifiedName && !subtree.children.empty() && subtree.children[0]
        && subtree.children[0]->kind == NodeKind::NameRef && !out->children.empty()) {
        Node* const qualifier = out->children[0].get();
        for (Node* n = qualifier;
             n && (n->kind == NodeKind::QualifiedName || n->kind == NodeKind::TemplateId || n->kind == NodeKind::NameRef);
             n = n->children.empty() ? nullptr : n->children[0].get())
            n->after_typename = n == qualifier && subtree.children[0]->after_typename;
    }
    if (out->kind == NodeKind::TemplateId && !out->children.empty() && out->children[0])
        pin_member_template_of_class(*out->children[0]);
    // SFINAE detector: a QualifiedName's qualifier slots must contain
    // name-like nodes after substitution.
    if (out->kind == NodeKind::QualifiedName) {
        // `T::t` with `T = const A` names `A::t`.
        while (!out->children.empty() && out->children[0]->kind == NodeKind::QualifiedType
               && !out->children[0]->children.empty() && out->children[0]->children[0]) {
            NodePtr unqualified = std::move(out->children[0]->children[0]);
            out->children[0] = std::move(unqualified);
        }
        for (std::size_t i = 0; i < out->children.size(); ++i) {
            const Node& c = *out->children[i];
            if (i == 0) {
                // A decltype-specifier is a legal nested-name-
                // specifier prefix ([expr.prim.id.qual]/1), and it is
                // what a template argument spelled `decltype(x)`
                // substitutes into: `using Ts::operator()...;` with
                // `Ts = decltype(l1)` becomes
                // `decltype(l1)::operator()`. Rejecting it here
                // pruned the entire class instance — the
                // `overloaded{l1, l2}` idiom's `O<decltype(l1), …>`
                // never existed at all (#667).
                if (c.kind != NodeKind::NameRef
                    && c.kind != NodeKind::QualifiedName
                    && c.kind != NodeKind::TemplateId
                    && c.kind != NodeKind::DecltypeExpr) {
                    ok = false;
                }
            } else {
                // The LAST slot is the member being named, and a
                // member can be an operator — `using Ts::operator()...;`
                // substitutes to `A::operator()`, whose leaf is an
                // OperatorName. Treating that as a substitution
                // failure pruned the whole class instance (#609).
                // Intermediate slots are nested-name-specifiers and
                // stay NameRef-only.
                const bool last = i + 1 == out->children.size();
                if (c.kind != NodeKind::NameRef
                    && !(last && c.kind == NodeKind::OperatorName)) {
                    ok = false;
                }
            }
        }
    }

    return out;
}

}  // namespace

SubstitutionResult substitute(const Node& subtree,
                               const SubstitutionMap& mapping,
                               const target::TargetInfo& ti) {
    return substitute(subtree, mapping, SubstitutionPackMap{}, ti);
}

SubstitutionResult substitute(const Node& subtree,
                               const SubstitutionMap& mapping,
                               const SubstitutionPackMap& pack_mapping,
                               const target::TargetInfo& ti) {
    return substitute(subtree, mapping, pack_mapping,
                       InjectedClassNameMap{}, ti);
}

SubstitutionResult substitute(const Node& subtree,
                               const SubstitutionMap& mapping,
                               const SubstitutionPackMap& pack_mapping,
                               const InjectedClassNameMap& injected,
                               const target::TargetInfo& ti) {
    SubstitutionResult result;
    result.ok = true;
    result.tree = walk(subtree, mapping, pack_mapping, injected, ti,
                        /*in_template_id_head=*/false,
                        /*parent_is_type_shape=*/false, result.ok);
    if (subtree.kind == NodeKind::RequiresExpr) result.ok = true;   // as for one inside `subtree`
    return result;
}

namespace semantics {

// Contract in the header.
void adjust_function_type_parameters(Node& fn) {
    if (fn.kind != NodeKind::FunctionType || fn.children.size() < 2 || !fn.children[1]
        || fn.children[1]->kind != NodeKind::ParamList) return;
    for (auto& pd : fn.children[1]->children) {
        if (!pd || pd->kind != NodeKind::ParamDecl || pd->children.empty() || !pd->children[0]) continue;
        NodePtr t = std::move(pd->children[0]);
        while (t->kind == NodeKind::QualifiedType && t->children.size() == 1 && t->children[0]
               && (t->children[0]->kind == NodeKind::BuiltinType || t->children[0]->kind == NodeKind::PointerType
                   || t->children[0]->kind == NodeKind::MemberPointerType)) {
            NodePtr of = std::move(t->children[0]);
            t = std::move(of);
        }
        if ((t->kind == NodeKind::ArrayType && !t->children.empty()) || t->kind == NodeKind::FunctionType) {
            auto ptr = std::make_unique<Node>();
            ptr->kind = NodeKind::PointerType;
            ptr->start_loc = t->start_loc;
            ptr->end_loc = t->end_loc;
            NodePtr of = t->kind == NodeKind::ArrayType ? std::move(t->children[0]) : std::move(t);
            ptr->children.push_back(std::move(of));
            t = std::move(ptr);
        }
        pd->children[0] = std::move(t);
        pd->children.refresh_kind(0);
    }
}

}  // namespace semantics
