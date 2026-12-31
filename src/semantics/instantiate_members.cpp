// Instances of templates: `typename X<T>::member` (`try_reduce_qname_member`), and member classes that are
// specialized.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/instantiate_internal.h"

namespace instantiate_internal {

// `Seq<short>::It` with `It` a class or an enumeration in the one body `Seq` has: a type
// itself, there is no alias to replace.
bool names_member_class(const Node& qname) {
    const std::size_t n = qname.children.size();
    if (n < 2 || !qname.children[n - 2] || !qname.children[n - 1]
        || qname.children[n - 1]->kind != NodeKind::NameRef) return false;
    const Node& tid = *qname.children[n - 2];
    if (tid.kind != NodeKind::TemplateId || tid.children.empty() || !tid.children[0]) return false;
    const Node& head = *tid.children[0];   // `Seq` or `ns::Seq`
    const bool qualified = head.kind == NodeKind::QualifiedName;
    if (qualified ? head.children.empty() || !head.children.back() || head.children.back()->kind != NodeKind::NameRef
                  : head.kind != NodeKind::NameRef) return false;
    for (std::size_t i = 0; i + 2 < n; ++i)
        if (qname.children[i] && qname.children[i]->kind == NodeKind::TemplateId) return false;
    const Declaration* cls = head.resolved_decl || !qualified ? head.resolved_decl : head.children.back()->resolved_decl;
    if (qualified && cls && cls->owning_scope && cls->owning_scope->kind == ScopeKind::Class) return false;
    if (!cls || !cls->is_template || cls->has_specialization) return false;
    const Scope* const body = class_scope_of(*cls);
    const auto* const found = body ? body->find_direct(qname.children[n - 1]->text) : nullptr;
    return found && !found->empty()
        && std::all_of(found->begin(), found->end(), [](const Declaration* d) {
               return d && !d->is_template && d->kind == DeclKind::Type && d->ast_node
                   && (d->ast_node->kind == NodeKind::ClassDecl || d->ast_node->kind == NodeKind::EnumDecl);
           });
}

void reduce_typename_member_aliases(Node& n, SymbolTable& st) {
    for (auto& c : n.children) {
        if (!c) continue;
        reduce_typename_member_aliases(*c, st);
        if (NodePtr rep = try_reduce_qname_member(*c, st)) {
            c = std::move(rep);
        }
    }
}

namespace {

// #3138 — every explicit specialisation of a member CLASS in the TU
// (`template <> struct O<long>::I { … };`, `template <> template <>
// struct O<int>::I<char>`), read from the AST itself: the instantiator's
// `g_member_specs` is refreshed only per `instantiate_all` round, and a
// reduction can be asked before the first one. Each entry is the
// member's name and its owner's class TEMPLATE name (`O`), never the
// owner's arguments: `O2<long>` and `O2<long, int>` are one
// specialisation when `U = int` is a default, and the two sides of a
// spelling compare need not be default-filled alike. The owner name is
// empty — the entry then matches every owner — when the owner is not a
// template-id whose name is pinned to a class template (a typedef
// `OL::I`, an alias template `AO<long>::I`, a class nested deeper).
// Cached per TU root.
struct MemberClassSpec {
    std::string owner;
    std::string name;
};

}  // namespace

const Declaration* pinned_class_template(const Node& tid) {
    const Declaration* d = tid.resolved_decl;
    if (!d && !tid.children.empty() && tid.children[0]) {
        const Node& nm = *tid.children[0];
        d = nm.resolved_decl;
        if (!d && nm.kind == NodeKind::QualifiedName && !nm.children.empty()
            && nm.children.back()) {
            d = nm.children.back()->resolved_decl;
        }
    }
    if (d && d->specialization_of) d = d->specialization_of;
    if (!d || !d->ast_node || d->ast_node->kind != NodeKind::ClassDecl
        || !d->template_decl_node) {
        return nullptr;
    }
    return d;
}

namespace {
bool append_flat_parts(const Node& head, ChildList& parts);
}

// `M` of `Al<int>::M`, a class, an enumeration or a class template of the body that
// the arguments select: an entity of its own, no alias of one. Null for anything else.
const Declaration* type_of_instance(const Node& path, SymbolTable& st) {
    // `Al<int>::R<char>::M` has one template-id in front; `R<char>` of `Al<int>` is a step of its own.
    ChildList parts;
    if (path.kind == NodeKind::QualifiedName && path.children.size() > 1 && path.children[0]
        && append_flat_parts(*path.children[0], parts)) {
        for (std::size_t i = 1; i < path.children.size(); ++i) {
            if (!path.children[i]) return nullptr;
            parts.push_back(deep_copy(*path.children[i]));
        }
    }
    const ChildList& steps = parts.empty() ? path.children : parts;
    const Declaration* cls = nullptr;
    for (const auto& c : steps) {
        if (!c) return nullptr;
        const Node* id = c.get();
        for (int hop = 0; hop < 16 && !cls && id && id->kind == NodeKind::NameRef; ++hop)
            id = canonical::peel_alias_target(*id);
        if (!cls && id && id->kind == NodeKind::TemplateId) {
            const Declaration* const primary = pinned_class_template(*id);
            if (!primary) return nullptr;
            const SpecMatch m = select_specialization_for_template_id(st, *primary, *id);
            if (m.undecided || m.constraint_undecided || m.ambiguous || m.needs_enclosing) return nullptr;
            cls = m.spec ? m.spec : primary;
            continue;
        }
        const bool last = &c == &steps.back();
        if (cls && !last && c->kind == NodeKind::TemplateId && c->children[0] && c->children[0]->kind == NodeKind::NameRef) {
            const Scope* const around = class_scope_of(*cls);
            const auto* const member = around ? around->find_direct(c->children[0]->text) : nullptr;
            const Declaration* const of = member && member->size() == 1 ? member->front() : nullptr;
            if (!of || !of->is_template || !of->ast_node || of->ast_node->kind != NodeKind::ClassDecl
                || !st.specializations_of(of).empty()) return nullptr;
            cls = of;
            continue;
        }
        if (c->kind != NodeKind::NameRef) return nullptr;
        if (!cls) continue;   // a namespace in front of the template
        const Scope* const scope = class_scope_of(*cls);
        const auto* const named = scope ? scope->find_direct(c->text) : nullptr;
        if (!named || named->empty()) return nullptr;
        for (const Declaration* d : *named)
            if (!d || !d->ast_node || (d->ast_node->kind != NodeKind::ClassDecl
                                       && d->ast_node->kind != NodeKind::EnumDecl)
                || (d->is_template && !last)) return nullptr;
        cls = named->front();
        if (last) return cls;
    }
    return nullptr;
}

bool names_type_of_instance(const Node& path, SymbolTable& st) {
    return type_of_instance(path, st) != nullptr;
}

namespace {

void collect_member_class_specs(const Node& n,
                                std::vector<MemberClassSpec>& out) {
    if (n.kind == NodeKind::TemplateDecl) {
        if (n.children.size() < 2 || !n.children[0]
            || n.children[0]->kind != NodeKind::TemplateParamList
            || !n.children[0]->children.empty()) {
            return;
        }
        const Node* d = n.children[1].get();
        while (d && d->kind == NodeKind::TemplateDecl
               && d->children.size() >= 2) {
            d = d->children[1].get();
        }
        if (!d || d->kind != NodeKind::ClassDecl || d->children.empty()
            || !d->children[0]) {
            return;
        }
        const Node* name = d->children[0].get();
        if (name->kind == NodeKind::TemplateId && !name->children.empty()) {
            name = name->children[0].get();
        }
        if (!name || name->kind != NodeKind::QualifiedName
            || name->children.size() < 2) {
            return;
        }
        const Node* leaf = name->children.back().get();
        if (leaf && leaf->kind == NodeKind::TemplateId
            && !leaf->children.empty()) {
            leaf = leaf->children[0].get();
        }
        if (!leaf || leaf->kind != NodeKind::NameRef) return;
        MemberClassSpec spec;
        spec.name = std::string(leaf->text);
        const Node* owner = name->children[name->children.size() - 2].get();
        if (owner && owner->kind == NodeKind::TemplateId) {
            if (const Declaration* tmpl = pinned_class_template(*owner)) {
                spec.owner = std::string(tmpl->name);
            }
        }
        out.push_back(std::move(spec));
        return;
    }
    if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceDecl
        && n.kind != NodeKind::NamespaceBody) {
        return;
    }
    for (const auto& c : n.children) {
        if (c) collect_member_class_specs(*c, out);
    }
}

}  // namespace

// True when the TU explicitly specialises a member class `name` of ANY
// specialisation of the class template `owner` (null for a class nested
// deeper, which every such specialisation of that name matches). By
// template and name only: an explicit specialisation that could apply
// is never read past. `in_plain_class`: the class it is nested in is no
// template, so a specialisation of a template's member is another one.
bool nested_class_member_specialized(SymbolTable& st,
                                     const Declaration* owner,
                                     std::string_view name,
                                     bool in_plain_class) {
    thread_local const SymbolTable* cached_st = nullptr;
    thread_local const Node* cached_root = nullptr;
    thread_local std::size_t cached_size = 0;
    thread_local std::vector<MemberClassSpec> cached;
    const Node* root = st.tu_root();
    if (!root) return true;
    if (&st != cached_st || root != cached_root
        || root->children.size() != cached_size) {
        cached.clear();
        collect_member_class_specs(*root, cached);
        cached_st = &st;
        cached_root = root;
        cached_size = root->children.size();
    }
    for (const MemberClassSpec& spec : cached) {
        if (spec.name != name) continue;
        if (in_plain_class && !spec.owner.empty()) continue;
        if (!owner || spec.owner.empty() || spec.owner == owner->name) {
            return true;
        }
    }
    return false;
}

// Wave d13 residue — the explicit specialisation of the member class
// `name` of `primary` (`template <> struct O<long>::I { … };`) that the
// head `primary<requested…>` provably names, or null. Proven means: every
// explicit specialisation of a member class `name` in the TU is a
// non-template member of a template-id pinned to a class template, and
// exactly one of those pinned to `primary` has an owner whose argument
// list, completed with the defaults ([temp.arg]/9), spells argument by
// argument as the head's completed list does — the key speller's identity
// (`spell_with_st`, which `apply_member_specializations` also spells the
// specialisation's qualifier with). Returns whether that
// question is DECIDED: `out` is the specialisation's ClassDecl, or null
// when provably none of them is named (the member class is the
// primary's). Anything else (an owner not pinned, a member template, a
// declaration without a body, an argument that does not spell) is no
// proof — false, and the caller keeps declining.
bool explicit_member_class_spec_for(
        SymbolTable& st, const Declaration& primary, const Node& head,
        const std::vector<const Node*>& requested_args,
        std::string_view name, const Node*& out) {
    out = nullptr;
    const Node* root = st.tu_root();
    if (!root || head.children.empty() || !head.children[0]) return false;
    // #3143 — each argument is spelled against ITS PARAMETER, as the
    // instance key spells it (`spell_template_argument_for_key`): a
    // value parameter's argument by value, so the head `OE<E(2)>` and
    // the owner `OE<E::c>` of `template<> struct OE<E::c>::I` are one
    // argument list, as their instance `OE<2>` is one instance. Spelled
    // alone, the enumerator kept its written name and the cast its
    // value, and the specialisation was missed.
    const Node* params =
        (primary.template_decl_node
         && primary.template_decl_node->kind == NodeKind::TemplateDecl
         && !primary.template_decl_node->children.empty())
            ? primary.template_decl_node->children[0].get()
            : nullptr;
    auto param_at = [&](std::size_t i) -> const Node* {
        if (!params || params->kind != NodeKind::TemplateParamList
            || params->children.empty()) {
            return nullptr;
        }
        if (i < params->children.size()) return params->children[i].get();
        const Node* last = params->children.back().get();
        return (last && last->is_pack) ? last : nullptr;
    };
    auto spelled_args = [&](const Node& tid,
                            std::vector<std::string>& out) -> bool {
        NodePtr completed = complete_defaulted_template_args(tid,
                                                             st.target_info());
        const Node& full = completed ? *completed : tid;
        if (full.children.size() < 2 || !full.children[1]
            || full.children[1]->kind != NodeKind::TemplateArgList) {
            return false;
        }
        const auto& list = full.children[1]->children;
        std::size_t k = 0;
        for (const auto& a : list) {
            std::string sp;
            const std::size_t tj =
                canonical::nttp_param_type_index(param_at(k), params);
            if (!a || a->kind == NodeKind::PackExpansion
                || !spell_template_argument_for_key(
                       *a, param_at(k), sp, st,
                       tj < list.size() ? list[tj].get() : nullptr)
                || sp.empty()) {
                return false;
            }
            out.push_back(std::move(sp));
            ++k;
        }
        return true;
    };
    Node probe;
    probe.kind = NodeKind::TemplateId;
    probe.children.push_back(deep_copy(*head.children[0]));
    auto list = std::make_unique<Node>();
    list->kind = NodeKind::TemplateArgList;
    for (const Node* a : requested_args) {
        if (!a) return false;
        list->children.push_back(deep_copy(*a));
    }
    probe.children.push_back(std::move(list));
    std::vector<std::string> want;
    if (!spelled_args(probe, want)) return false;
    const Node* found = nullptr;
    bool proof = true;
    std::function<void(const Node&)> walk = [&](const Node& n) {
        if (!proof) return;
        if (n.kind == NodeKind::TemplateDecl) {
            // The same shapes `collect_member_class_specs` files: through
            // every template header to a ClassDecl named `A<…>::name`
            // (or `A<…>::name<…>`). Only the plain one — one empty
            // header over a non-template `name` with a body — is read;
            // any other declaration of a member class `name` undecides.
            const Node* d = n.children.size() >= 2 ? n.children[1].get()
                                                   : nullptr;
            int headers = 1;
            while (d && d->kind == NodeKind::TemplateDecl
                   && d->children.size() >= 2) {
                d = d->children[1].get();
                ++headers;
            }
            if (!d || d->kind != NodeKind::ClassDecl || d->children.empty()
                || !d->children[0]) {
                return;
            }
            const Node* nm = d->children[0].get();
            const bool leaf_is_tid = nm->kind == NodeKind::TemplateId;
            if (leaf_is_tid && !nm->children.empty()) {
                nm = nm->children[0].get();
            }
            if (!nm || nm->kind != NodeKind::QualifiedName
                || nm->children.size() < 2) {
                return;
            }
            const Node* leaf = nm->children.back().get();
            bool templ_leaf = leaf_is_tid;
            if (leaf && leaf->kind == NodeKind::TemplateId
                && !leaf->children.empty()) {
                leaf = leaf->children[0].get();
                templ_leaf = true;
            }
            if (!leaf || leaf->kind != NodeKind::NameRef || leaf->text != name)
                return;
            if (headers != 1 || templ_leaf || !n.children[0]
                || n.children[0]->kind != NodeKind::TemplateParamList
                || !n.children[0]->children.empty()) {
                proof = false;
                return;
            }
            const Node* owner = nm->children[nm->children.size() - 2].get();
            const Declaration* tmpl = owner && owner->kind == NodeKind::TemplateId
                ? pinned_class_template(*owner) : nullptr;
            if (!tmpl) { proof = false; return; }
            if (tmpl != &primary) return;
            bool has_body = false;
            for (const auto& c : d->children) {
                if (c && c->kind == NodeKind::ClassBody) has_body = true;
            }
            std::vector<std::string> got;
            if (!has_body || !spelled_args(*owner, got)) {
                proof = false;
                return;
            }
            if (got != want) return;
            if (found) { proof = false; return; }
            found = d;
            return;
        }
        if (n.kind != NodeKind::Root && n.kind != NodeKind::NamespaceDecl
            && n.kind != NodeKind::NamespaceBody) {
            return;
        }
        for (const auto& c : n.children) {
            if (c) walk(*c);
        }
    };
    walk(*root);
    if (!proof) return false;
    out = found;
    return true;
}

namespace {

// A member alias that names the next instance (`R<N>::type` as `typename
// R<N - 1>::type`) is followed that far; an endless chain is reported by the
// instantiation of its classes.
constexpr int kMaxMemberChain = 512;
thread_local int g_member_chain = 0;

NodePtr reduce_qname_member_as_written(const Node& qname, SymbolTable& st);

// `G<long>::template ptr<int>` that a member's type-id names, by what the
// alias template `ptr` of `G` stands for: no later step pins that head.
void expand_member_alias_templates(NodePtr& n, SymbolTable& st, int depth = 0) {
    if (!n || depth > 32) return;
    if (args_are_concrete(*n)) {
        if (NodePtr named = expand_member_alias_template(*n, st)) {
            n = std::move(named);
            // `fr<H>` of `template <class X> using fr = typename rest::template front<X>::type;`
            if (n->kind == NodeKind::QualifiedName)
                if (NodePtr type = try_reduce_qname_member(*n, st)) n = std::move(type);
            expand_member_alias_templates(n, st, depth + 1);
            return;
        }
    }
    for (auto& c : n->children) expand_member_alias_templates(c, st, depth);
}

}  // namespace

bool holds_template_id(const Node& n) {
    return n.kind == NodeKind::TemplateId
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_template_id(*c); });
}

// `Rm<decltype((b))>::type` is `B` until the arguments of `B b(3L);` are deduced.
bool holds_pending_ctad_name(const Node& n) {
    return type_is_pending_ctad_name(n)
        || std::any_of(n.children.begin(), n.children.end(), [](const NodePtr& c) { return c && holds_pending_ctad_name(*c); });
}

namespace {

NodePtr read_qname_member(const Node& qname, SymbolTable& st);

}  // namespace

// What the type of each `decltype` in `n` depends on beside its operand: where its names are looked up from.
void append_decltype_contexts(const Node& n, std::string& out) {
    if (n.kind == NodeKind::DecltypeExpr)
        out += '@' + std::to_string(reinterpret_cast<std::uintptr_t>(n.decltype_definition_scope)) + ','
            + std::to_string(n.tu_order);
    for (const auto& c : n.children)
        if (c) append_decltype_contexts(*c, out);
}

namespace {

// What `type` stands for in `G<int>::Pre<List<char>>::type`, read in the class once that is made: where a partial
// specialization of the member template has it, the text of the templates does not say it.
NodePtr member_of_made_class(const Node& qname, SymbolTable& st) {
    const Node* owner = qname.kind == NodeKind::QualifiedName && qname.children.size() == 2 ? qname.children[0].get() : nullptr;
    const Node* const leaf = owner ? qname.children[1].get() : nullptr;
    if (!owner || owner->kind != NodeKind::TemplateId || !leaf || leaf->kind != NodeKind::NameRef || !st.instance_registry()
        || !args_are_concrete(*owner)) return nullptr;
    // `Mk<1>::type::cat<Seq<0>>`: the class is known as `Seq<0>::cat<Seq<0>>`.
    NodePtr named_owner;
    if (const Node* const head = owner->children.empty() ? nullptr : owner->children[0].get();
        head && head->kind == NodeKind::QualifiedName && head->children.size() > 2 && head->children[0]
        && head->children[0]->kind == NodeKind::TemplateId) {
        named_owner = deep_copy(*owner);
        if (name_the_owner(*named_owner->children[0], st)) owner = named_owner.get();
    }
    if (!tree_is_fully_reduced(*owner, &st)) {   // `Seq<0>::cat<typename Mk<2>::type>`
        if (owner != named_owner.get()) named_owner = deep_copy(*owner);
        reduce_inferred_alias_ids(named_owner, st);
        if (!named_owner || named_owner->kind != NodeKind::TemplateId) return nullptr;
        owner = named_owner.get();
    }
    if (!tree_is_fully_reduced(*owner, &st)) return nullptr;
    const Declaration* const cls = class_decl_for_type(*owner, st, &st.root(), st.instance_registry());
    const auto* const found = cls && !cls->is_template && cls->introduced_scope ? cls->introduced_scope->find_direct(leaf->text) : nullptr;
    const Declaration* const alias = found && found->size() == 1 ? found->front() : nullptr;
    const Node* const target = alias && alias->ast_node && !alias->is_template ? ast_helpers::alias_target_of(*alias->ast_node) : nullptr;
    if (!target || !args_are_concrete(*target)) return nullptr;
    canonical::MemberExpansionGuard cycle_guard(qname);   // `using q = typename W<T>::q;` in `W<T>`
    if (cycle_guard.cycle()) return nullptr;
    NodePtr type = target->kind == NodeKind::QualifiedName ? try_reduce_qname_member(*target, st) : deep_copy(*target);
    // `using type = Id_t<typename If_t<false, Id<rest>, typename rest::template front<H>>::type>;`
    if (type && !tree_is_fully_reduced(*type)) reduce_inferred_alias_ids(type, st);
    // `Tr<int>::pointer`: the specialization that names a member may be chosen before it is known whether there is one.
    const bool named_only = type && type->kind == NodeKind::QualifiedName && holds_template_id(*type);
    return type && !named_only && tree_is_fully_reduced(*type, &st) ? std::move(type) : nullptr;
}

NodePtr read_qname_member(const Node& qname, SymbolTable& st) {
    NodePtr named;
    bool guessed = false;
    {
        const UndecidedAliasPicksApart apart;
        const long guesses = undecided_alias_pick_count();
        named = reduce_qname_member_as_written(qname, st);
        guessed = undecided_alias_pick_count() != guesses;
    }
    // What the text only guesses, the class knows.
    if (guessed || !named || (named->kind == NodeKind::QualifiedName && holds_template_id(*named)))
        if (NodePtr type = member_of_made_class(qname, st)) return type;
    if (guessed) note_undecided_alias_pick();
    expand_member_alias_templates(named, st);
    // `Id_t<List<int>>` of `using type = Id_t<rest>;` is `List<int>`: a path goes on from the class, not from the alias.
    if (named && named->kind == NodeKind::TemplateId && template_id_names_alias_template(*named) && args_are_concrete(*named))
        if (NodePtr type = try_reduce_alias_template_id(*named, st)) named = std::move(type);
    // `using type = decltype(typename rest::template front<H>{});`: likewise.
    if (named && named->kind == NodeKind::DecltypeExpr) {
        if (named->is_dependent && !decltype_dependent_through_variable(*named))
            named->is_dependent = decltype_is_type_dependent(*named, &st);   // of the operand as it is read now
        if (NodePtr type = try_reduce_decltype_arg(*named, st)) named = std::move(type);
    }
    if (NodePtr collapsed = named ? collapsed_reference_argument(*named, st) : nullptr) return collapsed;
    return named;
}

}  // namespace

NodePtr try_reduce_qname_member(const Node& qname, SymbolTable& st) {
    // The operators of <iterator> ask 200000 times about 6000 names (`__iter_value<I>::value_type`), and each time a
    // specialization is selected by its constraints. A type found stays the type until another instance is known.
    const InstanceRegistry* const registry = st.instance_registry();
    std::string key;
    if (registry && holds_template_id(qname) && args_are_concrete(qname)) {
        if (st.reduced_member_names_instances != registry->entries().size()) {
            st.reduced_member_names.clear();
            st.reduced_member_names_instances = registry->entries().size();
        }
        key = std::to_string(qname.tu_index) + (qname.is_global_qualified ? "::" : ":")
            + std::to_string(reinterpret_cast<std::uintptr_t>(current_substitution_scope()));
        append_decltype_contexts(qname, key);
        semantics::append_structural_key(qname, key);
        if (const auto known = st.reduced_member_names.find(key); known != st.reduced_member_names.end()
            && (!known->second.question || known->second.question == DecltypeAnswersKept::question())) {
            const auto& kept = known->second;
            if (!kept.question && semantics::fold_maps_checked()) check_kept_type(*kept.type, [&] { return read_qname_member(qname, st); });
            if (kept.waits) note_class_request_waited_for();
            if (kept.guesses) note_undecided_alias_pick();
            return kept.type ? deep_copy(*kept.type) : nullptr;
        }
    }
    const long cuts = cut_evaluation_count(), waits = class_requests_waited_for();
    const long guesses = undecided_alias_pick_count();
    // `typename weaker<T, typename common<Ts...>::type>::type` asks for the tail to select `weaker` and to name its
    // argument: a class without a type yet would be asked for twice at each level.
    const DecltypeAnswersKept one_question;
    NodePtr named = read_qname_member(qname, st);
    if (!key.empty() && cuts == cut_evaluation_count() && st.reduced_member_names_instances == registry->entries().size()) {
        const bool waited = waits != class_requests_waited_for(), guessed = guesses != undecided_alias_pick_count();
        const bool final = named && !waited && !guessed && tree_is_fully_reduced(*named, &st)
            && !names_member_of_decltype(*named) && !holds_pending_ctad_name(*named);
        const unsigned long question = final ? 0 : DecltypeAnswersKept::question();
        if (final || question)
            st.reduced_member_names[std::move(key)] = {named ? deep_copy(*named) : nullptr, question, waited, guessed};
    }
    return named;
}

}  // namespace instantiate_internal

const Declaration* declaration_past_namespaces(const Node& qname, SymbolTable& st,
                                               std::size_t& k) {
    // Only the first component is pinned: the later ones are looked up from there.
    Scope* const start = qname.is_global_qualified ? &st.root()
        : !qname.children.empty() && qname.children[0] && qname.children[0]->resolved_decl
            ? qname.children[0]->resolved_decl->owning_scope : nullptr;
    LookupRequest req;
    req.tu = qname.tu_index;
    req.from_scope = start;
    req.kind = LookupKind::Ordinary;
    const Declaration* named = nullptr;
    for (k = 0; k + 1 < qname.children.size(); ++k) {
        const Node* c = qname.children[k].get();
        if (!c) return nullptr;
        if (c->kind != NodeKind::NameRef) break;
        named = c->resolved_decl;
        req.path.push_back(c->text);
        if (!named && k > 0 && start) {
            const LookupResult res = lookup(st, req);
            if (res.is_ambiguous || res.candidates.size() != 1) return nullptr;
            named = res.candidates[0];
        }
        if (!named || named->kind != DeclKind::Namespace) break;
    }
    return named;
}

bool has_more_nodes_than(const Node& n, int& limit) {
    if (--limit < 0) return true;
    return std::any_of(n.children.begin(), n.children.end(), [&](const NodePtr& c) { return c && has_more_nodes_than(*c, limit); });
}

// See instantiate.h.
NodePtr path_behind_alias(const Node& qname, SymbolTable& st) {
    const Node* first = &qname;
    while ((first->kind == NodeKind::QualifiedName || first->kind == NodeKind::TemplateId)
           && !first->children.empty() && first->children[0]) {
        if (first->kind == NodeKind::TemplateId && first->children[0]->kind == NodeKind::NameRef) {
            // `Mk<1>::type::push` with `using type = Seq<0>;`, or `(Mk<1>::type)::push`.
            NodePtr path = qname.kind == NodeKind::QualifiedName ? deep_copy(qname) : nullptr;
            if (path) ast_helpers::flatten_qualified_names(*path);
            const std::size_t names = path ? path->children.size() : 0;
            return names > 2 && path->children[0]->kind == NodeKind::TemplateId && instantiate_internal::name_the_owner(*path, st)
                && path->children.size() < names ? std::move(path) : nullptr;
        }
        first = first->children[0].get();
    }
    NodePtr path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = qname.start_loc;
    path->end_loc = qname.end_loc;
    path->tu_index = qname.tu_index;
    // The names of `n`, a template-id each where it has arguments.
    const std::function<bool(const Node&)> append = [&](const Node& n) {
        if (n.kind == NodeKind::QualifiedName)
            return std::all_of(n.children.begin(), n.children.end(),
                               [&](const NodePtr& c) { return c && append(*c); });
        const Declaration* const of = n.kind == NodeKind::TemplateId && n.children.size() == 2
            && n.children[0] ? class_template_primary(*n.children[0]) : nullptr;
        // `std::map<K, V>` is one name.
        if (n.kind == NodeKind::TemplateId && n.children.size() == 2 && n.children[0]
            && n.children[0]->kind == NodeKind::QualifiedName
            && (!of || class_scope_around(of->owning_scope))) {
            if (!append(*n.children[0]) || path->children.back()->kind != NodeKind::NameRef)
                return false;
            NodePtr id = deep_copy(n);
            id->children[0] = std::move(path->children.back());
            path->children.back() = std::move(id);
            return true;
        }
        path->children.push_back(deep_copy(n));
        return n.kind == NodeKind::NameRef || n.kind == NodeKind::TemplateId;
    };
    path->is_global_qualified = qname.is_global_qualified;
    if (!append(qname)) return nullptr;
    bool behind = false;
    for (int hop = 0; hop < 16; ++hop) {
        std::size_t k = 0;
        const Declaration* d = declaration_past_namespaces(*path, st, k);
        // `W::A` for a member alias `A` of a class `W`.
        while (d && names_plain_class(*d) && k + 2 < path->children.size()
               && path->children[k + 1]->kind == NodeKind::NameRef) {
            std::vector<const Declaration*> found;
            class_declares_member(*d, path->children[++k]->text, &found);
            d = found.size() == 1 ? found[0] : nullptr;
        }
        const Node* target = d && !d->is_template && d->ast_node
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (target) target = ast_helpers::peel_cv(target);
        if (!target || (has_dependent(*target) && !args_are_concrete(*target))) break;
        // `using I = decltype(v.begin());`: the type that the expression has.
        NodePtr denoted;
        if (target->kind == NodeKind::DecltypeExpr) {
            denoted = reduce_decltype_template_arg(*target, st, d->owning_scope);
            if (!denoted) return nullptr;
            target = ast_helpers::peel_cv(denoted.get());
        } else if (target->kind == NodeKind::TemplateId) {
            // `using Z = F<C>;` with an alias template `F`.
            denoted = try_reduce_alias_template_id(*target, st);
            if (NodePtr full = denoted ? complete_defaulted_template_args(*denoted, st.target_info()) : nullptr) denoted = std::move(full);
            if (denoted) target = ast_helpers::peel_cv(denoted.get());
        }
        const NodePtr from = deep_copy(*path);
        path->children.clear();
        path->is_global_qualified =
            target->kind == NodeKind::QualifiedName && target->is_global_qualified;
        if (!append(*target)) return nullptr;
        for (std::size_t i = k + 1; i < from->children.size(); ++i) {
            if (!append(*from->children[i])) return nullptr;
            Node& name = *path->children.back();
            (name.kind == NodeKind::TemplateId ? *name.children[0] : name).resolved_decl = nullptr;
        }
        behind = true;
    }
    return behind ? std::move(path) : nullptr;
}

namespace instantiate_internal {
namespace {

// The class that `n` is pinned to, or an alias in a class like it names, where its
// members are concrete as written.
const Declaration* class_in_instance(const Node& n) {
    const Declaration* d = n.kind == NodeKind::NameRef ? n.resolved_decl : nullptr;
    for (int hop = 0; hop < 16 && d && !d->is_template && d->ast_node; ++hop) {
        const Node* const target = ast_helpers::alias_target_of(*d->ast_node);
        if (!target) break;
        for (const Scope* s = d->owning_scope; s; s = s->parent)
            if (s->kind == ScopeKind::TemplateParams) return nullptr;
        d = target->kind == NodeKind::NameRef ? target->resolved_decl : nullptr;
    }
    return d && is_concrete_nested_class(*d) ? d : nullptr;
}

// `path`, whose first component is pinned to the class `cls` of an instance.
NodePtr reduce_member_of_class_in_instance(const Node& path, const Declaration& cls,
                                           SymbolTable& st) {
    NodePtr first = std::make_unique<Node>();
    first->kind = NodeKind::QualifiedName;
    first->start_loc = path.start_loc;
    first->end_loc = path.end_loc;
    first->tu_index = path.tu_index;
    first->children.push_back(deep_copy(*path.children[0]));
    first->children.push_back(deep_copy(*path.children[1]));
    if (path.children[1]->kind != NodeKind::NameRef) return nullptr;
    // `N::I::s` for a class `I` of `N`.
    if (path.children.size() > 2) {
        std::vector<const Declaration*> found;
        if (class_declares_member(cls, path.children[1]->text, &found) == ClassMember::Yes
            && found.size() == 1 && found[0] && is_concrete_nested_class(*found[0])) {
            NodePtr in = deep_copy(path);
            in->children.erase(in->children.begin());
            in->children[0]->resolved_decl = const_cast<Declaration*>(found[0]);
            return reduce_member_of_class_in_instance(*in, *found[0], st);
        }
    }
    NodePtr named = reduce_member_in_class_body(*first, *path.children[1], &cls,
                                                /*plain_body=*/true, SubstitutionMap{},
                                                SubstitutionPackMap{}, st);
    if (!named || path.children.size() == 2) return named;
    NodePtr rest = deep_copy(path);
    rest->children.erase(rest->children.begin());
    rest->children[0] = std::move(named);
    const Declaration* next = class_in_instance(*rest->children[0]);
    return next ? reduce_member_of_class_in_instance(*rest, *next, st)
                : try_reduce_qname_member(*rest, st);
}

// #1945 — `decltype(v.begin())::value_type`, or `It::value_type` for `using It =
// decltype(…);`: the path with the class the `decltype` denotes in front. Null
// when no `decltype` is there, or it has no answer yet.
NodePtr member_of_decltype_class(const Node& qname, SymbolTable& st) {
    std::size_t k = 0;
    const Declaration* const named = declaration_past_namespaces(qname, st, k);
    if (k + 1 >= qname.children.size() || !qname.children[k]) return nullptr;
    const Node* type = qname.children[k].get();
    const Scope* at = nullptr;                      // where the operand is written
    for (int hop = 0; hop < 32 && type->kind == NodeKind::NameRef; ++hop) {
        const Declaration* d = hop == 0 ? named : type->resolved_decl;
        const Node* target = d && !d->is_template && !d->is_dependent && d->ast_node
            ? ast_helpers::alias_target_of(*d->ast_node) : nullptr;
        if (!target) return nullptr;
        type = target;
        at = d->owning_scope;
    }
    if (type->kind != NodeKind::DecltypeExpr) return nullptr;
    NodePtr answer = infer_decltype_type(*type, st, at, st.instance_registry());
    if (answer) reduce_inferred_alias_ids(answer, st);   // `Rev<iter<V>>`, as the function writes it
    if (!answer || decltype_answer_not_yet_a_value(*type, answer.get())
        || has_dependent(*answer)) return nullptr;
    const Node* cls = ast_helpers::peel_cv(answer.get());
    if (!cls || (cls->kind != NodeKind::TemplateId && cls->kind != NodeKind::QualifiedName
                 && cls->kind != NodeKind::NameRef)) return nullptr;
    NodePtr path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = qname.start_loc;
    path->end_loc = qname.end_loc;
    path->tu_index = qname.tu_index;
    if (cls->kind == NodeKind::QualifiedName) {
        path->is_global_qualified = cls->is_global_qualified;
        for (const auto& c : cls->children) {
            if (!c) return nullptr;
            path->children.push_back(deep_copy(*c));
        }
    } else {
        path->children.push_back(deep_copy(*cls));
    }
    for (std::size_t i = k + 1; i < qname.children.size(); ++i) {
        if (!qname.children[i]) return nullptr;
        path->children.push_back(deep_copy(*qname.children[i]));
    }
    return path;
}

// The parts of the path `head` is, `O<int>`, `K<char>` for `(O<int>::K)<char>`, also deeper; false for any other id.
bool append_flat_parts(const Node& head, ChildList& parts) {
    const auto is_id = [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; };
    if (head.kind != NodeKind::TemplateId || head.children.size() < 2 || !head.children[0]
        || head.children[0]->kind != NodeKind::QualifiedName || !head.children[1]
        || head.children[1]->kind != NodeKind::TemplateArgList) return false;
    const ChildList& path = head.children[0]->children;
    if (path.size() < 2 || !path.back() || path.back()->kind != NodeKind::NameRef
        || !std::all_of(path.begin(), path.end(), [](const NodePtr& c) { return c != nullptr; })
        || !std::any_of(path.begin(), path.end() - 1, is_id)) return false;
    for (std::size_t i = 0; i + 1 < path.size(); ++i)
        if (i || !append_flat_parts(*path[i], parts)) parts.push_back(deep_copy(*path[i]));
    NodePtr member = std::make_unique<Node>();
    member->kind = NodeKind::TemplateId;
    member->start_loc = head.start_loc;
    member->end_loc = head.end_loc;
    member->tu_index = head.tu_index;
    member->children.push_back(deep_copy(*path.back()));
    member->children.push_back(deep_copy(*head.children[1]));
    parts.push_back(std::move(member));
    return true;
}

// #3263 — a MEMBER TEMPLATE of a class-template specialisation as the head:
// `O<int>::K<char>::dur` parses (and `typename C::dur` substitutes for
// `C = O<int>::K<char>`) as `QualifiedName(TemplateId(QualifiedName(O<int>, K),
// <char>), dur)`, whose template name `O<int>::K` carries no pin of its own. It
// names what the flat `O<int>::K<char>::dur` names: the member of the
// specialisation `K<char>` of the member template `K` of `O<int>` ([temp.mem]/1,
// [temp.mem.class]). Returns that spelling, null for any other name.
NodePtr with_flat_member_template_head(const Node& qname) {
    const Node* const head = qname.children.size() >= 2 ? qname.children[0].get() : nullptr;
    NodePtr flat = std::make_unique<Node>();
    if (!head || std::any_of(qname.children.begin(), qname.children.end(), [](const NodePtr& c) { return !c; })
        || !append_flat_parts(*head, flat->children)) return nullptr;
    flat->kind = NodeKind::QualifiedName;
    flat->start_loc = qname.start_loc;
    flat->end_loc = qname.end_loc;
    flat->tu_index = qname.tu_index;
    for (const Node* id = head; id && id->kind == NodeKind::TemplateId && !id->children.empty() && id->children[0]
             && id->children[0]->kind == NodeKind::QualifiedName && !id->children[0]->children.empty();
         id = id->children[0]->children[0].get())
        flat->is_global_qualified = flat->is_global_qualified || id->children[0]->is_global_qualified;
    // `O<int>::K<char>::In::dur`, too.
    for (std::size_t i = 1; i < qname.children.size(); ++i) flat->children.push_back(deep_copy(*qname.children[i]));
    return flat;
}

// The type `C::leaf` for a class `C`: what the alias `leaf` names, or `C::leaf` itself where
// that is a class or an enumeration.
NodePtr member_type_of_named_class(NodePtr c, const Node& leaf, SymbolTable& st) {
    const Declaration* cls = c->resolved_decl;
    if (!cls && c->kind == NodeKind::QualifiedName && !c->children.empty() && c->children.back())
        cls = c->children.back()->resolved_decl;
    NodePtr path = std::make_unique<Node>();
    path->kind = NodeKind::QualifiedName;
    path->start_loc = leaf.start_loc;
    path->end_loc = leaf.end_loc;
    path->tu_index = leaf.tu_index;
    path->children.push_back(std::move(c));
    path->children.push_back(deep_copy(leaf));
    path->children.back()->resolved_decl = nullptr;
    ast_helpers::flatten_qualified_names(*path);
    if (NodePtr named = try_reduce_qname_member(*path, st)) return named;
    std::vector<const Declaration*> found;
    if (!cls || !names_plain_class(*cls)) return nullptr;
    class_declares_member(*cls, leaf.text, &found);
    if (found.size() != 1 || found[0]->is_template || !found[0]->ast_node
        || (found[0]->ast_node->kind != NodeKind::ClassDecl && found[0]->ast_node->kind != NodeKind::EnumDecl))
        return nullptr;
    path->children.back()->resolved_decl = const_cast<Declaration*>(found[0]);
    path->children[path->children.size() - 2]->resolved_decl = const_cast<Declaration*>(cls);
    return path;
}

NodePtr reduce_qname_member_as_written(const Node& qname, SymbolTable& st) {
    struct Level {
        Level() { ++g_member_chain; }
        ~Level() { --g_member_chain; }
    } level;
    if (g_member_chain > kMaxMemberChain) return nullptr;
    if (qname.kind != NodeKind::QualifiedName) return nullptr;
    if (qname.children.size() < 2) return nullptr;
    if (const NodePtr read = member_of_decltype_class(qname, st)) {
        const Declaration* cls = class_in_instance(*read->children[0]);
        if (NodePtr r = cls ? reduce_member_of_class_in_instance(*read, *cls, st)
                            : try_reduce_qname_member(*read, st)) return r;
    }
    // Only when the walk of nested members decides; and before the guard, which knows both
    // spellings by one name.
    if (const NodePtr flat = with_flat_member_template_head(qname))
        if (NodePtr r = try_reduce_qname_member(*flat, st)) return r;
    // `M<L>::rest::front<H>::type`, where `rest` is an alias in `M<L>`: the class that it names has `front`.
    if (qname.children.size() > 2 && qname.children[0] && qname.children[0]->kind == NodeKind::TemplateId) {
        const NodePtr path = deep_copy(qname);
        if (name_the_owner(*path, st) && path->children.size() < qname.children.size()) return try_reduce_qname_member(*path, st);
    }
    // C-5a (#1193) — the cycle cut, and the ONLY one this expansion
    // has (canonical_name.h `MemberExpansionGuard`). Both routes back
    // here close at this line: the tail recursion at the bottom of
    // this function, and a key spelling that peels through the
    // engine's instance-member leg and asks again. Keyed on the
    // IDENTITY of `Head::member` — the head template's Declaration,
    // the shape of its arguments, the member name — because every turn
    // hands back a fresh tree, because the arguments are what tells a
    // 12-deep chain from a cycle, and because two same-named heads in
    // two namespaces must not share one expansion. Answering nullptr
    // leaves the key on the alias-vocabulary spelling, which is what
    // it was before C-5a.
    canonical::MemberExpansionGuard cycle_guard(qname);
    if (cycle_guard.cycle()) return nullptr;
    // `N::s` in a member of the instance that has the class `N`, or in the function
    // that declares it.
    if (const Declaration* cls = qname.children[0] ? class_in_instance(*qname.children[0]) : nullptr;
        cls && !names_plain_class(*cls))
        if (NodePtr r = reduce_member_of_class_in_instance(qname, *cls, st)) return r;
    if (const NodePtr path = path_behind_alias(qname, st)) {
        if (NodePtr r = try_reduce_qname_member(*path, st)) return r;
        // Where the member class has an explicit specialisation, that alone decides (wave d13).
        const Node& first = *path->children[0];
        const Declaration* const of =
            first.kind == NodeKind::TemplateId ? pinned_class_template(first) : nullptr;
        if (of && path->children.size() > 2 && path->children[1]->kind == NodeKind::NameRef
            && nested_class_member_specialized(st, of, path->children[1]->text)) return nullptr;
    }
    // A flat chain such as Traits<T>::value_type::first_type must
    // reduce the type-producing prefix before looking up the final
    // member. Its unpinned middle NameRef is not a namespace path.
    if (qname.children.size() > 2) {
        bool has_template_prefix = false;
        for (std::size_t i = 0; i + 1 < qname.children.size(); ++i)
            if (qname.children[i] && qname.children[i]->kind == NodeKind::TemplateId)
                has_template_prefix = true;
        if (has_template_prefix) {
            NodePtr prefix = deep_copy(qname);
            prefix->children.pop_back();
            prefix->resolved_decl = nullptr;
            NodePtr reduced;
            if (prefix->children.back() && prefix->children.back()->kind == NodeKind::TemplateId
                && prefix->children.back()->children.size() == 2
                && prefix->children.back()->children[0]
                && prefix->children.back()->children[0]->kind == NodeKind::NameRef) {
                // `at<P>::rt<long>` is a template-id with a qualified head.
                NodePtr id = std::move(prefix->children.back());
                prefix->children.back() = std::move(id->children[0]);
                id->children[0] = std::move(prefix);
                if (member_alias_template_of_class_template(*id, st))
                    reduced = try_reduce_alias_template_id(*id, st);
            } else {
                reduced = try_reduce_qname_member(*prefix, st);
            }
            if (reduced) {
                NodePtr joined = std::make_unique<Node>();
                joined->kind = NodeKind::QualifiedName;
                joined->start_loc = qname.start_loc;
                joined->end_loc = qname.end_loc;
                joined->tu_index = qname.tu_index;
                joined->children.push_back(std::move(reduced));
                joined->children.push_back(deep_copy(*qname.children.back()));
                if (NodePtr result = try_reduce_qname_member(*joined, st)) return result;
            }
        }
    }
    const Node* head_p = qname.children[qname.children.size() - 2].get();
    const Node& leaf = *qname.children.back();
    // #1622 — a QUALIFIED head spliced in whole: `typename C::dur` with
    // `C = O<long>::I` substitutes to `QualifiedName(O<long>::I, dur)`,
    // whose head is itself a QualifiedName that no arm below reads, so
    // the default argument kept the spelling `O<long int>::I::dur` and
    // `TP<O<long>::I>` filed a decoy beside `TP<O<long>::I, long>`. It
    // names the member the flat `O<long>::I::dur` names; read it so
    // (#3138's nested-class arm). Only a head that hangs off a
    // template-id — a qualified CLASS name (`ns::Clk2::dur`) keeps its
    // pinned-node route (c6f1p). `typename C::M::dur` is
    // `QualifiedName(O<long>::I, M, dur)`.
    if (const Node* const front = qname.children[0].get();
        front && front->kind == NodeKind::QualifiedName
        && front->children.size() >= 2 && front->children.back()
        && front->children.back()->kind == NodeKind::NameRef
        && std::any_of(front->children.begin(), front->children.end(),
                       [](const NodePtr& c) {
                           return c && c->kind == NodeKind::TemplateId;
                       })) {
        NodePtr flat = std::make_unique<Node>();
        flat->kind = NodeKind::QualifiedName;
        flat->start_loc = qname.start_loc;
        flat->end_loc = qname.end_loc;
        flat->tu_index = qname.tu_index;
        flat->is_global_qualified = front->is_global_qualified;
        for (const ChildList* const part : {&front->children, &qname.children}) {
            for (const auto& c : *part) {
                if (!c) return nullptr;
                if (c.get() != front) flat->children.push_back(deep_copy(*c));
            }
        }
        return try_reduce_qname_member(*flat, st);
    }
    // #3138 — `O<int>::I::type`: the head is a class NESTED (at any
    // depth, through plain names) in a class-template specialisation.
    // The flat-chain step above cannot help — `O<int>::I` names a
    // class, not an alias — and every arm below wants the head to be
    // the template-id. Reduce through the template-id's mapping (its
    // primary's or its selected specialisation's) and read the member
    // in the nested class's body, which is what that specialisation's
    // `I` is ([temp.mem.class], [temp.inst]/3).
    std::vector<std::string_view> nested_path;
    // #3263 — per step of `nested_path`, the TemplateId of a MEMBER
    // TEMPLATE step (`K<char>` in `O<int>::K<char>::dur`), null for a
    // nested class named plainly. Filled only by the member-template
    // arm right below; every other head leaves it all null.
    std::vector<const Node*> nested_args;
    auto member_template_step = [](const Node* c) {
        return c && c->kind == NodeKind::TemplateId && c->children.size() >= 2
               && c->children[0] && c->children[0]->kind == NodeKind::NameRef
               && c->children[1]
               && c->children[1]->kind == NodeKind::TemplateArgList;
    };
    // `O<int>::K<char>::In::dur` goes through `K<char>` as `O<int>::K<char>::dur` does.
    const auto outermost = std::find_if(qname.children.begin(), qname.children.end() - 1,
        [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; });
    const bool through_member_template = outermost != qname.children.end() - 1
        && std::any_of(outermost + 1, qname.children.end() - 1, [&](const NodePtr& c) { return member_template_step(c.get()); });
    if (qname.children.size() >= 3 && head_p
        && (member_template_step(head_p) || through_member_template)) {
        // The outer specialisation is the FIRST template-id of the
        // chain (everything after a class names its members); the
        // components between it and the leaf are nested classes and
        // member templates, at least one of them a template-id here.
        std::size_t first_tid = qname.children.size();
        for (std::size_t i = 0; i + 1 < qname.children.size(); ++i) {
            if (qname.children[i]
                && qname.children[i]->kind == NodeKind::TemplateId) {
                first_tid = i;
                break;
            }
        }
        bool ok = first_tid + 2 < qname.children.size();
        for (std::size_t i = 0; ok && i < first_tid; ++i) {
            ok = qname.children[i]
                 && qname.children[i]->kind == NodeKind::NameRef;
        }
        for (std::size_t j = first_tid + 1;
             ok && j + 1 < qname.children.size(); ++j) {
            const Node* c = qname.children[j].get();
            ok = c && (c->kind == NodeKind::NameRef || member_template_step(c));
        }
        if (ok) {
            for (std::size_t j = first_tid + 1; j + 1 < qname.children.size();
                 ++j) {
                const Node* c = qname.children[j].get();
                const bool tmpl = c->kind == NodeKind::TemplateId;
                nested_path.push_back(tmpl ? c->children[0]->text : c->text);
                nested_args.push_back(tmpl ? c : nullptr);
            }
            head_p = qname.children[first_tid].get();
        }
    } else if (qname.children.size() >= 3 && head_p
        && head_p->kind == NodeKind::NameRef) {
        std::size_t k = qname.children.size() - 2;
        while (k > 0 && qname.children[k]
               && qname.children[k]->kind == NodeKind::NameRef) {
            --k;
        }
        const Node* outer = qname.children[k].get();
        if (outer && outer->kind == NodeKind::TemplateId) {
            for (std::size_t j = k + 1; j + 1 < qname.children.size(); ++j) {
                nested_path.push_back(qname.children[j]->text);
            }
            head_p = outer;
        }
    }
    // A NameRef head naming a plain (non-template) alias whose chain
    // lands on a TemplateId — `milliseconds::rep` where
    // `using milliseconds = duration<long long, milli>;` — is the
    // same shape one peel away. Bounded like every alias walk here.
    const Declaration* plain_class = nullptr;
    // c6f1p — a QUALIFIED head (`ns::Clk2::dur`, which is what
    // `typename C::dur` becomes for `C = ns::Clk2`: the substituted
    // argument is spliced in whole) carries its pin on the
    // QualifiedName NODE, the leaf NameRef left unstamped — the same
    // reading `tree_is_fully_reduced` and the TemplateId arm below use.
    // Round 4: the class it NAMES decides, through any number of alias
    // hops (`C = ns::K` over `namespace ns { using K = ::Clk; }`) — the
    // hops are the engine's own `peel_alias_target`, so this is the
    // head `instance_member_alias_target` sent here, not a second
    // alias walker's opinion of it.
    auto qualified_head_class = [](const Node* h) -> const Declaration* {
        if (!h || h->kind != NodeKind::QualifiedName || h->children.empty()
            || !h->children.back()
            || h->children.back()->kind != NodeKind::NameRef) {
            return nullptr;
        }
        auto pin_of = [](const Node& n) -> const Declaration* {
            if (n.kind == NodeKind::NameRef) return n.resolved_decl;
            if (n.kind != NodeKind::QualifiedName) return nullptr;
            if (n.resolved_decl) return n.resolved_decl;
            return (!n.children.empty() && n.children.back())
                       ? n.children.back()->resolved_decl
                       : nullptr;
        };
        auto is_class = [](const Declaration* d) {
            return d && d->ast_node
                   && d->ast_node->kind == NodeKind::ClassDecl;
        };
        const Declaration* qd = pin_of(*h);
        if (is_class(qd)) return qd;
        if (!qd) return nullptr;
        const Node* peeled = canonical::peel_alias_target(*h);
        if (!peeled) return nullptr;
        const Declaration* pd = pin_of(*peeled);
        return is_class(pd) ? pd : nullptr;
    };
    plain_class = qualified_head_class(head_p);
    const Scope* alias_scope = nullptr;   // of the last alias the hops passed
    for (int hop = 0;
         hop < 4 && head_p && head_p->kind == NodeKind::NameRef; ++hop) {
        const Declaration* hd = head_p->resolved_decl;
        // Namespace-qualified spellings (`std::chrono::milliseconds::
        // rep`) leave the middle components unpinned — the resolver
        // only pins the QN head and the whole-chain leaf. Re-derive
        // the head's Declaration by walking the qualifier path.
        //
        // #1496 r2 — the walk STARTS WHERE THE FIRST COMPONENT'S PIN
        // lives, never at the global scope. `a::string::value_type`
        // written inside `namespace b { namespace a { … } }` names
        // `b::a::string`, and the resolver already said so on the
        // first component (`NameRef a -> a@…` = `b::a`); walking the
        // written path from the root found the GLOBAL `::a` whenever
        // one existed and keyed `Box<a::string::value_type>` as the
        // other namespace's type (merged with it). Looking the first
        // name up again from the scope that OWNS its pinned
        // Declaration lands on that same Declaration by construction,
        // and every later component is the qualified step `lookup`
        // already performs. A `::`-qualified path starts at the root
        // by definition (the flag, not the pin: the resolver pins
        // `::a`'s first component through the enclosing scope chain).
        // No pin and no `::` means the writing scope is unknown here,
        // so the path is NOT re-derived — the key stays on its alias
        // spelling, which is what it was before C-5a.
        if (!hd && head_p == qname.children[qname.children.size() - 2].get()
            && qname.children.size() >= 3) {
            const Node* first = qname.children[0].get();
            Scope* start = nullptr;
            if (qname.is_global_qualified) {
                start = &st.root();
            } else if (first && first->resolved_decl) {
                start = first->resolved_decl->owning_scope;
            }
            LookupRequest req;
            req.tu = qname.tu_index;
            bool path_ok = start != nullptr;
            for (std::size_t i = 0; i + 1 < qname.children.size(); ++i) {
                const Node* c = qname.children[i].get();
                if (!c || c->kind != NodeKind::NameRef) {
                    path_ok = false;
                    break;
                }
                req.path.push_back(c->text);
            }
            if (path_ok && !req.path.empty()) {
                req.from_scope = start;
                req.kind = LookupKind::Ordinary;
                LookupResult res = lookup(st, req);
                if (res.found_any() && !res.is_ambiguous) {
                    for (const Declaration* d : res.candidates) {
                        if (d && (d->kind == DeclKind::TypeAlias
                                  || d->kind == DeclKind::Type)) {
                            hd = d;
                            break;
                        }
                    }
                }
            }
        }
        if (!hd || !hd->ast_node) break;
        alias_scope = hd->owning_scope;
        const Node& had = *hd->ast_node;
        const Node* tgt = nullptr;
        if (had.kind == NodeKind::UsingAliasDecl
            && had.children.size() >= 2) {
            tgt = had.children[1].get();
        } else if (had.kind == NodeKind::TypedefDecl
                   && had.children.size() >= 2) {
            tgt = had.children[0].get();
        }
        if (!tgt) {
            // c6f1p — the chain ends on a CLASS name: `Clk::dur`, or
            // `C::dur` once `typename C::dur` (a default template
            // argument) is substituted with a non-template `C`.
            if (had.kind == NodeKind::ClassDecl) plain_class = hd;
            break;
        }
        head_p = tgt;
    }
    // `using R = decltype(f());` then `R::type`: the member of the class the
    // `decltype` denotes.
    if (!plain_class && alias_scope && nested_path.empty() && head_p
        && head_p->kind == NodeKind::DecltypeExpr) {
        NodePtr denoted =
            infer_decltype_type(*head_p, st, alias_scope, st.instance_registry());
        const Node* cls = denoted ? ast_helpers::peel_cv(denoted.get()) : nullptr;
        if (!cls || (cls->kind != NodeKind::TemplateId && cls->kind != NodeKind::NameRef
                     && cls->kind != NodeKind::QualifiedName)) return nullptr;
        NodePtr joined = std::make_unique<Node>();
        joined->kind = NodeKind::QualifiedName;
        joined->start_loc = qname.start_loc;
        joined->end_loc = qname.end_loc;
        joined->tu_index = qname.tu_index;
        joined->children.push_back(deep_copy(*cls));
        joined->children.push_back(deep_copy(leaf));
        joined->children.back()->resolved_decl = nullptr;
        return try_reduce_qname_member(*joined, st);
    }
    // c6f1p round 4 — a chain that leaves the NameRef hops on a
    // QUALIFIED class name (`using K2 = ns::K;`, `using K = ::Clk;`).
    // Only a class this leg can reduce: any other QualifiedName head
    // keeps going to the arms below exactly as before.
    if (!plain_class && head_p && head_p->kind == NodeKind::QualifiedName) {
        const Declaration* qc = qualified_head_class(head_p);
        if (qc && names_plain_class(*qc)) plain_class = qc;
    }
    // #1587 — the hops may instead leave on an INSTANCE's member alias:
    // `using VS = V<int*>::S;` then `VS::const_iterator`. No arm below
    // reads a QualifiedName head, so the key kept the alias vocabulary
    // (`Box<Str<long int>::const_iterator>`, a decoy beside `Box<const
    // long int*>`), although `V<int*>::S::const_iterator` written out
    // reduces through the flat-chain step above. Reduce the alias
    // target the hops reached to the type it names, then read the
    // member there — that step, one alias away ([dcl.typedef]/2).
    if (!plain_class && head_p && nested_path.empty()
        && head_p->kind == NodeKind::QualifiedName
        && head_p != qname.children[qname.children.size() - 2].get()) {
        if (NodePtr reduced = try_reduce_qname_member(*head_p, st)) {
            if (reduced->kind == NodeKind::TemplateId) {
                NodePtr joined = std::make_unique<Node>();
                joined->kind = NodeKind::QualifiedName;
                joined->start_loc = qname.start_loc;
                joined->end_loc = qname.end_loc;
                joined->tu_index = qname.tu_index;
                joined->children.push_back(std::move(reduced));
                joined->children.push_back(deep_copy(leaf));
                if (NodePtr result = try_reduce_qname_member(*joined, st)) {
                    return result;
                }
            }
        }
        // #3264 — the alias target may instead name a CLASS nested in
        // an instance (`using NP = V<int>::N;` then `NP::it`): it
        // reduces to no type (it is one), so the step above declines,
        // and the key kept `Box<V<int>::N::it>` — a decoy beside the
        // `Box<int>` the written-out `V<int>::N::it` reduces to. The
        // alias names that class ([dcl.typedef]/2), so `NP::it` is the
        // flat `V<int>::N::it`: read it through the nested-class walk,
        // as #1622 does for a qualified head spliced in whole. Only
        // when that walk decides.
        if (head_p->children.size() >= 2 && head_p->children.back()
            && head_p->children.back()->kind == NodeKind::NameRef
            && std::all_of(head_p->children.begin(), head_p->children.end(),
                           [](const NodePtr& c) { return c != nullptr; })
            && std::any_of(head_p->children.begin(),
                           head_p->children.end() - 1,
                           [](const NodePtr& c) {
                               return c->kind == NodeKind::TemplateId;
                           })) {
            NodePtr flat = std::make_unique<Node>();
            flat->kind = NodeKind::QualifiedName;
            flat->start_loc = qname.start_loc;
            flat->end_loc = qname.end_loc;
            flat->tu_index = qname.tu_index;
            flat->is_global_qualified = head_p->is_global_qualified;
            for (const auto& c : head_p->children) {
                flat->children.push_back(deep_copy(*c));
            }
            flat->children.push_back(deep_copy(leaf));
            if (NodePtr result = try_reduce_qname_member(*flat, st)) {
                return result;
            }
        }
    }
    // #3263 — the hops may leave on a member TEMPLATE's specialisation
    // (`using OK = O<int>::K<short>;` then `OK::dur`): the `Head::member`
    // shape read by the member-template arm above, one alias away.
    if (!plain_class && head_p && nested_path.empty()
        && head_p->kind == NodeKind::TemplateId
        && head_p != qname.children[qname.children.size() - 2].get()
        && !head_p->children.empty() && head_p->children[0]
        && head_p->children[0]->kind == NodeKind::QualifiedName) {
        NodePtr joined = std::make_unique<Node>();
        joined->kind = NodeKind::QualifiedName;
        joined->start_loc = qname.start_loc;
        joined->end_loc = qname.end_loc;
        joined->tu_index = qname.tu_index;
        joined->children.push_back(deep_copy(*head_p));
        joined->children.push_back(deep_copy(leaf));
        if (NodePtr result = try_reduce_qname_member(*joined, st)) {
            return result;
        }
    }
    // c6f1p — a head naming a NON-template class reduces through that
    // class's own member aliases, with nothing to substitute. Before
    // this every leg declined it (the engine's `instance_member_alias_
    // target` asks for a TemplateId head), so `time_point<Clock,
    // Duration = typename Clock::duration>` filled for `system_clock`
    // was keyed `time_point<system_clock, system_clock::duration>` — a
    // DECOY beside the `time_point<system_clock, nanoseconds>` the
    // source spells — and `TP<Clk>` / `TP<Clk, long>` were two types.
    if (plain_class && head_p
        && (head_p->kind == NodeKind::NameRef
            || head_p->kind == NodeKind::QualifiedName)) {
        if (!names_plain_class(*plain_class)
            || leaf.kind != NodeKind::NameRef) {
            return nullptr;
        }
        return reduce_member_in_class_body(qname, leaf, plain_class,
                                           /*plain_body=*/true,
                                           SubstitutionMap{},
                                           SubstitutionPackMap{}, st);
    }
    // #1496 — the head may name an ALIAS TEMPLATE specialization:
    // `pmr::string::const_iterator` over `using string =
    // basic_string<char>;` where THAT `basic_string` is `pmr`'s
    // `template<class C, class T = char_traits<C>> using basic_string
    // = std::basic_string<C, T, polymorphic_allocator<C>>`. The member
    // lives in the CLASS the alias template names, with the alias
    // template's own arguments substituted — the primary lookup below
    // reads an alias template as "no class" and gave up, so std/regex's
    // `pmr::smatch` keyed `match_results<basic_string<…>::
    // const_iterator, …>` (a decoy of `match_results<const char*, …>`)
    // and every member of the `basic_string<…::const_iterator::
    // value_type, …>` it spells lowered untyped. Reduce the head
    // through the one alias-template reducer first; the tree is owned
    // here for the rest of this reduction.
    NodePtr reduced_head;
    if (head_p && head_p->kind == NodeKind::TemplateId
        && (template_id_names_alias_template(*head_p)
            || member_alias_template_of_class_template(*head_p, st))) {
        reduced_head = try_reduce_alias_template_id(*head_p, st);
        if (!reduced_head) return nullptr;
        // #1945 — `typename iterator_t<R>::value_type`: the alias is a `decltype`. #3482 — `typename If_t<C, A,
        // List<>::front<int>>::type`: a member template's id is read by the class in front of it.
        const bool of_member_template = reduced_head->kind == NodeKind::TemplateId && !reduced_head->children.empty()
            && reduced_head->children[0] && reduced_head->children[0]->kind == NodeKind::QualifiedName
            && holds_template_id(*reduced_head->children[0]);
        if ((reduced_head->kind == NodeKind::DecltypeExpr || of_member_template) && nested_path.empty()
            && args_are_concrete(*head_p)) {
            NodePtr joined = std::make_unique<Node>();
            joined->kind = NodeKind::QualifiedName;
            joined->start_loc = qname.start_loc;
            joined->end_loc = qname.end_loc;
            joined->tu_index = qname.tu_index;
            joined->children.push_back(std::move(reduced_head));
            joined->children.push_back(deep_copy(leaf));
            return try_reduce_qname_member(*joined, st);
        }
        // `typename remove_reference_t<D&>::pointer`: a member of the class `D`.
        if (nested_path.empty() && leaf.kind == NodeKind::NameRef
            && (reduced_head->kind == NodeKind::NameRef || reduced_head->kind == NodeKind::QualifiedName))
            return member_type_of_named_class(std::move(reduced_head), leaf, st);
        head_p = reduced_head.get();
    }
    if (!head_p) return nullptr;
    const Node& head = *head_p;
    if (head.kind != NodeKind::TemplateId
        || leaf.kind != NodeKind::NameRef) {
        return nullptr;
    }
    if (head.children.empty()) return nullptr;
    // Resolve the head's primary class template Declaration.
    const Node& tid_head = *head.children[0];
    const Declaration* primary = nullptr;
    if (tid_head.kind == NodeKind::NameRef) {
        primary = tid_head.resolved_decl;
    } else if (tid_head.kind == NodeKind::QualifiedName
                && !tid_head.children.empty()
                && tid_head.children.back()) {
        // A namespace-qualified template name
        // (`__detail::alloc_pointer<A>`) is pinned on the
        // QualifiedName NODE, not on its trailing NameRef — the
        // resolver resolves the whole path at once. Reading only
        // the leaf left `typename allocator_traits<A>::pointer`
        // stuck one hop short of its underlying type.
        // `tree_is_fully_reduced` already reads it this way.
        primary = tid_head.resolved_decl;
        if (!primary) primary = tid_head.children.back()->resolved_decl;
    }
    if (!primary || !primary->ast_node) return nullptr;
    if (primary->ast_node->kind != NodeKind::ClassDecl) return nullptr;
    if (primary->specialization_of) {
        primary = primary->specialization_of;
        if (!primary || !primary->ast_node
            || primary->ast_node->kind != NodeKind::ClassDecl) {
            return nullptr;
        }
    }
    // Build requested-args view from the TemplateId.
    //
    // c6f1p3 — a non-type template argument is matched by its VALUE
    // ([temp.arg.nontype]/1, [temp.spec.partial.match]/2), also when it
    // sits INSIDE a type argument. A head this reduction substituted
    // carries it as written: `ratio<N / G, D / G>` reduced for
    // `N = D = G = 1` hands back `ratio<1 / 1, 1 / 1>`, and a partial
    // specialization `X<ratio<N1, D1>>` cannot deduce `N1` from `1 / 1`
    // — the spec was missed, the primary (declared only) had no body,
    // and the key kept the alias spelling. `select_specialization`
    // folds a TOP-level argument (`reduce_arg_once`); a NESTED one is
    // folded here, on a copy, by the pipeline's own template-argument
    // folder (`fold_template_arg_constants`: literals and operators on
    // them only — a dependent or non-constant argument stays as
    // written). The materialising path already sees `ratio<1, 1>`
    // (the pass runs over every instance body); this is the reduction
    // agreeing with it.
    std::vector<const Node*> requested_args;
    NodePtr folded_id;
    if (head.children.size() >= 2 && head.children[1]
        && head.children[1]->kind == NodeKind::TemplateArgList) {
        const Node* arg_list = head.children[1].get();
        std::function<bool(const Node&)> has_nested_expr =
            [&](const Node& x) -> bool {
            if (x.kind == NodeKind::TemplateArgList) {
                for (const auto& a : x.children) {
                    if (a && (a->kind == NodeKind::BinaryOp
                              || a->kind == NodeKind::UnaryOp
                              || a->kind == NodeKind::ParenExpr
                              || a->kind == NodeKind::TernaryExpr
                              || a->kind == NodeKind::QualifiedName)) {
                        return true;
                    }
                }
            }
            for (const auto& ch : x.children) {
                if (ch && has_nested_expr(*ch)) return true;
            }
            return false;
        };
        if (has_nested_expr(*arg_list) && args_are_concrete(head)) {
            // A `Head::member` argument (`X<typename R<ratio<1>>::type>`)
            // is matched by the TYPE it names, exactly as the key
            // speller spells it: reduce it first, with this same
            // reduction, then fold what the reduction substituted.
            // With its head: an argument for a reference is no value.
            folded_id = std::make_unique<Node>();
            folded_id->kind = NodeKind::Block;
            folded_id->children.push_back(deep_copy(head));
            Node& id = *folded_id->children[0];
            reduce_typename_member_aliases(*id.children[1], st);
            semantics::fold_template_arg_constants(*folded_id, st);
            arg_list = id.children[1].get();
        }
        for (const auto& c : arg_list->children) {
            requested_args.push_back(c.get());
        }
    }
    // Pick spec (or fall back to primary).
    const Declaration* body_decl = primary;
    SubstitutionMap mapping;
    // #615: the spec's pack bindings must ride along — dropping them
    // leaves any `Ts...` in the alias RHS unexpanded (an EMPTY pack
    // then never erases its PackExpansion), and the reduced type
    // (`List<int, Ts...>`) is not identity-equal to its spelled form
    // (`List<int>`), so `Same<A, A>`-style partial specs can't match.
    SubstitutionPackMap pack_mapping;
    // CB-212 / heap-use-after-free fix: `SpecMatch::spec_mapping`
    // holds raw `const Node*`s into trees that `SpecMatch::
    // mapping_storage` deep-owns. Move the storage out into a
    // call-scoped lifetime — without this, `sm`'s destructor at
    // the end of the if-block frees the storage and leaves
    // `mapping`'s values dangling, which `substitute` below
    // dereferences. ASan reports the use-after-free directly;
    // the non-deterministic SEGVs in CB-212's Phase 3 wiring
    // (rare ~15% failure rate, dependent on allocator reuse)
    // trace back here.
    std::vector<NodePtr> mapping_storage;
    // #1846 — [temp.arg]/9: the specialisation is selected for the
    // COMPLETED argument list, the one the materialising path hands
    // `select_specialization` (its canonical `synth` id is built from
    // `build_mapping`'s default-filled bindings). A head written short
    // (`dt<HasX>` against `template<class T, class = void>` with a
    // `dt<T, void_t<typename T::x>>` partial) matched no spec here —
    // arity differs — and the member was read from the PRIMARY, a
    // second answer disagreeing with the instance. Complete the TOP
    // level only, with the matcher's own filler; the written
    // arguments stay as they are.
    std::vector<const Node*> spec_requested = requested_args;
    std::vector<NodePtr> values_of_calls;
    NodePtr completed_head;
    bool value_waits = false;   // a filled `N = f(A<char>::v)`, not a value yet
    if (!st.specializations_of(primary).empty()
        && head.children.size() >= 2 && head.children[1]
        && head.children[1]->kind == NodeKind::TemplateArgList) {
        Node probe;
        probe.kind = NodeKind::TemplateId;
        probe.children.push_back(deep_copy(*head.children[0]));
        auto list_copy = std::make_unique<Node>();
        list_copy->kind = NodeKind::TemplateArgList;
        for (const Node* a : requested_args) {
            list_copy->children.push_back(a ? deep_copy(*a) : nullptr);
        }
        probe.children.push_back(std::move(list_copy));
        completed_head = complete_defaulted_template_args(probe, st.target_info());
        if (completed_head && completed_head->children.size() >= 2
            && completed_head->children[1]
            && completed_head->children[1]->children.size()
                   > requested_args.size()) {
            // A filled default is read as the TYPE it names, like the
            // instance's own binding: `A = typename T::alloc` filled for
            // `S1` is `int`, not `S1::alloc` (which no `tr<T, int>`
            // pattern matches). Reduced by the one inferred-type walker;
            // a default it cannot reduce fully leaves the selection
            // UNPROVEN, and the member is then not read at all (null —
            // every caller keeps the spelling as written) rather than
            // read from a primary the instance might not use.
            auto& full = completed_head->children[1]->children;
            for (std::size_t k = requested_args.size(); k < full.size();
                 ++k) {
                if (!full[k]) return nullptr;
                reduce_inferred_alias_ids(full[k], st);
                if (!full[k]) return nullptr;
                if (!tree_is_fully_reduced(*full[k], &st)) {
                    request_measured_classes(*full[k], st);
                    if (!binds_non_type_parameter(primary->template_decl_node, k)
                        || has_dependent(*full[k])) return nullptr;
                    value_waits = true;
                }
                spec_requested.push_back(full[k].get());
            }
        }
    }
    if (!st.specializations_of(primary).empty()) {
        const long waited_for = class_requests_waited_for();
        SpecMatch sm = select_specialization(st, *primary, spec_requested);
        // `If<Plain::has<int>(), A, B>::type`: the call may have a value.
        for (std::size_t i = 0; sm.undecided && i < spec_requested.size(); ++i) {
            if (!spec_requested[i] || !binds_non_type_parameter(primary->template_decl_node, i)
                || !ast_helpers::holds_call(*spec_requested[i]) || has_dependent(*spec_requested[i])) continue;
            Node valued;
            valued.kind = NodeKind::TemplateArgList;
            valued.children.push_back(deep_copy(*spec_requested[i]));
            semantics::fold_template_arg_constants(valued, st);
            if (!valued.children[0] || ast_helpers::holds_call(*valued.children[0])) continue;
            values_of_calls.push_back(std::move(valued.children[0]));
            spec_requested[i] = values_of_calls.back().get();
            sm = select_specialization(st, *primary, spec_requested);
        }
        // `If<same<long, short>, A, B>::type`: a pass gives the variable template its value where a program names it,
        // and nothing names what the text of a member alias says.
        if (sm.undecided && head.children.size() >= 2) {
            Node valued;
            valued.kind = NodeKind::TemplateId;
            valued.children.push_back(deep_copy(*head.children[0]));
            valued.children.push_back(std::make_unique<Node>());
            valued.children[1]->kind = NodeKind::TemplateArgList;
            for (const Node* a : spec_requested) valued.children[1]->children.push_back(a ? deep_copy(*a) : nullptr);
            if (semantics::evaluate_nttp_args_for_key_in(valued, st)) {
                for (std::size_t i = 0; i < spec_requested.size(); ++i) {
                    if (!spec_requested[i] || !binds_non_type_parameter(primary->template_decl_node, i)) continue;
                    values_of_calls.push_back(std::move(valued.children[1]->children[i]));
                    spec_requested[i] = values_of_calls.back().get();
                }
                sm = select_specialization(st, *primary, spec_requested);
            }
        }
        // #2172 — no specialisation matched only because a non-type
        // argument is not a value yet (SpecMatch::undecided): the
        // primary is NOT proven (`cond_t<sm<T>::value, long, X>` with
        // `sm` an `integral_constant`-style trait reads `long` for
        // every T). The member is still read from the primary — keys,
        // lowering and deduction keep the answer they always had —
        // but the walk is marked, so a reader that must not take a
        // guess for a verdict (`try_reduce_alias_template_id_decided`,
        // the overload ranker) sees it.
        if (sm.undecided)
            for (std::size_t i = 0; i < spec_requested.size(); ++i) {
                if (!spec_requested[i]) continue;
                request_measured_classes(*spec_requested[i], st);
                // `If<A<int>::value, B, C>::type`: the value of a base of `A<int>` has the instance.
                if (!binds_non_type_parameter(primary->template_decl_node, i)) continue;
                request_qualifying_classes(*spec_requested[i], st);
                if (names_member_of_base_to_be_made(*spec_requested[i], st)) note_class_request_waited_for();
            }
        if (sm.undecided && value_waits) return nullptr;
        // So does the size of a class in a constraint, which is known once the class is made.
        if (sm.undecided || (sm.constraint_undecided && (sm.ambiguous || class_requests_waited_for() != waited_for)))
            ++g_undecided_alias_picks;
        // Several match while the constraints of one wait for a class: none is chosen yet.
        if (sm.ambiguous && sm.constraint_undecided) return nullptr;
        // `Tr<I>::type` where the body of a new instance declares `I`: the name has its
        // meaning once the instance is resolved, and may then match one of them.
        // The callee in `prom<int, __is_integral(int)>` gets none.
        const std::function<void(Node&)> drop_callees = [&](Node& n) {
            if (n.kind == NodeKind::CallExpr && !n.children.empty() && n.children[0]
                && n.children[0]->kind == NodeKind::NameRef) n.children.erase(n.children.begin());
            for (auto& c : n.children)
                if (c) drop_callees(*c);
        };
        if (std::any_of(spec_requested.begin(), spec_requested.end(), [&](const Node* arg) {
                if (!arg || args_are_concrete_at(*arg, /*unresolved_is_concrete=*/false)) return false;
                const NodePtr operands = deep_copy(*arg);
                drop_callees(*operands);
                return !args_are_concrete_at(*operands, /*unresolved_is_concrete=*/false);
            })) return nullptr;
        // A type argument that is a `decltype` with no answer yet (a call of a
        // function whose return type is still to be deduced) matches no
        // specialisation, and proves nothing about the primary: the member
        // is read once the argument has a type.
        if (!sm.spec) {
            for (std::size_t i = 0; i < spec_requested.size(); ++i) {
                const Node* arg = spec_requested[i];
                if (!arg || binds_non_type_parameter(primary->template_decl_node, i)
                    || !holds_decltype(*arg, /*through_aliases=*/true)) {
                    continue;
                }
                NodePtr type = deep_copy(*arg);
                reduce_inferred_alias_ids(type, st);
                if (type && !has_dependent(*type) && holds_decltype(*type, false)) return nullptr;
            }
        }
        if (sm.spec && sm.spec->ast_node
            && sm.spec->ast_node->kind == NodeKind::ClassDecl) {
            body_decl = sm.spec;
            mapping = std::move(sm.spec_mapping);
            pack_mapping = std::move(sm.spec_pack_mapping);
            mapping_storage = std::move(sm.mapping_storage);
        }
    }
    // Read a primary's arguments with the same defaults/pack binding
    // as materialization. An empty pack is a binding too: omitting it
    // leaves declval<Args>()... in an alias such as invoke_result::type.
    NodePtr primary_head;
    DefaultFillScratch primary_scratch{nullptr};
    if (body_decl == primary && primary->template_decl_node) {
        primary_head = deep_copy(head);
        auto args = std::make_unique<Node>();
        args->kind = NodeKind::TemplateArgList;
        for (const Node* argument : spec_requested)
            args->children.push_back(argument ? deep_copy(*argument) : nullptr);
        if (primary_head->children.size() < 2)
            primary_head->children.push_back(std::move(args));
        else primary_head->children[1] = std::move(args);
        primary_scratch.root = primary_head.get();
        if (!build_mapping(*primary->template_decl_node, *primary_head,
                           mapping, pack_mapping, st)) return nullptr;
    }
    // w11-r2 — the member's initialiser is a BODY: its non-type
    // parameters carry their declared types (`stamp_nttp_arguments`).
    {
        const Node* td = body_decl ? body_decl->template_decl_node.get() : nullptr;
        if (!td && primary) td = primary->template_decl_node;
        if (td && td->kind == NodeKind::TemplateDecl && !td->children.empty()) {
            stamp_nttp_arguments({td->children[0].get()}, mapping,
                                 mapping_storage, st.target_info(), &pack_mapping);
        }
    }
    // #3138 — down the nested classes, keeping the enclosing
    // specialisation's mapping (a nested class has no parameters of its
    // own). A name that is not exactly one defined class there, or one
    // the TU specialises explicitly for any specialisation of this
    // owner's template (`template <> struct O<long>::I`, which that
    // instance splices in place of the primary's —
    // `nested_class_member_specialized`), is not read.
    for (std::size_t step = 0; step < nested_path.size(); ++step) {
        const std::string_view nm = nested_path[step];
        if (step < nested_args.size() && nested_args[step]
            && nested_class_member_specialized(
                   st, step == 0 ? primary : nullptr, nm)) {
            // #3263 — an explicit specialisation of a member TEMPLATE
            // (`template<> template<> struct O<int>::K<char>`) is not
            // decided by the owner's arguments alone: not read.
            return nullptr;
        }
        if (nested_class_member_specialized(st, step == 0 ? primary : nullptr,
                                            nm)) {
            // Wave d13 residue — `O<long>::I::type` beside `template <>
            // struct O<long>::I { using type = int; };`: the instance's
            // `I` IS that specialisation (the splice in
            // `apply_member_specializations`), a class with no
            // parameters, so its member is read from its own body with
            // no mapping when the head provably names it.
            // A head none of them names (`O<int>::I::type`) reads the
            // primary's member class, as without them.
            const Node* spec_class = nullptr;
            const bool decided = step == 0 && primary
                && explicit_member_class_spec_for(st, *primary, head,
                                                  requested_args, nm,
                                                  spec_class);
            if (!decided) return nullptr;
            // #3142 — the head selected a PARTIAL specialisation
            // (`P<int*>` from `P<T*>`): an explicit specialisation of
            // the member class of some other specialisation
            // (`template <> struct P<int>::I`) replaces only THAT
            // specialisation's member ([temp.expl.spec]/16), so when
            // none provably names this head, the member class is the
            // partial specialisation's own, read below with its
            // mapping. One that does name it is still not read here.
            if (spec_class && body_decl != primary) return nullptr;
            if (spec_class) {
                // The specialisation has no class scope of its own, so
                // its members are found by name in its body: a nested
                // class by its ClassDecl (`O<long>::I::J::deep`), and the
                // member read must name nothing that body declares — a
                // name of it would not be re-homed (no scope to judge it
                // by), and the bare spelling would be another type.
                std::unordered_set<std::string_view> declared;
                auto body_of = [](const Node& cls) -> const Node* {
                    for (const auto& c : cls.children) {
                        if (c && c->kind == NodeKind::ClassBody) return c.get();
                    }
                    return nullptr;
                };
                std::function<void(const Node&)> collect =
                    [&](const Node& cls) {
                    const Node* b = body_of(cls);
                    if (!b) return;
                    for (const auto& m : b->children) {
                        const Node* d = m.get();
                        if (d && d->kind == NodeKind::DeclModifierList
                            && !d->children.empty()) {
                            d = d->children.back().get();
                        }
                        if (!d) continue;
                        for (const auto& c : d->children) {
                            if (c && c->kind == NodeKind::NameRef
                                && !c->text.empty()) {
                                declared.insert(c->text);
                            }
                        }
                        if (d->kind == NodeKind::ClassDecl) collect(*d);
                    }
                };
                const Node* cls = spec_class;
                collect(*cls);
                for (std::size_t j = 1; j < nested_path.size(); ++j) {
                    if (nested_class_member_specialized(st, nullptr,
                                                        nested_path[j])) {
                        return nullptr;
                    }
                    const Node* b = body_of(*cls);
                    if (!b) return nullptr;
                    const Node* next = nullptr;
                    for (const auto& m : b->children) {
                        const Node* d = m.get();
                        if (d && d->kind == NodeKind::ClassDecl
                            && !d->children.empty() && d->children[0]
                            && d->children[0]->kind == NodeKind::NameRef
                            && d->children[0]->text == nested_path[j]
                            && body_of(*d)) {
                            if (next) return nullptr;
                            next = d;
                        }
                    }
                    if (!next) return nullptr;
                    cls = next;
                }
                Declaration spec_view;
                spec_view.name = nested_path.back();
                spec_view.kind = DeclKind::Type;
                spec_view.ast_node = cls;
                NodePtr r = reduce_member_in_class_body(
                    qname, leaf, &spec_view, /*plain_body=*/true,
                    SubstitutionMap{}, SubstitutionPackMap{}, st);
                bool names_own = false;
                std::function<void(const Node&)> scan = [&](const Node& x) {
                    if (x.kind == NodeKind::NameRef && declared.count(x.text))
                        names_own = true;
                    for (const auto& c : x.children) {
                        if (c) scan(*c);
                    }
                };
                if (r) scan(*r);
                std::string spelled;
                if (r && !names_own && tree_is_fully_reduced(*r, &st)
                    && spell_with_st(*r, spelled, st) && !spelled.empty()) {
                    return r;
                }
                return nullptr;
            }
        }
        const Scope* cs = class_scope_of(*body_decl);
        const auto* hit = cs ? cs->find_direct(nm) : nullptr;
        const Declaration* nested = nullptr;
        if (hit) {
            for (const Declaration* d : *hit) {
                if (!d || !d->ast_node
                    || d->ast_node->kind != NodeKind::ClassDecl) {
                    continue;
                }
                bool has_body = false;
                for (const auto& c : d->ast_node->children) {
                    if (c && c->kind == NodeKind::ClassBody) has_body = true;
                }
                if (!has_body) continue;
                if (nested) return nullptr;
                nested = d;
            }
        }
        if (!nested) return nullptr;
        body_decl = nested;
        // #3263 — a member TEMPLATE step: the class is the member
        // template's specialisation for the step's arguments
        // ([temp.mem.class]), so its own parameters join the enclosing
        // specialisation's mapping (a member template's parameter
        // names cannot shadow the enclosing ones, [temp.local]/6).
        // Decided only for complete and concrete arguments.
        const Node* step_tid =
            step < nested_args.size() ? nested_args[step] : nullptr;
        if (step_tid) {
            const Node* td = nested->template_decl_node;
            if (!td || td->kind != NodeKind::TemplateDecl
                || td->children.empty() || !td->children[0]
                || td->children[0]->kind != NodeKind::TemplateParamList
                || !args_are_concrete(*step_tid)) {
                return nullptr;
            }
            // #3262 — the arguments left to defaults, and which partial
            // specialisation all of them take, as the class in front has it.
            NodePtr through = std::make_unique<Node>();
            through->kind = NodeKind::TemplateId;
            through->children.push_back(std::make_unique<Node>());
            through->children[0]->kind = NodeKind::QualifiedName;
            for (const auto& c : qname.children) {
                if (c.get() == step_tid) break;
                through->children[0]->children.push_back(deep_copy(*c));
            }
            through->children[0]->children.push_back(
                deep_copy(*step_tid->children[0]));
            through->children.push_back(deep_copy(*step_tid->children[1]));
            if (NodePtr full = head_with_class_defaults(
                    *through, *nested, *td, st, /*any_default=*/true)) {
                through = std::move(full);
            }
            // One argument for each parameter, any number for a pack at the end.
            const auto fits = [&own = td->children[0]->children](const Node& given) {
                const bool pack = !own.empty() && own.back() && own.back()->is_pack;
                for (std::size_t i = 0; i + 1 < own.size(); ++i)
                    if (!own[i] || own[i]->is_pack) return false;
                return pack ? given.children.size() + 1 >= own.size() : given.children.size() == own.size();
            };
            if (!st.specializations_of(nested).empty()) {
                if (!fits(*through->children[1])) return nullptr;
                std::vector<const Node*> asked;
                for (const auto& a : through->children[1]->children) {
                    asked.push_back(a.get());
                }
                SpecMatch sm = select_specialization(
                    st, *nested, asked,
                    enclosing_instance_of_head(*through, *nested, st));
                if (sm.undecided || sm.constraint_undecided || sm.ambiguous
                    || sm.needs_enclosing) {
                    return nullptr;
                }
                if (sm.spec) {
                    if (!sm.spec->ast_node
                        || sm.spec->ast_node->kind != NodeKind::ClassDecl) {
                        return nullptr;
                    }
                    body_decl = sm.spec;
                    for (const auto& [name, arg] : sm.spec_mapping) {
                        mapping[name] = arg;
                    }
                    for (auto& [name, args] : sm.spec_pack_mapping) {
                        pack_mapping[name] = std::move(args);
                    }
                    for (NodePtr& n : sm.mapping_storage) {
                        mapping_storage.push_back(std::move(n));
                    }
                    mapping_storage.push_back(std::move(through));
                    continue;
                }
            }
            step_tid = through.get();
            mapping_storage.push_back(std::move(through));
            const Node& args = *step_tid->children[1];
            if (!fits(args)) return nullptr;
            for (const auto& a : args.children) {
                if (!a || a->kind == NodeKind::PackExpansion) return nullptr;
            }
            if (!build_mapping(*td, *step_tid, mapping, pack_mapping, st)) {
                return nullptr;
            }
            stamp_nttp_arguments({td->children[0].get()}, mapping,
                                 mapping_storage, st.target_info(),
                                 &pack_mapping);
        }
    }
    return reduce_member_in_class_body(qname, leaf, body_decl,
                                       /*plain_body=*/false, mapping,
                                       pack_mapping, st);
}

}  // namespace
}  // namespace instantiate_internal
