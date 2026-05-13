#include "semantics/instantiate.h"

#include "diagnostics/diagnostics.h"
#include "semantics/resolver.h"
#include "semantics/scope.h"
#include "semantics/scope_builder.h"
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
        case NodeKind::BuiltinType:
            out += keyword_spelling(n.keyword_id);
            return;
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
        const Node& wrapped = *n.children[1];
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
                    SubstitutionMap& out) {
    if (template_decl.children.size() < 2) return false;
    if (template_id.children.size() < 2) return false;
    const Node& params = *template_decl.children[0];
    const Node& args = *template_id.children[1];
    if (params.kind != NodeKind::TemplateParamList) return false;
    if (args.kind != NodeKind::TemplateArgList) return false;
    if (params.children.size() != args.children.size()) return false;
    for (std::size_t i = 0; i < params.children.size(); ++i) {
        const Node& p = *params.children[i];
        const Node* name_node = nullptr;
        if (p.kind == NodeKind::TemplateTypeParam) {
            if (!p.children.empty()) name_node = p.children[0].get();
        } else if (p.kind == NodeKind::TemplateNonTypeParam) {
            if (p.children.size() >= 2) name_node = p.children[1].get();
        }
        if (!name_node || name_node->kind != NodeKind::NameRef) return false;
        out[name_node->text] = args.children[i].get();
    }
    return true;
}

// One pending request: which TemplateDecl to expand, which TemplateId
// triggered it (used to compute the canonical name + mapping), and
// the depth at which the request was queued (top-level = 1).
struct Request {
    const Node* template_decl;
    const Node* template_id;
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
                queue.push_back(Request{it->second, &n, depth});
            }
        }
    }
    for (const auto& c : n.children) {
        scan_for_requests(*c, templates, depth, queue);
    }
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

int instantiate_all(SymbolTable& st,
                    InstanceRegistry& registry,
                    Diagnostics& diagnostics,
                    Node& root,
                    int max_depth) {
    std::unordered_map<std::string_view, const Node*> templates;
    collect_templates(root, templates);

    std::deque<Request> queue;
    scan_for_requests(root, templates, /*depth=*/1, queue);

    int created = 0;
    while (!queue.empty()) {
        Request req = queue.front();
        queue.pop_front();

        if (req.depth > max_depth) {
            diagnostics.error({},
                "instantiation depth exceeded (max=" + std::to_string(max_depth)
                + "); aborting expansion of further requests in this chain");
            continue;
        }

        std::string canonical;
        spell(*req.template_id, canonical);
        if (registry.find(canonical)) continue;  // cache hit

        SubstitutionMap mapping;
        if (!build_mapping(*req.template_decl, *req.template_id, mapping)) {
            // Malformed request — count mismatch, etc. Silent skip;
            // the dump still emits the original AST.
            continue;
        }

        NodePtr substituted = substitute(*req.template_decl->children[1], mapping);
        Instance* inst = registry.add(std::move(canonical),
                                       std::move(substituted),
                                       req.depth);
        ++created;

        // The outer scope is the same scope the original TemplateDecl
        // lived in — for this slice templates live at file scope (Root).
        // When templates appear inside a namespace, the instance should
        // land in the same namespace; deferred.
        Scope* outer = &st.root();

        // Rename the wrapped declaration's NameRef to the canonical
        // mangled name BEFORE handing it to the scope builder. The
        // visitor will then register the Declaration under the right
        // (mangled) name and create the Function / Class scope as a
        // child of `outer`. The `text` view points into the Instance's
        // owned `name` string, so the lifetime is tied to the registry.
        Node* name_node = nullptr;
        const NodeKind wk = inst->tree->kind;
        if (wk == NodeKind::FuncDef || wk == NodeKind::FuncDecl) {
            if (inst->tree->children.size() >= 2
                && inst->tree->children[1]->kind == NodeKind::NameRef) {
                name_node = inst->tree->children[1].get();
            }
        } else if (wk == NodeKind::ClassDecl) {
            if (!inst->tree->children.empty()
                && inst->tree->children[0]->kind == NodeKind::NameRef) {
                name_node = inst->tree->children[0].get();
            }
        }
        if (name_node) {
            name_node->text = std::string_view(inst->name);
        }

        register_declaration(st, *inst->tree, outer);

        // Recover the freshly-added Declaration so the Instance has a
        // back-pointer. find_direct returns the per-name overload set;
        // the last entry is the one we just added.
        if (const auto* hit = outer->find_direct(std::string_view(inst->name));
                hit && !hit->empty()) {
            inst->decl = hit->back();
        }

        // Resolve any Ambiguous and re-mark dependent inside the
        // instance. Usually a no-op (substituted args are concrete)
        // but matters when the args themselves contained dependent
        // shapes the outer template's resolver hadn't seen.
        resolve_ambiguous(st, *inst->tree);
        mark_dependent_names(st, *inst->tree);

        // Rescan the substituted subtree for nested TemplateIds —
        // those become the next round of requests at depth+1.
        scan_for_requests(*inst->tree, templates, req.depth + 1, queue);
    }

    return created;
}

void print_instances(const InstanceRegistry& registry, std::ostream& out) {
    for (const auto& entry : registry.entries()) {
        out << "== Instance: " << entry->name << " ==\n";
        print_ast(*entry->tree, out);
        out << '\n';
    }
}
