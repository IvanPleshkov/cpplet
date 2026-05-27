#include "backends/tree_interp/tree_interp.h"

#include "parser/ast.h"
#include "semantics/declaration.h"
#include "semantics/symbol_table.h"

#include <cstdio>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace ir {

namespace {

// Per-call environment. Local + parameter storage cells, keyed by
// their ir::Variable*. Each cell is a Value owned by the frame.
struct Frame {
    std::unordered_map<const Variable*, Value> env;
};

enum class FlowStatus { Normal, Returned, Broken, Continued, Goto };
struct FlowResult {
    FlowStatus status = FlowStatus::Normal;
    Value value;
    // Set when status == Goto. The interpreter's Block evaluator
    // searches its children for a matching `IrKind::Label`; on miss
    // the Goto status propagates up to the next enclosing Block.
    std::string_view label_name;
};

// Exception unwinding rides a C++-side throw rather than a flow
// status: `IrKind::Throw` raises this struct so it auto-propagates
// up the interpreter's recursive eval calls, and every `IrKind::Block`
// wraps its child-iteration loop in a `try`/`catch` that runs cleanup
// on caught exceptions and rethrows. The catch-handler matching at
// `IrKind::Try` (step 5) then peels the C++ throw and binds the
// stored object back into the IR-level handler param.
struct PendingException {
    Value thrown;
    TypePtr thrown_type;
};

// [except.spec]/9: terminate when an exception escapes a function
// whose declared exception specification was `noexcept` (or the
// equivalent `throw()`). Carries the type so the top-level reporter
// can render "terminate called: noexcept function 'f' threw 'int'".
// The catch chain inside the interpreter does not catch this — it
// is a one-shot escape signalling the terminate condition.
struct NoexceptViolation {
    std::string fn_name;
    TypePtr thrown_type;
};

// One-shot signal that terminates execution without an unhandled-
// exception diagnostic. Raised by the `__cpplet_terminate` intrinsic
// — `<contracts>`'s `invoke_default_contract_violation_handler`
// calls it after printing the diagnostic, so the program exits
// non-zero without a second "terminate called: noexcept function
// 'abort' threw" message.
struct TerminateRequested {};

// True when `base` is `derived` or appears anywhere in its inheritance
// graph. Used by catch-handler matching; cpplet doesn't model access
// specifiers yet, so all base classes are treated as public.
bool is_base_of(const Class* base, const Class* derived) {
    if (!base || !derived) return false;
    if (base == derived) return true;
    for (Class* b : derived->bases) {
        if (b && is_base_of(base, b)) return true;
    }
    return false;
}

// [except.handle]/3 matching, narrowed to the shapes cpplet's IR
// produces today:
//   * wildcard handler (handler.type == null) catches anything.
//   * exact-type match — TypeArena dedups, so pointer equality works
//     for every primitive / Struct / Pointer.
//   * public-base match — Struct(D) is caught by handler `Struct(B)`
//     when B is anywhere in D's base graph.
//   * Pointer(Struct(D)) is caught by handler Pointer(Struct(B))
//     under the same is-base-of relation on the pointee.
//
// cv-qualifier matching is implicit: `lower_type` already strips
// cv at the IR level, and `unwrap_for_match` strips top-level
// references on the handler side.
bool catch_matches(const PendingException& exc, const IrNode& handler) {
    if (!handler.type) return true;
    if (!exc.thrown_type) return false;
    if (handler.type == exc.thrown_type) return true;
    if (handler.class_ref) {
        if (exc.thrown_type->kind == TypeKind::Struct
            && is_base_of(handler.class_ref, exc.thrown_type->class_def)) {
            return true;
        }
        if (handler.type->kind == TypeKind::Pointer
            && exc.thrown_type->kind == TypeKind::Pointer
            && exc.thrown_type->pointee
            && exc.thrown_type->pointee->kind == TypeKind::Struct
            && is_base_of(handler.class_ref,
                          exc.thrown_type->pointee->class_def)) {
            return true;
        }
    }
    return false;
}

bool to_bool(const Value& v) {
    if (auto* b = std::get_if<bool>(&v.payload))         return *b;
    if (auto* i = std::get_if<std::int64_t>(&v.payload)) return *i != 0;
    if (auto* f = std::get_if<double>(&v.payload))       return *f != 0.0;
    // Pointer / reference payloads convert to bool per [conv.bool] —
    // null pointer is false, non-null is true.
    if (auto* p = std::get_if<Value*>(&v.payload))       return *p != nullptr;
    if (auto* fp = std::get_if<Function*>(&v.payload))   return *fp != nullptr;
    return false;
}

std::int64_t to_int(const Value& v) {
    if (auto* i = std::get_if<std::int64_t>(&v.payload)) return *i;
    if (auto* b = std::get_if<bool>(&v.payload))         return *b ? 1 : 0;
    if (auto* f = std::get_if<double>(&v.payload))       return static_cast<std::int64_t>(*f);
    return 0;
}

class Interpreter;

// Forward declarations. The optional `Interpreter*` lets the
// default-value path evaluate per-field default member initializers
// (`int x = 5;` / `int z{42};` in a class body) when one is present
// in `Class::field_init_ir` — falls back to zero-init when the
// interpreter pointer is null (callers that don't yet have a frame
// to evaluate against) or no init was recorded.
Value default_value(TypePtr t, Interpreter* interp = nullptr);

// Subobject default construction. Same complete-layout shape as a
// freestanding object (vbase slots duplicated in each subobject);
// the duplicates' dtors never fire because subobject destruction in
// `build_complete_destruction` skips vbases per [class.dtor].
Value default_subobject_value(Class* cls, TypePtr t,
                              Interpreter* interp = nullptr);

// Evaluate a single field's lowered default-member-initializer
// expression in a stand-alone frame and return its value.
Value eval_field_init(Interpreter* interp, const IrNode& init);

// Is slot `i` in `cls->fields` the vbase-subobject slot for one of
// `cls`'s transitively-virtual bases? Used to skip vbase slots when
// recursing into a subobject during field/subobject lookup — the
// most-derived owns the canonical vbase copy.
static bool is_vbase_slot_runtime(Class* cls, std::size_t i) {
    if (!cls || i >= cls->field_origin.size()) return false;
    Class* origin = cls->field_origin[i];
    if (!origin || origin == cls) return false;
    for (Class* v : cls->virtual_subobjects) {
        if (v == origin) return true;
    }
    return false;
}

// Resolve a field NAME against `cls`'s complete layout, returning a
// path (vector of slot indices) through nested subobjects. Mirrors
// the lowering's find_field. Subobjects use the same complete-layout
// shape as freestanding objects, so the path indices match runtime
// payloads directly.
bool find_field_path_in(Class* cls, std::string_view name,
                        std::vector<std::size_t>& out) {
    out.clear();
    if (!cls) return false;
    std::vector<std::vector<std::size_t>> hits;
    auto walk = [&](auto& self, Class* c, bool subobj,
                    std::vector<std::size_t> p) -> void {
        if (!c) return;
        const std::size_t before = hits.size();
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (c->field_origin[i] == c && c->fields[i].name == name) {
                auto pp = p;
                pp.push_back(i);
                hits.push_back(std::move(pp));
            }
        }
        if (hits.size() > before) return;
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (c->field_origin[i] == c) continue;
            if (subobj && is_vbase_slot_runtime(c, i)) continue;
            Class* sub = c->field_origin[i];
            auto pp = p;
            pp.push_back(i);
            self(self, sub, true, std::move(pp));
        }
    };
    walk(walk, cls, false, {});
    if (hits.size() != 1) return false;
    out = std::move(hits.front());
    return true;
}

// Resolve `target` as a (transitive) base subobject of `cls`.
bool find_subobject_path_in(Class* cls, Class* target,
                            std::vector<std::size_t>& out) {
    out.clear();
    if (!cls || !target) return false;
    if (cls == target) return true;
    std::vector<std::vector<std::size_t>> hits;
    auto walk = [&](auto& self, Class* c, bool subobj,
                    std::vector<std::size_t> p) -> void {
        if (!c) return;
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (c->field_origin[i] == c) continue;
            if (subobj && is_vbase_slot_runtime(c, i)) continue;
            Class* sub = c->field_origin[i];
            auto pp = p;
            pp.push_back(i);
            if (sub == target) {
                hits.push_back(std::move(pp));
            } else {
                self(self, sub, true, std::move(pp));
            }
        }
    };
    walk(walk, cls, false, {});
    if (hits.size() != 1) return false;
    out = std::move(hits.front());
    return true;
}

Value default_subobject_value(Class* cls, TypePtr t, Interpreter* interp) {
    // Subobjects use the same complete layout as freestanding
    // objects — duplication of vbase storage is tolerated because the
    // subobject dtor path never invokes vbase dtors, so the extra
    // copies are inert. Keeping layouts uniform means methods can use
    // class->fields indices unchanged whether they're called as
    // freestanding or as a subobject of a derived.
    Value v;
    v.type = t;
    if (!cls) {
        v.payload = ValueList{};
        return v;
    }
    ValueList fields;
    fields.reserve(cls->fields.size());
    for (std::size_t i = 0; i < cls->fields.size(); ++i) {
        if (cls->field_origin[i] == cls) {
            // Honour the per-field default member initializer when
            // one was lowered. Falls back to zero-init when no init
            // was declared or the interpreter wasn't supplied.
            if (interp && i < cls->field_init_ir.size()
                && cls->field_init_ir[i]) {
                fields.push_back(eval_field_init(interp,
                                                  *cls->field_init_ir[i]));
            } else {
                fields.push_back(default_value(cls->fields[i].type, interp));
            }
        } else {
            fields.push_back(default_subobject_value(
                cls->field_origin[i], cls->fields[i].type, interp));
        }
    }
    v.payload = std::move(fields);
    return v;
}

// Recursively build the canonical "zero" Value for a type. Structs
// recurse into their flattened field list so default-constructing
// `Foo p;` materialises a ValueList of the right shape with the
// declared per-field initialisers applied (zero-init for fields
// without an explicit initializer).
Value default_value(TypePtr t, Interpreter* interp) {
    Value v;
    v.type = t;
    if (!t) return v;
    switch (t->kind) {
        case TypeKind::Int:       v.payload = std::int64_t{0}; break;
        case TypeKind::Bool:      v.payload = false; break;
        case TypeKind::Float:     v.payload = 0.0; break;
        case TypeKind::Pointer:
        case TypeKind::Reference:
            // Function pointers (`Pointer(Function(...))`) need a
            // `Function*` payload — not the default `Value*` — so
            // a freshly-declared `int(*fp)(int);` zero-inits to
            // `nullptr` of the right alternative.
            if (t->kind == TypeKind::Pointer && t->pointee
                && t->pointee->kind == TypeKind::Function) {
                v.payload = static_cast<Function*>(nullptr);
            } else {
                v.payload = static_cast<Value*>(nullptr);
            }
            break;
        case TypeKind::Struct: {
            // Complete-object layout: nested vbase slots + nested
            // non-virtual base slots + own fields. Own fields with a
            // lowered default member initializer are evaluated; the
            // rest zero-init.
            ValueList fields;
            Class* c = t->class_def;
            if (c) {
                fields.reserve(c->fields.size());
                for (std::size_t i = 0; i < c->fields.size(); ++i) {
                    if (c->field_origin[i] == c) {
                        if (interp && i < c->field_init_ir.size()
                            && c->field_init_ir[i]) {
                            fields.push_back(eval_field_init(
                                interp, *c->field_init_ir[i]));
                        } else {
                            fields.push_back(default_value(
                                c->fields[i].type, interp));
                        }
                    } else {
                        fields.push_back(default_subobject_value(
                            c->field_origin[i], c->fields[i].type, interp));
                    }
                }
            }
            v.payload = std::move(fields);
            break;
        }
        case TypeKind::Array: {
            // Allocate the array as a flat ValueList sized to the
            // declared extent. Pointer arithmetic relies on these
            // Value cells being contiguous in memory (the
            // `std::vector` backing storage guarantees that), so
            // `Value* p` to element 0 + n addresses element n.
            ValueList elems;
            elems.reserve(t->array.size);
            for (std::uint32_t i = 0; i < t->array.size; ++i) {
                elems.push_back(default_value(t->array.elem, interp));
            }
            v.payload = std::move(elems);
            break;
        }
        case TypeKind::Void:
        default:                  break;
    }
    return v;
}

class Interpreter {
public:
    explicit Interpreter(const Module& m,
                          const SymbolTable* symbols = nullptr)
        : module_(m), symbols_(symbols) {
        initialise_globals();
    }

    // Evaluate every `module_.globals[i].init` once and stash the
    // result in `globals_`. Globals without an init get default-init.
    // Ordering follows `module_.globals` insertion order — namespace-
    // scope walk order, which is source order in practice. References
    // between globals at init time aren't validated; circular ones
    // would read a default-init cell.
    void initialise_globals() {
        for (const auto& gv_ptr : module_.globals) {
            const GlobalVar* gv = gv_ptr.get();
            if (!gv) continue;
            auto cell = std::make_unique<Value>(default_value(gv->type, this));
            if (gv->init) {
                Value v = eval_standalone(*gv->init);
                if (v.type) cell->type = v.type;
                cell->payload = std::move(v.payload);
            }
            globals_.emplace(gv, std::move(cell));
        }
    }

    Value call(const Function& fn, const std::vector<Value>& args,
                bool ctor_is_most_derived = true);

    // Evaluate a standalone expression in an empty function frame.
    // Used by the constexpr engine (static_assert et al.) so callers
    // don't need to synthesise a wrapper Function per expression.
    Value eval_standalone(const IrNode& expr) {
        frames_.push_back({});
        try {
            Value v = rvalue(expr);
            frames_.pop_back();
            return v;
        } catch (...) {
            frames_.pop_back();
            throw;
        }
    }

private:
    const Module& module_;
    // C++26 reflection — read-only handle to the SymbolTable so
    // `Interpreter::call` can resolve `info` ids (the int payload of
    // a `^^X` reflection) to their underlying `Declaration*` and
    // satisfy the consteval metafunctions at runtime when the AST
    // fold pass couldn't handle them (non-literal info args).
    const SymbolTable* symbols_ = nullptr;
    std::vector<Frame> frames_;
    // Heap pool for `new`-allocated cells. Each entry owns a
    // contiguous block of Values — one cell for scalar `new T`,
    // `N` cells for `new T[N]`. Wrapping each block in
    // `unique_ptr<vector<Value>>` keeps the data() pointer stable
    // across `heap_` growth (only the outer vector reallocates).
    // `delete` runs dtors but leaves the entry alive for V1 — the
    // tests check return values, not memory accounting.
    std::vector<std::unique_ptr<std::vector<Value>>> heap_;
    // Materialised storage for string literals — one block per unique
    // `IrKind::StringConst` node. Same `unique_ptr<vector<Value>>`
    // shape as the heap so `data()` stays stable; `string_pool_index_`
    // maps the IR node to the block's first element so repeated
    // evaluations return the same pointer (every `"hello"` site shares
    // its bytes within one program run, not across them).
    std::vector<std::unique_ptr<std::vector<Value>>> string_pool_;
    std::unordered_map<const ir::IrNode*, Value*> string_pool_index_;
    // Namespace-scope globals (`std::cout`, user-level `inline T g;`).
    // The `unique_ptr<Value>` keeps the cell pointer stable across map
    // rehashes — `Place{Value*}` references survive any growth. Lazily
    // initialised on first use via `init_global` (caller pays the
    // initializer evaluation cost once per program run).
    std::unordered_map<const ir::GlobalVar*, std::unique_ptr<Value>> globals_;
    // `static T x;` inside a function body — storage persists across
    // calls (not tied to the per-call env). `unique_ptr<Value>` keeps
    // the cell pointer stable across map rehashes so `&x` returns the
    // same address each time. The init expression is evaluated exactly
    // once on the first reach of the VarDecl IR node.
    std::unordered_map<const ir::Variable*, std::unique_ptr<Value>> static_locals_;
    // Element count for array allocations, keyed by the block's
    // base pointer. Absent for scalar `new`. `delete[]` consults
    // this; using `delete` on an array key (or `delete[]` on a
    // scalar) is undefined per the standard — V1 accepts both
    // leniently rather than diagnosing.
    std::unordered_map<Value*, std::size_t> heap_array_count_;

    // Currently-active exceptions, in nesting order. `IrKind::Try`
    // pushes when a handler is selected and pops after the handler
    // body exits (normal completion OR uncaught throw out of the
    // handler). `IrKind::Throw` with no operand consults the back of
    // this stack to rethrow the same object — `[except.throw]/8` for
    // bare `throw;`. Empty stack at a bare throw is a hard fail.
    std::vector<PendingException> active_exceptions_;

    // Stable storage for catch-by-reference handler params. The
    // exception object copied into a `unique_ptr<Value>` so the
    // pointer survives any rehash of `Frame::env` (which a nested
    // VarDecl might trigger). The handler param's env slot stores
    // a `Value{Reference, .ref = unique_ptr.get()}` aimed at this
    // cell. Pushed at handler entry, popped at handler exit (on
    // both normal completion and uncaught re-throw).
    std::vector<std::unique_ptr<Value>> exception_storage_;

    // B3 Tier 2c — current-coroutine-frame side channel. The ramp's
    // synth'd `__cpplet_set_current_frame(__frame)` call pushes a
    // Value* (frame heap cell); the user's `get_return_object` /
    // `from_promise` then consults `__cpplet_current_frame()` to
    // build a `coroutine_handle` over the same cell. Stack so
    // nested-ramp scenarios (rare today, anticipated) compose.
    std::vector<Value*> coro_current_frame_;

    Frame& cur() { return frames_.back(); }

    // Place — a stable pointer to a Value storage cell. Returned by
    // `place_of` for any C++ lvalue: VarRef into env, FieldAccess into
    // a struct's flat ValueList, Deref through a stored pointer. Used
    // by Assign / inc-dec / AddrOf / FieldAccess base / method-call
    // receiver. Stable as long as no env entry is rehashed-out
    // (unordered_map is pointer-stable per [container.requirements])
    // and no ValueList is resized (structs are built at full size).
    struct Place { Value* slot = nullptr; };

    Place      place_of(const IrNode& n);
    Value      rvalue(const IrNode& n);
    FlowResult run_stmt(const IrNode& n);

    Value eval_bin_op(BinOp op, const IrNode& n);
    Value eval_unary_op(const IrNode& n);
    Value eval_call(const IrNode& n);
    Value eval_virtual_call(const IrNode& n);
    Value eval_new(const IrNode& n);
    Value eval_delete(const IrNode& n);

    // Complete-object destruction for `delete`: invoke the dtor of
    // the cell's dynamic class (looked up at runtime, like
    // VirtualCall), followed by one call per virtual base subobject
    // in reverse construction order. Mirrors the IR sequence built
    // statically for stack locals.
    void run_complete_destruction(Value* cell);

    [[noreturn]] void fail(const IrNode& n, const std::string& msg);

    // C10 / P2795 — dereference an lvalue slot for an rvalue read,
    // erroring when the slot is flagged as a `[[indeterminate]]`
    // uninitialised local. `src` is the IR node being read (used for
    // the error location and, when it's a VarRef, the variable name).
    Value read_through(const IrNode& src, Value* slot);
};

void Interpreter::fail(const IrNode& n, const std::string& msg) {
    std::ostringstream os;
    os << "tree-interp: " << msg
       << " (at " << n.start_loc.line << ':' << n.start_loc.column << ')';
    throw std::runtime_error(os.str());
}

Value Interpreter::read_through(const IrNode& src, Value* slot) {
    if (slot && slot->is_indeterminate) {
        std::string name;
        if (src.kind == IrKind::VarRef && src.var_ref) {
            name = " '" + std::string(src.var_ref->name) + "'";
        }
        fail(src, "read of `[[indeterminate]]` variable" + name
                  + " before any assignment ([P2795], C++26)");
    }
    return *slot;
}

namespace {

// C++26 reflection — runtime dispatch for `std::meta` consteval
// predicates when the AST fold path couldn't reduce the call (the
// argument is a non-literal info: a variable, a function result,
// the body of a constexpr-but-not-foldable expression). Returns
// true and fills `out` if we recognised the metafunction and
// resolved the id; returns false to fall through to the normal
// "function has no body" error.
bool try_dispatch_meta(const Function& fn,
                        const std::vector<Value>& args,
                        const SymbolTable& symbols,
                        Value& out) {
    if (!fn.is_consteval || args.empty()) return false;

    // `info` lowers as an int64 payload — the var-decl init path
    // drops the single-field struct wrapper so `info r = ^^X;`
    // stores the raw id. ValueList branch covers the future
    // properly-aggregate-initialised case once info-as-prvalue
    // lowering grows a struct shape.
    std::int64_t id = -1;
    bool have_id = false;
    if (auto* i = std::get_if<std::int64_t>(&args[0].payload)) {
        id = *i;
        have_id = true;
    } else if (auto* vl = std::get_if<ValueList>(&args[0].payload)) {
        if (!vl->empty()) {
            if (auto* i2 = std::get_if<std::int64_t>(&(*vl)[0].payload)) {
                id = *i2;
                have_id = true;
            }
        }
    }
    if (!have_id || id < 0) return false;

    const Declaration* d = symbols.reflection_lookup(
        static_cast<std::uint32_t>(id));

    const std::string_view name = fn.name;
    auto bool_value = [&](bool v) {
        Value r;
        r.payload = v;
        r.type = fn.return_type;
        return r;
    };
    auto int_value = [&](std::int64_t v) {
        Value r;
        r.payload = v;
        r.type = fn.return_type;
        return r;
    };

    // Tier 3 — name predicates (string fns elided here; they need
    // a stable char-array storage we don't yet model at runtime).
    if (name == "has_identifier") {
        out = bool_value(d != nullptr); return true;
    }

    // Tier 5 — entity classification + property predicates.
    if (name == "is_type") {
        bool yes = d && (d->kind == DeclKind::Type
                         || d->kind == DeclKind::TypeAlias);
        out = bool_value(yes); return true;
    }
    if (name == "is_variable") {
        out = bool_value(d && d->kind == DeclKind::Variable); return true;
    }
    if (name == "is_function") {
        out = bool_value(d && d->kind == DeclKind::Function); return true;
    }
    if (name == "is_namespace") {
        out = bool_value(d && d->kind == DeclKind::Namespace); return true;
    }
    if (name == "is_enumerator") {
        out = bool_value(d && d->kind == DeclKind::Enumerator); return true;
    }
    if (name == "is_template") {
        out = bool_value(d && d->is_template); return true;
    }
    if (name == "is_template_specialization" || name == "is_specialization") {
        out = bool_value(d && d->is_specialization); return true;
    }
    if (name == "is_class") {
        bool yes = false;
        if (d && d->kind == DeclKind::Type && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl) {
            const KeywordId k = d->ast_node->keyword_id;
            yes = (k == KeywordId::Class || k == KeywordId::Struct);
        }
        out = bool_value(yes); return true;
    }
    if (name == "is_union") {
        bool yes = false;
        if (d && d->kind == DeclKind::Type && d->ast_node
            && d->ast_node->kind == NodeKind::ClassDecl) {
            yes = (d->ast_node->keyword_id == KeywordId::Union);
        }
        out = bool_value(yes); return true;
    }
    if (name == "is_type_alias" || name == "is_alias") {
        out = bool_value(d && d->kind == DeclKind::TypeAlias); return true;
    }
    if (name == "is_concept") {
        out = bool_value(d && d->kind == DeclKind::Concept); return true;
    }
    if (name == "is_explicit") {
        out = bool_value(d && d->is_explicit); return true;
    }
    if (name == "is_noexcept") {
        out = bool_value(d && d->is_noexcept); return true;
    }
    if (name == "is_virtual") {
        out = bool_value(d && d->is_virtual); return true;
    }
    if (name == "is_pure_virtual") {
        out = bool_value(d && d->is_pure_virtual); return true;
    }
    if (name == "is_static_member") {
        out = bool_value(d && d->is_static_member); return true;
    }
    if (name == "is_mutable_member") {
        out = bool_value(d && d->is_mutable_member); return true;
    }
    if (name == "is_inline") {
        out = bool_value(d && d->is_inline); return true;
    }
    if (name == "is_constexpr") {
        out = bool_value(d && d->is_constexpr); return true;
    }
    if (name == "is_consteval") {
        out = bool_value(d && d->is_consteval); return true;
    }
    if (name == "is_constinit") {
        out = bool_value(d && d->is_constinit); return true;
    }
    if (name == "is_const") {
        out = bool_value(d && d->is_const_method); return true;
    }
    if (name == "is_final") {
        out = bool_value(d && d->is_final_member); return true;
    }
    if (name == "is_public") {
        out = bool_value(d && d->access == Declaration::Access::Public);
        return true;
    }
    if (name == "is_private") {
        out = bool_value(d && d->access == Declaration::Access::Private);
        return true;
    }
    if (name == "is_protected") {
        out = bool_value(d && d->access == Declaration::Access::Protected);
        return true;
    }
    if (name == "is_constructor" || name == "is_destructor"
        || name == "is_volatile") {
        // Not modelled on Declaration yet — conservative `false`.
        // Same fallback as the fold path in intrinsics.cpp.
        out = bool_value(false); return true;
    }

    // Tier 4 — indexed-access counts (still int-typed).
    if (name == "bases_count") {
        std::size_t n =
            (d && d->kind == DeclKind::Type) ? d->bases.size() : 0;
        out = int_value(static_cast<std::int64_t>(n)); return true;
    }

    return false;
}

}  // namespace

Value Interpreter::call(const Function& fn, const std::vector<Value>& args,
                         bool ctor_is_most_derived) {
    // B3 Tier 2c — coroutine intrinsics intercept by name. Each is
    // a stub Function* registered by lower.cpp's
    // `register_cpplet_intrinsic_stubs`; the IR's `Call` dispatches
    // here, and we route to the side-channel behaviour instead of
    // running an empty body.
    if (fn.name == "__cpplet_set_current_frame") {
        Value* frame_ptr = nullptr;
        if (!args.empty() && std::holds_alternative<Value*>(args[0].payload)) {
            frame_ptr = std::get<Value*>(args[0].payload);
        }
        coro_current_frame_.push_back(frame_ptr);
        return Value{};
    }
    if (fn.name == "__cpplet_terminate") {
        // C2 / P2900 P9 — silent program termination. Raised by the
        // `<contracts>` default violation handler after it prints
        // the diagnostic, so the program exits non-zero without
        // tripping the noexcept-violation diagnostic chain that
        // `std::abort()`'s `throw 0` would.
        throw TerminateRequested{};
    }
    if (fn.name == "__cpplet_current_frame") {
        // Returned Value's `type` is left null — the type carries no
        // semantic load downstream for these synth pointer values
        // (the payload's `Value*` is what matters).
        Value out;
        Value* frame_ptr = coro_current_frame_.empty()
                              ? nullptr : coro_current_frame_.back();
        out.payload = frame_ptr;
        return out;
    }
    if (fn.name == "__cpplet_coro_done") {
        // Reads the frame's `state` field. State == -1 → done.
        bool done = false;
        if (!args.empty() && std::holds_alternative<Value*>(args[0].payload)) {
            Value* frame_ptr = std::get<Value*>(args[0].payload);
            if (frame_ptr
                && std::holds_alternative<ValueList>(frame_ptr->payload)) {
                const auto& fields = std::get<ValueList>(frame_ptr->payload);
                if (!fields.empty()
                    && std::holds_alternative<std::int64_t>(fields[0].payload)) {
                    done = std::get<std::int64_t>(fields[0].payload) == -1;
                }
            }
        }
        Value out;
        out.payload = done;
        return out;
    }
    if (fn.name == "__cpplet_coro_destroy") {
        // Force `state = -1` on the frame so `done()` returns true
        // and subsequent `resume()` calls are no-ops. cpplet's interp
        // doesn't free heap allocations today (no GC, no scoped
        // deletes for `new`), so this is the strongest "destroyed"
        // signal we can offer without leaking — the user can still
        // observe the frame's promise but resume/yield is silenced.
        if (!args.empty()
            && std::holds_alternative<Value*>(args[0].payload)) {
            Value* frame_ptr = std::get<Value*>(args[0].payload);
            if (frame_ptr
                && std::holds_alternative<ValueList>(frame_ptr->payload)) {
                auto& fields = std::get<ValueList>(frame_ptr->payload);
                if (!fields.empty()) {
                    fields[0].payload = static_cast<std::int64_t>(-1);
                }
            }
        }
        return Value{};
    }
    if (fn.name == "__cpplet_coro_resume") {
        if (args.empty()
            || !std::holds_alternative<Value*>(args[0].payload)) {
            return Value{};
        }
        Value* frame_ptr = std::get<Value*>(args[0].payload);
        if (!frame_ptr || !frame_ptr->type
            || frame_ptr->type->kind != TypeKind::Struct
            || !frame_ptr->type->class_def) {
            return Value{};
        }
        // Skip if the coroutine has already completed (or been
        // destroyed). The dispatcher's if-chain doesn't match
        // state == -1, so without this guard we'd accidentally
        // re-run the body's pre-suspend code.
        if (std::holds_alternative<ValueList>(frame_ptr->payload)) {
            const auto& fields = std::get<ValueList>(frame_ptr->payload);
            if (!fields.empty()
                && std::holds_alternative<std::int64_t>(fields[0].payload)
                && std::get<std::int64_t>(fields[0].payload) == -1) {
                return Value{};
            }
        }
        // Derive resume function name from frame class:
        // `__CoroFrame_<fn>` → `__<fn>_resume`.
        std::string_view cls_name = frame_ptr->type->class_def->name;
        const std::string_view prefix = "__CoroFrame_";
        if (cls_name.size() < prefix.size()
            || cls_name.substr(0, prefix.size()) != prefix) {
            return Value{};
        }
        std::string resume_name = "__";
        resume_name.append(cls_name.substr(prefix.size()));
        resume_name.append("_resume");
        // Look up the resume function on the module.
        Function* resume_fn = nullptr;
        for (auto& f : module_.functions) {
            if (f && f->name == resume_name) { resume_fn = f.get(); break; }
        }
        if (!resume_fn || !resume_fn->body) return Value{};
        // Call with frame_ptr as the single argument. Type left null
        // — the resume function reads it as Pointer<frame_class> from
        // its parameter. Wrap in `try` so an uncaught exception
        // inside the body routes through `promise.unhandled_exception()`
        // and marks the coroutine done — matching the standard's
        // implicit `try { body } catch (...) { promise.unhandled_exception(); }`
        // wrapper around the user body. Doing it at the interp's call
        // boundary (rather than as IR around the body) sidesteps the
        // goto-into-block restriction the state machine relies on.
        Value arg;
        arg.payload = frame_ptr;
        try {
            return call(*resume_fn, {std::move(arg)});
        } catch (PendingException& e) {
            // Find the promise field on the frame.
            Class* frame_cls = frame_ptr->type->class_def;
            std::size_t promise_field = static_cast<std::size_t>(-1);
            for (std::size_t i = 0; i < frame_cls->fields.size(); ++i) {
                if (frame_cls->fields[i].name == "promise") {
                    promise_field = i;
                    break;
                }
            }
            if (promise_field == static_cast<std::size_t>(-1)) throw;
            const auto& promise_field_t = frame_cls->fields[promise_field].type;
            if (!promise_field_t
                || promise_field_t->kind != TypeKind::Struct
                || !promise_field_t->class_def) throw;
            Class* promise_cls = promise_field_t->class_def;
            Function* ueh = nullptr;
            for (Function* m : promise_cls->methods) {
                if (m && m->name == "unhandled_exception"
                    && m->owning_class == promise_cls) {
                    ueh = m;
                    break;
                }
            }
            if (!ueh || !ueh->body) throw;  // no handler — propagate
            // Compose the promise's address: &(frame->promise).
            auto& fields = std::get<ValueList>(frame_ptr->payload);
            Value* promise_ptr = &fields[promise_field];
            Value this_arg;
            this_arg.payload = promise_ptr;
            (void)e;  // exception object swallowed — promise.unhandled_exception
                      // decides whether to rethrow or absorb.
            call(*ueh, {std::move(this_arg)});
            // Mark the frame done so subsequent resume()/done() agree
            // with the standard's "after unhandled_exception, the
            // coroutine is suspended at final_suspend" semantic.
            // Simplification: set state=-1 directly (we don't run
            // final_suspend here — Tier 3+ refinement).
            if (!fields.empty()) {
                fields[0].payload = static_cast<std::int64_t>(-1);
            }
            return Value{};
        }
    }
    // T4 — byte-write to host stdout / stderr. Args: `(const char*
    // bytes, long count)`. Reads `count` cells starting at the
    // pointer payload (each cell is an Int8 Value carrying one byte
    // in its `int64_t` payload) and writes them to the host. Ignores
    // null / negative count silently — same forgiving stance as the
    // coroutine intrinsics, since by the time we reach here a caller
    // mis-arg in std/ is the bug not the user's program.
    if (fn.name == "__cpplet_write_stdout"
        || fn.name == "__cpplet_write_stderr") {
        if (args.size() >= 2
            && std::holds_alternative<Value*>(args[0].payload)) {
            Value* base = std::get<Value*>(args[0].payload);
            std::int64_t count = to_int(args[1]);
            if (base && count > 0) {
                std::string buf;
                buf.reserve(static_cast<std::size_t>(count));
                for (std::int64_t k = 0; k < count; ++k) {
                    std::int64_t byte_val = to_int(base[k]);
                    buf.push_back(static_cast<char>(byte_val & 0xFF));
                }
                std::FILE* dest = (fn.name == "__cpplet_write_stderr")
                                    ? stderr : stdout;
                std::fwrite(buf.data(), 1, buf.size(), dest);
                std::fflush(dest);
            }
        }
        return Value{};
    }
    if (fn.name == "__cpplet_read_stdin_byte") {
        // Returns the next byte (0..255) from host stdin, or -1 on
        // EOF / error. The int payload is wide enough to encode both
        // bands; `std/iostream`'s `__istream` peeks one byte ahead
        // when needed, so we never have to push back here.
        int c = std::fgetc(stdin);
        Value v;
        v.payload = static_cast<std::int64_t>(c);
        return v;
    }

    if (!fn.body) {
        // C++26 reflection — non-literal info passed to a `std::meta`
        // metafunction. The AST fold path only handles literal `^^X`
        // arguments; everything else (info stored in a variable,
        // returned from a function, …) survives to the IR as a bare
        // `Call` to a consteval declaration with no body. Route it
        // through the registry-backed runtime dispatcher.
        if (symbols_) {
            Value out;
            if (try_dispatch_meta(fn, args, *symbols_, out)) {
                return out;
            }
        }
        throw std::runtime_error("tree-interp: function '"
                                 + std::string(fn.name) + "' has no body");
    }
    Frame frame;
    for (std::size_t i = 0; i < fn.params.size(); ++i) {
        const Variable* v = fn.params[i].get();
        Value val = (i < args.size()) ? args[i] : default_value(v->type, this);
        // Pin the param's declared type onto the slot. The caller
        // may have passed a Value whose type tracks the call-site
        // expression's type (e.g. `int` literal arg into an
        // `unsigned int` param) — without this, signed/unsigned
        // discrimination on later reads picks the WRONG semantics
        // (shifts, comparisons, division). Mirrors the VarDecl
        // declared-type pin.
        if (v->type) val.type = v->type;
        frame.env[v] = std::move(val);
    }
    // Ctor `__most_derived` local — bind to the call's flag so the
    // prologue's virtual-base init guard reads the right value.
    // Non-ctor calls (where `most_derived_local` is null) skip this.
    if (fn.most_derived_local) {
        Value md;
        md.type = fn.most_derived_local->type;
        md.payload = ctor_is_most_derived;
        frame.env[fn.most_derived_local] = std::move(md);
    }
    frames_.push_back(std::move(frame));
    FlowResult r;
    try {
        r = run_stmt(*fn.body);
    } catch (PendingException& e) {
        // Frame must be popped before the unwind continues; otherwise
        // the host-side stack of interpreter frames goes out of sync
        // with the C++ call stack on every uncaught throw.
        frames_.pop_back();
        // [except.spec]/9: an exception escaping a `noexcept`
        // function calls terminate. We don't propagate the
        // PendingException further — instead we raise a
        // NoexceptViolation that the top-level evaluator surfaces.
        if (fn.is_noexcept) {
            throw NoexceptViolation{std::string(fn.name), e.thrown_type};
        }
        throw;
    } catch (...) {
        frames_.pop_back();
        throw;
    }
    frames_.pop_back();
    if (r.status == FlowStatus::Returned) return r.value;
    if (r.status == FlowStatus::Goto) {
        throw std::runtime_error("tree-interp: function '"
            + std::string(fn.name) + "' returned via unresolved goto label '"
            + std::string(r.label_name) + "'");
    }
    return default_value(fn.return_type, this);
}

Interpreter::Place Interpreter::place_of(const IrNode& n) {
    switch (n.kind) {
        case IrKind::VarRef: {
            if (!n.var_ref) fail(n, "VarRef with null var_ref");
            // Static locals (`static T x;` inside a function body)
            // live in a frame-independent map keyed by Variable*
            // so `&x` stays stable across calls. Route the lvalue
            // place through that map.
            if (n.var_ref->is_static) {
                auto sit = static_locals_.find(n.var_ref);
                if (sit == static_locals_.end()) {
                    fail(n, "access to uninitialised static local '"
                              + std::string(n.var_ref->name) + "'");
                }
                Value* slot = sit->second.get();
                if (n.var_ref->type
                    && n.var_ref->type->kind == TypeKind::Reference) {
                    auto* target = std::get_if<Value*>(&slot->payload);
                    if (!target || !*target) {
                        fail(n, "use of uninitialised reference '"
                                  + std::string(n.var_ref->name) + "'");
                    }
                    return Place{*target};
                }
                return Place{slot};
            }
            auto& env = cur().env;
            auto it = env.find(n.var_ref);
            if (it == env.end()) {
                fail(n, "access to uninitialised variable '"
                          + std::string(n.var_ref->name) + "'");
            }
            Value* slot = &it->second;
            // Reference variables hold a `Value*` aimed at the
            // referent's storage. Auto-deref so every lvalue use of
            // the reference flows through to the bound object —
            // assignment writes there, reads load from there, AddrOf
            // yields the referent's address.
            if (n.var_ref->type
                && n.var_ref->type->kind == TypeKind::Reference) {
                auto* target = std::get_if<Value*>(&slot->payload);
                if (!target || !*target) {
                    fail(n, "use of uninitialised reference '"
                              + std::string(n.var_ref->name) + "'");
                }
                return Place{*target};
            }
            return Place{slot};
        }
        case IrKind::GlobalRef: {
            if (!n.global_ref) fail(n, "GlobalRef with null global_ref");
            auto it = globals_.find(n.global_ref);
            if (it == globals_.end()) {
                fail(n, "access to uninitialised global '"
                          + std::string(n.global_ref->name) + "'");
            }
            return Place{it->second.get()};
        }
        case IrKind::FieldAccess: {
            if (n.children.empty()) fail(n, "FieldAccess missing object");
            Place parent = place_of(*n.children[0]);
            if (!parent.slot) fail(n, "FieldAccess on null place");
            auto* fields = std::get_if<ValueList>(&parent.slot->payload);
            if (!fields) fail(n, "FieldAccess parent is not a struct value");

            // Polymorphic field access: the IR's `field_index` is in
            // the static class's layout, but at runtime the parent's
            // storage may be a derived class's. Translate via the
            // static slot's identity (its origin class for a base
            // subobject slot, or its name for an own field) into the
            // dynamic class's path.
            Class* stat = n.class_ref;
            Class* dyn = (parent.slot->type
                           && parent.slot->type->kind == TypeKind::Struct)
                              ? parent.slot->type->class_def
                              : nullptr;
            if (stat && dyn && stat != dyn
                && n.field_index < stat->fields.size()) {
                Class* origin = (n.field_index < stat->field_origin.size())
                                    ? stat->field_origin[n.field_index]
                                    : nullptr;
                std::vector<std::size_t> dyn_path;
                bool ok = false;
                if (origin == stat) {
                    // Own field — translate by name.
                    ok = find_field_path_in(dyn,
                                             stat->fields[n.field_index].name,
                                             dyn_path);
                } else if (origin) {
                    // Base / vbase slot — find subobject of origin.
                    ok = find_subobject_path_in(dyn, origin, dyn_path);
                }
                if (ok) {
                    Value* cur = parent.slot;
                    for (std::size_t step : dyn_path) {
                        auto* f = std::get_if<ValueList>(&cur->payload);
                        if (!f || step >= f->size()) {
                            fail(n, "FieldAccess: runtime path step "
                                    "out of range");
                        }
                        cur = &(*f)[step];
                    }
                    return Place{cur};
                }
                // Fall through to direct indexing if translation
                // failed — preserves the trivial cases for now.
            }

            if (n.field_index >= fields->size()) {
                fail(n, "FieldAccess index out of range");
            }
            Value* slot = &(*fields)[n.field_index];
            // Reference-typed fields hold a `Value*` aimed at the
            // bound storage. Auto-deref so reads/writes through the
            // field land on the referent — mirrors the `VarRef` of a
            // reference variable above. Without this, `[&x]` capture
            // produced a field with the outer's address as payload
            // and any use of `x` in the lambda body trips
            // "unsupported pointer binary op" downstream.
            if (n.type && n.type->kind == TypeKind::Reference) {
                auto* target = std::get_if<Value*>(&slot->payload);
                if (!target || !*target) {
                    fail(n, "use of uninitialised reference field");
                }
                return Place{*target};
            }
            return Place{slot};
        }
        case IrKind::Subscript: {
            if (n.children.size() < 2) fail(n, "Subscript missing parts");
            const IrNode& base_n = *n.children[0];
            std::int64_t idx = to_int(rvalue(*n.children[1]));
            // Array base: the base is an lvalue with payload = ValueList.
            // Pointer base: the base evaluates to a `Value*` and we
            // step by `idx` cells through the contiguous storage.
            // Reference-to-array (`int (&a)[N]` params, alias-bound
            // refs) flows through the same array branch — `place_of`
            // on the VarRef auto-derefs to the underlying array.
            TypePtr base_probe = base_n.type;
            if (base_probe
                && base_probe->kind == TypeKind::Reference
                && base_probe->pointee) {
                base_probe = base_probe->pointee;
            }
            if (base_probe
                && base_probe->kind == TypeKind::Array) {
                Place base = place_of(base_n);
                if (!base.slot) fail(n, "Subscript on null place");
                auto* elems = std::get_if<ValueList>(&base.slot->payload);
                if (!elems) fail(n, "Subscript base isn't an array value");
                if (idx < 0 || static_cast<std::size_t>(idx) >= elems->size()) {
                    fail(n, "Subscript index out of range");
                }
                return Place{&(*elems)[static_cast<std::size_t>(idx)]};
            }
            // Pointer subscript: read the pointer, advance by idx.
            Value p = rvalue(base_n);
            auto* target = std::get_if<Value*>(&p.payload);
            if (!target || !*target) fail(n, "Subscript on null pointer");
            return Place{*target + idx};
        }
        case IrKind::UnaryOp:
            if (n.un_op == UnOp::Deref) {
                if (n.children.empty()) fail(n, "Deref missing operand");
                Value ptr = rvalue(*n.children[0]);
                auto* target = std::get_if<Value*>(&ptr.payload);
                if (!target || !*target) fail(n, "null pointer deref");
                return Place{*target};
            }
            fail(n, "unary op not lvalue");
        case IrKind::Call:
        case IrKind::VirtualCall: {
            // Calls returning `T&` produce a `Value*` payload pointing
            // at the bound storage. Treat them as lvalues so writing
            // `f(x) = v;` (or binding `T& r = f(x);`) flows through.
            if (!n.type || n.type->kind != TypeKind::Reference) {
                fail(n, "non-reference call used as lvalue");
            }
            Value v = rvalue(n);
            auto* target = std::get_if<Value*>(&v.payload);
            if (!target || !*target) {
                fail(n, "reference-returning call yielded null");
            }
            return Place{*target};
        }
        case IrKind::Materialize: {
            // Evaluate the rvalue child, stash it in the temp's env
            // slot, hand back the slot's address. Future accesses
            // through this Materialize node would overwrite the
            // stored value — for V1 we accept that (the IR doesn't
            // re-visit a Materialize node within the same expression
            // tree; loops re-execute the whole subtree fresh).
            if (n.children.empty()) fail(n, "materialize missing operand");
            if (!n.var_ref) fail(n, "materialize without temp slot");
            Value v = rvalue(*n.children[0]);
            v.type = n.type ? n.type : v.type;
            auto [it, _] = cur().env.insert_or_assign(n.var_ref,
                                                      std::move(v));
            return Place{&it->second};
        }
        case IrKind::ExprBlock: {
            // Statement-list-with-trailing-lvalue. Same shape as the
            // rvalue path but the trailing child must itself denote
            // an lvalue (typically a VarRef into a hidden temp the
            // setup stmts have just initialised).
            if (n.children.empty()) fail(n, "ExprBlock empty (lvalue)");
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
                if (!n.children[i]) continue;
                run_stmt(*n.children[i]);
            }
            return place_of(*n.children.back());
        }
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit in lvalue: ")
                      + std::string(n.placeholder_reason));
        default:
            fail(n, "expression is not an lvalue in this evaluator");
    }
}

Value Interpreter::rvalue(const IrNode& n) {
    switch (n.kind) {
        case IrKind::IntConst: {
            Value v; v.type = n.type; v.payload = n.int_value; return v;
        }
        case IrKind::BoolConst: {
            Value v; v.type = n.type; v.payload = n.bool_value; return v;
        }
        case IrKind::FloatConst: {
            Value v; v.type = n.type; v.payload = n.float_value; return v;
        }
        case IrKind::Convert: {
            // Type-changing conversion. The lowerer emits `Convert`
            // for int ⇄ float crossings AND for int-to-int adjusts
            // that change bit-width or signedness (cv casts narrower
            // than the int64 storage type). Pointer / struct
            // conversions stay value-preserving and don't reach here.
            if (n.children.empty()) fail(n, "Convert missing operand");
            // `__builtin_bit_cast` shape: `int_value == 1` flags
            // a bit-preserving reinterpretation rather than the
            // value-preserving Convert default. For float↔int of
            // matching width the host's IEEE-754 layout is used:
            // copy the 32 / 64 bit pattern across through a union.
            // Mixed-width and pointer / struct cases land in the
            // standard Convert path below (legal `bit_cast` on
            // those would require a more general byte-level model).
            if (n.int_value == 1 && n.type) {
                Value v = rvalue(*n.children[0]);
                Value out;
                out.type = n.type;
                const TypePtr src_t = v.type;
                if (n.type->kind == TypeKind::Int
                    && src_t && src_t->kind == TypeKind::Float) {
                    if (auto* d = std::get_if<double>(&v.payload)) {
                        if (src_t->float_.bits == 32) {
                            float f = static_cast<float>(*d);
                            std::uint32_t bits = 0;
                            std::memcpy(&bits, &f, sizeof(bits));
                            out.payload =
                                static_cast<std::int64_t>(bits);
                        } else {
                            double dd = *d;
                            std::uint64_t bits = 0;
                            std::memcpy(&bits, &dd, sizeof(bits));
                            out.payload =
                                static_cast<std::int64_t>(bits);
                        }
                        return out;
                    }
                } else if (n.type->kind == TypeKind::Float
                    && src_t && src_t->kind == TypeKind::Int) {
                    if (auto* i = std::get_if<std::int64_t>(&v.payload)) {
                        if (n.type->float_.bits == 32) {
                            std::uint32_t bits =
                                static_cast<std::uint32_t>(*i);
                            float f = 0;
                            std::memcpy(&f, &bits, sizeof(bits));
                            out.payload = static_cast<double>(f);
                        } else {
                            std::uint64_t bits =
                                static_cast<std::uint64_t>(*i);
                            double d = 0;
                            std::memcpy(&d, &bits, sizeof(bits));
                            out.payload = d;
                        }
                        return out;
                    }
                }
                // Fall through to value-preserving path on
                // unhandled shape — at least returns a sensible
                // value rather than crashing.
            }
            Value v = rvalue(*n.children[0]);
            Value out;
            out.type = n.type;
            if (n.type && n.type->kind == TypeKind::Float) {
                if (auto* i = std::get_if<std::int64_t>(&v.payload)) {
                    out.payload = static_cast<double>(*i);
                } else if (auto* b = std::get_if<bool>(&v.payload)) {
                    out.payload = *b ? 1.0 : 0.0;
                } else {
                    out.payload = v.payload;
                }
            } else if (n.type && n.type->kind == TypeKind::Int) {
                std::int64_t i = 0;
                if (auto* p = std::get_if<std::int64_t>(&v.payload)) {
                    i = *p;
                } else if (auto* p = std::get_if<double>(&v.payload)) {
                    i = static_cast<std::int64_t>(*p);
                } else if (auto* p = std::get_if<bool>(&v.payload)) {
                    i = *p ? 1 : 0;
                }
                // Mask to target's bit-width; sign-extend back when
                // signed. Required for `(unsigned char)(-1)` to land
                // as 255 instead of -1 (the int64 payload would
                // otherwise carry the sign-extended -1 through the
                // comparison).
                const std::uint8_t bits = n.type->int_.bits
                    ? n.type->int_.bits : 64;
                if (bits < 64) {
                    const std::uint64_t mask =
                        (std::uint64_t{1} << bits) - 1;
                    std::uint64_t u =
                        static_cast<std::uint64_t>(i) & mask;
                    if (n.type->int_.sgn) {
                        const std::uint64_t sign_bit =
                            std::uint64_t{1} << (bits - 1);
                        if (u & sign_bit) u |= ~mask;
                    }
                    i = static_cast<std::int64_t>(u);
                }
                out.payload = i;
            } else {
                if (auto* d = std::get_if<double>(&v.payload)) {
                    out.payload = static_cast<std::int64_t>(*d);
                } else if (auto* b = std::get_if<bool>(&v.payload)) {
                    out.payload = static_cast<std::int64_t>(*b ? 1 : 0);
                } else {
                    out.payload = v.payload;
                }
            }
            return out;
        }
        case IrKind::NullPtrConst: {
            Value v;
            v.type = n.type;
            v.payload = static_cast<Value*>(nullptr);
            return v;
        }
        case IrKind::StringConst: {
            // Materialise on first eval, cache thereafter. Bytes in
            // `n.text` are the lex-decoded raw payload, one byte per
            // code unit for narrow / `u8`, two bytes for `u`, four
            // bytes for `L` / `U`. Each cell stores ONE code unit —
            // fold `element_bits / 8` bytes from `n.text` into the
            // cell's int64 payload (little-endian, matching the
            // lexer's `append_le`). The element bit-width is stashed
            // on the IR node's `field_index` slot by `lower_type`;
            // the pointee's `int_.bits` is the authoritative source.
            auto it = string_pool_index_.find(&n);
            Value* base = nullptr;
            if (it != string_pool_index_.end()) {
                base = it->second;
            } else {
                auto cells = std::make_unique<std::vector<Value>>();
                TypePtr char_t = n.type && n.type->pointee
                                  ? n.type->pointee : nullptr;
                int elem_bits = 8;
                if (char_t && char_t->kind == TypeKind::Int) {
                    elem_bits = char_t->int_.bits;
                } else if (n.field_index > 0) {
                    elem_bits = static_cast<int>(n.field_index);
                }
                const std::size_t elem_bytes =
                    static_cast<std::size_t>(elem_bits / 8);
                if (elem_bytes == 0 || elem_bytes > 8) {
                    fail(n, "StringConst: invalid element width");
                }
                const std::size_t elem_count =
                    elem_bytes ? n.text.size() / elem_bytes : 0;
                cells->reserve(elem_count + 1);
                for (std::size_t i = 0; i < elem_count; ++i) {
                    std::uint64_t code = 0;
                    for (std::size_t b = 0; b < elem_bytes; ++b) {
                        const std::uint8_t byte =
                            static_cast<std::uint8_t>(
                                n.text[i * elem_bytes + b]);
                        code |= static_cast<std::uint64_t>(byte) << (8 * b);
                    }
                    Value cell;
                    cell.type = char_t;
                    cell.payload = static_cast<std::int64_t>(code);
                    cells->push_back(std::move(cell));
                }
                Value term;
                term.type = char_t;
                term.payload = std::int64_t{0};
                cells->push_back(std::move(term));
                base = cells->data();
                string_pool_.push_back(std::move(cells));
                string_pool_index_.emplace(&n, base);
            }
            Value v;
            v.type = n.type;
            v.payload = base;
            return v;
        }
        case IrKind::VarRef:
        case IrKind::GlobalRef:
        case IrKind::FieldAccess:
        case IrKind::Subscript:
        case IrKind::Materialize:
            // Bare lvalue used in rvalue position (rare — usually
            // LValueToRValue wraps these). Same effect: read the cell.
            return read_through(n, place_of(n).slot);
        case IrKind::LValueToRValue: {
            if (n.children.empty()) fail(n, "LValueToRValue with no child");
            const IrNode& child = *n.children[0];
            // Reference-returning calls don't always emit a `Value*`
            // payload: an honest ref-returning method (`operator[]`
            // → `AddrOf(Subscript)`) does, but cpplet's V1 IR for
            // `std::move<T>(T&)` collapses the `static_cast<T&&>(x)`
            // body to `LValueToRValue(VarRef x)`, so the call's
            // rvalue is the substantive value rather than a bound
            // pointer. Evaluate the call directly; if the payload
            // turned out to be a `Value*`, finish the LValueToRValue
            // by dereferencing; otherwise hand the value back as-is.
            if ((child.kind == IrKind::Call
                  || child.kind == IrKind::VirtualCall)
                && child.type
                && child.type->kind == TypeKind::Reference) {
                Value v = rvalue(child);
                auto* target = std::get_if<Value*>(&v.payload);
                if (target && *target) return **target;
                return v;
            }
            return read_through(child, place_of(child).slot);
        }
        case IrKind::Assign: {
            if (n.children.size() < 2) fail(n, "Assign missing children");
            Place dest = place_of(*n.children[0]);
            Value v = rvalue(*n.children[1]);
            // If the rhs is a reference-typed rvalue (e.g.
            // `static_cast<int&&>(b)` lowers to `AddrOf(VarRef b)`
            // with type `Reference(int)`) but the destination slot
            // isn't a reference, deref through the held `Value*` so
            // we copy the underlying value rather than the address.
            if (v.type && v.type->kind == TypeKind::Reference
                && (!dest.slot->type
                    || dest.slot->type->kind != TypeKind::Reference)) {
                if (auto* target = std::get_if<Value*>(&v.payload);
                    target && *target) {
                    v = **target;
                }
            }
            *dest.slot = v;
            return v;
        }
        case IrKind::BinaryOp:
            return eval_bin_op(n.bin_op, n);
        case IrKind::UnaryOp:
            return eval_unary_op(n);
        case IrKind::Ternary: {
            // `cond ? then : else` — evaluate the condition, then
            // evaluate exactly one arm. Short-circuit semantics
            // match C++: the unchosen arm's potential side-effects
            // (or non-evaluable sub-expressions) never fire.
            if (n.children.size() < 3) fail(n, "Ternary missing operand");
            Value c = rvalue(*n.children[0]);
            return to_bool(c) ? rvalue(*n.children[1])
                              : rvalue(*n.children[2]);
        }
        case IrKind::ExprBlock: {
            // Statement-list-with-trailing-expression. Run every
            // child but the last as a statement; the last is the
            // expression whose value is the node's result. Used
            // by lowering for call-site brace-init of
            // `std::initializer_list<E>` and similar shapes that
            // need to set up a hidden temp before yielding it.
            if (n.children.empty()) fail(n, "ExprBlock empty");
            for (std::size_t i = 0; i + 1 < n.children.size(); ++i) {
                if (!n.children[i]) continue;
                run_stmt(*n.children[i]);
            }
            return rvalue(*n.children.back());
        }
        case IrKind::Call:
            return eval_call(n);
        case IrKind::VirtualCall:
            return eval_virtual_call(n);
        case IrKind::FuncAddr: {
            // `&f` / function-to-pointer decay. Yields a function-
            // pointer rvalue whose payload carries the `Function*`
            // directly — no heap cell needed.
            if (!n.callee) fail(n, "FuncAddr with null callee");
            Value v;
            v.type = n.type;
            v.payload = n.callee;
            return v;
        }
        case IrKind::New:
            return eval_new(n);
        case IrKind::Delete:
            return eval_delete(n);
        case IrKind::Construct: {
            // Class-typed brace-init prvalue. Each `n.children[i]` is
            // the rvalue IR for the i-th own field; the slots are
            // filled in own-field declaration order and interleaved
            // with default-init values for any base / vbase
            // sub-object slots so the final layout matches
            // `default_value(class)`'s.
            //
            // Array-typed brace-init: `class_ref` is null and `type`
            // is an Array. Each child evaluates to the rvalue for
            // one element; trailing missing elements default-init.
            // Used by namespace-scope `constexpr int arr[3] = {1, 2,
            // 3};` so the global cell holds a ValueList payload.
            //
            // Ctor-init prvalue: when `callee` and `var_ref` are
            // both set, the children are ctor args (not field
            // values). Allocate the temp slot, default-init it,
            // call the ctor with `&slot` as `this`, then yield the
            // slot's value. Required for `T(args)` in expression
            // position where T has a matching user-declared ctor —
            // see the ctor-call branch in `lower_call_expr` for
            // the `static_cast<T&&>` perfect-forwarding repro.
            if (n.class_ref && n.callee && n.var_ref) {
                Value init = default_value(n.type, this);
                auto [it, _] = cur().env.insert_or_assign(
                    n.var_ref, std::move(init));
                Value* slot = &it->second;
                // Build the ctor's arg list: this-pointer + ctor args.
                std::vector<Value> args;
                args.reserve(1 + n.children.size());
                Value this_v;
                this_v.type = n.type;
                this_v.payload = slot;
                args.push_back(std::move(this_v));
                for (const auto& c : n.children) {
                    if (!c) continue;
                    args.push_back(rvalue(*c));
                }
                call(*n.callee, args);
                return *slot;
            }
            Value v;
            v.type = n.type;
            ValueList fields;
            Class* cls = n.class_ref;
            if (!cls) {
                if (n.type && n.type->kind == TypeKind::Array) {
                    const std::size_t extent =
                        static_cast<std::size_t>(n.type->array.size);
                    fields.reserve(extent);
                    for (std::size_t i = 0; i < extent; ++i) {
                        if (i < n.children.size() && n.children[i]) {
                            fields.push_back(rvalue(*n.children[i]));
                        } else {
                            fields.push_back(
                                default_value(n.type->array.elem, this));
                        }
                    }
                    v.payload = std::move(fields);
                    return v;
                }
                fail(n, "Construct missing class_ref");
            }
            fields.reserve(cls->fields.size());
            std::size_t own_pos = 0;
            for (std::size_t i = 0; i < cls->fields.size(); ++i) {
                const bool is_own = (i < cls->field_origin.size())
                    && cls->field_origin[i] == cls;
                if (is_own) {
                    if (own_pos < n.children.size() && n.children[own_pos]) {
                        fields.push_back(rvalue(*n.children[own_pos]));
                    } else if (i < cls->field_init_ir.size()
                                && cls->field_init_ir[i]) {
                        // CB-122: aggregate-init via `T()` with
                        // missing trailing args still applies each
                        // field's default member initializer
                        // (`struct S { int v = 7; }; S s = S();` →
                        // `s.v == 7`). The plain `default_value`
                        // path zero-fills; mirror
                        // `default_value(class)`'s field-init
                        // evaluation instead.
                        fields.push_back(eval_field_init(
                            this, *cls->field_init_ir[i]));
                    } else {
                        fields.push_back(default_value(cls->fields[i].type, this));
                    }
                    ++own_pos;
                } else {
                    fields.push_back(default_subobject_value(
                        cls->field_origin[i], cls->fields[i].type, this));
                }
            }
            v.payload = std::move(fields);
            return v;
        }
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit: ")
                      + std::string(n.placeholder_reason));
        default:
            fail(n, "unsupported expression kind in evaluator");
    }
}

Value Interpreter::eval_bin_op(BinOp op, const IrNode& n) {
    if (n.children.size() < 2) fail(n, "binary-op missing operand");
    if (op == BinOp::LogicalAnd) {
        Value lhs = rvalue(*n.children[0]);
        Value out; out.type = n.type;
        if (!to_bool(lhs)) { out.payload = false; return out; }
        out.payload = to_bool(rvalue(*n.children[1]));
        return out;
    }
    if (op == BinOp::LogicalOr) {
        Value lhs = rvalue(*n.children[0]);
        Value out; out.type = n.type;
        if (to_bool(lhs)) { out.payload = true; return out; }
        out.payload = to_bool(rvalue(*n.children[1]));
        return out;
    }
    Value l = rvalue(*n.children[0]);
    Value r = rvalue(*n.children[1]);
    // Pointer arithmetic / comparison: either operand carries a
    // `Value*` payload. C++ defines `p + i`, `p - i`, `p - q`, and
    // pointer/equality/ordered comparisons; everything else with a
    // pointer operand is rejected. Stepping is in Value units —
    // contiguous Value storage (arrays / heap blocks) advances one
    // cell per `+1`, mirroring native C pointer arithmetic.
    // Function-pointer (`Function*`) equality. Function-pointer
    // values live in the `Function*` payload alternative (separate
    // from `Value*` data pointers), so `fp == nullptr` / `fp == gp`
    // need their own equality path. Only fires when:
    //   * BOTH operands are Function*, OR
    //   * one is Function* and the other is `Value*{nullptr}` (the
    //     literal `nullptr` shape).
    // Other mixed shapes fall through to existing arithmetic
    // handlers — keeps overload-resolution corners that compare
    // unrelated payloads working.
    {
        auto* lfp = std::get_if<Function*>(&l.payload);
        auto* rfp = std::get_if<Function*>(&r.payload);
        auto* lvp = std::get_if<Value*>(&l.payload);
        auto* rvp = std::get_if<Value*>(&r.payload);
        const bool l_fp_or_null =
            lfp != nullptr || (lvp && *lvp == nullptr);
        const bool r_fp_or_null =
            rfp != nullptr || (rvp && *rvp == nullptr);
        if ((lfp || rfp) && l_fp_or_null && r_fp_or_null
            && (op == BinOp::Eq || op == BinOp::Ne)) {
            Function* L = lfp ? *lfp : nullptr;
            Function* R = rfp ? *rfp : nullptr;
            Value out; out.type = n.type;
            if (op == BinOp::Eq) out.payload = (L == R);
            else                 out.payload = (L != R);
            return out;
        }
    }
    auto* lp = std::get_if<Value*>(&l.payload);
    auto* rp = std::get_if<Value*>(&r.payload);
    if (lp || rp) {
        Value out; out.type = n.type;
        if (op == BinOp::Add) {
            if (lp && !rp) { out.payload = *lp + to_int(r); return out; }
            if (rp && !lp) { out.payload = *rp + to_int(l); return out; }
            fail(n, "cannot add two pointers");
        }
        if (op == BinOp::Sub) {
            if (lp && rp) {
                // ptrdiff in Value-cell units. Standard says
                // ptrdiff_t but cpplet's int model is 64-bit, so we
                // store it as an int64.
                std::int64_t d = (*lp) - (*rp);
                out.payload = d;
                return out;
            }
            if (lp && !rp) { out.payload = *lp - to_int(r); return out; }
            fail(n, "invalid pointer subtraction");
        }
        if (lp && rp) {
            Value* L = *lp;
            Value* R = *rp;
            switch (op) {
                case BinOp::Eq: out.payload = (L == R); return out;
                case BinOp::Ne: out.payload = (L != R); return out;
                case BinOp::Lt:
                    out.payload = std::less<Value*>{}(L, R); return out;
                case BinOp::Le:
                    out.payload = !std::less<Value*>{}(R, L); return out;
                case BinOp::Gt:
                    out.payload = std::less<Value*>{}(R, L); return out;
                case BinOp::Ge:
                    out.payload = !std::less<Value*>{}(L, R); return out;
                default: break;
            }
        }
        // Mixed pointer/non-pointer comparison or unsupported op.
        if ((lp && !rp) || (!lp && rp)) {
            // Allow `p == nullptr` / `p != nullptr` style comparisons
            // where the non-pointer side reduces to a null Value*.
            Value* L = lp ? *lp : nullptr;
            Value* R = rp ? *rp : nullptr;
            if (op == BinOp::Eq) { out.payload = (L == R); return out; }
            if (op == BinOp::Ne) { out.payload = (L != R); return out; }
        }
        fail(n, "unsupported pointer binary op");
    }
    Value out; out.type = n.type;
    // Floating-point path: when either operand's payload is a
    // `double`, do the arithmetic in double precision. The result
    // type slot comes from `n.type` which the lowerer set per
    // standard arithmetic conversions. Comparison results are bool.
    const bool l_fp = std::holds_alternative<double>(l.payload);
    const bool r_fp = std::holds_alternative<double>(r.payload);
    if (l_fp || r_fp) {
        auto to_double = [](const Value& v) -> double {
            if (auto* d = std::get_if<double>(&v.payload)) return *d;
            if (auto* i = std::get_if<std::int64_t>(&v.payload))
                return static_cast<double>(*i);
            if (auto* b = std::get_if<bool>(&v.payload))
                return *b ? 1.0 : 0.0;
            return 0.0;
        };
        const double ld = to_double(l);
        const double rd = to_double(r);
        switch (op) {
            case BinOp::Add: out.payload = ld + rd; return out;
            case BinOp::Sub: out.payload = ld - rd; return out;
            case BinOp::Mul: out.payload = ld * rd; return out;
            case BinOp::Div:
                if (rd == 0.0) fail(n, "division by zero");
                out.payload = ld / rd; return out;
            case BinOp::Lt: out.payload = (ld <  rd); return out;
            case BinOp::Le: out.payload = (ld <= rd); return out;
            case BinOp::Gt: out.payload = (ld >  rd); return out;
            case BinOp::Ge: out.payload = (ld >= rd); return out;
            case BinOp::Eq: out.payload = (ld == rd); return out;
            case BinOp::Ne: out.payload = (ld != rd); return out;
            default: fail(n, "unhandled binary op on floating-point");
        }
    }
    const std::int64_t li = to_int(l);
    const std::int64_t ri = to_int(r);
    // Unsigned comparison / division: when EITHER operand's
    // declared type is an unsigned Int, the standard's "usual
    // arithmetic conversions" promote both to the common unsigned
    // type, so `size_t(-1)` (the canonical `npos`) compares
    // greater than every positive `size_t` value. Without this
    // check the int64 payload's sign-bit dominates and
    // `2u < size_t(-1)` evaluates to false.
    const auto is_unsigned = [](const Value& v) {
        return v.type
            && v.type->kind == TypeKind::Int
            && !v.type->int_.sgn;
    };
    const bool unsigned_cmp = is_unsigned(l) || is_unsigned(r);
    const std::uint64_t lu = static_cast<std::uint64_t>(li);
    const std::uint64_t ru = static_cast<std::uint64_t>(ri);
    switch (op) {
        case BinOp::Add: out.payload = li + ri; return out;
        case BinOp::Sub: out.payload = li - ri; return out;
        case BinOp::Mul: out.payload = li * ri; return out;
        case BinOp::Div:
            if (ri == 0) fail(n, "division by zero");
            if (unsigned_cmp) {
                out.payload = static_cast<std::int64_t>(lu / ru);
            } else {
                out.payload = li / ri;
            }
            return out;
        case BinOp::Mod:
            if (ri == 0) fail(n, "modulo by zero");
            if (unsigned_cmp) {
                out.payload = static_cast<std::int64_t>(lu % ru);
            } else {
                out.payload = li % ri;
            }
            return out;
        case BinOp::Lt:
            out.payload = unsigned_cmp ? (lu <  ru) : (li <  ri);
            return out;
        case BinOp::Le:
            out.payload = unsigned_cmp ? (lu <= ru) : (li <= ri);
            return out;
        case BinOp::Gt:
            out.payload = unsigned_cmp ? (lu >  ru) : (li >  ri);
            return out;
        case BinOp::Ge:
            out.payload = unsigned_cmp ? (lu >= ru) : (li >= ri);
            return out;
        case BinOp::Eq: out.payload = (li == ri); return out;
        case BinOp::Ne: out.payload = (li != ri); return out;
        case BinOp::BitAnd: out.payload = li & ri; return out;
        case BinOp::BitOr:  out.payload = li | ri; return out;
        case BinOp::BitXor: out.payload = li ^ ri; return out;
        case BinOp::BitShl: {
            // Mask to the LHS's bit-width when the LHS is an
            // unsigned integer — `0x10u << 28` for `unsigned int`
            // (32-bit) must wrap to 0, not extend into bit 32 of
            // the int64 payload. Per [expr.shift]/1 the result of
            // a left shift on unsigned T is `(lhs * 2^ri) mod 2^N`
            // where N is the width of T. Signed LHS keeps the
            // int64 << behaviour (the language leaves overflow
            // undefined; cpplet matches what GCC / clang emit).
            const Type* lhs_t = l.type ? l.type : n.type;
            const bool lhs_unsigned =
                lhs_t && lhs_t->kind == TypeKind::Int
                && !lhs_t->int_.sgn;
            if (lhs_unsigned) {
                const std::uint8_t bits = lhs_t->int_.bits
                    ? lhs_t->int_.bits : 64;
                const std::uint64_t mask = (bits >= 64)
                    ? ~std::uint64_t{0}
                    : ((std::uint64_t{1} << bits) - 1);
                const std::uint64_t lu =
                    static_cast<std::uint64_t>(li) & mask;
                out.payload = static_cast<std::int64_t>(
                    (lu << ri) & mask);
            } else {
                out.payload = li << ri;
            }
            return out;
        }
        case BinOp::BitShr: {
            // Right shift: when the LHS type is an unsigned integer,
            // do a logical (zero-fill) shift over the type's
            // bit-width; the implicit `std::int64_t` storage cpplet
            // uses for every integer payload would otherwise
            // arithmetic-shift `(unsigned int)-1` (stored as int64
            // `-1`) and produce a fixed `-1` forever, hanging any
            // `T mask = T(-1); while (mask) mask >>= 1;` loop on
            // unsigned `T`. Signed `T` keeps the int64
            // arithmetic-shift behaviour (the language leaves it
            // implementation-defined; cpplet picks arithmetic to
            // match GCC / clang).
            const Type* lhs_t = l.type ? l.type : n.type;
            const bool lhs_unsigned =
                lhs_t && lhs_t->kind == TypeKind::Int
                && !lhs_t->int_.sgn;
            if (lhs_unsigned) {
                const std::uint8_t bits = lhs_t->int_.bits
                    ? lhs_t->int_.bits : 64;
                const std::uint64_t mask = (bits >= 64)
                    ? ~std::uint64_t{0}
                    : ((std::uint64_t{1} << bits) - 1);
                const std::uint64_t lu =
                    static_cast<std::uint64_t>(li) & mask;
                out.payload = static_cast<std::int64_t>(
                    (lu >> ri) & mask);
            } else {
                out.payload = li >> ri;
            }
            return out;
        }
        default: fail(n, "unhandled binary op");
    }
}

Value Interpreter::eval_unary_op(const IrNode& n) {
    if (n.children.empty()) fail(n, "unary-op missing operand");
    switch (n.un_op) {
        case UnOp::Neg: {
            Value v; v.type = n.type;
            Value src = rvalue(*n.children[0]);
            // Float / double operand: negate as double so the
            // fractional part survives. The previous unconditional
            // `to_int` path truncated `double x = -3.5;` to `-3.0`,
            // losing every fractional bit on any unary minus. Math
            // header `<cmath>` worked around this by writing
            // `0.0 - x` everywhere; treating the float case
            // properly here removes the need for that.
            if (auto* d = std::get_if<double>(&src.payload)) {
                v.payload = -*d;
            } else {
                v.payload = -to_int(src);
            }
            return v;
        }
        case UnOp::BitNot: {
            Value v; v.type = n.type;
            v.payload = ~to_int(rvalue(*n.children[0]));
            return v;
        }
        case UnOp::LogicalNot: {
            Value v; v.type = n.type;
            v.payload = !to_bool(rvalue(*n.children[0]));
            return v;
        }
        case UnOp::PreInc:
        case UnOp::PreDec:
        case UnOp::PostInc:
        case UnOp::PostDec: {
            Place p = place_of(*n.children[0]);
            const std::int64_t delta =
                (n.un_op == UnOp::PreInc || n.un_op == UnOp::PostInc) ? 1 : -1;
            const bool is_pre = (n.un_op == UnOp::PreInc
                                  || n.un_op == UnOp::PreDec);
            // Pointer inc/dec advances by one Value cell, matching
            // the `p + 1` semantics in `eval_bin_op`.
            if (p.slot->type
                && p.slot->type->kind == TypeKind::Pointer) {
                auto* curr = std::get_if<Value*>(&p.slot->payload);
                if (!curr) fail(n, "inc/dec of pointer-typed cell with"
                                    " non-pointer payload");
                Value* before = *curr;
                Value* after  = before + delta;
                p.slot->payload = after;
                Value out; out.type = n.type;
                out.payload = is_pre ? after : before;
                return out;
            }
            std::int64_t prev = to_int(*p.slot);
            Value updated; updated.type = p.slot->type;
            updated.payload = prev + delta;
            *p.slot = updated;
            Value out; out.type = n.type;
            out.payload = is_pre ? (prev + delta) : prev;
            return out;
        }
        case UnOp::AddrOf: {
            Place p = place_of(*n.children[0]);
            Value v; v.type = n.type; v.payload = p.slot; return v;
        }
        case UnOp::Deref: {
            // Rvalue read through the pointer. Lvalue route goes
            // through place_of directly.
            return read_through(n, place_of(n).slot);
        }
    }
    fail(n, "unhandled unary op");
}

Value Interpreter::eval_call(const IrNode& n) {
    // Indirect call: `callee == nullptr`, children[0] is an
    // expression producing a function-pointer rvalue (payload
    // alternative `Function*`). children[1..N] are the args.
    if (!n.callee) {
        if (n.children.empty()) fail(n, "indirect call with no callee expr");
        Value fp = rvalue(*n.children[0]);
        Function* const* target = std::get_if<Function*>(&fp.payload);
        if (!target || !*target) fail(n, "indirect call through null fn-ptr");
        std::vector<Value> args;
        args.reserve(n.children.size() - 1);
        // Captureless lambda → function-pointer: the FuncAddr came
        // from a closure method (operator()), which carries a
        // synthesized `this` first param. The conversion site only
        // ever feeds non-`this` args (lambda body has no captures
        // and thus can't deref `this`), so we prepend a null Value
        // for the `this` slot. The body's lowered IR doesn't read
        // `this`, so the null sits unused.
        if ((*target)->owning_class
            && !(*target)->params.empty()
            && (*target)->params[0]
            && (*target)->params[0]->name == "this") {
            args.push_back(Value{});  // null `this`
        }
        for (std::size_t i = 1; i < n.children.size(); ++i) {
            if (n.children[i]) args.push_back(rvalue(*n.children[i]));
        }
        return call(**target, args);
    }
    std::vector<Value> args;
    args.reserve(n.children.size());
    for (const auto& c : n.children) {
        if (c) args.push_back(rvalue(*c));
    }
    return call(*n.callee, args, /*ctor_is_most_derived=*/!n.ctor_subobject_call);
}

// Locate a method by name in `cls`'s flat method list. Prefers own
// methods (so derived overrides win); falls back to inherited.
// Mirrors the lowerer's find_method but using only ir::Class state
// (no AST access at runtime).
static Function* dynamic_method_lookup(Class* cls, std::string_view name) {
    if (!cls) return nullptr;
    for (Function* m : cls->methods) {
        if (m && m->owning_class == cls && m->name == name) return m;
    }
    for (Function* m : cls->methods) {
        if (m && m->name == name) return m;
    }
    return nullptr;
}

Value Interpreter::eval_virtual_call(const IrNode& n) {
    if (!n.callee) fail(n, "virtual-call with null static callee");
    if (n.children.empty()) fail(n, "virtual-call missing this");
    Value this_val = rvalue(*n.children[0]);
    Value* recv = std::get_if<Value*>(&this_val.payload)
                   ? *std::get_if<Value*>(&this_val.payload)
                   : nullptr;
    if (!recv) fail(n, "virtual-call: null receiver pointer");
    if (!recv->type || recv->type->kind != TypeKind::Struct) {
        fail(n, "virtual-call: receiver value isn't a struct");
    }
    Class* dyn_class = recv->type->class_def;

    // Slot-based dispatch — lowering stored the vtable slot in
    // `field_index` against the receiver's static class. Single-
    // inheritance chains preserve slot positions base ↔ derived, so
    // the dynamic class's vtable[slot] is the most-derived override.
    // The sanity guard against the slot's entry name catches the
    // multi-inheritance edge case where slot positions diverge — we
    // then fall back to a per-class name lookup. Phase 5e (virtual
    // inheritance) will fold these into a single uniform path.
    Function* actual = nullptr;
    const std::uint32_t slot = n.field_index;
    if (dyn_class && slot < dyn_class->vtable.size()
        && dyn_class->vtable[slot]) {
        Function* via_slot = dyn_class->vtable[slot];
        if (via_slot->name == n.callee->name) actual = via_slot;
    }
    if (!actual) {
        actual = dynamic_method_lookup(dyn_class, n.callee->name);
    }
    if (!actual) {
        fail(n, "virtual-call: method '"
                  + std::string(n.callee->name)
                  + "' not found in dynamic class");
    }
    if (!actual->body) {
        // Pure-virtual (declaration only) hit at runtime — match
        // C++'s "pure virtual called" behaviour as a hard error.
        fail(n, "pure virtual function '"
                  + std::string(actual->name) + "' called");
    }

    std::vector<Value> args;
    args.reserve(n.children.size());
    args.push_back(std::move(this_val));   // `this` first
    for (std::size_t i = 1; i < n.children.size(); ++i) {
        if (n.children[i]) args.push_back(rvalue(*n.children[i]));
    }
    return call(*actual, args);
}

Value Interpreter::eval_new(const IrNode& n) {
    if (!n.type || n.type->kind != TypeKind::Pointer || !n.type->pointee) {
        fail(n, "new: missing pointee type");
    }
    // Scalar form: one child slot, no count expression.
    // Array form: single child = the count expression. Both share
    // the same contiguous-block layout so the returned pointer can
    // be incremented through the elements via the existing pointer
    // arithmetic path.
    // CB-68 precursor — `int_value == 2` flags scalar-with-init
    // (`new int(42)` style). children[0] is the init rvalue; no
    // count expression participates. Other `int_value` values:
    //   0 — scalar default-init (no children).
    //   1 — array form (`new T[N]`); children[0] is N.
    //   2 — scalar with init expr; children[0] is the init rvalue.
    //   3 — class with ctor call (CB-68); n.callee is the ctor,
    //       children are the lowered, ref-bound ctor args.
    //   4 — placement class-with-ctor (CB-128); children[0] is the
    //       placement pointer rvalue, children[1..] are the ctor
    //       args. No heap allocation — reinit the pointed-to slot
    //       to a default struct Value, then run the ctor.
    const bool scalar_with_init = (n.int_value == 2);
    const bool class_with_ctor = (n.int_value == 3);
    const bool placement_class = (n.int_value == 4);
    if (placement_class) {
        if (n.children.empty() || !n.children[0]) {
            fail(n, "placement-new: missing place pointer");
        }
        Value place_v = rvalue(*n.children[0]);
        auto* tgt = std::get_if<Value*>(&place_v.payload);
        if (!tgt || !*tgt) fail(n, "placement-new: null place pointer");
        Value* slot = *tgt;
        // Replace the slot's existing payload (typically a `char`
        // from the user's byte buffer) with a default-constructed
        // struct ValueList. Other cells in the buffer keep their
        // byte payloads and just go unused.
        *slot = default_value(n.type->pointee, this);
        if (n.callee && n.callee->body) {
            std::vector<Value> args;
            args.reserve(n.children.size());
            Value this_arg;
            this_arg.type = n.type;
            this_arg.payload = slot;
            args.push_back(std::move(this_arg));
            for (std::size_t i = 1; i < n.children.size(); ++i) {
                if (n.children[i]) args.push_back(rvalue(*n.children[i]));
            }
            call(*n.callee, args);
        }
        Value out;
        out.type = n.type;
        out.payload = slot;
        return out;
    }
    std::size_t count = 1;
    if (!scalar_with_init && !class_with_ctor
        && !n.children.empty() && n.children[0]) {
        std::int64_t c = to_int(rvalue(*n.children[0]));
        if (c < 0) fail(n, "new[]: negative element count");
        count = static_cast<std::size_t>(c);
    }
    auto block = std::make_unique<std::vector<Value>>();
    block->reserve(count == 0 ? 1 : count);
    for (std::size_t i = 0; i < count; ++i) {
        block->push_back(default_value(n.type->pointee, this));
    }
    // `new T[0]` is allowed and yields a non-null pointer. Reserve
    // one slot so `data()` is dereferenceable as a base address.
    if (count == 0) block->push_back(default_value(n.type->pointee, this));
    if (scalar_with_init) {
        Value init_v = rvalue(*n.children[0]);
        // Preserve the pointee type — the init may carry a narrower
        // ranking type that loses width info if copied verbatim.
        init_v.type = n.type->pointee ? n.type->pointee : init_v.type;
        (*block)[0] = std::move(init_v);
    }
    Value* base = block->data();
    if (!scalar_with_init && !class_with_ctor && !n.children.empty()) {
        // Array form: stash the count so `delete[]` can walk it.
        heap_array_count_[base] = count;
    }
    heap_.push_back(std::move(block));
    if (class_with_ctor && n.callee && n.callee->body) {
        // Run the user-declared ctor with `this = &block[0]` and
        // the pre-lowered args. Mirrors `eval_call`'s indirect
        // path: build a Value vector starting with the this-
        // pointer and delegate to `call()`.
        std::vector<Value> args;
        args.reserve(n.children.size() + 1);
        Value this_arg;
        this_arg.type = n.type;  // Pointer(Struct T)
        this_arg.payload = base;
        args.push_back(std::move(this_arg));
        for (const auto& c : n.children) {
            if (c) args.push_back(rvalue(*c));
        }
        call(*n.callee, args);
    }
    Value out;
    out.type = n.type;
    out.payload = base;
    return out;
}

Value Interpreter::eval_delete(const IrNode& n) {
    if (n.children.empty()) fail(n, "delete missing operand");
    Value ptr = rvalue(*n.children[0]);
    auto* target = std::get_if<Value*>(&ptr.payload);
    if (!target) fail(n, "delete: operand is not a pointer");
    if (!*target) {
        // `delete nullptr` is a no-op per [expr.delete]/2.
        Value v; v.type = n.type; return v;
    }
    Value* base = *target;
    const bool array_form = (n.int_value == 1);
    std::size_t count = 1;
    if (array_form) {
        auto it = heap_array_count_.find(base);
        if (it != heap_array_count_.end()) count = it->second;
        // If the pointer doesn't live in the heap-array side table,
        // assume `count = 1` and proceed — leniency matches the rest
        // of V1's heap behaviour.
    }
    for (std::size_t i = 0; i < count; ++i) {
        run_complete_destruction(base + i);
    }
    // V1: leak the storage. Adding a free-list would require
    // unique-owner tracking; revisit when programs need pressure.
    Value v; v.type = n.type; return v;
}

void Interpreter::run_complete_destruction(Value* cell) {
    if (!cell || !cell->type) return;
    if (cell->type->kind != TypeKind::Struct) return;  // trivial
    Class* dyn = cell->type->class_def;
    if (!dyn) return;
    auto find_own_dtor = [](Class* c) -> Function* {
        for (Function* m : c->methods) {
            if (m && m->is_destructor && m->owning_class == c) return m;
        }
        return nullptr;
    };
    auto invoke = [&](Function* d, Value* this_target) {
        if (!d || !d->body) return;
        Value this_arg;
        this_arg.type = d->params.empty() ? nullptr : d->params.front()->type;
        this_arg.payload = this_target;
        std::vector<Value> args = { std::move(this_arg) };
        call(*d, args);
    };
    invoke(find_own_dtor(dyn), cell);
    // Most-derived rule: this `delete` site is the complete-object
    // destruction, so virtual base subobjects fire here (once each),
    // in reverse construction order — same pattern as the static
    // sequence emitted at stack-local scope exit.
    for (auto it = dyn->virtual_subobjects.rbegin();
         it != dyn->virtual_subobjects.rend(); ++it) {
        Class* vbase = *it;
        if (!vbase) continue;
        invoke(find_own_dtor(vbase), cell);
    }
}

FlowResult Interpreter::run_stmt(const IrNode& n) {
    switch (n.kind) {
        case IrKind::Block: {
            FlowResult r;
            bool pending = false;
            PendingException caught_exc;
            try {
                std::size_t i = 0;
                while (i < n.children.size()) {
                    const auto& c = n.children[i];
                    if (!c) { ++i; continue; }
                    r = run_stmt(*c);
                    if (r.status == FlowStatus::Goto) {
                        // Forward or backward jump WITHIN this block:
                        // search children for a matching Label and
                        // resume there. Cleanup does NOT fire on
                        // intra-block jumps — the locals stay in
                        // scope. Cross-block jumps fall through to
                        // the cleanup-on-bail path below.
                        std::size_t target = static_cast<std::size_t>(-1);
                        for (std::size_t j = 0; j < n.children.size(); ++j) {
                            if (n.children[j]
                                && n.children[j]->kind == IrKind::Label
                                && n.children[j]->label_name == r.label_name) {
                                target = j;
                                break;
                            }
                        }
                        if (target != static_cast<std::size_t>(-1)) {
                            r = FlowResult{};
                            i = target;
                            continue;
                        }
                        break;  // propagate up, cleanup below
                    }
                    if (r.status != FlowStatus::Normal) break;
                    ++i;
                }
            } catch (PendingException& e) {
                pending = true;
                caught_exc = std::move(e);
            }
            // Scope-exit cleanup runs on EVERY exit path so RAII
            // unwinding is uniform across flow statuses (Normal,
            // Returned, Broken, Continued, Goto) AND across the
            // host-side PendingException path. Dtor calls in v1 are
            // status-neutral; we ignore their flow result and let
            // the original `r` (or the caught exception) propagate.
            // Cleanup runs dtors for each block-local. In coroutine
            // resume functions, suspend-points can `return` past
            // local VarDecls that never ran (the goto from the
            // dispatcher jumps over the materialize-init for some
            // temps). Their env slots are missing. Standard C++
            // handles this via per-state destruction tables; cpplet
            // defers that, so we skip a cleanup whose primary
            // VarRef target isn't in the current env.
            for (const auto& c : n.cleanup) {
                if (!c) continue;
                Variable* skip_var = nullptr;
                {
                    // Inspect the first VarRef the cleanup stmt
                    // references; if it isn't initialised, skip.
                    const IrNode* cur = c.get();
                    while (cur && cur->kind != IrKind::VarRef
                            && !cur->children.empty()) {
                        cur = cur->children[0].get();
                    }
                    if (cur && cur->kind == IrKind::VarRef) {
                        skip_var = cur->var_ref;
                    }
                }
                if (skip_var
                    && cur().env.find(skip_var) == cur().env.end()) {
                    continue;
                }
                run_stmt(*c);
            }
            if (pending) throw caught_exc;
            return r;
        }
        case IrKind::ExprStmt:
            if (!n.children.empty() && n.children[0]) rvalue(*n.children[0]);
            return {};
        case IrKind::Return: {
            FlowResult r;
            r.status = FlowStatus::Returned;
            if (!n.children.empty() && n.children[0]) {
                r.value = rvalue(*n.children[0]);
            }
            return r;
        }
        case IrKind::VarDecl: {
            if (!n.var_ref) fail(n, "VarDecl with null var_ref");
            // Static local — init runs exactly once per program.
            // If the slot already exists in `static_locals_`, this
            // is a re-entry on a subsequent call; skip the init.
            if (n.var_ref->is_static) {
                if (static_locals_.find(n.var_ref) != static_locals_.end()) {
                    return {};
                }
                const bool no_init = n.children.empty() || !n.children[0];
                Value v = !no_init
                    ? rvalue(*n.children[0])
                    : default_value(n.var_ref->type, this);
                if (n.var_ref->type) v.type = n.var_ref->type;
                static_locals_.emplace(
                    n.var_ref, std::make_unique<Value>(std::move(v)));
                return {};
            }
            const bool no_init = n.children.empty() || !n.children[0];
            Value v = !no_init
                ? rvalue(*n.children[0])
                : default_value(n.var_ref->type, this);
            // C10 / P2795 — `[[indeterminate]] T x;` with no initializer
            // opts out of the default zero-init. The slot is created
            // (so writes can target it via place_of) but flagged so
            // any read trips the read_value() diagnostic before the
            // poisoned payload is observed. Writes copy a fresh Value
            // in over the slot, which clears the flag.
            if (no_init && n.var_ref->is_indeterminate) {
                v.is_indeterminate = true;
            }
            // Same shape as the Assign branch: a reference-typed
            // rvalue init (e.g. `int b = static_cast<int&&>(a);` →
            // `VarDecl b (AddrOf (VarRef a))` typed `Reference(int)`)
            // landing in a non-reference slot must be dereffed so we
            // copy the value rather than the held pointer.
            if (v.type && v.type->kind == TypeKind::Reference
                && n.var_ref->type
                && n.var_ref->type->kind != TypeKind::Reference) {
                if (auto* target = std::get_if<Value*>(&v.payload);
                    target && *target) {
                    v = **target;
                }
            }
            // Pin the slot's declared type so subsequent reads
            // carry the variable's static type (signed/unsigned,
            // bit-width) rather than the init expression's type.
            // Required for shifts / comparisons that switch on
            // signedness — `unsigned int y = (signed int)x;` must
            // read back as unsigned later.
            if (n.var_ref->type) v.type = n.var_ref->type;
            cur().env[n.var_ref] = std::move(v);
            return {};
        }
        case IrKind::If: {
            if (n.children.size() < 2) fail(n, "if missing parts");
            bool cond = to_bool(rvalue(*n.children[0]));
            if (cond) return run_stmt(*n.children[1]);
            if (n.children.size() >= 3 && n.children[2]) {
                return run_stmt(*n.children[2]);
            }
            return {};
        }
        case IrKind::ContractCheck: {
            // C2 / P2900 — full semantic-aware dispatch:
            //
            //   semantic=ignore        → skip predicate evaluation.
            //   semantic=observe       → eval; on false, run handler; continue.
            //   semantic=enforce       → eval; on false, run handler; terminate.
            //   semantic=quick_enforce → eval; on false, terminate (no handler).
            //
            // `n.int_value` is the IR-side kind tag (0=pre, 1=post,
            // 2=assert); the std API uses 1/2/3.
            // `module_.contracts_semantic` is the TU-level config
            // (0=ignore, 1=observe, 2=enforce, 3=quick_enforce per
            // `ContractsSemantic` enum), mapped to P2900 enumerator
            // tags 1/2/3/4 when handed to `__cpp_contracts_invoke`.
            const int sem = module_.contracts_semantic;
            if (sem == 0 /* Ignore */) return {};
            if (n.children.empty()) return {};
            const int kind_tag = n.int_value + 1;  // 1/2/3
            // Optionally capture predicate exception for the
            // `evaluation_exception` detection mode.
            bool predicate_threw = false;
            bool ok = false;
            try {
                Value cv = rvalue(*n.children[0]);
                ok = to_bool(cv);
            } catch (...) {
                predicate_threw = true;
            }
            if (!predicate_threw && ok) return {};
            // ContractCheck failure (or predicate exception). Decide
            // whether to invoke the user-visible handler.
            const bool call_handler = (sem == 1 /*observe*/ ||
                                        sem == 2 /*enforce*/);
            const bool terminate = (sem == 2 /*enforce*/ ||
                                     sem == 3 /*quick_enforce*/);
            bool handler_called = false;
            if (call_handler) {
                Function* invoke_fn = nullptr;
                for (auto& f : module_.functions) {
                    if (f && f->name == "__cpp_contracts_invoke") {
                        invoke_fn = f.get();
                        break;
                    }
                }
                if (invoke_fn && invoke_fn->body) {
                    handler_called = true;
                    auto mk_cstr = [&](const std::string& s) -> Value* {
                        auto block = std::make_unique<std::vector<Value>>();
                        block->reserve(s.size() + 1);
                        for (unsigned char c : s) {
                            Value cell;
                            cell.payload = static_cast<std::int64_t>(c);
                            block->push_back(std::move(cell));
                        }
                        Value term;
                        term.payload = static_cast<std::int64_t>(0);
                        block->push_back(std::move(term));
                        Value* base = block->data();
                        heap_.push_back(std::move(block));
                        return base;
                    };
                    // Standard semantic enumerator tags (1/2/3/4)
                    // pulled from the four cpplet IDs.
                    const int sem_tag = (sem == 0) ? 1   // ignore
                                       : (sem == 1) ? 2  // observe
                                       : (sem == 2) ? 3  // enforce
                                                     : 4; // quick_enforce
                    const int det_tag = predicate_threw ? 2 : 1;
                    std::vector<Value> args(6);
                    args[0].payload = static_cast<std::int64_t>(kind_tag);
                    args[1].payload = static_cast<std::int64_t>(sem_tag);
                    args[2].payload = static_cast<std::int64_t>(det_tag);
                    // C2 / P2900 P12 — predicate source spelling.
                    // IR-lower side stashes it on `n.text`; empty when
                    // unavailable.
                    args[3].payload = mk_cstr(std::string(n.text));
                    // C2 / P2900 P11 — source file path.
                    args[4].payload = mk_cstr(module_.source_file_path);
                    args[5].payload = static_cast<std::int64_t>(n.start_loc.line);
                    // Wrap in try/catch so handlers that throw to
                    // terminate (the default std header does this via
                    // `std::abort` → `throw 0`) don't escape past the
                    // observe/enforce decision below.
                    try {
                        call(*invoke_fn, args);
                    } catch (...) {
                        if (terminate) throw;
                        // observe: swallow handler's abort, continue.
                    }
                    if (!terminate) return {};
                    // terminating semantic + handler returned normally
                    // (e.g. user override didn't throw): fall through
                    // to terminate path below.
                }
            }
            if (terminate) {
                if (handler_called) {
                    // User handler ran and chose not to terminate
                    // (return path, not exception). The semantic
                    // still demands termination; raise a host-side
                    // `PendingException` carrying an `int(0)` —
                    // same shape `std::abort()` raises through the
                    // tree-interp — so the top-level evaluate()
                    // catches it and reports "terminate called
                    // after throwing an instance of int" without a
                    // duplicate contract-specific diagnostic.
                    Value zero;
                    zero.type = nullptr;
                    zero.payload = static_cast<std::int64_t>(0);
                    throw PendingException{std::move(zero), nullptr};
                }
                std::string msg = "contract violation: ";
                msg += (n.int_value == 0) ? "pre"
                     : (n.int_value == 1) ? "post"
                                           : "contract_assert";
                msg += predicate_threw
                       ? " (predicate threw)"
                       : "";
                msg += " ([P2900], C++26)";
                fail(n, msg);
            }
            return {};
        }
        case IrKind::While: {
            if (n.children.size() < 2) fail(n, "while missing parts");
            while (to_bool(rvalue(*n.children[0]))) {
                FlowResult r = run_stmt(*n.children[1]);
                if (r.status == FlowStatus::Returned) return r;
                if (r.status == FlowStatus::Goto)     return r;
                if (r.status == FlowStatus::Broken)   break;
                // Continued (or Normal) — just iterate again.
            }
            return {};
        }
        case IrKind::For: {
            if (n.children.size() < 4) fail(n, "for missing parts");
            FlowResult r = run_stmt(*n.children[0]);
            if (r.status != FlowStatus::Normal) return r;
            while (to_bool(rvalue(*n.children[1]))) {
                r = run_stmt(*n.children[3]);
                if (r.status == FlowStatus::Returned) return r;
                if (r.status == FlowStatus::Goto)     return r;
                if (r.status == FlowStatus::Broken)   break;
                // Continued falls through to the step — `continue` in
                // a for-loop still runs the step before re-testing.
                // The step is normally an Expr (`++i`); when the source
                // was a comma-separated post-iter (`++i, ++j`) the
                // lowerer wraps the operands in a `Block` of
                // ExprStmts, which `rvalue` can't evaluate. Route
                // Block iters through `run_stmt` instead.
                if (n.children[2]
                    && n.children[2]->kind == IrKind::Block) {
                    run_stmt(*n.children[2]);
                } else {
                    rvalue(*n.children[2]);
                }
            }
            return {};
        }
        case IrKind::Break: {
            FlowResult r; r.status = FlowStatus::Broken; return r;
        }
        case IrKind::Continue: {
            FlowResult r; r.status = FlowStatus::Continued; return r;
        }
        case IrKind::Goto: {
            FlowResult r;
            r.status = FlowStatus::Goto;
            r.label_name = n.label_name;
            return r;
        }
        case IrKind::Label: {
            // The label itself is a marker the enclosing Block targets
            // when routing a Goto. Executing the node just runs the
            // wrapped statement, if any.
            if (!n.children.empty() && n.children[0]) {
                return run_stmt(*n.children[0]);
            }
            return {};
        }
        case IrKind::Throw: {
            // Evaluate the operand to a Value, then raise a host-side
            // PendingException so the unwinding rides the C++ stack
            // up through every interpreter eval call — each enclosing
            // Block's try/catch catches it, runs scope-exit cleanup,
            // and rethrows. Bare `throw;` rethrows the currently-
            // active exception (the one whose handler we're inside).
            if (n.children.empty() || !n.children[0]) {
                if (active_exceptions_.empty()) {
                    fail(n, "`throw;` outside an active exception handler");
                }
                throw active_exceptions_.back();
            }
            Value v = rvalue(*n.children[0]);
            TypePtr t = n.children[0]->type;
            throw PendingException{std::move(v), t};
        }
        case IrKind::Try: {
            // Children: [body, handler_1, handler_2, …]. Wrap the body
            // eval in a host-side try/catch; on caught throw, walk
            // handlers in declaration order and dispatch to the first
            // whose declared type matches the thrown object.
            if (n.children.empty() || !n.children[0]) return {};
            FlowResult r;
            bool caught = false;
            PendingException exc;
            try {
                r = run_stmt(*n.children[0]);
            } catch (PendingException& e) {
                caught = true;
                exc = std::move(e);
            }
            if (!caught) return r;
            for (std::size_t i = 1; i < n.children.size(); ++i) {
                const IrNode* cc = n.children[i].get();
                if (!cc || cc->kind != IrKind::Catch) continue;
                if (!catch_matches(exc, *cc)) continue;
                // Bind the handler param. Reference-typed handlers
                // (`catch (T& e)` / `catch (const T& e)`) point at a
                // stable storage cell in `exception_storage_`; non-
                // reference handlers (`catch (T e)`) get a by-value
                // copy directly into the env slot. The reference path
                // makes mutation through `e` observable via the param
                // for the duration of the handler, matching the
                // standard's "the handler is entered with the
                // exception object as the operand".
                bool by_ref = (cc->var_ref && cc->var_ref->type
                               && cc->var_ref->type->kind
                                  == TypeKind::Reference);
                bool storage_pushed = false;
                if (cc->var_ref) {
                    if (by_ref) {
                        // Reference handlers see the full thrown
                        // object — runtime FieldAccess translation
                        // already maps base-class member lookups to
                        // the right slot in the derived layout.
                        auto cell = std::make_unique<Value>(exc.thrown);
                        Value ref_val;
                        ref_val.type = cc->var_ref->type;
                        ref_val.payload = cell.get();
                        cur().env[cc->var_ref] = std::move(ref_val);
                        exception_storage_.push_back(std::move(cell));
                        storage_pushed = true;
                    } else {
                        // By-value handler: slice the thrown object
                        // when its dynamic type is a proper descendant
                        // of the handler's static type. Walk the
                        // base-subobject path through `find_subobject_
                        // path_in` and copy that subobject as the
                        // env entry — [class.derived]/4 + [except.
                        // handle]/15 semantics.
                        Value sliced = exc.thrown;
                        Class* derived = (exc.thrown_type
                            && exc.thrown_type->kind == TypeKind::Struct)
                                ? exc.thrown_type->class_def : nullptr;
                        Class* base = cc->class_ref;
                        if (derived && base && derived != base) {
                            std::vector<std::size_t> path;
                            if (find_subobject_path_in(derived, base, path)) {
                                Value* cursor = &sliced;
                                bool ok = true;
                                for (std::size_t idx : path) {
                                    auto* fields = std::get_if<ValueList>(
                                        &cursor->payload);
                                    if (!fields || idx >= fields->size()) {
                                        ok = false; break;
                                    }
                                    cursor = &(*fields)[idx];
                                }
                                // Copy out to a temp first — `cursor`
                                // points INTO `sliced`, and a direct
                                // `sliced = *cursor` would self-assign
                                // the variant while the source still
                                // lives inside the destination.
                                if (ok) {
                                    Value sub_copy = *cursor;
                                    sliced = std::move(sub_copy);
                                }
                            }
                        }
                        cur().env[cc->var_ref] = std::move(sliced);
                    }
                }
                // Mark this throw as the active exception while the
                // handler runs so a bare `throw;` inside the body
                // (or in any function it calls) rethrows the same
                // object. Pop on every exit path — normal completion
                // and re-throws both pass through here.
                active_exceptions_.push_back(exc);
                FlowResult hr;
                try {
                    if (!cc->children.empty() && cc->children[0]) {
                        hr = run_stmt(*cc->children[0]);
                    }
                } catch (...) {
                    active_exceptions_.pop_back();
                    if (storage_pushed) exception_storage_.pop_back();
                    throw;
                }
                active_exceptions_.pop_back();
                if (storage_pushed) exception_storage_.pop_back();
                return hr;
            }
            // No handler matched — rethrow the same PendingException
            // so an outer Try / function frame / top-level terminate
            // catches it.
            throw exc;
        }
        case IrKind::Catch:
            // Catch nodes are dispatched from IrKind::Try; reaching
            // them directly means the IR is malformed.
            fail(n, "IrKind::Catch evaluated outside enclosing Try");
        case IrKind::Placeholder:
            fail(n, std::string("placeholder hit in statement: ")
                      + std::string(n.placeholder_reason));
        default:
            fail(n, "unsupported statement kind in evaluator");
    }
}

Value eval_field_init(Interpreter* interp, const IrNode& init) {
    if (!interp) {
        Value v;
        v.type = init.type;
        return v;
    }
    return interp->eval_standalone(init);
}

}  // namespace

void TreeInterpBackend::compile_module(const Module& m) {
    module_ = &m;
}

// Render an IR type for diagnostics in a C++-source-like form:
// `int`, `unsigned long`, `Foo`, `Foo*`, `const Foo&` (we drop cv
// since the IR doesn't carry it), etc. Used by the uncaught-throw
// message so the user sees `throwing an instance of int` rather
// than the S-expression `(Int 32 signed)` that `dump_type` produces.
std::string render_type(const Type& t) {
    switch (t.kind) {
        case TypeKind::Void:  return "void";
        case TypeKind::Bool:  return "bool";
        case TypeKind::Int: {
            std::string base;
            switch (t.int_.bits) {
                case 8:  base = "char"; break;
                case 16: base = "short"; break;
                case 32: base = "int"; break;
                case 64: base = "long long"; break;
                default: base = "int" + std::to_string(t.int_.bits); break;
            }
            if (!t.int_.sgn && t.int_.bits != 8) return "unsigned " + base;
            return base;
        }
        case TypeKind::Float:
            return t.float_.bits == 64 ? "double" : "float";
        case TypeKind::Pointer:
            return (t.pointee ? render_type(*t.pointee) : std::string("?"))
                   + "*";
        case TypeKind::Reference:
            return (t.pointee ? render_type(*t.pointee) : std::string("?"))
                   + "&";
        case TypeKind::Array:
            return (t.array.elem ? render_type(*t.array.elem) : std::string("?"))
                   + "[" + std::to_string(t.array.size) + "]";
        case TypeKind::Struct:
            return t.class_def ? std::string(t.class_def->name) : "<struct>";
        case TypeKind::Function:
            return "<function>";
    }
    return "?";
}

Value TreeInterpBackend::evaluate(const Function& fn,
                                   const std::vector<Value>& args) {
    if (!module_) {
        throw std::runtime_error("tree-interp: compile_module not called");
    }
    Interpreter interp(*module_, symbols_);
    try {
        return interp.call(fn, args);
    } catch (const TerminateRequested&) {
        // C2 / P2900 P9 — silent termination. The `__cpplet_terminate`
        // intrinsic raises this after the contract handler has
        // already printed; surface as a generic runtime_error with
        // empty `what()` so the driver's catch sees a non-zero exit
        // without printing a duplicate diagnostic.
        throw std::runtime_error("");
    } catch (const NoexceptViolation& e) {
        std::string what = "terminate called: noexcept function '";
        what += e.fn_name;
        what += "' threw an instance of '";
        what += e.thrown_type ? render_type(*e.thrown_type) : "<unknown>";
        what += "'";
        throw std::runtime_error("tree-interp: " + what);
    } catch (const PendingException& e) {
        // Uncaught throw escaped the entry function. Wrap as a host
        // diagnostic so the compiler-side `catch (std::exception&)`
        // surfaces "terminate called after throwing an instance of …"
        // and the process exits non-zero.
        std::string what = "terminate called after throwing an instance of '";
        what += e.thrown_type ? render_type(*e.thrown_type) : "<unknown>";
        what += "'";
        throw std::runtime_error("tree-interp: " + what);
    }
}

Value TreeInterpBackend::evaluate_expr(const IrNode& expr) {
    if (!module_) {
        throw std::runtime_error("tree-interp: compile_module not called");
    }
    Interpreter interp(*module_, symbols_);
    try {
        return interp.eval_standalone(expr);
    } catch (const NoexceptViolation& e) {
        // Same surfacing as the entry-call path — a NoexceptViolation
        // raised during constexpr eval (`static_assert(noexcept_fn())`)
        // must not escape into the host runtime as an uncaught
        // exception (which terminates the cpplet driver itself).
        std::string what = "terminate called: noexcept function '";
        what += e.fn_name;
        what += "' threw an instance of '";
        what += e.thrown_type ? render_type(*e.thrown_type) : "<unknown>";
        what += "' during constexpr evaluation";
        throw std::runtime_error("tree-interp: " + what);
    } catch (const PendingException&) {
        throw std::runtime_error(
            "tree-interp: uncaught throw in constexpr evaluation");
    }
}

// C14 / P2741 — evaluate a message expression and decode the
// resulting `std::basic_string` Value into a byte string before the
// Interpreter (and its heap pool) goes out of scope. Recognises the
// canonical `basic_string` layout: a Struct whose fields include
// `_data` (Value* aimed at a contiguous block of char cells) and
// `_size` (int64). Anything else returns nullopt — the caller falls
// back to a bare `static_assert failed` diagnostic.
std::optional<std::string>
TreeInterpBackend::evaluate_to_string(const IrNode& expr) {
    if (!module_) return std::nullopt;
    Interpreter interp(*module_, symbols_);
    Value v;
    try {
        v = interp.eval_standalone(expr);
    } catch (...) {
        return std::nullopt;
    }
    if (!v.type || v.type->kind != TypeKind::Struct) return std::nullopt;
    Class* c = v.type->class_def;
    if (!c) return std::nullopt;
    auto* fields = std::get_if<ValueList>(&v.payload);
    if (!fields) return std::nullopt;
    std::size_t data_idx = c->fields.size();
    std::size_t size_idx = c->fields.size();
    for (std::size_t i = 0; i < c->fields.size(); ++i) {
        if (c->fields[i].name == "_data") data_idx = i;
        else if (c->fields[i].name == "_size") size_idx = i;
    }
    if (data_idx >= fields->size() || size_idx >= fields->size()) {
        return std::nullopt;
    }
    auto* data_ptr = std::get_if<Value*>(&(*fields)[data_idx].payload);
    auto* size_int = std::get_if<std::int64_t>(&(*fields)[size_idx].payload);
    if (!data_ptr || !*data_ptr || !size_int || *size_int < 0) {
        return std::nullopt;
    }
    std::string out;
    out.reserve(static_cast<std::size_t>(*size_int));
    Value* p = *data_ptr;
    for (std::int64_t i = 0; i < *size_int; ++i) {
        auto* ch = std::get_if<std::int64_t>(&p[i].payload);
        if (!ch) return std::nullopt;
        out.push_back(static_cast<char>(*ch & 0xff));
    }
    return out;
}

}  // namespace ir
