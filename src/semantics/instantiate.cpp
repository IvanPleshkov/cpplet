#include "semantics/instantiate.h"

#include "diagnostics/diagnostics.h"
#include "semantics/declaration.h"
#include "semantics/deduce.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
#include "semantics/specialize.h"
#include "semantics/substitute.h"
#include "semantics/symbol_table.h"

#include <deque>
#include <ostream>
#include <utility>

namespace {

// Canonical-spelling helper. Same shape as compiler.cpp's `spell()`,
// duplicated here so the instantiator doesn't pull in the
// compiler-driver layer. Two TemplateIds that should yield the same
// instance map to the same string.
void spell(const Node& n, std::string& out) {
    switch (n.kind) {
        case NodeKind::BuiltinType: {
            const std::uint8_t m = n.type_modifiers;
            if (m == 0) {
                out += keyword_spelling(n.keyword_id);
                return;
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
            emit(keyword_spelling(n.keyword_id));
            return;
        }
        case NodeKind::NameRef:
            out.append(n.text.data(), n.text.size());
            return;
        case NodeKind::QualifiedName:
            for (std::size_t i = 0; i < n.children.size(); ++i) {
                if (i) out += "::";
                spell(*n.children[i], out);
            }
            return;
        case NodeKind::TemplateId:
            if (!n.children.empty()) spell(*n.children[0], out);
            out += '<';
            if (n.children.size() >= 2) {
                const Node& args = *n.children[1];
                for (std::size_t i = 0; i < args.children.size(); ++i) {
                    if (i) out += ", ";
                    spell(*args.children[i], out);
                }
            }
            out += '>';
            return;
        case NodeKind::PointerType:
            if (!n.children.empty()) spell(*n.children[0], out);
            out += '*';
            return;
        case NodeKind::ReferenceType:
            if (!n.children.empty()) spell(*n.children[0], out);
            out += '&';
            return;
        case NodeKind::QualifiedType:
            out += keyword_spelling(n.keyword_id);
            out += ' ';
            if (!n.children.empty()) spell(*n.children[0], out);
            return;
        case NodeKind::IntegerLit:
            out += std::to_string(n.int_value);
            return;
        case NodeKind::BoolLit:
            out += (n.keyword_id == KeywordId::True) ? "true" : "false";
            return;
        default:
            out += "<expr>";
            return;
    }
}

// True if any node in `subtree` carries the `is_dependent` flag. Used
// to skip TemplateIds whose args are still dependent on an enclosing
// template — those must wait until the outer template is itself
// instantiated.
bool has_dependent(const Node& subtree) {
    if (subtree.is_dependent) return true;
    for (const auto& c : subtree.children) {
        if (has_dependent(*c)) return true;
    }
    return false;
}

// Pull the template-name from a TemplateId's first child.
std::string_view template_name_of(const Node& template_id) {
    if (template_id.children.empty()) return {};
    const Node& head = *template_id.children[0];
    if (head.kind == NodeKind::NameRef) return head.text;
    if (head.kind == NodeKind::QualifiedName
        && !head.children.empty()
        && head.children.back()->kind == NodeKind::NameRef) {
        return head.children.back()->text;
    }
    return {};
}

// Walk `n`, indexing every TemplateDecl by the wrapped declaration's
// name. The map points at the TemplateDecl node so we can recover
// both the parameter list and the wrapped decl.
void collect_templates(const Node& n,
                        std::unordered_map<std::string_view, const Node*>& out) {
    if (n.kind == NodeKind::TemplateDecl && n.children.size() >= 2) {
        const Node* wrapped_p = template_wrapped_decl(n);
        if (!wrapped_p) {
            for (const auto& c : n.children) collect_templates(*c, out);
            return;
        }
        const Node& wrapped = *wrapped_p;
        std::string_view nm;
        if (wrapped.kind == NodeKind::FuncDef
            || wrapped.kind == NodeKind::FuncDecl) {
            if (wrapped.children.size() >= 2
                && wrapped.children[1]->kind == NodeKind::NameRef) {
                nm = wrapped.children[1]->text;
            }
        } else if (wrapped.kind == NodeKind::ClassDecl) {
            if (!wrapped.children.empty()
                && wrapped.children[0]->kind == NodeKind::NameRef) {
                nm = wrapped.children[0]->text;
            }
        }
        if (!nm.empty() && out.find(nm) == out.end()) out[nm] = &n;
    }
    for (const auto& c : n.children) collect_templates(*c, out);
}

bool build_mapping(const Node& template_decl, const Node& template_id,
                    SubstitutionMap& out, SubstitutionPackMap& out_packs) {
    if (template_decl.children.size() < 2) return false;
    if (template_id.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node& args = *template_id.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;

    // Locate the (at most one) pack template-param. Pack position
    // may be anywhere (head, middle, tail). Multiple packs in the
    // same list are ill-formed.
    std::size_t pack_idx = SIZE_MAX;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        if (params.children[i]->is_pack) {
            if (pack_idx != SIZE_MAX) return false;
            pack_idx = i;
        }
    }
    const std::size_t head_count =
        (pack_idx == SIZE_MAX) ? params.children.size() : pack_idx;
    const std::size_t tail_count =
        (pack_idx == SIZE_MAX) ? 0
                                 : (params.children.size() - pack_idx - 1);
    if (pack_idx == SIZE_MAX) {
        if (params.children.size() != args.children.size()) return false;
    } else {
        if (args.children.size() < head_count + tail_count) return false;
    }

    auto param_name = [](const Node& p) -> const Node* {
        if (p.kind == NodeKind::TemplateTypeParam) {
            if (!p.children.empty()) return p.children[0].get();
        } else if (p.kind == NodeKind::TemplateNonTypeParam) {
            if (p.children.size() >= 2) return p.children[1].get();
        }
        return nullptr;
    };

    // Head positions.
    for (std::size_t i = 0; i < head_count; ++i) {
        const Node* name_node = param_name(*params.children[i]);
        if (!name_node || name_node->kind != NodeKind::NameRef) return false;
        out[name_node->text] = args.children[i].get();
    }
    // Tail positions: last `tail_count` params bind to last
    // `tail_count` args.
    if (tail_count > 0) {
        const std::size_t tail_arg_base =
            args.children.size() - tail_count;
        for (std::size_t k = 0; k < tail_count; ++k) {
            const Node* name_node =
                param_name(*params.children[pack_idx + 1 + k]);
            if (!name_node || name_node->kind != NodeKind::NameRef) return false;
            out[name_node->text] = args.children[tail_arg_base + k].get();
        }
    }
    // Pack absorbs the middle.
    if (pack_idx != SIZE_MAX) {
        const Node* name_node = param_name(*params.children[pack_idx]);
        if (!name_node || name_node->kind != NodeKind::NameRef) return false;
        auto& pack_list = out_packs[name_node->text];
        const std::size_t pack_end =
            args.children.size() - tail_count;
        for (std::size_t i = head_count; i < pack_end; ++i) {
            pack_list.push_back(args.children[i].get());
        }
    }
    return true;
}

// One pending request: which TemplateDecl to expand, which TemplateId
// triggered it (used to compute the canonical name + mapping), and
// the depth at which the request was queued (top-level = 1).
//
// `owned_template_id` holds storage for synthesised TemplateId nodes
// produced by slice-7 deduction; for explicit `f<args>` calls it
// stays null and `template_id` points into the source AST.
struct Request {
    const Node* template_decl;
    const Node* template_id;
    NodePtr owned_template_id;
    int depth;
};

void scan_for_requests(const Node& n,
                       const std::unordered_map<std::string_view, const Node*>& templates,
                       int depth,
                       std::deque<Request>& queue) {
    if (n.kind == NodeKind::TemplateId && n.children.size() >= 2) {
        const std::string_view nm = template_name_of(n);
        auto it = templates.find(nm);
        if (it != templates.end()) {
            // Skip dependent args — those will be queued after the
            // outer template gets instantiated.
            if (!has_dependent(*n.children[1])) {
                queue.push_back(Request{it->second, &n, nullptr, depth});
            }
        }
    }
    for (const auto& c : n.children) {
        scan_for_requests(*c, templates, depth, queue);
    }
}

// Synthesize a `TemplateId(NameRef(template-name), TemplateArgList(deduced-args))`
// node from a successful deduction.  The new node's children own
// deep-copies of the deduced types; the template name is taken from
// the wrapped declaration's NameRef (start_loc inherited so the
// canonical-spelling helper's source-location heuristic stays sane).
// Pretty-print an OperatorName as `operator+`, `operator()` etc.
// Mirrors the table in scope_builder.cpp; kept local so the
// canonical-name builder doesn't pull in scope_builder.
std::string spell_operator_name(const Node& op) {
    if (op.keyword_id == KeywordId::New) return "operator new";
    if (op.keyword_id == KeywordId::Delete) return "operator delete";
    std::string out = "operator";
    switch (op.punct_id) {
        case PunctuatorId::LeftParen:   return out + "()";
        case PunctuatorId::LeftBracket: return out + "[]";
        case PunctuatorId::Plus:        return out + "+";
        case PunctuatorId::Minus:       return out + "-";
        case PunctuatorId::Star:        return out + "*";
        case PunctuatorId::Slash:       return out + "/";
        case PunctuatorId::Percent:     return out + "%";
        case PunctuatorId::Amp:         return out + "&";
        case PunctuatorId::Pipe:        return out + "|";
        case PunctuatorId::Caret:       return out + "^";
        case PunctuatorId::Tilde:       return out + "~";
        case PunctuatorId::LogicalNot:  return out + "!";
        case PunctuatorId::Assign:      return out + "=";
        case PunctuatorId::Less:        return out + "<";
        case PunctuatorId::Greater:     return out + ">";
        case PunctuatorId::Equal:       return out + "==";
        case PunctuatorId::NotEqual:    return out + "!=";
        case PunctuatorId::LessEqual:   return out + "<=";
        case PunctuatorId::GreaterEqual:return out + ">=";
        case PunctuatorId::LogicalAnd:  return out + "&&";
        case PunctuatorId::LogicalOr:   return out + "||";
        case PunctuatorId::LeftShift:   return out + "<<";
        case PunctuatorId::RightShift:  return out + ">>";
        case PunctuatorId::Arrow:       return out + "->";
        case PunctuatorId::PlusPlus:    return out + "++";
        case PunctuatorId::MinusMinus:  return out + "--";
        case PunctuatorId::Comma:       return out + ",";
        default: return out;
    }
}

NodePtr synth_template_id(const Node& template_decl,
                           const SubstitutionMap& mapping,
                           SymbolTable& st,
                           const SubstitutionPackMap& pack_mapping = {}) {
    const Node* wrapped_p = template_wrapped_decl(template_decl);
    if (!wrapped_p) return nullptr;
    const Node& wrapped = *wrapped_p;
    const Node* tmpl_name_node = nullptr;
    if (wrapped.kind == NodeKind::FuncDef
        || wrapped.kind == NodeKind::FuncDecl) {
        if (wrapped.children.size() >= 2) {
            const Node& name_slot = *wrapped.children[1];
            if (name_slot.kind == NodeKind::NameRef
                || name_slot.kind == NodeKind::OperatorName) {
                tmpl_name_node = &name_slot;
            }
        }
    } else if (wrapped.kind == NodeKind::ClassDecl) {
        if (!wrapped.children.empty()
            && wrapped.children[0]->kind == NodeKind::NameRef) {
            tmpl_name_node = wrapped.children[0].get();
        }
    }
    if (!tmpl_name_node) return nullptr;

    auto tid = std::make_unique<Node>();
    tid->kind = NodeKind::TemplateId;
    tid->start_loc = template_decl.start_loc;
    tid->end_loc = template_decl.end_loc;

    auto head = std::make_unique<Node>();
    head->kind = NodeKind::NameRef;
    if (tmpl_name_node->kind == NodeKind::OperatorName) {
        // OperatorName has no text — synthesise the canonical
        // `operator<…>` spelling so the instance's canonical name
        // (and the instance dump) is readable.
        head->text = st.intern(spell_operator_name(*tmpl_name_node));
    } else {
        head->text = tmpl_name_node->text;
    }
    head->start_loc = tmpl_name_node->start_loc;
    head->end_loc = tmpl_name_node->end_loc;
    tid->children.push_back(std::move(head));

    auto args = std::make_unique<Node>();
    args->kind = NodeKind::TemplateArgList;
    args->start_loc = template_decl.start_loc;
    args->end_loc = template_decl.end_loc;

    // Emit args in TemplateParamList order so canonical spelling is
    // stable across runs. For pack template params, the pack's
    // elements expand inline as separate args.
    const Node& params = *template_decl.children[0];
    for (const auto& p : params.children) {
        const Node* name_node = nullptr;
        if (p->kind == NodeKind::TemplateTypeParam) {
            if (!p->children.empty()) name_node = p->children[0].get();
        } else if (p->kind == NodeKind::TemplateNonTypeParam) {
            if (p->children.size() >= 2) name_node = p->children[1].get();
        }
        if (!name_node) continue;
        if (p->is_pack) {
            auto pit = pack_mapping.find(name_node->text);
            if (pit == pack_mapping.end()) continue;  // empty pack
            for (const Node* elem : pit->second) {
                args->children.push_back(deep_copy(*elem));
            }
            continue;
        }
        auto it = mapping.find(name_node->text);
        if (it == mapping.end()) return nullptr;
        args->children.push_back(deep_copy(*it->second));
    }
    tid->children.push_back(std::move(args));
    return tid;
}

}  // namespace

const Instance* InstanceRegistry::find(std::string_view canonical_name) const {
    auto it = by_name_.find(canonical_name);
    return it == by_name_.end() ? nullptr : it->second;
}

Instance* InstanceRegistry::add(std::string name, NodePtr tree, int depth) {
    auto entry = std::make_unique<Instance>();
    entry->name = std::move(name);
    entry->tree = std::move(tree);
    entry->depth = depth;
    Instance* raw = entry.get();
    // Map key uses the moved-in name's storage — stable for the
    // entry's lifetime.
    by_name_[std::string_view(raw->name)] = raw;
    entries_.push_back(std::move(entry));
    return raw;
}

namespace {

// Single-instance materialisation: substitute, register, alias. Does
// NOT scan the new instance body for nested instantiations — that's
// the caller's job. Returns the materialised Instance (which the
// caller can inspect for pruning / Declaration / tree), or nullptr
// on depth-overflow / mapping-malformed / cache-hit-not-real-decl.
Instance* materialize_one(const Node& template_decl,
                          const SubstitutionMap& mapping,
                          const SubstitutionPackMap& pack_mapping,
                          SymbolTable& st,
                          InstanceRegistry& registry,
                          Diagnostics& diagnostics,
                          int depth,
                          int max_depth) {
    if (depth > max_depth) {
        diagnostics.error({},
            "instantiation depth exceeded (max=" + std::to_string(max_depth)
            + "); aborting expansion of further requests in this chain");
        return nullptr;
    }
    if (template_decl.children.size() < 2) return nullptr;

    // Compute canonical name via a synthesised TemplateId mirror of
    // the mapping so naming is stable regardless of whether the
    // request came from an explicit `f<T>` or implicit deduction.
    NodePtr synth = synth_template_id(template_decl, mapping, st, pack_mapping);
    if (!synth) return nullptr;
    std::string canonical;
    spell(*synth, canonical);
    // Member-template canonicalisation: when this template_decl is a
    // class-member function template (e.g. `template<class T, class U>
    // operator()(T&&, U&&)` inside `equal_to<void>`), prefix the
    // canonical name with the enclosing class's spelling. Without this,
    // two unrelated classes' same-named member templates (e.g.
    // `A<void>::operator()<int, int>` and `B<void>::operator()<int,
    // int>`) collide in the registry under `operator()<int, int>` and
    // every call after the first reuses whichever instance won the
    // race. We resolve the enclosing class via the template's primary
    // Declaration's `owning_scope`'s `owning_decl`, which carries the
    // class's already-mangled canonical name (`equal_to<void>`,
    // `Box<int>`, …).
    if (Declaration* func_decl = st.primary_for_template_decl(&template_decl)) {
        if (func_decl->owning_scope
            && func_decl->owning_scope->kind == ScopeKind::Class
            && func_decl->owning_scope->owning_decl) {
            const Declaration* cls_decl = func_decl->owning_scope->owning_decl;
            if (!cls_decl->name.empty()) {
                std::string prefixed;
                prefixed.reserve(cls_decl->name.size() + 2 + canonical.size());
                prefixed.append(cls_decl->name.data(), cls_decl->name.size());
                prefixed.append("::");
                prefixed.append(canonical);
                canonical = std::move(prefixed);
            }
        }
    }
    if (Instance* existing = const_cast<Instance*>(registry.find(canonical))) {
        return existing;
    }

    // Specialisation lookup: if the primary template has an explicit
    // or partial specialisation matching this mapping, materialise
    // from the spec's body instead of the primary's. The canonical
    // name (`f<int>`, `Box<int*>`) stays the same — only the body
    // (and the substitution map applied to it) changes.
    //
    // For an explicit spec, the returned spec_mapping is empty —
    // substitute deep-copies the spec body verbatim.
    // For a partial spec, the returned spec_mapping holds bindings
    // for the spec's own template parameters (e.g. `T → int` when
    // a `template<T> struct Box<T*>` matched `Box<int*>`).
    const Node* body_source = template_wrapped_decl(template_decl);
    if (!body_source) return nullptr;
    SubstitutionMap effective_mapping = mapping;
    SubstitutionPackMap effective_pack_mapping = pack_mapping;
    SpecMatch spec_match;
    if (Declaration* primary =
            st.primary_for_template_decl(&template_decl)) {
        // Spec matching runs against the user's actual arg list (the
        // synthesised TemplateArgList we just built for canonical
        // naming carries that information). For variadic primaries
        // this list has pack elements already inlined.
        std::vector<const Node*> requested_args;
        if (synth && synth->children.size() >= 2
            && synth->children[1]->kind == NodeKind::TemplateArgList) {
            for (const auto& c : synth->children[1]->children) {
                requested_args.push_back(c.get());
            }
        }
        spec_match = select_specialization(st, *primary, requested_args);
        if (spec_match.spec) {
            body_source = spec_match.spec->ast_node;
            effective_mapping = std::move(spec_match.spec_mapping);
            effective_pack_mapping = std::move(spec_match.spec_pack_mapping);
        }
    }

    // From here on, instead of `pack_mapping` use
    // `effective_pack_mapping` (might have been replaced with the
    // matched spec's pack bindings).
    (void)pack_mapping;
    // Function parameter pack expansion: when the wrapped decl is a
    // FuncDef / FuncDecl whose ParamList contains a pack ParamDecl,
    // expand that ParamDecl into N concrete ParamDecls with fresh
    // identifier names (`<orig>_0`, `<orig>_1`, …), and add a
    // function-pack binding (`<orig>` → list of fresh-name NameRefs)
    // to `combined_pack`. Subsequent substitute() then expands any
    // `args...` body references via the combined map.
    //
    // The expansion mutates a deep-copy of the body — we never touch
    // the source template tree.
    NodePtr local_body = deep_copy(*body_source);
    SubstitutionPackMap combined_pack = effective_pack_mapping;
    if (local_body->kind == NodeKind::FuncDef
        || local_body->kind == NodeKind::FuncDecl) {
        if (local_body->children.size() >= 3
            && local_body->children[2]->kind == NodeKind::ParamList) {
            Node& pl = *local_body->children[2];
            std::vector<NodePtr> new_children;
            new_children.reserve(pl.children.size());
            for (auto& pd_ptr : pl.children) {
                if (pd_ptr->kind != NodeKind::ParamDecl || !pd_ptr->is_pack) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
                Node& pd = *pd_ptr;
                if (pd.children.size() < 1) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
                const Node& pack_type = *pd.children[0];
                if (pack_type.kind != NodeKind::NameRef) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
                auto pit = effective_pack_mapping.find(pack_type.text);
                if (pit == effective_pack_mapping.end()) {
                    new_children.push_back(std::move(pd_ptr));
                    continue;
                }
                const std::vector<const Node*>& elements = pit->second;
                std::string_view func_pack_name;
                if (pd.children.size() >= 2
                    && pd.children[1]->kind == NodeKind::NameRef) {
                    func_pack_name = pd.children[1]->text;
                }
                // Generate one ParamDecl per pack element.
                std::vector<const Node*> fresh_refs;
                for (std::size_t e = 0; e < elements.size(); ++e) {
                    auto npd = std::make_unique<Node>();
                    npd->kind = NodeKind::ParamDecl;
                    npd->start_loc = pd.start_loc;
                    npd->end_loc = pd.end_loc;
                    // Concrete type (deep-copy from pack_mapping element).
                    npd->children.push_back(deep_copy(*elements[e]));
                    // Fresh identifier `<func_pack_name>_<i>`.
                    if (!func_pack_name.empty()) {
                        std::string fresh_str;
                        fresh_str.reserve(func_pack_name.size() + 4);
                        fresh_str.append(func_pack_name.data(), func_pack_name.size());
                        fresh_str.push_back('_');
                        fresh_str += std::to_string(e);
                        auto fresh_name = std::make_unique<Node>();
                        fresh_name->kind = NodeKind::NameRef;
                        fresh_name->text = st.intern(fresh_str);
                        fresh_name->start_loc = pd.start_loc;
                        fresh_name->end_loc = pd.end_loc;
                        fresh_refs.push_back(fresh_name.get());
                        npd->children.push_back(std::move(fresh_name));
                    }
                    new_children.push_back(std::move(npd));
                }
                if (!func_pack_name.empty()) {
                    auto& list = combined_pack[func_pack_name];
                    for (const Node* n : fresh_refs) list.push_back(n);
                }
                // pd_ptr is now empty (its contents moved into the npd
                // copies above for type/name slots — but actually we
                // *deep_copied* from elements and built fresh names, so
                // pd_ptr's data is still intact and would be leaked.
                // Discard it by not appending — local_body keeps the
                // ownership chain via children swap below.
            }
            pl.children = std::move(new_children);
        }
    }

    SubstitutionResult sub_result =
        substitute(*local_body, effective_mapping, combined_pack);
    Instance* inst = registry.add(std::move(canonical),
                                   std::move(sub_result.tree),
                                   depth);

    // SFINAE-shape failure. Per [temp.deduct]/8, "deduction failure"
    // makes a candidate non-viable — this is *normal* template overload
    // resolution flow, not a diagnostic. Keep the instance entry so
    // `--dump-instantiations` can show the ill-formed tree under
    // `== Pruned: name ==`, but emit no stderr note: the SFINAE prune
    // is silent, like the standard requires.
    if (!sub_result.ok) {
        inst->pruned = true;
        (void)diagnostics;
        return inst;
    }

    // The outer scope is the same scope the original TemplateDecl
    // lived in — for this slice templates live at file scope (Root).
    // When templates appear inside a namespace, the instance should
    // land in the same namespace; deferred.
    Scope* outer = &st.root();

    // Rewrite the wrapped declaration's name slot to a plain NameRef
    // carrying the canonical mangled name. This serves two purposes:
    //   - The scope builder registers the Declaration under the
    //     right (mangled) name.
    //   - For specs whose source body had a TemplateId name slot
    //     (`f<int>` / `Box<int>`), collapsing it to a NameRef stops
    //     `scan_for_requests` from treating the instance's own head
    //     as a re-instantiation request and recursing forever.
    auto rewrite_name = [&](std::size_t idx) {
        if (inst->tree->children.size() <= idx) return;
        Node& slot = *inst->tree->children[idx];
        if (slot.kind == NodeKind::NameRef) {
            slot.text = std::string_view(inst->name);
        } else if (slot.kind == NodeKind::TemplateId
                    || slot.kind == NodeKind::OperatorName) {
            // Replace the original name (TemplateId for class
            // partial-spec heads, OperatorName for generic-lambda
            // `operator()`) with a fresh NameRef carrying the
            // canonical instance name.
            auto fresh_name = std::make_unique<Node>();
            fresh_name->kind = NodeKind::NameRef;
            fresh_name->text = std::string_view(inst->name);
            fresh_name->start_loc = slot.start_loc;
            fresh_name->end_loc = slot.end_loc;
            inst->tree->children[idx] = std::move(fresh_name);
        }
    };
    const NodeKind wk = inst->tree->kind;
    if (wk == NodeKind::FuncDef || wk == NodeKind::FuncDecl) {
        rewrite_name(1);
    } else if (wk == NodeKind::ClassDecl) {
        rewrite_name(0);
    }

    register_declaration(st, *inst->tree, outer);

    // Recover the freshly-added Declaration so the Instance has a
    // back-pointer. find_direct returns the per-name overload set;
    // the last entry is the one we just added.
    if (const auto* hit = outer->find_direct(std::string_view(inst->name));
            hit && !hit->empty()) {
        inst->decl = hit->back();
        // Mark the instance Decl as a specialization so the slice-7
        // overload picker can prefer user-written concrete decls
        // over auto-generated ones on a tie.
        inst->decl->is_specialization = true;
        // Back-pointer to the primary template Declaration. C++26
        // reflection's `template_of(^^Spec)` reads this to recover
        // the primary — without it, the Tier 12 fold returns the
        // spec itself and `template_of(substitute(^^Tmpl,…)) ==
        // ^^Tmpl` fails at runtime. Resolved through the same
        // `template_ast_to_primary_` map the spec-matcher above uses.
        inst->decl->specialization_of =
            st.primary_for_template_decl(&template_decl);
    }

    // Expose the instance under the bare template name too so an
    // `f(x)` call (which looks up `f`, not `f<int>`) finds the
    // deduced specialization in its candidate set. The alias Decl
    // shares the instance's `ast_node` so dedup-by-ast_node logic
    // in the picker still works.
    const Node& wrapped_orig = *template_decl.children[1];
    std::string_view bare_name;
    if (wrapped_orig.kind == NodeKind::FuncDef
        || wrapped_orig.kind == NodeKind::FuncDecl) {
        if (wrapped_orig.children.size() >= 2
            && wrapped_orig.children[1]->kind == NodeKind::NameRef) {
            bare_name = wrapped_orig.children[1]->text;
        }
    } else if (wrapped_orig.kind == NodeKind::ClassDecl) {
        if (!wrapped_orig.children.empty()
            && wrapped_orig.children[0]->kind == NodeKind::NameRef) {
            bare_name = wrapped_orig.children[0]->text;
        }
    }
    if (!bare_name.empty() && bare_name != std::string_view(inst->name)) {
        DeclKind dk = DeclKind::Variable;
        if (wrapped_orig.kind == NodeKind::FuncDef
            || wrapped_orig.kind == NodeKind::FuncDecl) {
            dk = DeclKind::Function;
        } else if (wrapped_orig.kind == NodeKind::ClassDecl) {
            dk = DeclKind::Type;
        }
        Declaration* alias = st.make_declaration(bare_name, dk,
                                                 outer, inst->tree.get());
        alias->is_specialization = true;
        // Same back-pointer to the primary template that the
        // canonical-name spec carries. Reflection's `template_of`
        // walks `specialization_of` to recover the primary, so the
        // alias (returned by `instantiate_on_demand` for class
        // templates) must thread it too.
        alias->specialization_of =
            st.primary_for_template_decl(&template_decl);
        alias->location = inst->tree->start_loc;
        inst->bare_name_alias = alias;
    }

    // Resolve any Ambiguous and re-mark dependent inside the instance.
    // Usually a no-op (substituted args are concrete) but matters when
    // the args themselves contained dependent shapes the outer
    // template's resolver hadn't seen.
    resolve_ambiguous(st, *inst->tree);
    mark_dependent_names(st, *inst->tree);

    return inst;
}

}  // namespace

int instantiate_all(SymbolTable& st,
                    InstanceRegistry& registry,
                    Diagnostics& diagnostics,
                    Node& root,
                    int max_depth) {
    std::unordered_map<std::string_view, const Node*> templates;
    collect_templates(root, templates);

    std::deque<Request> queue;
    // Only explicit-TemplateId requests are pre-materialised here.
    // Implicit deduction from `f(args)` calls is handled later by the
    // C3 overload picker through `instantiate_on_demand`, so partial-
    // ordering tie-breaks across overloaded function templates work
    // uniformly (an earlier batch-pass version pre-picked one template
    // by name and hid the rest from the picker).
    scan_for_requests(root, templates, /*depth=*/1, queue);

    // Pick up instances created previously (e.g. by the C3 picker
    // through `instantiate_on_demand` during a prior
    // `resolve_overloads` cycle) whose substituted bodies haven't yet
    // been scanned for nested explicit TemplateIds. Without this an
    // instance like `wrap<int>` — created on-demand from a call
    // `wrap(1, 2)` — would never trigger materialisation of nested
    // class-template references such as `LessTmpl<int>` in the body,
    // leaving the IR's class lookup unable to resolve the variable's
    // type. Scanning here is idempotent: the `scan_done` flag prevents
    // a second pass on the same instance.
    for (const auto& inst : registry.entries()) {
        if (!inst || inst->pruned || inst->scan_done || !inst->tree) {
            continue;
        }
        inst->scan_done = true;
        scan_for_requests(*inst->tree, templates,
                          inst->depth + 1, queue);
    }

    int created = 0;
    while (!queue.empty()) {
        Request req = std::move(queue.front());
        queue.pop_front();

        SubstitutionMap mapping;
        SubstitutionPackMap pack_mapping;
        if (!build_mapping(*req.template_decl, *req.template_id,
                            mapping, pack_mapping)) {
            // Malformed request — count mismatch, etc. Silent skip.
            continue;
        }

        Instance* inst = materialize_one(*req.template_decl, mapping,
                                          pack_mapping, st,
                                          registry, diagnostics,
                                          req.depth, max_depth);
        if (!inst) continue;
        ++created;
        if (inst->pruned) continue;

        // Rescan the substituted subtree for nested explicit TemplateIds.
        // Implicit-deduction calls inside the body are handled by the
        // C3 picker when resolve_overloads walks this instance.
        //
        // Guard against re-scanning a cached instance: when an instance's
        // body still contains a TemplateId that canonicalises to the
        // same instance (e.g. `pair<T1,T2>` has a member-template ctor
        // mentioning `pair<U1,U2>` where U1/U2 aren't seen as dependent),
        // every cache hit would otherwise re-queue the same children and
        // grow the worklist by a constant forever.
        if (inst->scan_done) continue;
        inst->scan_done = true;
        scan_for_requests(*inst->tree, templates, req.depth + 1, queue);
    }

    return created;
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth) {
    SubstitutionPackMap empty_pack;
    return instantiate_on_demand(template_decl, mapping, empty_pack, st,
                                  registry, diagnostics, depth, max_depth);
}

Declaration* instantiate_on_demand(const Node& template_decl,
                                    const SubstitutionMap& mapping,
                                    const SubstitutionPackMap& pack_mapping,
                                    SymbolTable& st,
                                    InstanceRegistry& registry,
                                    Diagnostics& diagnostics,
                                    int depth,
                                    int max_depth) {
    Instance* inst = materialize_one(template_decl, mapping, pack_mapping, st,
                                      registry, diagnostics,
                                      depth, max_depth);
    if (!inst) return nullptr;
    if (inst->pruned) return nullptr;
    if (inst->bare_name_alias) return inst->bare_name_alias;
    return inst->decl;
}

void print_instances(const InstanceRegistry& registry, std::ostream& out) {
    // Successful instances first, then the SFINAE-pruned ones so the
    // healthy-instance section of the dump stays uncluttered.
    for (const auto& entry : registry.entries()) {
        if (entry->pruned) continue;
        out << "== Instance: " << entry->name << " ==\n";
        print_ast(*entry->tree, out);
        out << '\n';
    }
    for (const auto& entry : registry.entries()) {
        if (!entry->pruned) continue;
        out << "== Pruned: " << entry->name << " ==\n";
        print_ast(*entry->tree, out);
        out << '\n';
    }
}
