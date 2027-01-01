// Instances of templates: the closures of an instance (`synthesize_for_lambda`), copies of the scopes of a
// body, and the closures of a pattern that an instance replaces.
// The other files of the subject: docs/maps/resolve.md.

#include "semantics/instantiate_internal.h"

namespace instantiate_internal {
namespace {

// Walk a subtree and replace any NameRef whose `text` matches a key
// in `field_map` AND whose `resolved_decl` is one of the parameter
// declarations the closure captured-by-pack, with the corresponding
// closure-field Declaration. Skips nested LambdaExprs (their own
// captures live in a different closure class). Used to retarget the
// substituted body of a pack-capture lambda away from the outer
// function's params and onto the new closure's fields.
void retarget_pack_body(
        Node& n,
        const std::unordered_map<std::string_view, Declaration*>& field_map,
        const std::unordered_set<const Declaration*>& source_params,
        SymbolTable& st, bool constant = false) {
    if (n.kind == NodeKind::LambdaExpr) {
        // The initializer of `[z = v]` is evaluated in this body.
        if (n.children.empty() || !n.children[0] || n.children[0]->kind != NodeKind::CaptureList) return;
        for (auto& cap : n.children[0]->children) {
            if (!cap || cap->punct_id == PunctuatorId::Ellipsis) continue;
            for (std::size_t i = 1; i < cap->children.size(); ++i)
                if (cap->children[i]) retarget_pack_body(*cap->children[i], field_map, source_params, st);
        }
        return;
    }
    if (n.kind == NodeKind::NameRef) {
        auto it = field_map.find(n.text);
        if (it != field_map.end()
            && n.resolved_decl
            && source_params.count(n.resolved_decl)) {
            const Declaration* variable =
                constant ? constant_behind_capture(st, *it->second, n.tu_order) : nullptr;
            n.resolved_decl = variable ? const_cast<Declaration*>(variable) : it->second;
        }
    }
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        if (n.children[i])
            retarget_pack_body(*n.children[i], field_map, source_params, st,
                               constant || ast_helpers::requires_constant(n, i));
    }
}

// True when `t` is a still-unresolved `auto` type slot (bare, or
// wrapped in the reference/qualifier layers a capture field can carry).
bool is_auto_type_node(const Node& t) {
    if (t.kind == NodeKind::BuiltinType) {
        return t.keyword_id == KeywordId::Auto;
    }
    if (t.kind == NodeKind::ReferenceType
        || t.kind == NodeKind::QualifiedType) {
        return !t.children.empty() && t.children[0]
            && is_auto_type_node(*t.children[0]);
    }
    return false;
}

// The type of `e`, which a lambda captures. Null where it rests on a guess, as `a.v` with a class of `a` that a condition over
// a type without an answer chose: a later round knows better, and the member is `auto` until then.
NodePtr infer_type_of_capture(const Node& e, SymbolTable& st, const Scope* scope) {
    const long guesses = undecided_alias_pick_count();
    NodePtr type = infer_type(e, st, scope);
    if (type) reduce_inferred_alias_ids(type, st);
    const InstanceRegistry* const registry = st.instance_registry();
    if (undecided_alias_pick_count() == guesses || !registry || registry->arguments_are_final()) return type;
    registry->note_argument_without_verdict();
    return nullptr;
}

// The lambda of the pattern that `lower_lambdas` tagged `tag`: substitution copies the tag. A lambda
// of an instance that the pattern does not have came in with a template argument, and is no lambda of
// the instance.
const Node* find_primary_lambda(const Node& pattern,
                                 std::string_view tag) {
    if (pattern.kind == NodeKind::LambdaExpr && pattern.text == tag) {
        return &pattern;
    }
    for (const auto& c : pattern.children) {
        if (!c) continue;
        if (const Node* hit = find_primary_lambda(*c, tag)) return hit;
    }
    return nullptr;
}

// The per-instance `operator()` body is a DEEP COPY of the instance
// LambdaExpr's body, and a deep copy keeps every `resolved_decl` —
// so a NameRef naming a local of the lambda body (`Arg<T> z; z.n()`)
// still pointed at the Declaration of the ORIGINAL body's VarDecl,
// a node that is not in this function. The lowerer binds a local by
// its Declaration's AST node, found no slot for it in `operator()`,
// and lowered every use to `<untyped>` / "ambiguous or unresolved
// name: z" — for EVERY per-instance closure, capturing ones
// included (CB-189(c) never had a body local that was used).
// The copy needs what scope_builder gives any function body: one
// Scope per scope-introducing node, re-parented onto the copy, and
// one Declaration per name declared there, over the COPY's node;
// then every pin into the original body is moved onto its twin.
// Structure is identical by construction (deep_copy), so the walk
// pairs nodes by position.
// The Scopes and Declarations are copied WHOLE (`SymbolTable::
// clone_scope` / `clone_declaration`: the struct's own copy, complete by
// construction — round 1 copied a hand-picked field list and dropped
// `enumerator_value`, so `enum { q = 5 }; return q;` read 0 in every
// instance lambda), then every LINK into the original body — a node, a
// Declaration or a Scope of the region — is moved onto its twin by the
// struct's own list (`remap_scope_links` / `remap_declaration_links`,
// next to each struct, pinned by a sizeof check so a new field cannot be
// forgotten). A link OUT of the region (an enclosing class, a namespace
// Declaration) is kept.
void clone_body_scopes(SymbolTable& st, const Node& orig, Node& copy,
                       Scope* outer) {
    std::unordered_map<const Node*, Node*> node_map;
    std::function<void(const Node&, Node&)> pair =
        [&](const Node& o, Node& c) {
        node_map[&o] = &c;
        const std::size_t k = std::min(o.children.size(),
                                       c.children.size());
        for (std::size_t i = 0; i < k; ++i) {
            if (o.children[i] && c.children[i]) {
                pair(*o.children[i], *c.children[i]);
            }
        }
    };
    pair(orig, copy);
    std::unordered_map<const Scope*, Scope*> scope_map;
    std::unordered_map<const Declaration*, Declaration*> decl_map;
    std::vector<std::pair<const Scope*, Scope*>> order;
    // Pre-order, so a parent scope is cloned before its children.
    std::function<void(const Node&)> clone_scopes = [&](const Node& o) {
        Scope* s = st.scope_for(&o);
        if (s && s->ast_node == &o && !scope_map.count(s)) {
            auto pit = scope_map.find(s->parent);
            Scope* parent = pit != scope_map.end() ? pit->second : outer;
            Node* c = node_map[&o];
            Scope* ns = st.clone_scope(*s, parent, c);
            st.bind_node_scope(c, ns);
            scope_map[s] = ns;
            order.push_back({s, ns});
        } else if (s && s->ast_node != &o) {
            // The initializer of a capture belongs to the scope around its lambda.
            if (const auto around = scope_map.find(s); around != scope_map.end())
                st.bind_node_scope(node_map[&o], around->second);
        }
        for (const auto& ch : o.children) {
            if (ch) clone_scopes(*ch);
        }
    };
    clone_scopes(orig);
    std::vector<std::pair<const Declaration*, Declaration*>> decl_order;
    for (auto& [os, ns] : order) {
        for (const Declaration* d : declarations_in_order(*os)) {
            if (!d->ast_node) continue;
            auto nit = node_map.find(d->ast_node);
            if (nit == node_map.end()) continue;
            Declaration* nd =
                st.clone_declaration(*d, ns, nit->second);
            decl_map[d] = nd;
            decl_order.push_back({d, nd});
        }
    }
    auto map_node = [&](const Node* n) -> const Node* {
        auto it = node_map.find(n);
        return it != node_map.end() ? it->second : n;
    };
    // A region Declaration's twin, null for any other (the link stays).
    auto twin_decl = [&](const Declaration* d) -> Declaration* {
        auto it = decl_map.find(d);
        return it != decl_map.end() ? it->second : nullptr;
    };
    auto map_scope = [&](Scope* s) -> Scope* {
        auto it = scope_map.find(s);
        return it != scope_map.end() ? it->second : s;
    };
    for (auto& [os, ns] : order) {
        remap_scope_links(*ns, *os, twin_decl, map_scope);
    }
    for (auto& [od, nd] : decl_order) {
        remap_declaration_links(*nd, *od, map_node, twin_decl,
                                map_scope);
    }
    // Every pin into the region moves onto its twin. A pin OUT of the
    // region was made by the instance resolver on the INLINE LambdaExpr,
    // whose body it resolved through plain parents — no closure edge, so
    // no [basic.scope.pdecl] on the instance's blocks: `[]{ Node n; };
    // struct Node {…};` pinned `Node` to the LATER local class, and this
    // copy is what lowers (the primary closure, which main lowered, was
    // resolved through the edge and was right). Such a pin is re-derived
    // by lookup itself from the copy's own scope, i.e. across the edge
    // with all its rules (`LambdaEdgeWalk`, lookup.h): one candidate is
    // the answer, anything else leaves the name unpinned for the later
    // rounds rather than naming a declaration the lambda cannot see.
    std::function<void(Node&, Scope*)> repin = [&](Node& n, Scope* cur) {
        if (Scope* own = st.scope_for(&n)) cur = own;
        if (n.resolved_decl) {
            auto it = decl_map.find(n.resolved_decl);
            if (it != decl_map.end()) {
                n.resolved_decl = it->second;
            } else if (n.kind == NodeKind::NameRef && cur) {
                LambdaEdgeWalk edge;
                if (edge.pin_declared_after(cur, n.resolved_decl)) {
                    LookupRequest req;
                    req.path.push_back(n.text);
                    req.from_scope = cur;
                    req.tu = n.tu_index;
                    LookupResult r = lookup(st, req);
                    n.resolved_decl = r.candidates.size() == 1
                                          ? r.candidates.front()
                                          : nullptr;
                }
            }
        }
        for (auto& ch : n.children) {
            if (ch) repin(*ch, cur);
        }
    };
    repin(copy, outer);
    // The closures of the lambdas in the body were made before the one around them: they too name
    // what is declared in the copy, a local class for one.
    const std::function<void(Node&)> follow = [&](Node& n) {
        if (n.kind == NodeKind::LambdaExpr && !n.text.empty()) {
            const auto* const named = st.root().find_direct(n.text);
            Node* const closure = named && named->size() == 1 && named->front()->ast_node != &n
                ? const_cast<Node*>(named->front()->ast_node.get()) : nullptr;
            Scope* const members = closure && closure->kind == NodeKind::ClassDecl ? st.scope_for(closure) : nullptr;
            if (members) {
                if (const auto around = scope_map.find(members->lambda_enclosing); around != scope_map.end())
                    members->lambda_enclosing = around->second;
                const std::function<void(Node&)> move = [&](Node& m) {
                    if (const auto twin = decl_map.find(m.resolved_decl); twin != decl_map.end())
                        m.resolved_decl = twin->second;
                    for (auto& c : m.children)
                        if (c) move(*c);
                };
                move(*closure);
            }
        }
        for (auto& c : n.children)
            if (c) follow(*c);
    };
    follow(copy);
}

// Synthesize a per-instance closure class for one pack-capture
// LambdaExpr. The instance tree already has the substituted body
// (the `(xs + ...)` fold is expanded; `xs` names point at outer
// function params). We mint a fresh class, build VarDecl fields
// matching the expanded capture, register Declarations in a
// freshly-made class scope, and re-target the body's NameRefs at
// the new fields so the lower-pass synthesises `this->vs_N`
// accesses uniformly.
//
// Returns true when the LambdaExpr was rewritten, false otherwise.
// The innermost scope of `root` (an instance tree) that encloses `le`:
// the nearest proper ancestor of the LambdaExpr that owns a bound Scope.
// Null when none is bound (the edge is then simply absent).
Scope* instance_enclosing_scope(SymbolTable& st, const Node& root,
                                const Node& le) {
    Scope* found = nullptr;
    std::function<bool(const Node&, Scope*)> walk =
        [&](const Node& n, Scope* inner) -> bool {
        if (&n == &le) { found = inner; return true; }
        Scope* s = st.scope_for(&n);
        if (s && s->ast_node == &n) inner = s;
        for (const auto& c : n.children) {
            if (c && walk(*c, inner)) return true;
        }
        return false;
    };
    walk(root, nullptr);
    return found;
}

// The names in `n` of the explicit object parameter `param` of a lambda, `this auto&& self`, name
// `self`, the declaration that stands for it in the body of the call operator.
void name_explicit_object(Node& n, const Node& param, const Declaration& self) {
    if (n.kind == NodeKind::NameRef && n.resolved_decl && n.resolved_decl->ast_node == &param)
        n.resolved_decl = &self;
    for (auto& c : n.children)
        if (c) name_explicit_object(*c, param, self);
}

// The member-template `operator()` of a per-instance closure: the
// scope builder has just built the copy's own scopes and Declarations
// (`register_declaration`), but the body — deep-copied out of the
// instance's LambdaExpr — still pins the INSTANCE's body locals and the
// lambda's own parameters there. Pair the two bodies node by node
// (structure is identical by construction, as in `clone_body_scopes`)
// and move every pin to a declaration of the ORIGINAL region onto the
// declaration the builder made for the twin node under the same name.
// A pin to a parameter of the same name that is not the copy's own is
// moved onto the copy's. A pin out of the region (a closure field, an
// enclosing instance member, a namespace entity) is left alone.
void repin_copied_body(SymbolTable& st, const Node& orig_body,
                       Node& op_fd) {
    // (return type, name, parameters, body), then the noexcept-specifier and
    // the requires-clause.
    if (op_fd.children.size() < 4 || !op_fd.children[3]) return;
    Node& copy_body = *op_fd.children[3];
    std::unordered_map<const Node*, Node*> node_map;
    std::function<void(const Node&, Node&)> pair =
        [&](const Node& o, Node& c) {
        node_map[&o] = &c;
        const std::size_t k = std::min(o.children.size(),
                                       c.children.size());
        for (std::size_t i = 0; i < k; ++i) {
            if (o.children[i] && c.children[i]) {
                pair(*o.children[i], *c.children[i]);
            }
        }
    };
    pair(orig_body, copy_body);
    std::unordered_map<const Declaration*, Declaration*> decl_map;
    auto twin_in = [&](const Scope* os, Scope* ns) {
        for (const auto& [nm, decls] : os->by_name) {
            for (const Declaration* d : decls) {
                if (!d || !d->ast_node) continue;
                auto nit = node_map.find(d->ast_node);
                if (nit == node_map.end()) continue;
                auto cit = ns->by_name.find(nm);
                if (cit == ns->by_name.end()) continue;
                for (Declaration* nd : cit->second) {
                    if (nd && nd->ast_node == nit->second) {
                        decl_map[d] = nd;
                        break;
                    }
                }
            }
        }
    };
    std::function<void(const Node&)> scopes = [&](const Node& o) {
        const Scope* os = st.scope_for(&o);
        auto nit = node_map.find(&o);
        if (os && os->ast_node == &o && nit != node_map.end()) {
            Scope* ns = st.scope_for(nit->second);
            if (ns && ns->ast_node == nit->second) twin_in(os, ns);
        }
        for (const auto& ch : o.children) {
            if (ch) scopes(*ch);
        }
    };
    scopes(orig_body);
    std::unordered_map<std::string_view, Declaration*> params;
    if (Scope* fs = st.scope_for(&op_fd);
        fs && op_fd.children[2]
        && op_fd.children[2]->kind == NodeKind::ParamList) {
        for (const auto& pd : op_fd.children[2]->children) {
            if (!pd || pd->kind != NodeKind::ParamDecl) continue;
            if (pd->children.size() < 2 || !pd->children[1]) continue;
            auto it = fs->by_name.find(pd->children[1]->text);
            if (it == fs->by_name.end()) continue;
            for (Declaration* d : it->second) {
                if (d && d->ast_node == pd.get()) {
                    params[pd->children[1]->text] = d;
                }
            }
        }
    }
    // A pin OUT of the region that the lambda cannot see — reached
    // across the closure edge, declared AFTER the lambda — is
    // re-derived by lookup from the copy's own scope, exactly as
    // `clone_body_scopes` does for the non-template copy (the instance
    // resolver pinned the inline body through plain parents).
    std::function<void(Node&, Scope*)> repin = [&](Node& n, Scope* cur) {
        if (Scope* own = st.scope_for(&n)) {
            if (own->ast_node == &n) cur = own;
        }
        if (n.resolved_decl) {
            auto it = decl_map.find(n.resolved_decl);
            if (it != decl_map.end()) {
                n.resolved_decl = it->second;
            } else if (n.kind == NodeKind::NameRef) {
                const Declaration* d = n.resolved_decl;
                auto pit = params.find(n.text);
                LambdaEdgeWalk edge;
                if (pit != params.end() && d != pit->second
                    && d->kind == DeclKind::Variable && d->ast_node
                    && d->ast_node->kind == NodeKind::ParamDecl) {
                    n.resolved_decl = pit->second;
                } else if (cur && edge.pin_declared_after(cur, d)) {
                    LookupRequest req;
                    req.path.push_back(n.text);
                    req.from_scope = cur;
                    req.tu = n.tu_index;
                    LookupResult r = lookup(st, req);
                    n.resolved_decl = r.candidates.size() == 1
                                          ? r.candidates.front()
                                          : nullptr;
                }
            }
        }
        for (auto& ch : n.children) {
            if (ch) repin(*ch, cur);
        }
    };
    for (std::size_t i = 3; i < op_fd.children.size(); ++i)
        if (op_fd.children[i]) repin(*op_fd.children[i], st.scope_for(&op_fd));
}

// Is there a name in this type that nothing binds, or a template parameter?
bool names_template_parameter(const Node& type) {
    if (type.kind == NodeKind::NameRef
        && (!type.resolved_decl || type.resolved_decl->kind == DeclKind::TemplateParam)) return true;
    return std::any_of(type.children.begin(), type.children.end(), [](const NodePtr& c) {
        return c && names_template_parameter(*c); });
}

// The member `name` of the closure whose operator() has a lambda written at `from`.
const Node* member_of_enclosing_closure(const Scope* from, std::string_view name) {
    while (from && from->kind != ScopeKind::Class) from = from->parent;
    if (!from || !from->ast_node || !is_closure_class_decl(*from->ast_node)) return nullptr;
    const auto* const found = from->find_direct(name);
    const Declaration* const d = found && found->size() == 1 ? found->front() : nullptr;
    const Node* const field = d ? d->ast_node.get() : nullptr;
    return field && field->kind == NodeKind::VarDecl && !field->children.empty()
        && field->children[0] && !names_template_parameter(*field->children[0]) ? field : nullptr;
}

// The type of `*this` in the call operator of a closure whose member `__this` has the
// type `field`: a pointer, or with `[*this]` the object, const as the operator is.
NodePtr this_object_type(const Node& field, bool const_operator) {
    const Node* t = &field;
    while (t->kind == NodeKind::QualifiedType && !t->children.empty() && t->children[0]
           && t->children[0]->kind != NodeKind::NameRef && t->children[0]->kind != NodeKind::TemplateId)
        t = t->children[0].get();
    if (t->kind == NodeKind::PointerType)
        return t->children.empty() || !t->children[0] ? nullptr : deep_copy(*t->children[0]);
    if (!const_operator || (t->kind == NodeKind::QualifiedType && t->keyword_id == KeywordId::Const))
        return deep_copy(*t);
    auto q = std::make_unique<Node>();
    q->kind = NodeKind::QualifiedType;
    q->keyword_id = KeywordId::Const;
    q->start_loc = field.start_loc;
    q->end_loc = field.end_loc;
    q->children.push_back(deep_copy(*t));
    return q;
}

void rescope_decltypes(SymbolTable& st, Node& n, Scope* at) {
    Scope* const around = at;
    if (Scope* s = st.scope_for(&n); s && s->ast_node == &n) at = s;
    if (n.kind == NodeKind::DecltypeExpr) n.decltype_definition_scope = at;
    // `[a, v = Same<decltype((a)), const int&>]`: an initializer names the `a` around
    // the lambda, not its copy ([expr.prim.lambda.capture]/6).
    for (const auto& c : n.children)
        if (c) rescope_decltypes(st, *c, n.kind == NodeKind::LambdaExpr && c->kind == NodeKind::CaptureList ? around : at);
}

bool synthesize_for_lambda(Node& le, SymbolTable& st, Node& root,
                              int& fresh_id) {
    if (le.text.empty()) return false;
    if (le.children.empty()
        || le.children[0]->kind != NodeKind::CaptureList) return false;
    Node& caps = *le.children[0];

    const ReadThroughCaptures nested;
    // The captures in order. The resolved_decl of each names the source
    // function param that provides this slot's value at construct time.
    struct CapEntry {
        std::string_view name;
        Declaration* src_decl;
        // `Capture::is_pack` is the BY-REF marker on a capture
        // (lambda_expr.cpp:342; pack-ness is `punct_id == Ellipsis`).
        // It decides the field's SHAPE — see `capture_field_type`.
        bool by_ref;
        // #870 — the `this` / `*this` capture: ONE field `__this`, at
        // the capture's own POSITION in the list (lower_expr.cpp fills
        // the closure `Construct` slot i from capture entry i).
        // `by_ref` is unused for it; `star_this` is `[*this]`.
        bool is_this = false;
        bool star_this = false;
        // #1703 — an init-capture's initializer (`[v = e]`, `[&r = e]`):
        // the field's type is deduced from it, never looked up by name.
        const Node* init = nullptr;
    };
    std::vector<CapEntry> entries;
    // Walk caps.children in their original order so closure-field
    // order matches the LambdaExpr's capture-list order — the
    // post-instantiation `Construct` call (built from the primary
    // closure's field layout) hands arguments positionally, so
    // mismatched order silently writes f-ptr into the wrong slot
    // and the body's call dispatches through whatever bytes
    // happen to land in `this->f`. CB-183.
    for (const auto& cap_owned : caps.children) {
        const Node* cap = cap_owned.get();
        if (!cap) continue;
        if (cap->keyword_id == KeywordId::This) {
            // `Capture::is_pack` on a this-capture is the `[*this]`
            // marker (lambda_expr.cpp), as `resolve_for_lambda` reads it.
            entries.push_back({std::string_view("__this"), nullptr, false,
                               /*is_this=*/true, cap->is_pack});
            continue;
        }
        // A pack without elements (`walk_lambda_with_packs`, substitute.cpp).
        if (cap->punct_id == PunctuatorId::Ellipsis) continue;
        // First non-null NameRef child
        // pins the captured entity. By-ref `[&x]` and by-value
        // `[x]` share the same AST shape here, but NOT the same
        // field type — `cap->is_pack` (the by-ref marker) is carried
        // on the entry and applied by `capture_field_type` below.
        // Reading the source param's declared type verbatim was
        // #1058.
        //
        // #1703 — an init-capture (`[v = e]`: the name, then the
        // initializer, the shape `bind_capture_types` tests) declares
        // its own variable; a same-named local or parameter is not the
        // entity, so the entry carries the initializer instead.
        if (cap->children.size() >= 2 && cap->children[0]
            && cap->children[0]->kind == NodeKind::NameRef
            && cap->children[1]) {
            const Node& v = *cap->children[0];
            entries.push_back({v.text,
                               const_cast<Declaration*>(v.resolved_decl),
                               cap->is_pack, false, false,
                               cap->children[1].get()});
            continue;
        }
        const Node* nm = nullptr;
        for (const auto& c : cap->children) {
            if (c && c->kind == NodeKind::NameRef) {
                nm = c.get(); break;
            }
        }
        if (!nm) continue;
        if (!nm->resolved_decl) {
            // No pinned resolution — likely a substitute-introduced
            // bare NameRef. Look up the name in the surrounding
            // function's ParamList below; we still add the entry
            // with a null src_decl placeholder.
            entries.push_back({nm->text, nullptr, cap->is_pack});
            continue;
        }
        entries.push_back({nm->text,
                            const_cast<Declaration*>(nm->resolved_decl),
                            cap->is_pack});
    }
    // Mint a fresh class name unique per pack-lambda instance.
    std::string raw = std::string(le.text) + "_" + std::to_string(fresh_id++);
    std::string_view class_name = st.intern(raw);

    // Synthesize the ClassDecl/ClassBody/FuncDef tree. The
    // operator() body is the LambdaExpr's existing body — already
    // pack-expanded by substitution.
    auto class_decl = std::make_unique<Node>();
    class_decl->kind = NodeKind::ClassDecl;
    class_decl->lambda_pointer_conversion = classify_lambda_pointer_conversion(le);
    // Pack expansion has produced actual capture entries in this instance.
    if (!entries.empty() && class_decl->lambda_pointer_conversion
            == LambdaPointerConversion::DependentCapturePack) {
        class_decl->lambda_pointer_conversion = LambdaPointerConversion::Unavailable;
    }
    class_decl->keyword_id = KeywordId::Struct;
    class_decl->start_loc = le.start_loc;
    class_decl->end_loc = le.end_loc;

    auto name_n = std::make_unique<Node>();
    name_n->kind = NodeKind::NameRef;
    name_n->text = class_name;
    name_n->start_loc = le.start_loc;
    name_n->end_loc = le.end_loc;
    class_decl->children.push_back(std::move(name_n));

    auto body = std::make_unique<Node>();
    body->kind = NodeKind::ClassBody;
    body->keyword_id = KeywordId::Struct;
    body->start_loc = le.start_loc;
    body->end_loc = le.end_loc;

    // Build a class scope so name lookup inside the operator() body
    // finds the fields by name. We register Declarations onto this
    // scope directly; scope_builder doesn't see synthesized
    // post-instantiation classes.
    Scope* class_scope = st.make_scope(ScopeKind::Class,
                                         &st.root(),
                                         class_decl.get());
    st.bind_node_scope(class_decl.get(), class_scope);
    // [expr.prim.lambda.closure]/2 + [basic.lookup.unqual]: the lambda
    // body is in the scope the lambda was WRITTEN in — here, inside THIS
    // instance (the member function of `S<int>`, the body of `f<int>`),
    // so an unqualified name the body does not declare continues outward
    // from there: the instance's blocks, its class (a static member, a
    // member type, an enumerator shadowing a same-named global), then
    // the namespace. The class is registered at namespace scope (its
    // `parent`), exactly like the primary closure `lower_lambdas` parks
    // there, and the primary gets the same edge from scope_builder
    // (#1397, `Scope::lambda_enclosing`); lookup crosses it with the
    // capture filter — an automatic local or parameter that would need a
    // capture stays unreachable (the field, one scope earlier, is what a
    // capture names), and a declaration written after the lambda is not
    // seen. Without the edge the walk went body → closure → namespace,
    // and a member that shadows a global silently bound the GLOBAL.
    class_scope->lambda_enclosing = instance_enclosing_scope(st, root, le);

    // One VarDecl field per capture entry, named identically. Type
    // slot is a deep-copy of the source param's declared type.
    std::unordered_map<std::string_view, Declaration*> field_map;
    // Look up each capture name in the enclosing function's
    // ParamList — the source-of-truth for the type and a stable
    // Declaration to add to `source_params` for the body retarget.
    // We accept any ascending scope walk from the lambda site, but
    // the immediate ParamList is where pack-expanded param decls
    // live.
    auto find_param_in_root = [&](std::string_view nm,
                                    const Node*& out_type,
                                    Declaration*& out_decl) -> bool {
        // BFS for a FuncDef ancestor containing this name in its
        // ParamList. The root passed here is the instance tree (a
        // FuncDef); checking it directly is enough.
        std::function<bool(const Node&)> walk_param =
            [&](const Node& node) -> bool {
            // FuncDef has ParamList at index 2 (ReturnType, NameRef,
            // ParamList, Block). CtorDef has it at index 1 (NameRef,
            // ParamList, [MemInitList], Block) — CB-189(c).
            const Node* pl_ptr = nullptr;
            if (node.kind == NodeKind::FuncDef
                && node.children.size() >= 3) {
                pl_ptr = node.children[2].get();
            } else if (node.kind == NodeKind::CtorDef
                && node.children.size() >= 2) {
                pl_ptr = node.children[1].get();
            }
            if (pl_ptr) {
                const Node& pl = *pl_ptr;
                if (pl.kind == NodeKind::ParamList) {
                    for (const auto& pd : pl.children) {
                        if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                        if (pd->children.size() < 2) continue;
                        const Node& nm_n = *pd->children[1];
                        if (nm_n.kind != NodeKind::NameRef) continue;
                        if (nm_n.text != nm) continue;
                        out_type = pd->children[0].get();
                        // ParamDecl is the AST. We need the matching
                        // Declaration in scope. The instance's scope
                        // for the FuncDef has Variable decls for
                        // each param.
                        if (Scope* fs = st.scope_for(&node)) {
                            const auto* found = fs->find_direct(nm);
                            if (found) {
                                for (Declaration* d : *found) {
                                    if (d->ast_node == pd.get()) {
                                        out_decl = d;
                                        break;
                                    }
                                }
                            }
                        }
                        return true;
                    }
                }
            }
            for (const auto& c : node.children) {
                if (c && walk_param(*c)) return true;
            }
            return false;
        };
        return walk_param(root);
    };
    // A captured entity that is a LOCAL of the enclosing function
    // rather than a parameter. Its VarDecl in the INSTANCE tree is the
    // same source of truth the parameter walk uses: instantiation has
    // already re-pinned the type's names onto the INSTANCE's
    // declarations. The primary-closure fallback below has not — the
    // primary's field type still names the PRIMARY template's members,
    // and a nested class of a class template has no ir::Class under
    // that key, so `[c]` over a `W<X>::Ctx` local lowered to
    // `(Field c ?)` and every `c.k` to
    // `Placeholder "member-access on non-class type"` (#1315, the
    // #1058 family).
    //
    // The ancestor chain root → … → LambdaExpr, computed once: only
    // the Blocks ON it scope over the capture, and inside each of them
    // only the declarations that PRECEDE the child the lambda sits in.
    std::vector<const Node*> le_path;
    {
        std::function<bool(const Node&)> build_path =
            [&](const Node& node) -> bool {
            le_path.push_back(&node);
            if (&node == &le) return true;
            for (const auto& c : node.children) {
                if (c && build_path(*c)) return true;
            }
            le_path.pop_back();
            return false;
        };
        build_path(root);
    }
    auto find_local_in_root = [&](std::string_view nm,
                                    const Node*& out_type,
                                    Declaration*& out_decl) -> bool {
        // Innermost block FIRST: an inner declaration shadows an outer
        // one of the same name, and the capture names the shadowing
        // entity.
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (node.kind != NodeKind::Block) continue;
            std::size_t upto = node.children.size();
            if (i + 1 < le_path.size()) {
                for (std::size_t j = 0; j < node.children.size(); ++j) {
                    if (node.children[j].get() == le_path[i + 1]) {
                        upto = j + 1;
                        break;
                    }
                }
            }
            for (std::size_t j = 0; j < upto; ++j) {
                const auto& vd = node.children[j];
                if (!vd || vd->kind != NodeKind::VarDecl) continue;
                if (vd->children.size() < 2 || !vd->children[0]
                    || !vd->children[1]) continue;
                if (vd->children[1]->kind != NodeKind::NameRef) continue;
                if (vd->children[1]->text != nm) continue;
                // An `auto` slot is not a type yet (a local closure, a
                // deduced init). This declaration is still the one the
                // capture names, so stop rather than reach past it —
                // the primary-closure fallback takes over.
                if (is_auto_type_node(*vd->children[0])) return false;
                out_type = vd->children[0].get();
                if (Scope* bs = st.scope_for(&node)) {
                    if (const auto* found = bs->find_direct(nm)) {
                        for (Declaration* d : *found) {
                            if (d->ast_node == vd.get()) {
                                out_decl = d;
                                break;
                            }
                        }
                    }
                }
                return true;
            }
        }
        return false;
    };
    // The local variable `nm` names where the lambda is written, read from the
    // scopes of this instance, innermost first: also one declared with
    // specifiers (`constexpr T k = 1;`), in a header (`if (T x = t)`), with
    // `auto`, or as a structured binding. A lambda's own parameters and
    // init-captures are not looked at (`find_enclosing_lambda_entity`).
    auto find_visible_local = [&](std::string_view nm, NodePtr& out_type,
                                  Declaration*& out_decl) -> bool {
        const std::function<bool(const Node&, const Node*)> holds =
            [&](const Node& n, const Node* wanted) {
            if (&n == wanted) return true;
            for (const auto& c : n.children)
                if (c && holds(*c, wanted)) return true;
            return false;
        };
        for (std::size_t i = le_path.size() - 1; i-- > 0;) {
            const Node& node = *le_path[i];
            if (node.kind == NodeKind::FuncDef || node.kind == NodeKind::CtorDef
                || node.kind == NodeKind::ClassDecl) return false;
            Scope* s = st.scope_for(&node);
            if (!s || s->ast_node != &node) continue;
            const auto* found = s->find_direct(nm);
            if (!found) continue;
            for (Declaration* d : *found) {
                if (!d || d->kind != DeclKind::Variable || !d->ast_node) continue;
                const Node& decl = *d->ast_node;
                if (decl.kind != NodeKind::VarDecl
                    && decl.kind != NodeKind::StructuredBindingDecl
                    && (decl.kind != NodeKind::ParamDecl || node.kind == NodeKind::LambdaExpr)) continue;
                // Declared before the lambda, in this instance.
                bool before = false;
                for (const auto& c : node.children) {
                    if (c && holds(*c, &decl)) { before = true; break; }
                    if (c.get() == le_path[i + 1]) break;
                }
                if (!before) continue;
                NodePtr t;
                if (decl.kind != NodeKind::StructuredBindingDecl && !decl.children.empty()
                    && decl.children[0] && !type_contains_auto_anchor(*decl.children[0])) {
                    t = deep_copy(*decl.children[0]);
                } else {
                    Node name;
                    name.kind = NodeKind::NameRef;
                    name.text = nm;
                    name.resolved_decl = d;
                    t = infer_type_of_capture(name, st, s);
                }
                if (t && !type_contains_auto_anchor(*t)) {
                    qualify_constexpr_object(t, *d, st, s, nullptr);
                } else if (!tree_has_dependent_name_ref(decl)) {
                    // `auto x = f(t);` before overload resolution: the member
                    // is typed with `x` (`resolve_capture_auto_types`).
                    if (decl.kind == NodeKind::StructuredBindingDecl) {
                        t = std::make_unique<Node>();
                        t->kind = NodeKind::BuiltinType;
                        t->keyword_id = KeywordId::Auto;
                        t->start_loc = decl.start_loc;
                        t->end_loc = decl.end_loc;
                    } else {
                        t = deep_copy(*decl.children[0]);
                    }
                    st.note_untyped_instance_capture();
                }
                if (!t || tree_has_dependent_name_ref(*t)) return false;
                out_type = std::move(t);
                out_decl = d;
                return true;
            }
        }
        return false;
    };
    // #1707 — a capture of an ENCLOSING LAMBDA's own entity: one of its
    // parameters (`[=](T p) { [=] { return p; }; }`) or one of its
    // init-captures (`[v = base + 1] { [v] { return v; }; }`). Neither
    // is a parameter of a FuncDef nor a block VarDecl, so the two
    // searches above miss it, and the primary closure's field — the
    // fallback — was typed in the TEMPLATE: `T p` gave the instance's
    // closure a `T` field and every read of it went untyped. The
    // instance's own LambdaExpr is the source of truth, as the
    // enclosing function's ParamList is for its parameters: its
    // ParamList is substituted (`int p`), and an init-capture is
    // `auto v = e;` ([expr.prim.lambda.capture]/6), deduced from the
    // initializer where that lambda was written in this instance.
    // Walked innermost-first along the path to `le`: a block local
    // declared before the path (the searches above own it) or the
    // enclosing FuncDef ends the walk with `None`; a simple capture of
    // the enclosing lambda (`[p]`, `[&p]`) names an entity further out,
    // so the walk goes on past it.
    enum class LambdaEntity { None, Typed, Untyped };
    auto find_enclosing_lambda_entity =
        [&](std::string_view nm, NodePtr& out_type,
            Declaration*& out_decl) -> LambdaEntity {
        auto decl_over = [&](const Node& lambda,
                             const Node* ast) -> Declaration* {
            Scope* ls = st.scope_for(&lambda);
            if (!ls || ls->ast_node != &lambda) return nullptr;
            if (const auto* found = ls->find_direct(nm)) {
                for (Declaration* d : *found) {
                    if (d && d->ast_node == ast) return d;
                }
            }
            return nullptr;
        };
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (&node == &le) continue;
            if (node.kind == NodeKind::FuncDef
                || node.kind == NodeKind::CtorDef) {
                return LambdaEntity::None;
            }
            if (node.kind == NodeKind::Block) {
                for (const auto& vd : node.children) {
                    if (i + 1 < le_path.size()
                        && vd.get() == le_path[i + 1]) {
                        break;
                    }
                    if (vd && vd->kind == NodeKind::VarDecl
                        && vd->children.size() >= 2 && vd->children[1]
                        && vd->children[1]->kind == NodeKind::NameRef
                        && vd->children[1]->text == nm) {
                        return LambdaEntity::None;
                    }
                }
                continue;
            }
            if (node.kind != NodeKind::LambdaExpr) continue;
            // In the initializer of one of its captures: outside of it.
            if (i + 1 < le_path.size() && le_path[i + 1] == node.children[0].get()) continue;
            for (const auto& c : node.children) {
                if (!c || c->kind != NodeKind::ParamList) continue;
                for (const auto& pd : c->children) {
                    if (!pd || pd->kind != NodeKind::ParamDecl
                        || pd->children.size() < 2 || !pd->children[0]
                        || !pd->children[1]
                        || pd->children[1]->kind != NodeKind::NameRef
                        || pd->children[1]->text != nm) {
                        continue;
                    }
                    out_decl = decl_over(node, pd.get());
                    const Node& t = *pd->children[0];
                    if (is_auto_type_node(t) || type_contains_auto_anchor(t)
                        || tree_has_dependent_name_ref(t)) {
                        return LambdaEntity::Untyped;
                    }
                    out_type = deep_copy(t);
                    return LambdaEntity::Typed;
                }
                break;
            }
            if (node.children.empty() || !node.children[0]
                || node.children[0]->kind != NodeKind::CaptureList) {
                continue;
            }
            for (const auto& cap : node.children[0]->children) {
                if (!cap || cap->children.size() < 2 || !cap->children[0]
                    || !cap->children[1]
                    || cap->punct_id == PunctuatorId::Ellipsis
                    || cap->children[0]->kind != NodeKind::NameRef
                    || cap->children[0]->text != nm) {
                    continue;
                }
                out_decl = decl_over(node, cap.get());
                NodePtr t = infer_type_of_capture(*cap->children[1], st,
                                                  instance_enclosing_scope(st, root, node));
                if (t && t->kind == NodeKind::ReferenceType
                    && !t->children.empty()) {
                    NodePtr referent = std::move(t->children[0]);
                    t = std::move(referent);
                }
                if ((!t || type_contains_auto_anchor(*t))
                    && !tree_has_dependent_name_ref(*cap->children[1])) {
                    // `[v = f(a)]` before overload resolution: the member is
                    // typed with `v`, as the one of a block's `auto x = f(a);`.
                    t = std::make_unique<Node>();
                    t->kind = NodeKind::BuiltinType;
                    t->keyword_id = KeywordId::Auto;
                    t->start_loc = cap->start_loc;
                    t->end_loc = cap->end_loc;
                    st.note_untyped_instance_capture();
                    out_type = std::move(t);
                    return LambdaEntity::Typed;
                }
                if (!t || type_contains_auto_anchor(*t)
                    || tree_has_dependent_name_ref(*t)) {
                    return LambdaEntity::Untyped;
                }
                // `[&v = e]` is `auto& v`: the entity is e's object
                // (the field shape is the capturing lambda's to pick);
                // `[v = e]` is `auto v`, a decayed copy.
                if (!cap->is_pack) t = decay_auto_inference(std::move(t));
                if (!t) return LambdaEntity::Untyped;
                out_type = std::move(t);
                return LambdaEntity::Typed;
            }
        }
        return LambdaEntity::None;
    };
    // Wave d13 residue — `nm`, captured by reference by `le`, names
    // the by-copy capture of an enclosing lambda whose `operator()` is
    // const: walked innermost-first along the path to `le`, the
    // nearest lambda capturing `nm` BY COPY (explicitly, by `[=]`, or
    // as a by-copy init-capture) decides by its operator's `const`;
    // one capturing it by reference hands the question outward. A
    // scope declaring `nm` (a block local before the path, a lambda
    // parameter, a by-reference init-capture, the enclosing function)
    // ends the walk with no. The caller asks only for an entity of
    // automatic storage duration (a `static` local is named directly
    // even under `[=]`). `by_copy`: `le` captures it by copy, and the
    // question is whether its member is const; as in
    // `capture_names_const_copy` (bind_capture_types.cpp).
    auto names_const_copy = [&](std::string_view nm, bool by_copy) -> bool {
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (&node == &le) continue;
            // The call operator of a generic lambda, made for its arguments: `nm` is the
            // member of its closure.
            if (const Node* const member = node.kind == NodeKind::FuncDef
                    ? member_of_enclosing_closure(class_scope->lambda_enclosing, nm) : nullptr) {
                return member->children[0]->kind == NodeKind::ReferenceType
                    ? member->captured_const_added : !by_copy && node.keyword_id == KeywordId::Const;
            }
            if (node.kind == NodeKind::FuncDef
                || node.kind == NodeKind::CtorDef
                || node.kind == NodeKind::ClassDecl
                || node.kind == NodeKind::ClassBody) {
                return false;
            }
            if (node.kind == NodeKind::Block) {
                for (const auto& vd : node.children) {
                    if (i + 1 < le_path.size()
                        && vd.get() == le_path[i + 1]) {
                        break;
                    }
                    if (vd && vd->kind == NodeKind::VarDecl
                        && vd->children.size() >= 2 && vd->children[1]
                        && vd->children[1]->kind == NodeKind::NameRef
                        && vd->children[1]->text == nm) {
                        return false;
                    }
                }
                continue;
            }
            if (node.kind != NodeKind::LambdaExpr) continue;
            // In the initializer of one of its captures: outside of it.
            if (i + 1 < le_path.size() && le_path[i + 1] == node.children[0].get()) continue;
            for (const auto& c : node.children) {
                if (!c || c->kind != NodeKind::ParamList) continue;
                for (const auto& pd : c->children) {
                    if (pd && pd->kind == NodeKind::ParamDecl
                        && pd->children.size() >= 2 && pd->children[1]
                        && pd->children[1]->kind == NodeKind::NameRef
                        && pd->children[1]->text == nm) {
                        return false;
                    }
                }
                break;
            }
            if (node.children.empty() || !node.children[0]
                || node.children[0]->kind != NodeKind::CaptureList) {
                return false;
            }
            const Node& caps = *node.children[0];
            int how = 0;  // 1: by copy, 2: by reference
            bool declares = false;
            for (const auto& c : caps.children) {
                if (!c || c->kind != NodeKind::Capture
                    || c->keyword_id == KeywordId::This
                    || c->children.empty() || !c->children[0]
                    || c->children[0]->kind != NodeKind::NameRef
                    || c->children[0]->text != nm) {
                    continue;
                }
                if (c->punct_id == PunctuatorId::Ellipsis) return false;
                declares = c->children.size() >= 2;
                // An init-capture declares `nm` here: a by-reference
                // one is a reference, whose referent's cv is its own.
                if (c->children.size() >= 2 && c->is_pack) return false;
                how = c->is_pack ? 2 : 1;
                break;
            }
            if (how == 0) {
                how = caps.punct_id == PunctuatorId::Assign ? 1
                    : caps.punct_id == PunctuatorId::Amp ? 2 : 0;
            }
            if (how == 0) return false;
            if (how == 1 && !by_copy && lambda_call_operator_is_const(node)) return true;
            if (declares) return false;
            by_copy = how == 1;
        }
        return false;
    };
    // Wave d13 residue — the `this` `le` captures as a pointer points
    // to the copy of the nearest enclosing `[*this]` lambda, a `const`
    // object when that lambda's call operator is const
    // ([expr.prim.lambda.closure]/12): walked innermost-first along the
    // instance's path to `le`, a lambda capturing the pointer passes
    // the question on; a `mutable` `[*this]` (its copy keeps the
    // member function's cv, which `infer_this_type` gives), the
    // enclosing function or a class answers no.
    auto this_points_to_const_copy = [&]() -> bool {
        for (std::size_t i = le_path.size(); i-- > 0;) {
            const Node& node = *le_path[i];
            if (&node == &le) continue;
            if (node.kind == NodeKind::FuncDef
                || node.kind == NodeKind::CtorDef
                || node.kind == NodeKind::ClassDecl
                || node.kind == NodeKind::ClassBody) {
                return false;
            }
            if (node.kind != NodeKind::LambdaExpr) continue;
            // In the initializer of one of its captures: outside of it.
            if (i + 1 < le_path.size() && le_path[i + 1] == node.children[0].get()) continue;
            if (node.children.empty() || !node.children[0]
                || node.children[0]->kind != NodeKind::CaptureList) {
                return false;
            }
            for (const auto& c : node.children[0]->children) {
                if (c && c->kind == NodeKind::Capture
                    && c->keyword_id == KeywordId::This && c->is_pack) {
                    return lambda_call_operator_is_const(node);
                }
            }
        }
        return false;
    };
    // Type slot of the primary closure class's field for `nm`, or
    // nullptr. `lower_lambdas` emits one field per named capture and
    // `bind_capture_types` splices the captured entity's real type in,
    // so this is the fallback source of truth for a capture that is
    // not a parameter of the enclosing function.
    auto primary_field_type = [&](std::string_view nm) -> const Node* {
        const Node* primary = nullptr;
        // Declared in the namespace the lambda is written in.
        for (const Scope* s = class_scope->lambda_enclosing ? class_scope->lambda_enclosing : &st.root();
             s && !primary; s = s->lambda_enclosing ? s->lambda_enclosing : s->parent) {
            const auto* hit = s->find_direct(le.text);
            if (!hit) continue;
            for (Declaration* d : *hit) {
                if (d && d->kind == DeclKind::Type && d->ast_node
                    && d->ast_node->kind == NodeKind::ClassDecl) {
                    primary = d->ast_node;
                    break;
                }
            }
        }
        if (!primary || primary->children.size() < 2
            || !primary->children[1]) return nullptr;
        const Node& cb = *primary->children[1];
        if (cb.kind != NodeKind::ClassBody) return nullptr;
        for (const auto& f : cb.children) {
            if (!f || f->kind != NodeKind::VarDecl) continue;
            if (f->children.size() < 2 || !f->children[0]
                || !f->children[1]) continue;
            if (f->children[1]->kind != NodeKind::NameRef) continue;
            if (f->children[1]->text != nm) continue;
            if (is_auto_type_node(*f->children[0])) return nullptr;
            return f->children[0].get();
        }
        return nullptr;
    };
    // [expr.prim.lambda.capture]/10 — a capture names the ENTITY, not
    // the reference that denotes it: the closure member's type is the
    // REFERENCED type for a by-copy capture and a reference to the same
    // object for a by-reference one (a reference to a reference does
    // not exist). `bind_capture_types` applies exactly this to the
    // PRIMARY closure's field (#395), but the per-instance synthesis
    // below used to deep-copy the enclosing parameter's declared type
    // VERBATIM — so `[u]` inside
    // `template <class U> int wrap(const U& u)` produced a `T&` field
    // and the by-value "copy" silently aliased the caller's object:
    // clang runs one copy constructor, cpplet ran none (#1058). The
    // shape is decided here, from the entry's by-ref bit, exactly as
    // `build_closure_class` decides it for the primary.
    auto capture_field_type = [&](const Node& entity_type,
                                    bool by_ref) -> NodePtr {
        const Node* peeled = &entity_type;
        if (peeled->kind == NodeKind::ReferenceType
            && !peeled->children.empty() && peeled->children[0]) {
            peeled = peeled->children[0].get();
        }
        // The copy of a reference to a function refers to it, too.
        NodePtr t = deep_copy(!by_ref && peeled->kind == NodeKind::FunctionType ? entity_type : *peeled);
        if (!by_ref || !t) return t;
        auto rt = std::make_unique<Node>();
        rt->kind = NodeKind::ReferenceType;
        rt->punct_id = PunctuatorId::Amp;    // #1227 — `[&x]` is `T&`
        rt->start_loc = t->start_loc;
        rt->end_loc = t->end_loc;
        rt->children.push_back(std::move(t));
        return rt;
    };
    std::unordered_set<const Declaration*> source_params;
    // #870 — the class whose `this` the lambda captures: the nearest
    // enclosing class of the site the lambda was WRITTEN at in this
    // instance ([expr.prim.lambda.capture]/7 — the innermost enclosing
    // non-static member function's class), i.e. the INSTANCE
    // (`Ctx<int>`), never the bare template the primary closure's
    // `__this` is typed with. A hoisted closure class there would mean
    // the site is inside the `operator()` of a generic lambda, made for
    // its arguments: the class is the one that lambda was written in.
    const Scope* this_class_scope = nullptr;
    Declaration* this_field_decl = nullptr;
    NodePtr outer_this;   // the type of `*this` in the call operator of a lambda around
    bool this_star = false;
    for (const CapEntry& e : entries) {
        if (!e.is_this) continue;
        const Scope* s = class_scope->lambda_enclosing;
        const Node* op = nullptr;
        while (s) {
            for (; s && s->kind != ScopeKind::Class; s = s->parent)
                if (s->kind == ScopeKind::Function && s->ast_node
                    && s->ast_node->kind == NodeKind::FuncDef) op = s->ast_node;
            if (!s || !s->ast_node || !is_closure_class_decl(*s->ast_node)) break;
            // In the call operator of a generic lambda: `this` is what that one captured.
            const auto* const held = s->find_direct("__this");
            const Node* const field = held && held->size() == 1 ? held->front()->ast_node.get() : nullptr;
            if (!field || field->children.empty() || !field->children[0] || !op) return false;
            if (!outer_this) outer_this = this_object_type(*field->children[0], op->keyword_id == KeywordId::Const);
            s = s->lambda_enclosing;
        }
        if (!s || !s->ast_node || !s->owning_decl
            || s->ast_node->children.empty() || !s->ast_node->children[0]
            || s->ast_node->children[0]->kind != NodeKind::NameRef) {
            return false;
        }
        this_class_scope = s;
        this_star = e.star_this;
    }
    for (const CapEntry& e : entries) {
        if (e.is_this) {
            // `[this]` → `Cls* __this;`, `[*this]` → `Cls __this;` —
            // the shape `resolve_for_lambda` gives the primary's field.
            const Node& cls_name = *this_class_scope->ast_node->children[0];
            auto name = std::make_unique<Node>();
            name->kind = NodeKind::NameRef;
            name->text = cls_name.text;
            name->resolved_decl = this_class_scope->owning_decl;
            name->start_loc = le.start_loc;
            name->end_loc = le.end_loc;
            NodePtr ftype;
            if (e.star_this && outer_this) {
                ftype = std::move(outer_this);
            } else if (e.star_this) {
                // A `const T` copy in a const member function, as the
                // primary closure's field (bind_capture_types).
                ftype = star_this_capture_type(std::move(name), le,
                                               class_scope->lambda_enclosing);
            } else {
                // #2195: preserve the instance member's cv exactly as
                // the primary capture and ordinary `this` inference do.
                if (outer_this) {
                    ftype = std::make_unique<Node>();
                    ftype->kind = NodeKind::PointerType;
                    ftype->start_loc = le.start_loc;
                    ftype->end_loc = le.end_loc;
                    ftype->children.push_back(std::move(outer_this));
                } else {
                    ftype = infer_this_type(le, class_scope->lambda_enclosing);
                }
                if (!ftype) return false;
                if (this_points_to_const_copy()) {
                    // Wave d13 residue — as `bind_capture_types` types
                    // the primary closure's `__this`: the copy of an
                    // enclosing non-`mutable` `[*this]` lambda is const.
                    Node* pointee = ftype->kind == NodeKind::PointerType
                            && !ftype->children.empty()
                        ? ftype->children[0].get() : nullptr;
                    bool has_const = false;
                    for (const Node* q = pointee;
                         q && q->kind == NodeKind::QualifiedType;
                         q = q->children.empty()
                             ? nullptr : q->children[0].get()) {
                        if (q->keyword_id == KeywordId::Const)
                            has_const = true;
                    }
                    if (pointee && !has_const) {
                        auto q = std::make_unique<Node>();
                        q->kind = NodeKind::QualifiedType;
                        q->keyword_id = KeywordId::Const;
                        q->start_loc = pointee->start_loc;
                        q->end_loc = pointee->end_loc;
                        q->children.push_back(std::move(ftype->children[0]));
                        ftype->children[0] = std::move(q);
                    }
                }
            }
            auto vd = std::make_unique<Node>();
            vd->kind = NodeKind::VarDecl;
            vd->start_loc = le.start_loc;
            vd->end_loc = le.end_loc;
            vd->children.push_back(std::move(ftype));
            auto fn = std::make_unique<Node>();
            fn->kind = NodeKind::NameRef;
            fn->text = e.name;
            fn->int_value = e.star_this ? 1 : 0;   // as `build_capture_field`
            fn->start_loc = le.start_loc;
            fn->end_loc = le.end_loc;
            vd->children.push_back(std::move(fn));
            this_field_decl = st.make_declaration(e.name, DeclKind::Variable,
                                                  class_scope, vd.get());
            body->children.push_back(std::move(vd));
            continue;
        }
        if (e.init) {
            // #1703 — `[v = e]` is `auto v = e;`, `[&v = e]` is
            // `auto& v = e;` ([expr.prim.lambda.capture]/6), the
            // initializer read where the lambda was WRITTEN — this
            // instance (`*this` is `C<int>`), the deduction
            // `sync_for_lambda` gives the primary closure's field. The
            // primary's own field is no answer here: it was deduced in
            // the template, and for a name it is still `auto`.
            NodePtr t = infer_type_of_capture(*e.init, st, class_scope->lambda_enclosing);
            if (t && t->kind == NodeKind::ReferenceType && !t->children.empty()) {
                NodePtr referent = std::move(t->children[0]);
                t = std::move(referent);
            } else if (t && !type_contains_auto_anchor(*t)
                       && !(t->kind == NodeKind::QualifiedType
                            && t->keyword_id == KeywordId::Const)
                       && names_member_of_const_object(
                              *e.init, class_scope->lambda_enclosing, root)) {
                // Wave d13 residue — as `sync_for_lambda` deduces the
                // primary closure's field: a member read through a
                // `const` implicit object is a `const` lvalue
                // (`[&b = m]` in a `const` member function of a class
                // template, or in a `const` member function template).
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = KeywordId::Const;
                q->start_loc = t->start_loc;
                q->end_loc = t->end_loc;
                q->children.push_back(std::move(t));
                t = std::move(q);
            }
            if (t && type_contains_auto_anchor(*t)) t.reset();
            // A call that overload resolution has not reached: the member is
            // `auto` or `auto&` until `resolve_capture_auto_types` types it.
            const bool later = !t && !tree_has_dependent_name_ref(*e.init);
            if (later) {
                t = std::make_unique<Node>();
                t->kind = NodeKind::BuiltinType;
                t->keyword_id = KeywordId::Auto;
                t->start_loc = le.start_loc;
                t->end_loc = le.end_loc;
                st.note_untyped_instance_capture();
            }
            if (t && e.by_ref) {
                auto rt = std::make_unique<Node>();
                rt->kind = NodeKind::ReferenceType;
                rt->punct_id = PunctuatorId::Amp;   // #1227 — `auto&`
                rt->start_loc = le.start_loc;
                rt->end_loc = le.end_loc;
                rt->children.push_back(std::move(t));
                t = std::move(rt);
            } else if (t && !later) {
                t = decay_auto_inference(std::move(t));
            }
            if (t) {
                auto vd = std::make_unique<Node>();
                vd->kind = NodeKind::VarDecl;
                vd->start_loc = le.start_loc;
                vd->end_loc = le.end_loc;
                vd->children.push_back(std::move(t));
                auto fn = std::make_unique<Node>();
                fn->kind = NodeKind::NameRef;
                fn->text = e.name;
                fn->start_loc = le.start_loc;
                fn->end_loc = le.end_loc;
                vd->children.push_back(std::move(fn));
                vd->captured_as = Node::CapturedAs::Own;
                Declaration* fd = st.make_declaration(
                    e.name, DeclKind::Variable, class_scope, vd.get());
                field_map[e.name] = fd;
                if (e.src_decl) source_params.insert(e.src_decl);
                body->children.push_back(std::move(vd));
                continue;
            }
        }
        const Node* src_type = nullptr;
        Declaration* src_decl_real = nullptr;
        // True while `src_type` is the captured ENTITY's declared type
        // and still needs the /10 transform; the primary-closure
        // fallback below is already a finished FIELD type.
        bool src_is_entity_type = true;
        NodePtr lambda_entity_type;
        const LambdaEntity le_hit = find_enclosing_lambda_entity(
            e.name, lambda_entity_type, src_decl_real);
        // Wave d13 residue — whether the entity is one a lambda can
        // capture BY COPY ([expr.prim.lambda.capture]/7: automatic
        // storage duration): an enclosing lambda's parameter or
        // init-capture, a parameter of the enclosing function, or a
        // block local that is not `static` / `thread_local` / `extern`.
        bool src_automatic = false;
        if (le_hit == LambdaEntity::Typed) {
            src_type = lambda_entity_type.get();
            src_automatic = true;
        } else if (le_hit == LambdaEntity::Untyped) {
            // An enclosing lambda's entity the instance cannot type
            // (a generic lambda's `auto` parameter): no other source
            // names THIS entity, so only the primary's field is left.
            src_type = primary_field_type(e.name);
            if (!src_type) return false;
            src_is_entity_type = false;
        } else if (find_visible_local(e.name, lambda_entity_type, src_decl_real)) {
            src_type = lambda_entity_type.get();
            src_automatic = !src_decl_real->is_static_local;
        } else if ((!find_param_in_root(e.name, src_type, src_decl_real)
             || !src_type)
            && (src_type = nullptr,
                !find_local_in_root(e.name, src_type, src_decl_real)
                || !src_type)) {
            // Not a parameter of the enclosing function. A capture
            // list may legitimately mix a pack with a capture of an
            // enclosing LOCAL (`[xs..., y]` where `y` is a block-scope
            // variable); bailing here dropped the per-instance closure
            // entirely and left the field-less primary behind, so the
            // pack captures lowered to nothing. `bind_capture_types`
            // has already typed the primary closure's field for that
            // name — reuse that type slot.
            src_type = primary_field_type(e.name);
            src_is_entity_type = false;
            // That type can name the `T` of the function around a lambda around
            // this one, whose closure has the capture as a member. Without one, the
            // member is `auto` until a call is resolved (`auto v = f(1);`).
            const bool later = !src_type || type_contains_auto_anchor(*src_type);
            const Node* const outer = later || names_template_parameter(*src_type)
                ? member_of_enclosing_closure(class_scope->lambda_enclosing, e.name) : nullptr;
            if (!src_type && !outer) return false;
            if (later) st.note_untyped_instance_capture();
            if (outer) {
                lambda_entity_type = ast_helpers::captured_entity_type(*outer);
                if (!lambda_entity_type) lambda_entity_type = deep_copy(*outer->children[0]);
                src_type = lambda_entity_type.get();
                src_is_entity_type = true;
                src_automatic = true;
            }
        } else {
            src_automatic = src_decl_real
                && !src_decl_real->is_static_local;
        }
        if (src_decl_real) source_params.insert(src_decl_real);
        // Also include the entry's stale resolved_decl in case the
        // body's NameRefs still carry it.
        if (e.src_decl) source_params.insert(e.src_decl);

        auto vd = std::make_unique<Node>();
        vd->kind = NodeKind::VarDecl;
        vd->start_loc = le.start_loc;
        vd->end_loc = le.end_loc;
        // [dcl.fct]/5: a parameter declared with an array type (its
        // DECLARED type, before `capture_field_type` peels a
        // reference) is a pointer, and so is the closure member that
        // copies or refers to it — as `bind_capture_types` types the
        // primary closure's field.
        const NodePtr by_decltype = src_is_entity_type ? declared_by_decltype(*src_type, src_decl_real, st, true) : nullptr;
        if (by_decltype) src_type = by_decltype.get();
        NodePtr param_ptr_t;
        if (src_is_entity_type && src_decl_real && src_decl_real->ast_node
            && src_decl_real->ast_node->kind == NodeKind::ParamDecl) {
            param_ptr_t = deep_copy(*src_type);
            if (adjust_array_parameter_type(param_ptr_t, *src_decl_real, st,
                                            class_scope->lambda_enclosing,
                                            nullptr)) {
                src_type = param_ptr_t.get();
            }
        }
        NodePtr field_t = src_is_entity_type
            ? capture_field_type(*src_type, e.by_ref)
            : deep_copy(*src_type);
        if (e.init) vd->captured_as = Node::CapturedAs::Own;
        else if (src_is_entity_type) note_captured_as(*vd, *src_type, src_decl_real);
        NodePtr* const held = !field_t || field_t->kind != NodeKind::ReferenceType ? &field_t
            : !field_t->children.empty() ? &field_t->children[0] : nullptr;
        // #3398 — `typename Seq<T>::reference r = x;`: with the class `Seq<int>` it is known to be a
        // reference, whose referent the closure copies (`resolve_capture_auto_types`).
        const Node* const meant = src_is_entity_type && held && *held && src_decl_real
            ? peel_type_alias_chain(held->get(), st, src_decl_real->owning_scope, st.instance_registry()) : nullptr;
        if (meant && meant->kind == NodeKind::QualifiedName
            && meant->children.back() && meant->children.back()->kind == NodeKind::NameRef
            && std::any_of(meant->children.begin(), meant->children.end(),
                           [](const NodePtr& c) { return c && c->kind == NodeKind::TemplateId; }))
            st.note_untyped_instance_capture();
        if (src_is_entity_type && src_automatic && held && *held
            && e.by_ref == (held != &field_t)
            && !((*held)->kind == NodeKind::QualifiedType
                 && (*held)->keyword_id == KeywordId::Const)
            && names_const_copy(e.name, !e.by_ref)) {
            // Wave d13 residue — as `bind_capture_types` types the
            // primary closure's field: a by-reference capture of an
            // enclosing non-`mutable` lambda's by-copy capture refers
            // to that closure's member, a `const` lvalue in its call
            // operator ([expr.prim.lambda.capture]/11) — `[=] { [&] {
            // g(loc); } }` in a function template calls
            // `g(const int&)`.
            auto q = std::make_unique<Node>();
            q->kind = NodeKind::QualifiedType;
            q->keyword_id = KeywordId::Const;
            q->start_loc = (*held)->start_loc;
            q->end_loc = (*held)->end_loc;
            q->children.push_back(std::move(*held));
            *held = std::move(q);
            vd->captured_const_added = true;
        }
        vd->children.push_back(std::move(field_t));
        auto fn = std::make_unique<Node>();
        fn->kind = NodeKind::NameRef;
        fn->text = e.name;
        fn->start_loc = le.start_loc;
        fn->end_loc = le.end_loc;
        vd->children.push_back(std::move(fn));

        Declaration* fd = st.make_declaration(e.name,
                                                 DeclKind::Variable,
                                                 class_scope, vd.get());
        // Map source-param-name → field decl for body retarget.
        field_map[e.name] = fd;
        body->children.push_back(std::move(vd));
    }

    // Pull the body out of the LambdaExpr so we can repoint it onto
    // the closure fields and reuse it as `operator()`'s body. The
    // LambdaExpr's structure stays — its body slot becomes an empty
    // Block so the source AST keeps its arity, but lowering reads
    // the closure class's operator() body anyway.
    NodePtr op_body;
    const Node* orig_body = nullptr;
    if (!le.children.empty() && le.children.back()
        && le.children.back()->kind == NodeKind::Block) {
        orig_body = le.children.back().get();
        op_body = deep_copy(*orig_body);
        record_lambda_static_copies(*orig_body, *op_body, st);   // #3152
    }
    if (!op_body) return false;

    // `source_params` is already populated above (instance ParamDecl
    // Declarations + each entry's stale resolved_decl, when set).
    // The NameRefs that point at outer-param Declarations go to the
    // matching closure-field decl.
    retarget_pack_body(*op_body, field_map, source_params, st);
    // #870 — the body copied out of the instance's LambdaExpr is the RAW
    // body: `this` in it still denotes whatever encloses the LambdaExpr,
    // and a bare member name (`base`, `get()`, the implicit `this` of a
    // `[=]` / `[&]` that `expand_default_captures` turned into an
    // explicit capture) names the enclosing object's member. Inside the
    // closure's `operator()` both must read through the captured
    // pointer: the ONE rewriter the primary closure's body goes through
    // (`bind_capture_types`), run here on this copy, with the instance
    // class as the outer class and the field this closure owns.
    if (this_class_scope) {
        const Node* le_param_list = nullptr;
        for (const auto& c : le.children) {
            if (c && c->kind == NodeKind::ParamList) {
                le_param_list = c.get();
                break;
            }
        }
        rewrite_closure_member_refs(this_class_scope, le_param_list, *body,
                                    op_body, /*qualify_statics=*/false,
                                    /*has_this_cap=*/true, this_star,
                                    this_field_decl,
                                    class_scope->lambda_enclosing, le, st);
    }

    // operator(): (auto-return-type, OperatorName "()", ParamList, Body).
    auto op_fd = std::make_unique<Node>();
    op_fd->kind = NodeKind::FuncDef;
    if (lambda_call_operator_is_const(le)) op_fd->keyword_id = KeywordId::Const;
    op_fd->is_noexcept = le.is_noexcept;
    op_fd->start_loc = le.start_loc;
    op_fd->end_loc = le.end_loc;
    // The explicit return type (`[]() -> long`) rides along, as in
    // build_closure_class (lower_lambdas.cpp `inspect_lambda`: the
    // node between the ParamList and the body). It used to be
    // dropped for `auto`, so `[t]() -> long { return t; }` in a
    // template instance returned `int`.
    const Node* explicit_ret = nullptr;
    const Node* requires_clause = nullptr;
    const Node* noexcept_spec = nullptr;
    bool after_params = false;
    for (std::size_t i = 1; i + 1 < le.children.size(); ++i) {
        const Node* const c = le.children[i].get();
        if (!c) continue;
        if (!after_params) after_params = c->kind == NodeKind::ParamList;
        else if (c->kind == NodeKind::RequiresClause) requires_clause = c;
        else if (c->kind == NodeKind::NoexceptSpec) noexcept_spec = c;
        else explicit_ret = c;
    }
    NodePtr ret_t;
    if (explicit_ret) {
        ret_t = deep_copy(*explicit_ret);
    } else {
        ret_t = std::make_unique<Node>();
        ret_t->kind = NodeKind::BuiltinType;
        ret_t->keyword_id = KeywordId::Auto;
        ret_t->start_loc = le.start_loc;
        ret_t->end_loc = le.end_loc;
    }
    op_fd->children.push_back(std::move(ret_t));
    auto op_name = std::make_unique<Node>();
    op_name->kind = NodeKind::OperatorName;
    op_name->punct_id = PunctuatorId::LeftParen;
    op_name->start_loc = le.start_loc;
    op_name->end_loc = le.end_loc;
    op_fd->children.push_back(std::move(op_name));
    // #570 — the lambda's own parameter list must ride along. This
    // synth path used to emit an EMPTY ParamList, so every explicit
    // param (`[&pred](int x)`) vanished from the instance closure and
    // the body's references to it lowered to a Placeholder. Mirror
    // build_closure_class (lower_lambdas.cpp): deep-copy the
    // LambdaExpr's ParamList; the matching scope Declarations are
    // registered below, next to the fn_scope they live in.
    const Node* le_params = nullptr;
    for (const auto& c : le.children) {
        if (c && c->kind == NodeKind::ParamList) { le_params = c.get(); break; }
    }
    NodePtr pl;
    if (le_params) {
        pl = deep_copy(*le_params);
    } else {
        pl = std::make_unique<Node>();
        pl->kind = NodeKind::ParamList;
        pl->start_loc = le.start_loc;
        pl->end_loc = le.end_loc;
    }
    // `this auto&& self` is a declaration of the body, as in the primary closure.
    bool takes_const_closure = false;
    NodePtr self = take_explicit_object(*pl, class_name, le, takes_const_closure);
    if (takes_const_closure) op_fd->keyword_id = KeywordId::Const;
    op_fd->children.push_back(std::move(pl));
    op_fd->children.push_back(std::move(op_body));
    if (noexcept_spec) op_fd->children.push_back(deep_copy(*noexcept_spec));
    if (requires_clause) op_fd->children.push_back(deep_copy(*requires_clause));
    // [expr.prim.lambda.closure]/4 — a GENERIC lambda's call operator is
    // a member TEMPLATE: `[]<class U>(U u)` over its written list, and
    // every `auto` parameter adds an invented template parameter. The
    // primary closure gets that shape from `build_closure_class` and the
    // `abbreviate_function_templates` pass; this copy is built after the
    // pass ran, so it takes the same two steps here — the SAME wrap and
    // the pass's own per-declaration step. Before this the copied
    // `auto y` stayed a plain `auto` parameter of a non-template
    // `operator()`: `(Param y ?)`, every read of `y` untyped (#1606 R2).
    // Only the enclosing template's parameters are substituted in the
    // copy; the operator's own parameters stay dependent, so each CALL
    // instantiates it like any member template.
    const Node* le_tparams = nullptr;
    for (const auto& c : le.children) {
        if (!c) continue;
        if (c->kind == NodeKind::TemplateParamList) le_tparams = c.get();
        if (c->kind == NodeKind::ParamList) break;
    }
    NodePtr op_node = wrap_call_operator(std::move(op_fd), le_tparams, le);
    abbreviate_function_template(st, op_node);
    Node* op_template =
        op_node->kind == NodeKind::TemplateDecl ? op_node.get() : nullptr;
    // Below a template head and a `static`.
    Node* op_fd_for_decl = op_node.get();
    while (op_fd_for_decl->kind != NodeKind::FuncDef) op_fd_for_decl = op_fd_for_decl->children.back().get();
    body->children.push_back(std::move(op_node));

    class_decl->children.push_back(std::move(body));

    // Register the class Declaration on root so qualified-name /
    // ordinary lookup of the closure name succeeds. We also keep
    // the ClassDecl AST in root.children so `collect_classes` in
    // the IR pass picks it up alongside source-level classes.
    Declaration* cls_decl_obj = st.make_declaration(
        class_name, DeclKind::Type, &st.root(), class_decl.get());
    cls_decl_obj->introduced_scope = class_scope;
    class_scope->owning_decl = cls_decl_obj;

    // A member-template `operator()` is registered by the scope
    // builder's own TemplateDecl handler — template-parameter scope,
    // the function Declaration, its parameters and the body's scopes —
    // exactly what a template written in source gets; the body's pins
    // into the instance's copy of the lambda body then move onto the
    // copy's twins (`repin_copied_body`).
    if (op_template) {
        ChildList& statements = op_fd_for_decl->children[3]->children;
        const Node* const declared = self.get();
        if (self) statements.insert(statements.begin(), std::move(self));
        register_declaration(st, *op_template, class_scope);
        // The copy is the original node for node without it.
        if (declared) {
            self = std::move(statements.front());
            statements.erase(statements.begin());
        }
        if (orig_body) {
            repin_copied_body(st, *orig_body, *op_fd_for_decl);
        }
        if (declared) {
            const Scope* const in = st.scope_for(op_fd_for_decl->children[3].get());
            const auto* const found = in ? in->find_direct(declared->children[1]->text) : nullptr;
            if (found && found->size() == 1)
                name_explicit_object(*op_fd_for_decl->children[3], *le_params->children.front(), *found->front());
            statements.insert(statements.begin(), std::move(self));
        }
    } else {
    // Register an operator() Declaration in the class scope. The
    // body uses unqualified `f(...)` which resolves to `f`'s class
    // `operator()` via the callable-object dispatch — that path
    // walks the closure's class scope, so the method has to be
    // registered there for IR lookup.
        Declaration* op_decl = st.make_declaration(st.intern("operator()"),
                             DeclKind::Function,
                             class_scope, op_fd_for_decl);
        op_decl->is_const_method = op_fd_for_decl->keyword_id == KeywordId::Const;
        op_decl->is_static_member = le.keyword_id == KeywordId::Static;
        op_decl->is_noexcept = op_fd_for_decl->is_noexcept;
        for (const auto& c : op_fd_for_decl->children)
            if (c && c->kind == NodeKind::RequiresClause) op_decl->trailing_constraint_holder = c.get();
        // The lowering of operator()'s body reads `current_scope_`
        // via `scope_for(fn_ast)` — without a bound scope it falls
        // through to a "no enclosing scope" placeholder. Build a
        // Function scope hanging off the class scope and a Block
        // scope inside that for the body, mirroring what
        // scope_builder does for normal methods.
        Scope* fn_scope = st.make_scope(ScopeKind::Function,
                                          class_scope, op_fd_for_decl);
        st.bind_node_scope(op_fd_for_decl, fn_scope);
        if (op_fd_for_decl->children.size() >= 4
            && op_fd_for_decl->children[3]
            && op_fd_for_decl->children[3]->kind == NodeKind::Block) {
            Node* block = op_fd_for_decl->children[3].get();
            // The body's locals get Declarations over the COPY
            // (`clone_body_scopes`).
            Scope* orig_scope = orig_body ? st.scope_for(orig_body)
                                          : nullptr;
            if (orig_scope && orig_scope->ast_node == orig_body) {
                clone_body_scopes(st, *orig_body, *block, fn_scope);
            } else {
                Scope* block_scope = st.make_scope(ScopeKind::Block,
                                                     fn_scope, block);
                st.bind_node_scope(block, block_scope);
            }
        }
        // #570 — register the copied params as Variable declarations
        // in fn_scope (what scope_builder does for normal methods),
        // then re-pin the body's references to them. The body was
        // deep-copied out of the substituted LambdaExpr, so its param
        // NameRefs still carry the PRIMARY closure's param
        // Declarations — pins into a different function that the
        // lowerer can't map onto this operator()'s frame. The gate is
        // deliberately tight: only a NameRef whose current pin is a
        // Variable over a ParamDecl outside this closure (or no pin
        // at all) is re-pointed; closure-field pins (retargeted
        // above) and any non-param resolution stay untouched.
        std::unordered_map<std::string_view, Declaration*> param_map;
        if (op_fd_for_decl->children.size() >= 3
            && op_fd_for_decl->children[2]
            && op_fd_for_decl->children[2]->kind == NodeKind::ParamList) {
            for (auto& pd : op_fd_for_decl->children[2]->children) {
                if (!pd || pd->kind != NodeKind::ParamDecl) continue;
                if (pd->children.size() < 2 || !pd->children[1]) continue;
                const Node& nm_n = *pd->children[1];
                if (nm_n.kind != NodeKind::NameRef) continue;
                param_map[nm_n.text] = st.make_declaration(
                    nm_n.text, DeclKind::Variable, fn_scope, pd.get());
            }
        }
        Scope* const in_body = self ? st.scope_for(op_fd_for_decl->children[3].get()) : nullptr;
        if (in_body && self->children[1]->kind == NodeKind::NameRef)
            param_map[self->children[1]->text] = st.make_declaration(
                self->children[1]->text, DeclKind::Variable, in_body, self.get());
        if (!param_map.empty()) {
            std::function<void(Node&)> repin = [&](Node& n) {
                if (n.kind == NodeKind::LambdaExpr) {
                    // `[z = p]` reads `p` in this body.
                    if (n.children.empty() || !n.children[0]
                        || n.children[0]->kind != NodeKind::CaptureList) return;
                    for (auto& cap : n.children[0]->children)
                        for (std::size_t i = 1; cap && i < cap->children.size(); ++i)
                            if (cap->children[i]) repin(*cap->children[i]);
                    return;
                }
                if (n.kind == NodeKind::NameRef) {
                    auto it = param_map.find(n.text);
                    if (it != param_map.end()) {
                        const Declaration* d = n.resolved_decl;
                        const bool stale_param_pin =
                            d && d->kind == DeclKind::Variable
                            && d->owning_scope != class_scope
                            && d->ast_node
                            && d->ast_node->kind == NodeKind::ParamDecl
                            && d->ast_node
                                   != it->second->ast_node;
                        if (!d || stale_param_pin) {
                            n.resolved_decl = it->second;
                        }
                    }
                }
                for (auto& c : n.children) {
                    if (c) repin(*c);
                }
            };
            for (std::size_t i = 3; i < op_fd_for_decl->children.size(); ++i)
                if (op_fd_for_decl->children[i]) repin(*op_fd_for_decl->children[i]);
        }
        if (in_body) {
            ChildList& statements = op_fd_for_decl->children[3]->children;
            statements.insert(statements.begin(), std::move(self));
        }
    }

    // The name of a capture stands for the member in the initializer of a nested
    // init-capture, `[w = f(v)]`: an lvalue of the member's type, const as the
    // call operator is.
    if (const Scope* own = st.scope_for(&le))
        for (const auto& f : class_decl->children[1]->children) {
            if (!f || f->kind != NodeKind::VarDecl || f->children.size() < 2 || !f->children[0]
                || !f->children[1] || type_contains_auto_anchor(*f->children[0])) continue;
            const auto* named = own->find_direct(f->children[1]->text);
            Declaration* d = named && named->size() == 1 ? named->front() : nullptr;
            if (!d || !d->ast_node || d->ast_node->kind != NodeKind::Capture || d->synthesized_type) continue;
            NodePtr type = deep_copy(*f->children[0]);
            if (type->kind != NodeKind::ReferenceType && lambda_call_operator_is_const(le)) {
                auto q = std::make_unique<Node>();
                q->kind = NodeKind::QualifiedType;
                q->keyword_id = KeywordId::Const;
                q->start_loc = type->start_loc;
                q->end_loc = type->end_loc;
                q->children.push_back(std::move(type));
                q->captured_const_added = true;   // not what a nested lambda copies
                type = std::move(q);
            }
            d->synthesized_type = std::move(type);
        }
    // A `decltype` in the copy is written in this class: `decltype((v))` is
    // const for a by-copy `v` unless the lambda is mutable.
    rescope_decltypes(st, *op_fd_for_decl, class_scope);

    // Move the ClassDecl into root so the IR collector visits it.
    root.children.push_back(std::move(class_decl));
    bump_named_node_epoch();   // #3296 — with the aliases in its body

    // Repoint the LambdaExpr at the per-instance class.
    le.text = class_name;
    return true;
}

}  // namespace

// Counter shared across every `synthesize_pack_capture_closures` call
// of one compilation: per-lambda fresh suffix prevents collisions when
// the same pack lambda template is instantiated multiple times. At
// namespace scope (not function-local static) so
// `reset_instantiation_process_state` can zero it between the
// sequential compilations of one multi-input process (#291) — a
// carried-over counter renamed run 2's closures `__lambda_0_2...`
// instead of `__lambda_0_0...`, breaking N-processes bit-identity.
int g_pack_closure_fresh_id = 0;

// c6f5 — the primary closure tags (`__lambda_N`) some instance has
// REPLACED with a per-instance closure (`synthesize_for_lambda`
// returned true). Recorded here, where the per-instance decision is
// made, and read once per lowering by
// `mark_superseded_pattern_closures`. Process state for the same
// reason as the counter above (reset in
// `reset_instantiation_process_state`).
std::unordered_set<std::string> g_synthesized_closure_tags;

void synthesize_pack_capture_closures(SymbolTable& st, Node& root,
                                      const Node* pattern) {
    int& fresh_id = g_pack_closure_fresh_id;
    // Nesting depth of TemplateDecls strictly INSIDE this instance
    // (a member template of a class instance): a lambda there is
    // still in a dependent context and gets its per-instance closure
    // when THAT template is instantiated, with its own pattern.
    int inner_template_depth = 0;
    // Inside `template <> int C<int>::f() {...}`, which the pattern does not have.
    bool in_member_specialization = false;
    // Walk a copy-list of pointers — `synthesize_for_lambda` adds
    // ClassDecls to `root.children`, and mutating during iteration
    // is unsafe. We scan first into `pending`, then process.
    std::vector<Node*> pending;
    std::function<void(Node&)> visit = [&](Node& n) {
        // Pushed AFTER the children are visited (post-order), below.
        bool push_self = false;
        if (n.kind == NodeKind::LambdaExpr) {
            if (!n.children.empty()
                && n.children[0]
                && n.children[0]->kind == NodeKind::CaptureList) {
                // A pack of a template in this instance is not expanded yet.
                if (std::any_of(n.children[0]->children.begin(), n.children[0]->children.end(), [](const NodePtr& cap) {
                        return cap && !cap->children.empty() && cap->children.back()
                            && cap->children.back()->kind == NodeKind::PackExpansion;
                    })) {
                    for (auto& c : n.children) if (c) visit(*c);
                    return;
                }
                // [expr.prim.lambda.closure]/1: the type of a lambda-expression is a unique one, so each
                // specialization has its own, `f<int>` and `f<char>` with one `[] { return 1; }` too: a
                // static variable of a template called with it is one for each. The closure that
                // `lower_lambdas` made of the pattern is outside of the template, where its parameters,
                // members and local types have no name; the captures and the body of the instance have
                // concrete types.
                push_self = std::any_of(n.children[0]->children.begin(), n.children[0]->children.end(),
                                        [](const NodePtr& cap) { return cap != nullptr; })
                    || (pattern && inner_template_depth == 0 && !n.text.empty()
                        && (in_member_specialization || find_primary_lambda(*pattern, n.text)));
            }
        }
        const bool inner_td =
            n.kind == NodeKind::TemplateDecl && &n != &root;
        if (inner_td) ++inner_template_depth;
        const bool was_in_member_specialization = in_member_specialization;
        in_member_specialization |= n.is_concrete_member_specialization;
        for (auto& c : n.children) {
            if (c) visit(*c);
        }
        in_member_specialization = was_in_member_specialization;
        if (inner_td) --inner_template_depth;
        // POST-order — a nested lambda before the one enclosing it (the
        // order `lower_lambdas` tags them in, for the same reason),
        // siblings in source order: `synthesize_for_lambda` DEEP-COPIES
        // the lambda's body into the new `operator()`, so an enclosing
        // lambda processed first would copy the nested LambdaExpr still
        // tagged with the primary closure, and the nested per-instance
        // closure would be built for the dead original body instead.
        if (push_self) pending.push_back(&n);
    };
    visit(root);
    for (Node* const le : pending) {
        std::string_view old_text = le->text;
        bool r = synthesize_for_lambda(*le, st, st.root().ast_node
                                  ? const_cast<Node&>(*st.root().ast_node)
                                  : root,
                                fresh_id);
        if (r) {
            g_synthesized_closure_tags.insert(std::string(old_text));
            // Update any NameRef in the tree whose text was the OLD
            // closure name to the new per-instance class name. The
            // type slot of the enclosing VarDecl was set by
            // `resolve_auto` during the original pass to the
            // synthesized closure class name; we rewrite it here so
            // the IR lowering creates a local of the right struct
            // type. We restrict to NameRefs pinned at a `Type`
            // declaration to avoid touching expression-position uses.
            //
            // Then clear `resolved_decl` on call-callee NameRefs that
            // point at the original closure's `operator()`. The
            // callable-object dispatch in `lower_call_expr` finds
            // the new closure's `operator()` through the receiver
            // variable's type — which we've just retyped to the
            // per-instance class. Leaving the stale pin causes
            // dispatch to bind the OLD operator() body, which has
            // the un-expanded pack reference.
            std::string_view new_text = le->text;
            // CB-189(a) — look up the per-instance closure's Type
            // Declaration once so retype can update BOTH the text
            // and the resolved_decl. Without the resolved_decl
            // update, the substituted body of a downstream function-
            // template (e.g. `spawn<C>` calling `entry<C>(p)`)
            // carries `(NameRef "__lambda_0_0" -> resolved_decl=
            // primary "__lambda_0")` — the text-vs-resolved_decl
            // mismatch causes canonical_name to spell the primary
            // and the nested entry-template instance ends up keyed
            // against `__lambda_0` instead of `__lambda_0_0`.
            Declaration* new_type_decl = nullptr;
            if (const auto* hit = st.root().find_direct(new_text)) {
                for (Declaration* d : *hit) {
                    if (d && d->kind == DeclKind::Type) {
                        new_type_decl = d;
                        break;
                    }
                }
            }
            std::function<void(Node&)> retype = [&](Node& n) {
                if (n.kind == NodeKind::NameRef && n.text == old_text) {
                    if (n.resolved_decl
                        && n.resolved_decl->kind == DeclKind::Type) {
                        n.text = new_text;
                        if (new_type_decl) n.resolved_decl = new_type_decl;
                    }
                }
                if (n.kind == NodeKind::CallExpr
                    && !n.children.empty() && n.children[0]) {
                    Node& callee = *n.children[0];
                    if (callee.kind == NodeKind::NameRef
                        && callee.resolved_decl
                        && callee.resolved_decl->kind == DeclKind::Function
                        && callee.resolved_decl->owning_scope
                        && callee.resolved_decl->owning_scope->kind
                             == ScopeKind::Class) {
                        Declaration* owner =
                            callee.resolved_decl->owning_scope->owning_decl;
                        if (owner && owner->name == old_text) {
                            callee.resolved_decl = nullptr;
                            n.resolved_decl = nullptr;
                        }
                    }
                    // CB-189(a) — a TemplateId callee
                    // (`entry<C>(p)`) whose TemplateArgList carries
                    // a NameRef matching the old closure name has a
                    // stale resolution pinned at the entry<primary>
                    // instance's Declaration. Clear the pins so
                    // resolve_callee re-runs against the now-
                    // retyped (`entry<__lambda_0_0>`) shape.
                    if (callee.kind == NodeKind::TemplateId
                        && callee.children.size() >= 2
                        && callee.children[1]) {
                        const Node& args = *callee.children[1];
                        bool has_old_arg = false;
                        for (const auto& a : args.children) {
                            if (a && a->kind == NodeKind::NameRef
                                && a->text == old_text) {
                                has_old_arg = true;
                                break;
                            }
                        }
                        if (has_old_arg) {
                            callee.resolved_decl = nullptr;
                            n.resolved_decl = nullptr;
                            if (!callee.children.empty()
                                && callee.children[0]
                                && callee.children[0]->kind
                                     == NodeKind::NameRef) {
                                callee.children[0]->resolved_decl = nullptr;
                            }
                        }
                    }
                }
                for (auto& c : n.children) if (c) retype(*c);
            };
            retype(root);
        }
    }
}

namespace {

// c6f5 — an instance BELONGS to a closure of `closures` when it is a
// member of it (`__lambda_N::operator()<int>`, the pattern's own
// `g(1)`) or its registry KEY names it (`dispatch<__lambda_N>`,
// `Box<__lambda_N>`, `__thread_entry<__lambda_N>` — the pattern's own
// non-dependent calls, resolved before any instance existed). The key
// is the identity contract (`registry_key`), and a closure name is a
// reserved identifier unique in the TU, so an identifier of the key
// equal to a closure's name IS that closure.
bool instance_belongs_to_closure(
        const Instance& inst,
        const std::unordered_map<std::string_view, Declaration*>& closures) {
    const Scope* os = inst.decl ? inst.decl->owning_scope : nullptr;
    const Declaration* od = os && os->kind == ScopeKind::Class
        ? os->owning_decl : nullptr;
    if (od) {
        auto it = closures.find(od->name);
        if (it != closures.end() && it->second == od) return true;
    }
    const std::string& k = inst.name;
    auto ident = [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
            || (c >= '0' && c <= '9') || c == '_';
    };
    for (std::size_t i = 0; i < k.size();) {
        if (!ident(k[i])) { ++i; continue; }
        std::size_t j = i;
        while (j < k.size() && ident(k[j])) ++j;
        if (closures.count(std::string_view(k).substr(i, j - i))) {
            return true;
        }
        i = j;
    }
    return false;
}

}  // namespace
}  // namespace instantiate_internal

// #2568 — bumped on every write of `Declaration::superseded_pattern_
// closure` (this file is its only writer); `ClosureDecoyIndex` is valid
// only while it reads the generation it last saw.
static std::uint64_t g_superseded_closure_generation = 0;

void stamp_superseded_closure_decoys(SymbolTable& st, const Node* root,
                                     const InstanceRegistry& registry) {
    stamp_superseded_closure_decoys(st, root, registry, nullptr);
}

void stamp_superseded_closure_decoys(SymbolTable& st, const Node* root,
                                     const InstanceRegistry& registry,
                                     ClosureDecoyIndex* index) {
    const auto& decls = st.all_decls();
    // #2568 — with an index whose generation is current, the dead set
    // is the remembered one plus the flagged declarations appended since
    // (the same first-by-name emplace, in the same declaration order, so
    // the same map a full scan builds). Without one, or after a
    // `mark_superseded_pattern_closures`, scan from the first.
    if (index && (index->st != &st
                  || index->generation != g_superseded_closure_generation
                  || index->decls_scanned > decls.size())) {
        index->st = &st;
        index->generation = g_superseded_closure_generation;
        index->decls_scanned = 0;
        index->dead.clear();
        index->entries_closed = 0;
    }
    std::unordered_map<std::string_view, Declaration*> local_dead;
    std::unordered_map<std::string_view, Declaration*>& dead =
        index ? index->dead : local_dead;
    for (std::size_t i = index ? index->decls_scanned : 0;
         i < decls.size(); ++i) {
        Declaration* d = decls[i].get();
        if (d && d->superseded_pattern_closure) dead.emplace(d->name, d);
    }
    if (index) index->decls_scanned = decls.size();
    auto stamp = [&](std::size_t from = 0) {
        for (std::size_t i = from; i < registry.entries().size(); ++i) {
            const auto& inst = registry.entries()[i];
            if (!inst) continue;
            // Kept: `materialize_one` marks one over a class of a LambdaExpr (#3189).
            inst->superseded_closure_decoy = inst->superseded_closure_decoy
                || (!dead.empty() && instance_belongs_to_closure(*inst, dead));
        }
    };
    // The entries the last stamp of this lowering already closed over.
    const std::size_t closed = index && root && index->dead_stamped == dead.size()
                                       && index->entries_closed <= registry.entries().size()
                                   ? index->entries_closed : 0;
    stamp(closed);
    if (!root || (dead.empty()
                  && std::none_of(registry.entries().begin(), registry.entries().end(),
                                  [](const auto& inst) { return inst && inst->superseded_closure_decoy; }))) return;
    // Every closure class of the TU by name (a closure name is a
    // reserved identifier unique in the TU) — where a tag found in a
    // decoy's tree is looked up when it joins `dead`. Read only here,
    // for a tag that could join, so it is built only then.
    std::unordered_map<std::string_view, Declaration*> closures;
    bool closures_built = false;
    const auto closures_by_name = [&]() -> const auto& {
        if (closures_built) return closures;
        closures_built = true;
        for (const auto& up : decls) {
            Declaration* d = up.get();
            if (!d) continue;
            if (d->kind == DeclKind::Type && d->ast_node
                && is_closure_class_decl(*d->ast_node)) {
                closures.emplace(d->name, d);
            }
        }
        return closures;
    };
    // c6f5 r2 — the dead set is CLOSED. A decoy's tree is never
    // lowered, so every closure it constructs (a LambdaExpr in it: the
    // per-instance closure `materialize_one` synthesized for the decoy,
    // `__lambda_0_2` of `dispatch<__lambda_1>`) and every closure
    // ClassDecl inside it is as dead as the decoy — and so is every
    // instance keyed on one of those (`entry<__lambda_0_2>`,
    // `__thread_entry<__lambda_0_2>`), which would otherwise be lowered
    // against a closure no lowered code builds. The same reachability
    // rule as the LIVE side of `mark_superseded_pattern_closures`,
    // applied to the DEAD side: a closure whose tag is still
    // constructed by lowered code — the source tree outside every
    // TemplateDecl, a non-decoy instance, the body of a closure that is
    // not dead — stays live (an "independent" lambda of the pattern
    // keeps its shared tag in the decoy AND in the live instances).
    // Monotone: `dead` only grows, the lowered set only shrinks;
    // iterated until the decoy set stops growing.
    std::unordered_set<std::string_view> live_seen;
    std::unordered_set<std::string_view> decoy_seen;
    std::unordered_set<std::string_view>* sink = &live_seen;
    std::function<void(const Node&)> scan = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateDecl) return;
        if (n.kind == NodeKind::ClassDecl && is_closure_class_decl(n)) {
            std::string_view nm = n.children[0]->text;
            auto it = dead.find(nm);
            if (it != dead.end() && it->second->ast_node == &n) return;
            // A closure class declared INSIDE a decoy's tree.
            if (sink == &decoy_seen) decoy_seen.insert(nm);
        }
        if (n.kind == NodeKind::LambdaExpr && !n.text.empty()) {
            sink->insert(n.text);
        }
        for (const auto& c : n.children) {
            if (c) scan(*c);
        }
    };
    const auto scan_entry = [&](const Instance* inst) {
        if (!inst || inst->pruned || !inst->tree) return;
        sink = inst->superseded_closure_decoy ? &decoy_seen : &live_seen;
        scan(*inst->tree);
    };
    const auto remember = [&] {
        if (!index) return;
        index->generation = g_superseded_closure_generation;
        index->dead_stamped = dead.size();
        index->entries_closed = registry.entries().size();
        index->live = std::move(live_seen);
        index->decoy = std::move(decoy_seen);
    };
    if (closed != 0) {
        live_seen = std::move(index->live);
        decoy_seen = std::move(index->decoy);
        for (std::size_t i = closed; i < registry.entries().size(); ++i)
            scan_entry(registry.entries()[i].get());
        const bool grows = std::any_of(decoy_seen.begin(), decoy_seen.end(), [&](std::string_view tag) {
            return !live_seen.count(tag) && !dead.count(tag) && closures_by_name().count(tag);
        });
        if (!grows) return remember();
    }
    for (bool grew = true; grew;) {
        grew = false;
        live_seen.clear();
        decoy_seen.clear();
        sink = &live_seen;
        scan(*root);
        for (const auto& inst : registry.entries()) scan_entry(inst.get());
        for (std::string_view tag : decoy_seen) {
            if (live_seen.count(tag) || dead.count(tag)) continue;
            auto it = closures_by_name().find(tag);
            if (it == closures_by_name().end()) continue;
            it->second->superseded_pattern_closure = true;
            ++g_superseded_closure_generation;
            dead.emplace(it->first, it->second);
            grew = true;
        }
        if (grew) stamp();
    }
    // The flags written above are already in `dead`: the index stays
    // valid across its own writes.
    remember();
}

std::vector<const Node*> revive_pattern_closures(SymbolTable& st,
                                                 const InstanceRegistry& registry,
                                                 std::size_t from) {
    std::vector<const Node*> revived;
    std::unordered_map<std::string_view, Declaration*> dead;
    std::function<bool(const Node&)> has_lambda = [&](const Node& n) {
        return n.kind == NodeKind::LambdaExpr
            || std::any_of(n.children.begin(), n.children.end(),
                           [&](const NodePtr& c) { return c && has_lambda(*c); });
    };
    if (std::any_of(registry.entries().begin() + std::min(from, registry.entries().size()),
                    registry.entries().end(), [&](const auto& inst) {
                        return inst && !inst->pruned && inst->tree && has_lambda(*inst->tree);
                    })) {
        for (const auto& d : st.all_decls()) {
            if (d && d->superseded_pattern_closure && d->ast_node
                && is_closure_class_decl(*d->ast_node)) dead.emplace(d->name, d.get());
        }
    }
    if (dead.empty()) return revived;
    std::function<void(const Node&)> scan = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateDecl) return;
        if (n.kind == NodeKind::LambdaExpr) {
            // The body runs as the closure's `operator()`.
            if (!n.children.empty() && n.children[0]) scan(*n.children[0]);
            const auto it = n.text.empty() ? dead.end() : dead.find(n.text);
            if (it == dead.end()) return;
            Declaration* d = it->second;
            dead.erase(it);
            d->superseded_pattern_closure = false;
            revived.push_back(d->ast_node);
            scan(*d->ast_node);
            return;
        }
        for (const auto& c : n.children) {
            if (c) scan(*c);
        }
    };
    // An instance keyed on a closure revived here is lowered too.
    std::size_t before;
    do {
        before = revived.size();
        for (std::size_t i = from; i < registry.entries().size(); ++i) {
            const auto& inst = registry.entries()[i];
            if (inst && !inst->pruned && inst->tree && !instance_belongs_to_closure(*inst, dead))
                scan(*inst->tree);
        }
    } while (revived.size() != before);
    if (!revived.empty()) ++g_superseded_closure_generation;
    return revived;
}

void mark_superseded_pattern_closures(SymbolTable& st, const Node& root,
                                      const InstanceRegistry& registry) {
    // Idempotent — every lowering (`lower_to_ir`, `lower_to_ir#2`)
    // re-derives the verdict from the current tree and registry.
    std::unordered_map<std::string_view, Declaration*> cand;
    ++g_superseded_closure_generation;   // #2568: every flag is rewritten
    // #3155 — the tags of the lambdas written in a template PATTERN of
    // the source tree. A closure of one that no instance synthesized a
    // copy of (its template was never instantiated) was never a
    // candidate, so it stayed live and was lowered as an ordinary
    // class with its capture fields typed by the pattern's dependent
    // types: `[&] { return a[0]; }` in an uncalled `template<int N> int
    // first(int (&a)[N])` gave a field `int (&)[N]` whose bound the
    // lowering refused. Such a closure is a pattern, never lowered
    // ([temp.res.general]/6, [temp.inst]/2). It is only a CANDIDATE:
    // the fixpoint below keeps it live wherever lowered code still
    // builds it (an instance that kept the shared tag).
    // One outside of a pattern's BODY, in a default template argument or a
    // signature, may name its closure TYPE in an instance that builds no
    // lambda of it: the name keeps it too.
    std::unordered_set<std::string_view> pattern_tags;
    std::unordered_set<std::string_view> named_tags;
    {
        std::function<void(const Node&, bool, bool)> walk =
            [&](const Node& n, bool in_pattern, bool in_body) {
                if (n.kind == NodeKind::TemplateDecl) in_pattern = true;
                if (in_pattern && n.kind == NodeKind::Block) in_body = true;
                if (in_pattern && n.kind == NodeKind::LambdaExpr
                    && !n.text.empty()) {
                    pattern_tags.insert(n.text);
                    if (!in_body) named_tags.insert(n.text);
                }
                for (const auto& c : n.children) {
                    if (c) walk(*c, in_pattern, in_body);
                }
            };
        walk(root, false, false);
    }
    for (const auto& up : st.all_decls()) {
        Declaration* d = up.get();
        if (!d || d->kind != DeclKind::Type || !d->ast_node) continue;
        d->superseded_pattern_closure = false;
        if (!is_closure_class_decl(*d->ast_node)) continue;
        // #3152 — and the closure of a lambda written in a discarded
        // `if constexpr` arm ([stmt.if]/2: never executed), whether the
        // arm was an instance's or a plain function's.
        if (g_synthesized_closure_tags.count(std::string(d->name))
            || pattern_tags.count(d->name)
            || st.discarded_lambda_tags.count(std::string(d->name))) {
            cand.emplace(d->name, d);
        }
    }
    if (cand.empty()) {
        stamp_superseded_closure_decoys(st, &root, registry);
        return;
    }
    // A closure made for a lambda in an instance that dies with a candidate
    // (the pattern's own `__lambda_2::operator()<int>`) is one too, and so are
    // the instances of that closure.
    for (bool more = true; more;) {
        more = false;
        std::unordered_set<const Node*> bodies;
        for (const auto& inst : registry.entries())
            if (inst && !inst->pruned && inst->tree && instance_belongs_to_closure(*inst, cand))
                bodies.insert(inst->tree.get());
        if (bodies.empty()) break;
        for (const auto& up : st.all_decls()) {
            Declaration* d = up.get();
            if (!d || d->kind != DeclKind::Type || !d->ast_node || !d->introduced_scope
                || !is_closure_class_decl(*d->ast_node) || cand.count(d->name)) continue;
            const Scope* s = d->introduced_scope->lambda_enclosing;
            while (s && !bodies.count(s->ast_node)) s = s->parent;
            if (!s) continue;
            cand.emplace(d->name, d);
            more = true;
        }
    }
    // A candidate stays LIVE while any LambdaExpr carrying its tag is
    // reachable from code that is lowered: the source tree outside
    // every TemplateDecl (a pattern is never lowered), every
    // non-pruned instance tree outside its own nested TemplateDecls
    // (a member template of a class instance is still a pattern), and
    // the body of every closure class that is itself live (a nested
    // lambda in a lambda whose own closure is kept). In an instance a
    // lambda that got its per-instance closure carries the NEW tag, so
    // a primary tag still found there is an instance that kept the
    // shared closure (the detector said "independent", or the
    // synthesis could not rebuild it) — the primary is then live.
    // Monotone fixpoint: reviving a candidate exposes its body.
    auto belongs_to_candidate = [&](const Instance& inst) {
        return instance_belongs_to_closure(inst, cand);
    };
    std::unordered_set<std::string_view> seen;
    std::function<void(const Node&)> scan = [&](const Node& n) {
        if (n.kind == NodeKind::TemplateDecl) return;
        if (n.kind == NodeKind::ClassDecl && is_closure_class_decl(n)) {
            auto it = cand.find(n.children[0]->text);
            if (it != cand.end() && it->second->ast_node == &n) return;
        }
        if (n.kind == NodeKind::NameRef && named_tags.count(n.text)) seen.insert(n.text);
        if (n.kind == NodeKind::LambdaExpr) {
            if (!n.text.empty()) seen.insert(n.text);
            // A lambda-expression lowers to the CONSTRUCTION of its
            // closure (lower_expr.cpp: one value per capture, the
            // init-capture initializers evaluated here); its body
            // runs only as the closure's `operator()`, a copy in the
            // closure class that this scan reaches on its own (the
            // class at namespace scope, or the instance of a generic
            // `operator()`). So the body left in the expression is
            // not lowered, and a nested lambda in it — the dead
            // user-code copy `lower_lambdas` leaves behind, still
            // carrying a tag the per-instance synthesis replaced in
            // the live copy — must not revive that closure (#1525: a
            // lambda nested in a generic lambda kept its superseded
            // closure, whose field is typed by the `auto` parameter,
            // alive and lowered).
            if (!n.children.empty() && n.children[0]) scan(*n.children[0]);
            return;
        }
        for (const auto& c : n.children) {
            if (c) scan(*c);
        }
    };
    for (bool changed = true; changed && !cand.empty();) {
        changed = false;
        seen.clear();
        scan(root);
        for (const auto& inst : registry.entries()) {
            if (!inst || inst->pruned || !inst->tree) continue;
            // A member instance of a candidate closure (the pattern's
            // own call `g(1)` resolved to `__lambda_N::operator()<int>`
            // before any instance existed) dies with its class.
            if (belongs_to_candidate(*inst)) continue;
            // The instance ROOT may itself be a TemplateDecl-free
            // FuncDef / ClassDecl; its nested TemplateDecls are
            // patterns and `scan` stops at them.
            scan(*inst->tree);
        }
        for (auto it = cand.begin(); it != cand.end();) {
            if (seen.count(it->first)) {
                it = cand.erase(it);
                changed = true;
            } else {
                ++it;
            }
        }
    }
    for (auto& kv : cand) kv.second->superseded_pattern_closure = true;
    ++g_superseded_closure_generation;
    stamp_superseded_closure_decoys(st, &root, registry);
}
