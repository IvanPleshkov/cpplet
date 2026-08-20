#include "semantics/merge_program.h"

#include <cstdint>
#include <cstring>

#include "diagnostics/diagnostics.h"

namespace semantics {

namespace {

DiagnosticLocation loc_of(const Node& n) {
    DiagnosticLocation loc;
    loc.line = static_cast<std::uint32_t>(n.start_loc.line);
    loc.column = static_cast<std::uint32_t>(n.start_loc.column);
    return loc;
}

// Deterministic spelling of a parse subtree: node kind plus every
// parse-time payload field, length-prefixed where content is free-form.
// Two textually identical header inclusions parse to subtrees that spell
// identically; any surviving source difference spells differently. Loc
// fields, tu_order, serials and driver marks are deliberately excluded —
// they differ between TUs by construction.
void spell(const Node& n, std::string& out) {
    out += std::to_string(static_cast<int>(n.kind));
    out += '(';
    if (n.keyword_id != KeywordId::Invalid) {
        out += 'k';
        out += std::to_string(static_cast<int>(n.keyword_id));
    }
    if (n.punct_id != PunctuatorId::Invalid) {
        out += 'p';
        out += std::to_string(static_cast<int>(n.punct_id));
    }
    if (!n.text.empty()) {
        out += 't';
        out += std::to_string(n.text.size());
        out += ':';
        out += n.text;
    }
    if (n.int_value != 0) {
        out += 'i';
        out += std::to_string(n.int_value);
    }
    if (n.float_value != 0.0) {
        std::uint64_t bits = 0;
        std::memcpy(&bits, &n.float_value, sizeof(bits));
        out += 'f';
        out += std::to_string(bits);
    }
    if (!n.ud_suffix.empty()) {
        out += 'u';
        out += std::to_string(n.ud_suffix.size());
        out += ':';
        out += n.ud_suffix;
    }
    if (n.type_modifiers != 0) {
        out += 'm';
        out += std::to_string(static_cast<int>(n.type_modifiers));
    }
    const unsigned flags = (n.is_pack ? 1u : 0u) | (n.is_defaulted ? 2u : 0u)
                           | (n.is_noexcept ? 4u : 0u) | (n.is_final ? 8u : 0u)
                           | (n.is_pure_virtual ? 16u : 0u)
                           | (n.is_deleted ? 32u : 0u)
                           | (n.is_destructor_name ? 64u : 0u);
    if (flags != 0) {
        out += 'b';
        out += std::to_string(flags);
    }
    if (!n.deleted_reason.empty()) {
        out += 'r';
        out += std::to_string(n.deleted_reason.size());
        out += ':';
        out += n.deleted_reason;
    }
    for (const NodePtr& c : n.children) {
        if (c) {
            spell(*c, out);
        } else {
            out += '~';
        }
    }
    out += ')';
}

std::string spell(const Node& n) {
    std::string out;
    spell(n, out);
    return out;
}

// Last NameRef text in the subtree — the human name for the diagnostic
// (`K::m` names m, matching validate_redefinitions' bare-NameRef style).
// Template arguments are skipped: the entity a specialization defines is
// `X`, not the last name mentioned inside its argument list (`X<T*>`
// would otherwise diagnose as 'T').
std::string_view last_name_ref(const Node& n) {
    std::string_view found;
    if (n.kind == NodeKind::NameRef && !n.text.empty()) found = n.text;
    for (const NodePtr& c : n.children) {
        if (!c || c->kind == NodeKind::TemplateArgList) continue;
        std::string_view inner = last_name_ref(*c);
        if (!inner.empty()) found = inner;
    }
    return found;
}

const Node* child_at(const Node& n, std::size_t i) {
    return i < n.children.size() ? n.children[i].get() : nullptr;
}

bool has_child_of_kind(const Node& n, NodeKind k) {
    for (const NodePtr& c : n.children) {
        if (c && c->kind == k) return true;
    }
    return false;
}

// How the merge treats one top-level (or namespace-member) node.
struct Entity {
    enum class Bucket {
        Passthrough,  // declarations, TU-locals, unrecognised shapes
        KeyedDef,     // functions / classes / variables: identity key
        Opaque,       // enums / aliases / typedefs / concepts: spelling key
    };
    Bucket bucket = Bucket::Passthrough;
    std::string key;       // KeyedDef: scope + identity; Opaque: spelling
    std::string spelling;  // KeyedDef: full subtree spelling
    const Node* diag_node = nullptr;
    std::string name;
};

// Spell every direct child except the listed kinds — the definition's
// "identity" part (name, parameters, template head) without its body.
void spell_children_except(const Node& n, std::string& out, NodeKind skip1,
                           NodeKind skip2 = NodeKind::Root) {
    for (const NodePtr& c : n.children) {
        if (!c) {
            out += '~';
            continue;
        }
        if (c->kind == skip1 || c->kind == skip2) continue;
        spell(*c, out);
    }
}

Entity classify(const Node& top, const std::string& path) {
    Entity e;
    const Node* cur = &top;
    bool is_extern = false;
    std::string head;  // spelled modifier keywords + template heads
    // Peel DeclModifierList and TemplateDecl wrappers (in any nesting
    // order); their non-decl children become part of the identity key so
    // `template <class T>` overloads keyed apart from non-templates.
    while (true) {
        if (cur->kind == NodeKind::DeclModifierList) {
            if (cur->children.empty()) return e;
            for (std::size_t i = 0; i + 1 < cur->children.size(); ++i) {
                const Node* m = cur->children[i].get();
                if (!m) continue;
                if (m->keyword_id == KeywordId::Static
                    || m->keyword_id == KeywordId::Friend) {
                    return e;  // TU-local / non-defining: passthrough
                }
                if (m->keyword_id == KeywordId::Extern) is_extern = true;
                spell(*m, head);
            }
            const Node* inner = cur->children.back().get();
            if (!inner) return e;
            cur = inner;
            continue;
        }
        if (cur->kind == NodeKind::TemplateDecl) {
            const Node* wrapped = template_wrapped_decl(*cur);
            if (!wrapped) return e;
            for (const NodePtr& c : cur->children) {
                if (c && c.get() != wrapped) spell(*c, head);
            }
            cur = wrapped;
            continue;
        }
        break;
    }

    auto keyed = [&](const char* tag, std::string identity) {
        e.bucket = Entity::Bucket::KeyedDef;
        e.key = path;
        e.key += tag;
        e.key += head;
        e.key += identity;
        e.spelling = spell(top);
        e.diag_node = cur;
    };

    switch (cur->kind) {
        case NodeKind::FuncDef: {
            std::string id;
            spell_children_except(*cur, id, NodeKind::Block);
            keyed("fn:", std::move(id));
            const Node* name = child_at(*cur, 1);
            if (name) e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::CtorDef: {
            std::string id;
            spell_children_except(*cur, id, NodeKind::Block,
                                  NodeKind::MemInitList);
            keyed("ctor:", std::move(id));
            const Node* name = child_at(*cur, 0);
            if (name) e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::DtorDef: {
            std::string id;
            spell_children_except(*cur, id, NodeKind::Block);
            keyed("dtor:", std::move(id));
            const Node* name = child_at(*cur, 0);
            if (name) e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::ClassDecl: {
            // A body-less head is a forward declaration — never merged.
            if (!has_child_of_kind(*cur, NodeKind::ClassBody)) return e;
            const Node* name = child_at(*cur, 0);
            if (!name) return e;
            keyed("class:", spell(*name));
            e.name = std::string(last_name_ref(*name));
            break;
        }
        case NodeKind::VarDecl: {
            // `extern int x;` (no initializer) only declares.
            if (is_extern && cur->children.size() < 3) return e;
            const Node* declarator = child_at(*cur, 1);
            if (!declarator) return e;
            keyed("var:", spell(*declarator));
            e.name = std::string(last_name_ref(*declarator));
            break;
        }
        case NodeKind::EnumDecl:
        case NodeKind::UsingAliasDecl:
        case NodeKind::TypedefDecl:
        case NodeKind::ConceptDecl: {
            // The parse tree can't reliably split declaration from
            // definition here (`enum class E : int;` vs an empty enum),
            // and identical redeclaration is legal for aliases — so only
            // exact duplicates dedup, and a mismatch never diagnoses.
            e.bucket = Entity::Bucket::Opaque;
            e.key = path;
            e.key += "opaque:";
            e.key += spell(top);
            break;
        }
        default:
            break;
    }
    if (e.bucket == Entity::Bucket::KeyedDef && e.name.empty()) {
        e.name = "?";
    }
    return e;
}

// A named namespace's body scope, or null (anonymous namespaces are
// TU-local: their contents must never merge across TUs).
Node* named_namespace_body(Node& n, std::string_view& name_out) {
    if (n.kind != NodeKind::NamespaceDecl) return nullptr;
    const Node* name = child_at(n, 0);
    if (!name || name->kind != NodeKind::NameRef || name->text.empty()) {
        return nullptr;
    }
    for (const NodePtr& c : n.children) {
        if (c && c->kind == NodeKind::NamespaceBody) {
            name_out = name->text;
            return c.get();
        }
    }
    return nullptr;
}

}  // namespace

void ProgramMerger::walk_scope(Node& scope, const std::string& path,
                               Mode mode) {
    ChildList kept;
    if (mode == Mode::Dedup) kept.reserve(scope.children.size());
    for (NodePtr& child : scope.children) {
        if (!child) {
            if (mode == Mode::Dedup) kept.push_back(std::move(child));
            continue;
        }
        std::string_view ns_name;
        if (Node* body = named_namespace_body(*child, ns_name)) {
            std::string inner_path = path;
            inner_path += ns_name;
            inner_path += "::";
            walk_scope(*body, inner_path, mode);
            if (mode == Mode::Dedup) kept.push_back(std::move(child));
            continue;
        }
        Entity e = classify(*child, path);
        bool drop = false;
        switch (e.bucket) {
            case Entity::Bucket::Passthrough:
                break;
            case Entity::Bucket::KeyedDef: {
                auto it = defs_.find(e.key);
                if (mode == Mode::Dedup && it != defs_.end()) {
                    drop = true;
                    bool matched = false;
                    for (const std::string& s : it->second) {
                        if (s == e.spelling) {
                            matched = true;
                            break;
                        }
                    }
                    if (!matched) {
                        DiagnosticLocation loc = loc_of(*e.diag_node);
                        loc.file = tu_file_;  // empty unless --diag-paths
                        diag_.error(std::move(loc),
                                    "redefinition of '" + e.name + "'");
                    }
                } else if (mode == Mode::Seed) {
                    defs_[std::move(e.key)].push_back(std::move(e.spelling));
                } else {
                    pending_defs_.emplace_back(std::move(e.key),
                                               std::move(e.spelling));
                }
                break;
            }
            case Entity::Bucket::Opaque: {
                if (mode == Mode::Dedup && opaque_.count(e.key) != 0) {
                    drop = true;
                } else if (mode == Mode::Seed) {
                    opaque_.insert(std::move(e.key));
                } else {
                    pending_opaque_.push_back(std::move(e.key));
                }
                break;
            }
        }
        if (mode == Mode::Dedup && !drop) kept.push_back(std::move(child));
    }
    if (mode == Mode::Dedup) scope.children = std::move(kept);
}

void ProgramMerger::flush_pending() {
    for (auto& kv : pending_defs_) {
        std::vector<std::string>& spellings = defs_[std::move(kv.first)];
        bool present = false;
        for (const std::string& s : spellings) {
            if (s == kv.second) {
                present = true;
                break;
            }
        }
        if (!present) spellings.push_back(std::move(kv.second));
    }
    pending_defs_.clear();
    for (auto& k : pending_opaque_) opaque_.insert(std::move(k));
    pending_opaque_.clear();
}

void ProgramMerger::seed(Node& first_root) {
    walk_scope(first_root, "", Mode::Seed);
}

void ProgramMerger::merge_into(Node& program_root, Node& tu_root,
                               std::string_view tu_path) {
    tu_file_ = diag_.paths_enabled() ? std::string(tu_path) : std::string();
    walk_scope(tu_root, "", Mode::Dedup);
    flush_pending();
    for (NodePtr& child : tu_root.children) {
        program_root.children.push_back(std::move(child));
    }
    tu_root.children.clear();
}

}  // namespace semantics
