#include "semantics/resolver.h"

#include "parser/ast.h"
#include "semantics/instantiate.h"
#include "semantics/lookup.h"
#include "semantics/scope.h"
#include "semantics/symbol_table.h"

#include <string>

namespace {

// Canonical name spelling used by the instantiator (`spell` in
// instantiate.cpp). Resolver-side mini-copy so we can look up a
// post-substitution `TemplateId` (e.g. `allocator_traits<allocator
// <int>>`) under the same name the instantiator registered the
// Declaration under. Kept narrow: only the leaf shapes that actually
// appear inside class-typed template-arg lists. Anything outside
// that vocabulary returns empty so the caller bails — better than
// a partial spelling that mismatches the registry's.
bool spell_canonical(const Node& n, std::string& out) {
    switch (n.kind) {
        case NodeKind::NameRef:
            out.append(n.text.data(), n.text.size());
            return true;
        case NodeKind::QualifiedName:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                if (i) out += "::";
                if (!n.children[i]
                    || !spell_canonical(*n.children[i], out)) return false;
            }
            return true;
        case NodeKind::TemplateId: {
            if (n.children.empty()
                || !spell_canonical(*n.children[0], out)) return false;
            out += '<';
            if (n.children.size() >= 2) {
                const Node& args = *n.children[1];
                for (std::size_t i = 0; i < args.children.size(); ++i) {
                    if (i) out += ", ";
                    if (!args.children[i]
                        || !spell_canonical(*args.children[i], out)) return false;
                }
            }
            out += '>';
            return true;
        }
        case NodeKind::BuiltinType: {
            // Must match instantiate.cpp's `spell` so canonical names
            // line up: `unsigned int` becomes `"unsigned int"`, not
            // `"int"`. Dropping the modifier collapsed every signed/
            // unsigned/long pair onto the same lookup key, making the
            // resolver pick the first registered instance regardless
            // of signedness — e.g. `numeric_limits<unsigned int>::digits`
            // bound to `numeric_limits<int>`'s `digits = 31` instead
            // of the unsigned spec's `32`.
            auto kw_text = [](KeywordId k) -> std::string_view {
                switch (k) {
                    case KeywordId::Void:    return "void";
                    case KeywordId::Bool:    return "bool";
                    case KeywordId::Int:     return "int";
                    case KeywordId::Char:    return "char";
                    case KeywordId::Float:   return "float";
                    case KeywordId::Double:  return "double";
                    case KeywordId::Long:    return "long";
                    case KeywordId::Short:   return "short";
                    case KeywordId::Char8T:  return "char8_t";
                    case KeywordId::Char16T: return "char16_t";
                    case KeywordId::Char32T: return "char32_t";
                    case KeywordId::WCharT:  return "wchar_t";
                    default:                 return {};
                }
            };
            const std::string_view base = kw_text(n.keyword_id);
            if (base.empty()) return false;
            const std::uint8_t m = n.type_modifiers;
            if (m == 0) {
                out.append(base.data(), base.size());
                return true;
            }
            bool first = true;
            auto emit = [&](std::string_view s) {
                if (!first) out += ' ';
                out.append(s.data(), s.size());
                first = false;
            };
            if (m & kTypeModUnsigned) emit("unsigned");
            else if (m & kTypeModSigned) emit("signed");
            if (m & kTypeModShort) emit("short");
            if (m & kTypeModLongLong) emit("long long");
            else if (m & kTypeModLong) emit("long");
            emit(base);
            return true;
        }
        case NodeKind::PointerType:
            if (n.children.empty()
                || !spell_canonical(*n.children[0], out)) return false;
            out += '*';
            return true;
        case NodeKind::ReferenceType:
            if (n.children.empty()
                || !spell_canonical(*n.children[0], out)) return false;
            out += '&';
            return true;
        case NodeKind::QualifiedType: {
            // CB-164 — `const T` / `volatile T` inside a template
            // arg (e.g. `vector<W<const int*>>`). The instantiator's
            // canonical spelling is `"const T"` (see
            // `canonical_name.cpp`); mirror it here so the resolver's
            // lookup key matches what the registry filed the class
            // instance under. Without this, any const-qualified
            // inner template arg made `spell_canonical` return false
            // and `resolved_decl` stayed null on the QualifiedName
            // callee.
            out += keyword_spelling(n.keyword_id);
            out += ' ';
            if (n.children.empty()
                || !spell_canonical(*n.children[0], out)) return false;
            return true;
        }
        case NodeKind::IntegerLit:
            out += std::to_string(n.int_value);
            return true;
        case NodeKind::BoolLit:
            out += (n.keyword_id == KeywordId::True) ? "true" : "false";
            return true;
        default:
            return false;
    }
}

// Extract the path (single name or qualified parts) from a leaf that may
// be either a NameRef or a QualifiedName. Returns empty if neither.
std::vector<std::string_view> path_of(const Node& n) {
    if (n.kind == NodeKind::NameRef) {
        return {n.text};
    }
    if (n.kind == NodeKind::QualifiedName) {
        std::vector<std::string_view> parts;
        parts.reserve(n.children.size());
        for (const auto& c : n.children) {
            if (c->kind != NodeKind::NameRef) return {};
            parts.push_back(c->text);
        }
        return parts;
    }
    // CB-202: a TemplateId in a cast position (`(myalias<int>)x`)
    // means the name to look up is the template's head. Recurse
    // through TemplateId(NameRef/QualifiedName, TemplateArgList).
    if (n.kind == NodeKind::TemplateId
        && !n.children.empty()
        && n.children[0]) {
        return path_of(*n.children[0]);
    }
    return {};
}

// Replace `amb`'s payload with the chosen alternative's payload,
// preserving the parent's child slot identity.
void collapse_to(Node& amb, NodePtr chosen) {
    Node& src = *chosen;
    amb.kind = src.kind;
    amb.keyword_id = src.keyword_id;
    amb.punct_id = src.punct_id;
    amb.text = src.text;
    amb.int_value = src.int_value;
    amb.start_loc = src.start_loc;
    amb.end_loc = src.end_loc;
    amb.children = std::move(src.children);
}

// Match the cast-vs-binop Ambiguous shape and pull out the shared
// inner name. Returns empty path if the shape doesn't match.
//
//   Ambiguous {
//     CastExpr(NAME, UnaryOp(op, ...)),       <- children[0]
//     BinaryOp(op, ParenExpr(NAME), ...)      <- children[1]
//   }
std::vector<std::string_view> cast_ambig_inner_name(const Node& amb) {
    if (amb.children.size() != 2) return {};
    const Node& cast_alt = *amb.children[0];
    if (cast_alt.kind != NodeKind::CastExpr) return {};
    if (cast_alt.children.empty()) return {};
    return path_of(*cast_alt.children[0]);
}

// Match the template-id-vs-comparison Ambiguous shape and pull out the
// template-name path.
//
//   Ambiguous {
//     CallExpr(TemplateId(NAME, …), ArgList(…)),    <- children[0]
//     BinaryOp(>, BinaryOp(<, NAME, …), …)           <- children[1]
//   }
std::vector<std::string_view> template_ambig_name(const Node& amb) {
    if (amb.children.size() != 2) return {};
    const Node& call_alt = *amb.children[0];
    if (call_alt.kind != NodeKind::CallExpr) return {};
    if (call_alt.children.empty()) return {};
    const Node& tid = *call_alt.children[0];
    if (tid.kind != NodeKind::TemplateId) return {};
    if (tid.children.empty()) return {};
    return path_of(*tid.children[0]);
}

bool try_resolve_cast_ambig(Node& amb, Scope* current,
                             const SymbolTable& st) {
    auto path = cast_ambig_inner_name(amb);
    if (path.empty()) return false;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);

    if (!res.found_any() || res.is_ambiguous) return true;  // shape matched

    NodePtr chosen;
    if (res.is_type_only()) {
        chosen = std::move(amb.children[0]);
    } else if (res.is_value_only()) {
        chosen = std::move(amb.children[1]);
    } else {
        return true;
    }
    collapse_to(amb, std::move(chosen));
    return true;
}

bool try_resolve_template_ambig(Node& amb, Scope* current,
                                 const SymbolTable& st) {
    auto path = template_ambig_name(amb);
    if (path.empty()) return false;

    LookupRequest req;
    req.path = std::move(path);
    req.from_scope = current;
    req.kind = LookupKind::Ordinary;
    LookupResult res = lookup(st, req);

    if (!res.found_any() || res.is_ambiguous) return true;

    bool any_template = false;
    for (const Declaration* d : res.candidates) {
        if (d->is_template) { any_template = true; break; }
    }

    NodePtr chosen;
    if (any_template) {
        chosen = std::move(amb.children[0]);   // template-call
    } else {
        chosen = std::move(amb.children[1]);   // binary-op chain
    }
    collapse_to(amb, std::move(chosen));
    return true;
}

void resolve_one(Node& amb, Scope* current, const SymbolTable& st) {
    if (try_resolve_cast_ambig(amb, current, st)) return;
    if (try_resolve_template_ambig(amb, current, st)) return;
    // Unknown Ambiguous shape — leave alone.
}

void walk(SymbolTable& st, Node& node, Scope* current) {
    // Update the scope cursor when entering a scope-introducing node.
    Scope* here = current;
    Scope* maybe = st.scope_for(&node);
    if (maybe) here = maybe;

    if (node.kind == NodeKind::Ambiguous) {
        resolve_one(node, here, st);
        // After resolution, `node` may now be e.g. a BinaryOp containing
        // children that themselves want walking. Re-dispatch.
        if (node.kind != NodeKind::Ambiguous) {
            walk(st, node, here);
            return;
        }
    }

    for (auto& c : node.children) {
        walk(st, *c, here);
    }
}

// Returns true when `(parent, idx)` is the slot that *introduces* the
// declaration's name (and isn't a use of an already-declared name).
// We skip phase-1 binding on those NameRefs because the binding would
// just point the name back at its own Declaration, which adds no
// information and only pollutes diagnostic dumps with `-> self`
// annotations.
bool is_defining_name_slot(NodeKind parent_kind, std::size_t idx) {
    switch (parent_kind) {
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            return idx == 1;
        case NodeKind::ClassDecl:
        case NodeKind::CtorDef:
        case NodeKind::CtorDecl:
        case NodeKind::DtorDef:
        case NodeKind::DtorDecl:
        case NodeKind::ConceptDecl:
        case NodeKind::EnumDecl:
        case NodeKind::Enumerator:
        case NodeKind::NamespaceDecl:
        case NodeKind::TemplateTypeParam:
            return idx == 0;
        case NodeKind::VarDecl:
        case NodeKind::ParamDecl:
        case NodeKind::TemplateNonTypeParam:
            return idx == 1;
        // MemberAccess's second child names a class member; the
        // correct lookup runs against the object's class scope, not
        // the enclosing ordinary scope. Treating it as "defining"
        // here is a bit of a category error (the name *is* a use,
        // not a declaration) but it's the right behavioural knob:
        // the ordinary-lookup pinning that would otherwise pick up
        // a same-named function visible at the call site (e.g.
        // `a.allocate(...)` inside `allocator_traits<allocator<int>>
        // ::allocate`, where the enclosing class also has an
        // `allocate` — that's the recursive-call bug) gets skipped.
        // The IR's `lower_member_access` does the proper
        // object-class member resolution at lower time.
        case NodeKind::MemberAccess:
            return idx == 1;
        // QualifiedName's non-head components name members in the
        // chain's preceding scope; ordinary lookup against the
        // surrounding block would pick up local-var shadows. The
        // QN-level walk above pins the leaf when the chain
        // resolves; when it's left dependent (any head component
        // is a template param), the leaf must stay unbound until
        // post-substitute mark_walk re-fires on the concrete
        // chain. Without this skip, the leaf gets ordinary-
        // resolved to a local — e.g. `Period::num` inside
        // `long long num = Period::num * …` binds `num` to the
        // local var instead of the qualified-name member. CB-48
        // follow-on.
        case NodeKind::QualifiedName:
            return idx > 0;
        // LabelStmt's first child is a label-name, never a use.
        case NodeKind::LabelStmt:
        case NodeKind::GotoStmt:
            // GotoStmt's target is also a label, looked up via a label
            // table — not the ordinary name lookup.
            return idx == 0;
        default:
            return false;
    }
}

// Walk the AST setting `is_dependent` on NameRefs whose lookup
// finds a TemplateParam Declaration. Also captures **phase-1
// bindings** on the NameRef itself: when ordinary lookup at the
// definition's scope yields a single non-dependent Declaration,
// store it on `Node::resolved_decl`. That binding is the C++
// standard's "name was looked up at template definition" and stays
// stable across substitution (deep_copy preserves it).
//
// `parent_kind` / `index_in_parent` carry the AST context so the
// walker can skip NameRefs that introduce a declaration (FuncDef's
// name slot, etc.) — those are not name uses and binding them
// just produces self-references.
//
// Tracks the scope cursor the same way `walk` does. Operates after
// `resolve_ambiguous` so the tree shape is stable.
void mark_walk(SymbolTable& st, Node& node, Scope* current,
               NodeKind parent_kind, std::size_t index_in_parent,
               const Node* parent_node = nullptr) {
    Scope* here = current;
    if (Scope* s = st.scope_for(&node)) here = s;

    const bool defining = is_defining_name_slot(parent_kind, index_in_parent);
    // Type-shape parents — when this NameRef sits in a type position
    // we prefer Type Decls over Function/Variable candidates of the
    // same name. Used to disambiguate the injected-class-name from
    // its own ctor inside the class body (CB-58 follow-on): the
    // ctor registers under the class's name in `by_name`, and
    // walk_chain now also surfaces the class Decl via the
    // injected-class-name rule. ParamDecl is intentionally NOT in
    // this list — the param's TYPE NameRef has parent = type-wrapper
    // (QualifiedType / NameRef-as-type), not ParamDecl itself; and
    // the ParamDecl's NAME slot (idx 1) is a defining position.
    auto is_type_context = [](NodeKind k) {
        switch (k) {
            case NodeKind::QualifiedType:
            case NodeKind::PointerType:
            case NodeKind::ReferenceType:
            case NodeKind::ArrayType:
            case NodeKind::FunctionType:
            case NodeKind::MemberPointerType:
            case NodeKind::BaseSpec:
                return true;
            default:
                return false;
        }
    };
    if (node.kind == NodeKind::NameRef && !node.resolved_decl) {
        LookupRequest req;
        req.path = {node.text};
        req.from_scope = here;
        req.kind = LookupKind::Ordinary;
        LookupResult res = lookup(st, req);
        if (res.found_any() && !res.is_ambiguous) {
            // Dependent flag: every candidate must be dependent for
            // the NameRef to be classified dependent. A mixed set
            // means the call site picks via other context and the
            // dependent half doesn't dictate. We set this even for
            // declaration-name positions (e.g. the `T` in
            // `template<typename T>`) — `T` IS dependent there.
            bool all_dep = true;
            for (const Declaration* d : res.candidates) {
                if (!d->is_dependent) { all_dep = false; break; }
            }
            if (all_dep) {
                node.is_dependent = true;
            } else if (res.candidates.size() == 1 && !defining) {
                // Phase-1 binding: a single, non-dependent candidate
                // is stable — record it. Overload sets are left
                // unbound so the picker can narrow at the call site
                // (and ADL can extend the candidate list with
                // argument-dependent finds). Defining-name positions
                // (FuncDef's name slot etc.) are skipped — they
                // introduce the Declaration rather than refer to it.
                const Declaration* d = res.candidates.front();
                if (!d->is_dependent) {
                    node.resolved_decl = d;
                }
            } else if (!defining && is_type_context(parent_kind)) {
                // Type-position NameRef with multiple candidates —
                // prefer the unique non-dependent, non-specialization
                // Type Decl, ignoring Function / Variable candidates
                // (the ctor that shares the class's name, or a same-
                // named static-data member). Lets `X` resolve to the
                // injected class type inside X's body even when the
                // class scope's by_name also carries `X(...)` ctor
                // entries. Specialization Decls are skipped — the
                // primary template's Decl is the canonical type entry
                // and the existing instantiator routes specialization
                // dispatch through the primary's specialization list.
                const Declaration* type_pick = nullptr;
                bool multiple_types = false;
                for (const Declaration* d : res.candidates) {
                    if (!d || d->is_dependent) continue;
                    if (d->kind != DeclKind::Type) continue;
                    if (d->is_specialization) continue;
                    if (type_pick && type_pick != d) {
                        multiple_types = true;
                        break;
                    }
                    type_pick = d;
                }
                if (type_pick && !multiple_types) {
                    node.resolved_decl = type_pick;
                }
            }
        }
    } else if (node.kind == NodeKind::QualifiedName && !node.resolved_decl
               && node.children.size() >= 2) {
        // Multi-component lookup for `A::B::…` when the leading
        // component is concrete. Post-substitute this also handles
        // `T::value_type` after the template-param T was replaced by
        // a concrete class — the alias / member resolves to a stable
        // Declaration that lower_type / the picker can consume.
        // Skip when any component is dependent (the whole name is
        // dependent and only phase-2 / instance-time substitution
        // can pin it down) or non-NameRef-shaped (template-id
        // components live under a richer rule and the multi-step
        // walk_chain doesn't model them — except the leading-
        // TemplateId variant handled below).
        LookupRequest req;
        req.path.reserve(node.children.size());
        bool ok = true;
        bool any_template_id = false;
        for (std::size_t k = 0; k < node.children.size(); ++k) {
            const auto& c = node.children[k];
            if (!c) { ok = false; break; }
            if (c->kind == NodeKind::NameRef) {
                if (c->is_dependent) { ok = false; break; }
                req.path.push_back(c->text);
            } else if (c->kind == NodeKind::TemplateId
                       && k + 1 < node.children.size()) {
                // `…::Tmpl<args>::member` form (allowed at any
                // non-leaf position). The instantiator registers
                // each concrete instance under its canonical
                // spelling (e.g. `allocator_traits<allocator
                // <int>>`) **in the namespace where the primary
                // lives** — `std::` for `allocator_traits`. So
                // when the TemplateId's head is itself a
                // QualifiedName (`std::allocator_traits<…>`), the
                // namespace prefix has to become *separate* path
                // components so `walk_chain` first descends into
                // `std` and only then looks up the bare
                // `allocator_traits<…>` registered there. Without
                // the split the lookup would search for a literal
                // `"std::allocator_traits<allocator<int>>"`
                // identifier (which doesn't exist — the symbol
                // is filed as `"allocator_traits<allocator<int>>"`
                // inside the std namespace scope).
                if (c->is_dependent) { ok = false; break; }
                if (c->children.empty()) { ok = false; break; }
                const Node& head = *c->children[0];
                std::string leaf_spell;
                if (head.kind == NodeKind::NameRef) {
                    // Unqualified TemplateId head — spell the whole
                    // node as one path entry.
                    if (!spell_canonical(*c, leaf_spell)) {
                        ok = false; break;
                    }
                    req.path.push_back(st.intern(leaf_spell));
                } else if (head.kind == NodeKind::QualifiedName) {
                    // Qualified head — push each prefix NameRef as
                    // its own path entry, then spell the leaf
                    // template-id (`Name<args>`) without the
                    // namespace qualifier and push that as the
                    // final TID path entry.
                    if (head.children.empty()) { ok = false; break; }
                    for (std::size_t hi = 0; hi + 1 < head.children.size(); ++hi) {
                        const auto& hc = head.children[hi];
                        if (!hc || hc->kind != NodeKind::NameRef
                            || hc->is_dependent) { ok = false; break; }
                        req.path.push_back(hc->text);
                    }
                    if (!ok) break;
                    const Node& head_leaf = *head.children.back();
                    if (head_leaf.kind != NodeKind::NameRef) {
                        ok = false; break;
                    }
                    leaf_spell.append(head_leaf.text.data(),
                                       head_leaf.text.size());
                    leaf_spell += '<';
                    if (c->children.size() >= 2) {
                        const Node& args = *c->children[1];
                        for (std::size_t i = 0; i < args.children.size(); ++i) {
                            if (i) leaf_spell += ", ";
                            if (!args.children[i]
                                || !spell_canonical(*args.children[i], leaf_spell)) {
                                ok = false; break;
                            }
                        }
                        if (!ok) break;
                    }
                    leaf_spell += '>';
                    req.path.push_back(st.intern(leaf_spell));
                } else {
                    ok = false; break;
                }
                any_template_id = true;
            } else {
                ok = false; break;
            }
        }
        if (ok) {
            req.from_scope = here;
            req.kind = LookupKind::Ordinary;
            LookupResult res = lookup(st, req);
            const Declaration* picked = nullptr;
            if (res.found_any() && !res.is_ambiguous) {
                if (res.candidates.size() == 1) {
                    picked = res.candidates.front();
                } else if (any_template_id
                           && parent_kind == NodeKind::CallExpr
                           && index_in_parent == 0
                           && parent_node) {
                    // Multi-candidate QN+TID callee — disambiguate
                    // by the parent CallExpr's arg count. Each
                    // overload's `ast_node` is a FuncDef with a
                    // ParamList at children[2]; count its
                    // ParamDecls and match against the call's
                    // ArgList. Only used as a tiebreak (not full
                    // overload ranking) — sufficient for the
                    // `allocator_traits::allocate(a, n)` vs
                    // `allocate(a, n, hint)` pair, which the
                    // standard distinguishes purely by arity.
                    // The richer ranking lives in
                    // `resolve_overloads`; this is the QN+TID
                    // shortcut so a call-site whose target
                    // wasn't pinned earlier still resolves
                    // before lower runs.
                    std::size_t call_arg_count = 0;
                    if (parent_node->children.size() >= 2
                        && parent_node->children[1]
                        && parent_node->children[1]->kind
                                == NodeKind::ArgList) {
                        for (const auto& a :
                                parent_node->children[1]->children) {
                            if (a) ++call_arg_count;
                        }
                    }
                    for (const Declaration* c : res.candidates) {
                        if (!c || !c->ast_node) continue;
                        const Node& a = *c->ast_node;
                        if (a.kind != NodeKind::FuncDef
                            && a.kind != NodeKind::FuncDecl) continue;
                        if (a.children.size() < 3
                            || !a.children[2]
                            || a.children[2]->kind != NodeKind::ParamList) continue;
                        std::size_t pc = 0;
                        for (const auto& pd : a.children[2]->children) {
                            if (pd && pd->kind == NodeKind::ParamDecl) ++pc;
                        }
                        if (pc == call_arg_count) {
                            picked = c;
                            break;
                        }
                    }
                }
            }
            if (picked) {
                node.resolved_decl = picked;
                // Pin the leaf-NameRef as well when the head is a
                // TemplateId: the IR's call-expr lowering reads
                // `resolved_decl` off the QN-leaf to pick the
                // target Function, and the walker below won't
                // recurse a NameRef leaf carrying no `is_dependent`
                // hint into the same lookup path.
                if (any_template_id
                    && !node.children.empty()
                    && node.children.back()
                    && node.children.back()->kind == NodeKind::NameRef
                    && !node.children.back()->resolved_decl) {
                    node.children.back()->resolved_decl = picked;
                }
            }
        }
    }

    for (std::size_t i = 0; i < node.children.size(); ++i) {
        if (node.children[i]) {
            mark_walk(st, *node.children[i], here, node.kind, i, &node);
        }
    }
}

}  // namespace

void resolve_ambiguous(SymbolTable& st, Node& root) {
    walk(st, root, &st.root());
}

void mark_dependent_names(SymbolTable& st, Node& root) {
    mark_walk(st, root, &st.root(), NodeKind::Root, 0);
}

void mark_dependent_names_with_instances(SymbolTable& st, Node& root,
                                          InstanceRegistry& registry) {
    mark_walk(st, root, &st.root(), NodeKind::Root, 0);
    // Iterate by index rather than range-for so we still cover any
    // instance entries appended during the walk (none today, but
    // future passes that lazily materialise from the resolver
    // shouldn't silently lose coverage). Snapshot the size up front
    // — a walk that triggers new instantiation can extend the
    // registry, and we want those new bodies covered on this same
    // pass.
    for (std::size_t i = 0; i < registry.entries().size(); ++i) {
        const auto& inst = registry.entries()[i];
        if (!inst || inst->pruned || !inst->tree) continue;
        // For a function-template instance whose decl was registered
        // inside a class scope (member-template-of-class-template
        // instance), start the walk at that class scope so unqualified
        // field references (`first_`) in the substituted body re-resolve
        // to the class instance's field rather than failing through
        // root scope. Without this, member templates of class templates
        // lose their class context for field lookup once substitute
        // drops the primary's Variable pins per CB-75. CB-135 follow-on.
        Scope* start = &st.root();
        if (inst->decl && inst->decl->owning_scope
            && inst->decl->owning_scope->kind == ScopeKind::Class) {
            start = inst->decl->owning_scope;
        }
        mark_walk(st, *inst->tree, start, NodeKind::Root, 0);
    }
}
