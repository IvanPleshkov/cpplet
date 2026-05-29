#include "backends/stack_interp/stack_interp.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include "backends/interp_ops.h"
#include "ir/dump.h"

namespace ir {
namespace {

[[noreturn]] void boom(const std::string& m) {
    throw std::runtime_error("stack-interp: " + m);
}

// Most-derived override of `name` visible in `cls` — own methods first,
// then any inherited match. Used by virtual dispatch when the vtable
// slot guard doesn't resolve (multi-inheritance slot divergence).
Function* dynamic_method_lookup(Class* cls, std::string_view name) {
    if (!cls) return nullptr;
    for (Function* m : cls->methods)
        if (m && m->owning_class == cls && m->name == name) return m;
    for (Function* m : cls->methods)
        if (m && m->name == name) return m;
    return nullptr;
}

// Host-side exception object: unwinding rides the C++ stack (statements
// are recursive in this slice), so a `throw` raises one of these and each
// enclosing Block catches it to run scope-exit cleanup, then rethrows.
// Explicit CEK unwinding is deferred to Phase 3.
struct PendingException { Value thrown; TypePtr thrown_type; };

// [except.spec]/9: an exception escaping a `noexcept` function calls
// terminate. Raised by run_function and surfaced at the top level.
struct NoexceptViolation { std::string fn_name; TypePtr thrown_type; };

// C2 / P2900 P9 — silent program termination raised by the
// `__cpplet_terminate` intrinsic (the contracts default handler calls
// it after printing). Surfaced as a non-zero exit at the top level.
struct TerminateRequested {};

bool is_base_of(const Class* base, const Class* derived) {
    if (!base || !derived) return false;
    if (base == derived) return true;
    for (Class* b : derived->bases)
        if (b && is_base_of(base, b)) return true;
    return false;
}

bool is_vbase_slot_runtime(Class* cls, std::size_t i) {
    if (!cls || i >= cls->field_origin.size()) return false;
    Class* origin = cls->field_origin[i];
    if (!origin || origin == cls) return false;
    for (Class* v : cls->virtual_subobjects) if (v == origin) return true;
    return false;
}

// Path (slot indices) from `cls`'s complete layout down to a unique
// `target` base subobject. Ambiguous/absent → false. Used to slice a
// thrown derived object into a by-value base handler.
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
            auto pp = p; pp.push_back(i);
            if (sub == target) hits.push_back(std::move(pp));
            else self(self, sub, true, std::move(pp));
        }
    };
    walk(walk, cls, false, {});
    if (hits.size() != 1) return false;
    out = std::move(hits.front());
    return true;
}

// Path to a field NAME in `cls`'s complete layout (own fields first,
// then recurse into base subobjects). Ambiguous/absent → false. Used to
// translate a static-class FieldAccess into the dynamic layout.
bool find_field_path_in(Class* cls, std::string_view name,
                        std::vector<std::size_t>& out) {
    out.clear();
    if (!cls) return false;
    std::vector<std::vector<std::size_t>> hits;
    auto walk = [&](auto& self, Class* c, bool subobj,
                    std::vector<std::size_t> p) -> void {
        if (!c) return;
        const std::size_t before = hits.size();
        for (std::size_t i = 0; i < c->fields.size(); ++i)
            if (c->field_origin[i] == c && c->fields[i].name == name) {
                auto pp = p; pp.push_back(i); hits.push_back(std::move(pp));
            }
        if (hits.size() > before) return;
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            if (c->field_origin[i] == c) continue;
            if (subobj && is_vbase_slot_runtime(c, i)) continue;
            auto pp = p; pp.push_back(i);
            self(self, c->field_origin[i], true, std::move(pp));
        }
    };
    walk(walk, cls, false, {});
    if (hits.size() != 1) return false;
    out = std::move(hits.front());
    return true;
}

// Does a `catch` handler match the thrown object? `catch(...)` (null
// type) always matches; exact canonical type; or base-of-derived (incl.
// pointer-to-base).
bool catch_matches(const PendingException& exc, const IrNode& handler) {
    if (!handler.type) return true;
    if (!exc.thrown_type) return false;
    if (handler.type == exc.thrown_type) return true;
    if (handler.class_ref) {
        if (exc.thrown_type->kind == TypeKind::Struct
            && is_base_of(handler.class_ref, exc.thrown_type->class_def))
            return true;
        if (handler.type->kind == TypeKind::Pointer
            && exc.thrown_type->kind == TypeKind::Pointer
            && exc.thrown_type->pointee
            && exc.thrown_type->pointee->kind == TypeKind::Struct
            && is_base_of(handler.class_ref,
                          exc.thrown_type->pointee->class_def))
            return true;
    }
    return false;
}

// Lvalue = a pointer to a live Value cell (env slot, etc.).
struct Place { Value* slot = nullptr; };

struct SFrame {
    std::unordered_map<const Variable*, Value> env;
};

enum class Flow { Normal, Returned, Broke, Continued, Goto };

// One entry on the explicit control stack: either descend into a node
// (EvalRV / EvalPlace) or a reified continuation that consumes the
// value/place register. SLICE 1 covers expressions only.
struct Step {
    enum Kind {
        EvalRV, EvalPlace,
        KConvert, KLToR, KBinRhs, KBinCombine, KAndRhs, KAndFin, KOrRhs,
        KOrFin, KUnaryVal, KIncDec, KAssignDest, KAssignStore, KTernary,
        KCallArg, KAddrOf, KDeref,
    } kind;
    const IrNode* node = nullptr;   // EvalRV/EvalPlace target, or kont's pending node
    Value held;                     // held value (binop lhs, etc.)
    Place place;                    // held place (assign dest)
    TypePtr type;                   // KConvert target / result type
    BinOp binop{};
    UnOp unop{};
    std::size_t idx = 0;            // call arg index
    std::vector<Value> args;        // call arg accumulator
    const Function* callee = nullptr;
    const IrNode* else_node = nullptr;  // KTernary else branch
    bool bitcast = false;           // KConvert: __builtin_bit_cast marker

    static Step ev(const IrNode* n) { Step s; s.kind = EvalRV; s.node = n; return s; }
    static Step evp(const IrNode* n) { Step s; s.kind = EvalPlace; s.node = n; return s; }
};

class Machine {
public:
    Machine(const Module* m, const SymbolTable* st) : module_(m), symbols_(st) {
        (void)symbols_; (void)module_;
    }

    // Bodyless `__cpplet_*` stubs are intercepted by name (registered by
    // lower.cpp). Returns true + fills `out` when handled. Mirrors
    // tree-interp's `call()` prologue. NOTE: the coroutine `resume`'s
    // unhandled-exception catch is omitted until the Try/Throw slice
    // lands (no host exceptions flow through this backend yet).
    bool try_intrinsic(const Function& fn, const std::vector<Value>& args,
                       Value& out) {
        const std::string_view nm = fn.name;
        if (nm == "__cpplet_terminate") throw TerminateRequested{};
        if (nm == "__cpplet_set_current_frame") {
            Value* fp = (!args.empty()
                         && std::holds_alternative<Value*>(args[0].payload))
                            ? std::get<Value*>(args[0].payload) : nullptr;
            coro_current_frame_.push_back(fp);
            out = Value{}; return true;
        }
        if (nm == "__cpplet_current_frame") {
            out = Value{};
            out.payload = coro_current_frame_.empty()
                              ? nullptr : coro_current_frame_.back();
            return true;
        }
        if (nm == "__cpplet_coro_done") {
            bool done = false;
            if (!args.empty()
                && std::holds_alternative<Value*>(args[0].payload)) {
                Value* fp = std::get<Value*>(args[0].payload);
                if (fp && std::holds_alternative<ValueList>(fp->payload)) {
                    const auto& f = std::get<ValueList>(fp->payload);
                    if (!f.empty()
                        && std::holds_alternative<std::int64_t>(f[0].payload))
                        done = std::get<std::int64_t>(f[0].payload) == -1;
                }
            }
            out = Value{}; out.payload = done; return true;
        }
        if (nm == "__cpplet_coro_destroy") {
            if (!args.empty()
                && std::holds_alternative<Value*>(args[0].payload)) {
                Value* fp = std::get<Value*>(args[0].payload);
                if (fp && std::holds_alternative<ValueList>(fp->payload)) {
                    auto& f = std::get<ValueList>(fp->payload);
                    if (!f.empty()) f[0].payload = static_cast<std::int64_t>(-1);
                }
            }
            out = Value{}; return true;
        }
        if (nm == "__cpplet_coro_resume") {
            out = Value{};
            if (args.empty()
                || !std::holds_alternative<Value*>(args[0].payload))
                return true;
            Value* fp = std::get<Value*>(args[0].payload);
            if (!fp || !fp->type || fp->type->kind != TypeKind::Struct
                || !fp->type->class_def)
                return true;
            if (std::holds_alternative<ValueList>(fp->payload)) {
                const auto& f = std::get<ValueList>(fp->payload);
                if (!f.empty()
                    && std::holds_alternative<std::int64_t>(f[0].payload)
                    && std::get<std::int64_t>(f[0].payload) == -1)
                    return true;   // already done/destroyed
            }
            std::string_view cls_name = fp->type->class_def->name;
            const std::string_view prefix = "__CoroFrame_";
            if (cls_name.size() < prefix.size()
                || cls_name.substr(0, prefix.size()) != prefix)
                return true;
            std::string resume_name = "__";
            resume_name.append(cls_name.substr(prefix.size()));
            resume_name.append("_resume");
            const Function* resume_fn = nullptr;
            if (module_)
                for (auto& f : module_->functions)
                    if (f && f->name == resume_name) { resume_fn = f.get(); break; }
            if (!resume_fn || !resume_fn->body) return true;
            Value arg; arg.payload = fp;
            try {
                out = run_function(*resume_fn, {std::move(arg)});
            } catch (PendingException& e) {
                // Standard's implicit `catch (...) { promise.
                // unhandled_exception(); }` around the coroutine body.
                Class* frame_cls = fp->type->class_def;
                std::size_t pf = static_cast<std::size_t>(-1);
                for (std::size_t i = 0; i < frame_cls->fields.size(); ++i)
                    if (frame_cls->fields[i].name == "promise") { pf = i; break; }
                if (pf == static_cast<std::size_t>(-1)) throw;
                const auto& pft = frame_cls->fields[pf].type;
                if (!pft || pft->kind != TypeKind::Struct || !pft->class_def)
                    throw;
                Function* ueh = nullptr;
                for (Function* m : pft->class_def->methods)
                    if (m && m->name == "unhandled_exception"
                        && m->owning_class == pft->class_def) { ueh = m; break; }
                if (!ueh || !ueh->body) throw;
                auto& fields = std::get<ValueList>(fp->payload);
                Value this_arg; this_arg.payload = &fields[pf];
                (void)e;   // promise decides whether to absorb or rethrow
                run_function(*ueh, {std::move(this_arg)});
                if (!fields.empty())
                    fields[0].payload = static_cast<std::int64_t>(-1);
                out = Value{};
            }
            return true;
        }
        if (nm == "__cpplet_write_stdout" || nm == "__cpplet_write_stderr") {
            if (args.size() >= 2
                && std::holds_alternative<Value*>(args[0].payload)) {
                Value* base = std::get<Value*>(args[0].payload);
                std::int64_t count = to_int(args[1]);
                if (base && count > 0) {
                    std::string buf;
                    buf.reserve(static_cast<std::size_t>(count));
                    for (std::int64_t k = 0; k < count; ++k)
                        buf.push_back(static_cast<char>(to_int(base[k]) & 0xFF));
                    std::FILE* dest = (nm == "__cpplet_write_stderr")
                                          ? stderr : stdout;
                    std::fwrite(buf.data(), 1, buf.size(), dest);
                    std::fflush(dest);
                }
            }
            out = Value{}; return true;
        }
        if (nm == "__cpplet_read_stdin_byte") {
            out = Value{};
            out.payload = static_cast<std::int64_t>(std::fgetc(stdin));
            return true;
        }
        return false;
    }

    Value run_function(const Function& fn, const std::vector<Value>& args,
                       bool ctor_is_most_derived = true) {
        if (Value out; try_intrinsic(fn, args, out)) return out;
        if (!fn.body) {
            // C++26 reflection — a bodyless consteval `std::meta` predicate
            // (info that escaped the AST fold path) dispatches at runtime.
            if (symbols_) {
                Value out;
                if (try_dispatch_meta(fn, args, *symbols_, out)) return out;
            }
            boom("function '" + std::string(fn.name) + "' has no body");
        }
        frames_.push_back({});
        SFrame& f = frames_.back();
        for (std::size_t i = 0; i < fn.params.size(); ++i) {
            const Variable* p = fn.params[i].get();
            Value val = (i < args.size()) ? args[i] : default_value(p->type);
            if (p->type) val.type = p->type;
            f.env[p] = std::move(val);
        }
        // Ctor `__most_derived` flag — the virtual-base init block reads it
        // via VarRef and skips vbase init when false ([class.base.init]/13).
        if (fn.most_derived_local) {
            Value md; md.type = fn.most_derived_local->type;
            md.payload = ctor_is_most_derived;
            f.env[fn.most_derived_local] = std::move(md);
        }
        Value ret;
        // Exception-safe: a `throw` unwinds via a host exception, so pop
        // the frame on every exit path (normal or exceptional).
        try {
            exec(*fn.body, ret);
        } catch (PendingException& e) {
            frames_.pop_back();
            // [except.spec]/9 — escaping a noexcept function terminates.
            if (fn.is_noexcept)
                throw NoexceptViolation{std::string(fn.name), e.thrown_type};
            throw;
        } catch (...) {
            frames_.pop_back();
            throw;
        }
        frames_.pop_back();
        return ret;
    }

private:
    std::vector<SFrame> frames_;
    std::vector<PendingException> active_exceptions_;
    std::vector<std::unique_ptr<Value>> exception_storage_;
    // Stable-address cells (unique_ptr) so `&global` stays valid.
    std::unordered_map<const GlobalVar*, std::unique_ptr<Value>> globals_;
    // Heap: each `new` block is a contiguous vector<Value> kept behind a
    // unique_ptr so `data()` (and pointer arithmetic over it) stays valid
    // across further allocations. `heap_array_count_` records `new T[N]`
    // extents so `delete[]` knows how many dtors to run. (V1 leaks on
    // delete, like tree-interp.) This is shared state for the eventual
    // concurrency model — single-threaded for now.
    std::vector<std::unique_ptr<std::vector<Value>>> heap_;
    std::unordered_map<Value*, std::size_t> heap_array_count_;
    // String literals: materialised once per IR node into a contiguous
    // char-cell block (one code unit per cell + a null terminator),
    // cached by node so repeated evals yield the same pointer.
    std::vector<std::unique_ptr<std::vector<Value>>> string_pool_;
    std::unordered_map<const IrNode*, Value*> string_pool_index_;
    // Coroutine: a synth'd `__cpplet_set_current_frame(__frame)` pushes
    // the active frame pointer; `from_promise` / `current_frame` read it.
    std::vector<Value*> coro_current_frame_;
    // Target label carried while a `Flow::Goto` propagates up to the
    // enclosing Block that owns the matching Label.
    std::string_view pending_goto_;

    // Lazily materialise a global on first access (eager init would fail
    // the whole program on any one unsupported global's init, even ones
    // never touched). The default cell is inserted BEFORE evaluating the
    // init so a self-referential init reads a default (matches tree).
    // The init runs in a fresh empty frame (no enclosing locals visible).
    Value* global_slot(const GlobalVar* g) {
        auto it = globals_.find(g);
        if (it != globals_.end()) return it->second.get();
        auto [pos, _] = globals_.emplace(
            g, std::make_unique<Value>(default_value(g ? g->type : nullptr)));
        Value* cell = pos->second.get();
        if (g && g->init) {
            frames_.push_back({});
            Value v;
            try { v = eval(*g->init); }
            catch (...) { frames_.pop_back(); throw; }
            frames_.pop_back();
            if (v.type) cell->type = v.type;
            cell->payload = std::move(v.payload);
        }
        return cell;
    }

    Value* var_slot(const Variable* v) {
        auto& env = frames_.back().env;
        auto it = env.find(v);
        if (it == env.end()) boom("use of unbound variable");
        return &it->second;
    }

    // Canonical "default" Value for a type — scalars zero/null, structs
    // and arrays recurse into a flat `ValueList` so `T x;` materialises a
    // value of the right shape. Own struct fields honour their lowered
    // default member initializer; base subobjects build the origin
    // class's complete layout (mirrors tree-interp's default_value).
    Value default_value(TypePtr t) {
        Value v; v.type = t;
        if (!t) { v.payload = std::int64_t{0}; return v; }
        switch (t->kind) {
            case TypeKind::Bool:  v.payload = false; return v;
            case TypeKind::Float: v.payload = 0.0;   return v;
            case TypeKind::Pointer:
                if (t->pointee && t->pointee->kind == TypeKind::Function)
                    v.payload = static_cast<Function*>(nullptr);
                else
                    v.payload = static_cast<Value*>(nullptr);
                return v;
            case TypeKind::Reference:
                v.payload = static_cast<Value*>(nullptr); return v;
            case TypeKind::Struct:
                v.payload = build_struct_fields(t->class_def); return v;
            case TypeKind::Array: {
                ValueList elems;
                elems.reserve(t->array.size);
                for (std::uint32_t i = 0; i < t->array.size; ++i)
                    elems.push_back(default_value(t->array.elem));
                v.payload = std::move(elems); return v;
            }
            default: v.payload = std::int64_t{0}; return v;
        }
    }

    ValueList build_struct_fields(Class* c) {
        ValueList fields;
        if (!c) return fields;
        fields.reserve(c->fields.size());
        for (std::size_t i = 0; i < c->fields.size(); ++i) {
            const bool own = (i < c->field_origin.size()
                              && c->field_origin[i] == c);
            if (own && i < c->field_init_ir.size() && c->field_init_ir[i]) {
                // Default member initializer — evaluate in a fresh frame
                // (an init that needs `this`/siblings will fail → UNSUP).
                frames_.push_back({});
                Value fv;
                try { fv = eval(*c->field_init_ir[i]); }
                catch (...) { frames_.pop_back(); throw; }
                frames_.pop_back();
                if (c->fields[i].type) fv.type = c->fields[i].type;
                fields.push_back(std::move(fv));
            } else if (own) {
                fields.push_back(default_value(c->fields[i].type));
            } else {
                // Base subobject: build the origin class's full layout.
                Value sv; sv.type = c->fields[i].type;
                sv.payload = build_struct_fields(
                    i < c->field_origin.size() ? c->field_origin[i] : nullptr);
                fields.push_back(std::move(sv));
            }
        }
        return fields;
    }

    // Class-typed prvalue. Three shapes (mirrors tree-interp):
    //  - ctor-init (class_ref+callee+var_ref): materialise a temp,
    //    default-init, run the ctor with `&temp` as `this`, yield it.
    //  - array brace-init (class_ref null, Array type): element rvalues
    //    with trailing default-init.
    //  - aggregate brace-init (class_ref set): own fields from children
    //    (default-member-init / zero fallback), base subobjects default.
    Value eval_construct(const IrNode& n) {
        if (n.class_ref && n.callee && n.var_ref) {
            Value init = default_value(n.type);
            auto [it, _] = frames_.back().env.insert_or_assign(
                n.var_ref, std::move(init));
            Value* slot = &it->second;
            std::vector<Value> args;
            args.reserve(1 + n.children.size());
            Value this_v; this_v.type = n.type; this_v.payload = slot;
            args.push_back(std::move(this_v));
            for (const auto& c : n.children)
                if (c) args.push_back(eval(*c));
            run_function(*n.callee, args);
            return *slot;
        }
        Value v; v.type = n.type;
        ValueList fields;
        Class* cls = n.class_ref;
        if (!cls) {
            if (n.type && n.type->kind == TypeKind::Array) {
                const std::size_t extent =
                    static_cast<std::size_t>(n.type->array.size);
                fields.reserve(extent);
                for (std::size_t i = 0; i < extent; ++i) {
                    if (i < n.children.size() && n.children[i])
                        fields.push_back(eval(*n.children[i]));
                    else
                        fields.push_back(default_value(n.type->array.elem));
                }
                v.payload = std::move(fields);
                return v;
            }
            boom("Construct missing class_ref");
        }
        fields.reserve(cls->fields.size());
        std::size_t own_pos = 0;
        for (std::size_t i = 0; i < cls->fields.size(); ++i) {
            const bool is_own = (i < cls->field_origin.size())
                                && cls->field_origin[i] == cls;
            if (is_own) {
                if (own_pos < n.children.size() && n.children[own_pos]) {
                    fields.push_back(eval(*n.children[own_pos]));
                } else if (i < cls->field_init_ir.size()
                           && cls->field_init_ir[i]) {
                    frames_.push_back({});
                    Value fv;
                    try { fv = eval(*cls->field_init_ir[i]); }
                    catch (...) { frames_.pop_back(); throw; }
                    frames_.pop_back();
                    if (cls->fields[i].type) fv.type = cls->fields[i].type;
                    fields.push_back(std::move(fv));
                } else {
                    fields.push_back(default_value(cls->fields[i].type));
                }
                ++own_pos;
            } else {
                Value sv; sv.type = cls->fields[i].type;
                sv.payload = build_struct_fields(
                    i < cls->field_origin.size() ? cls->field_origin[i]
                                                  : nullptr);
                fields.push_back(std::move(sv));
            }
        }
        v.payload = std::move(fields);
        return v;
    }

    // try { body } catch (...) { ... } — run the body; on a caught
    // PendingException, dispatch to the first matching handler. Reference
    // handlers see the full thrown object via a stable storage cell;
    // by-value handlers slice to the caught base subobject. The active
    // exception is pushed for the handler's duration so a bare `throw;`
    // rethrows it. Unmatched → rethrow to an outer Try / frame.
    Flow exec_try(const IrNode& n, Value& ret) {
        if (n.children.empty() || !n.children[0]) return Flow::Normal;
        Flow r = Flow::Normal;
        bool caught = false;
        PendingException exc;
        try {
            r = exec(*n.children[0], ret);
        } catch (PendingException& e) {
            caught = true; exc = std::move(e);
        }
        if (!caught) return r;
        for (std::size_t i = 1; i < n.children.size(); ++i) {
            const IrNode* cc = n.children[i].get();
            if (!cc || cc->kind != IrKind::Catch) continue;
            if (!catch_matches(exc, *cc)) continue;
            const bool by_ref = (cc->var_ref && cc->var_ref->type
                                 && cc->var_ref->type->kind == TypeKind::Reference);
            bool storage_pushed = false;
            if (cc->var_ref) {
                if (by_ref) {
                    auto cell = std::make_unique<Value>(exc.thrown);
                    Value ref_val; ref_val.type = cc->var_ref->type;
                    ref_val.payload = cell.get();
                    frames_.back().env[cc->var_ref] = std::move(ref_val);
                    exception_storage_.push_back(std::move(cell));
                    storage_pushed = true;
                } else {
                    // By-value: slice the thrown object to the handler's
                    // base subobject when the dynamic type is a descendant.
                    Value sliced = exc.thrown;
                    Class* derived = (exc.thrown_type
                        && exc.thrown_type->kind == TypeKind::Struct)
                            ? exc.thrown_type->class_def : nullptr;
                    Class* base = cc->class_ref;
                    if (derived && base && derived != base) {
                        std::vector<std::size_t> path;
                        if (find_subobject_path_in(derived, base, path)) {
                            Value* cursor = &sliced; bool ok = true;
                            for (std::size_t idx : path) {
                                auto* f = std::get_if<ValueList>(&cursor->payload);
                                if (!f || idx >= f->size()) { ok = false; break; }
                                cursor = &(*f)[idx];
                            }
                            if (ok) { Value sub = *cursor; sliced = std::move(sub); }
                        }
                    }
                    frames_.back().env[cc->var_ref] = std::move(sliced);
                }
            }
            active_exceptions_.push_back(exc);
            Flow hr = Flow::Normal;
            try {
                if (!cc->children.empty() && cc->children[0])
                    hr = exec(*cc->children[0], ret);
            } catch (...) {
                active_exceptions_.pop_back();
                if (storage_pushed) exception_storage_.pop_back();
                throw;
            }
            active_exceptions_.pop_back();
            if (storage_pushed) exception_storage_.pop_back();
            return hr;
        }
        throw exc;   // no handler matched — propagate
    }

    // C2 / P2900 contract check. Semantic from `module_->contracts_semantic`
    // (0 ignore / 1 observe / 2 enforce / 3 quick_enforce). On a false (or
    // throwing) predicate: optionally call `__cpp_contracts_invoke`, then
    // terminate for enforce/quick_enforce.
    Flow exec_contract_check(const IrNode& n) {
        const int sem = module_ ? module_->contracts_semantic : 2;
        if (sem == 0) return Flow::Normal;          // ignore
        if (n.children.empty()) return Flow::Normal;
        const int kind_tag = n.int_value + 1;
        bool predicate_threw = false, ok = false;
        try { ok = to_bool(eval(*n.children[0])); }
        catch (PendingException&) { predicate_threw = true; }
        if (!predicate_threw && ok) return Flow::Normal;
        const bool call_handler = (sem == 1 || sem == 2);
        const bool terminate = (sem == 2 || sem == 3);
        bool handler_called = false;
        if (call_handler && module_) {
            Function* invoke_fn = nullptr;
            for (auto& f : module_->functions)
                if (f && f->name == "__cpp_contracts_invoke") {
                    invoke_fn = f.get(); break;
                }
            if (invoke_fn && invoke_fn->body) {
                handler_called = true;
                auto mk_cstr = [&](const std::string& s) -> Value* {
                    auto block = std::make_unique<std::vector<Value>>();
                    block->reserve(s.size() + 1);
                    for (unsigned char c : s) {
                        Value cell; cell.payload = static_cast<std::int64_t>(c);
                        block->push_back(std::move(cell));
                    }
                    Value term; term.payload = std::int64_t{0};
                    block->push_back(std::move(term));
                    Value* base = block->data();
                    heap_.push_back(std::move(block));
                    return base;
                };
                const int sem_tag = (sem == 1) ? 2 : (sem == 2) ? 3 : 4;
                const int det_tag = predicate_threw ? 2 : 1;
                std::vector<Value> args(6);
                args[0].payload = static_cast<std::int64_t>(kind_tag);
                args[1].payload = static_cast<std::int64_t>(sem_tag);
                args[2].payload = static_cast<std::int64_t>(det_tag);
                args[3].payload = mk_cstr(std::string(n.text));
                args[4].payload = mk_cstr(module_->source_file_path);
                args[5].payload = static_cast<std::int64_t>(n.start_loc.line);
                try { run_function(*invoke_fn, args); }
                catch (...) { if (terminate) throw; }
                if (!terminate) return Flow::Normal;
            }
        }
        if (terminate) {
            if (handler_called) {
                Value zero; zero.payload = std::int64_t{0};
                throw PendingException{std::move(zero), nullptr};
            }
            std::string msg = "contract violation: ";
            msg += (n.int_value == 0) ? "pre"
                 : (n.int_value == 1) ? "post" : "contract_assert";
            msg += predicate_threw ? " (predicate threw)" : "";
            msg += " ([P2900], C++26)";
            // Plain runtime_error (NOT `stack-interp:`, the UNSUP marker)
            // so the driver exits non-zero like tree-interp's fail() path.
            throw std::runtime_error(msg);
        }
        return Flow::Normal;
    }

    // Virtual dispatch: resolve the override from the receiver's DYNAMIC
    // class (vtable slot, with a name-lookup fallback), then call it with
    // `this` first. Pure-virtual (no body) hit at runtime is a hard error.
    Value eval_virtual_call(const IrNode& n) {
        if (!n.callee) boom("virtual-call with null static callee");
        if (n.children.empty()) boom("virtual-call missing this");
        Value this_val = eval(*n.children[0]);
        auto* pp = std::get_if<Value*>(&this_val.payload);
        Value* recv = pp ? *pp : nullptr;
        if (!recv) boom("virtual-call: null receiver pointer");
        if (!recv->type || recv->type->kind != TypeKind::Struct)
            boom("virtual-call: receiver value isn't a struct");
        Class* dyn_class = recv->type->class_def;
        Function* actual = nullptr;
        const std::uint32_t slot = n.field_index;
        if (dyn_class && slot < dyn_class->vtable.size()
            && dyn_class->vtable[slot]) {
            Function* via_slot = dyn_class->vtable[slot];
            if (via_slot->name == n.callee->name) actual = via_slot;
        }
        if (!actual) actual = dynamic_method_lookup(dyn_class, n.callee->name);
        if (!actual)
            boom("virtual-call: method '" + std::string(n.callee->name)
                 + "' not found in dynamic class");
        if (!actual->body)
            boom("pure virtual function '" + std::string(actual->name)
                 + "' called");
        std::vector<Value> args;
        args.reserve(n.children.size());
        args.push_back(std::move(this_val));
        for (std::size_t i = 1; i < n.children.size(); ++i)
            if (n.children[i]) args.push_back(eval(*n.children[i]));
        return run_function(*actual, args);
    }

    // Heap allocation. `int_value` selects the mode (see tree-interp):
    //   0 scalar default · 1 array (children[0]=N) · 2 scalar-with-init
    //   3 class-with-ctor · 4 placement-class (children[0]=place ptr).
    Value eval_new(const IrNode& n) {
        if (!n.type || n.type->kind != TypeKind::Pointer || !n.type->pointee)
            boom("new: missing pointee type");
        const bool scalar_with_init = (n.int_value == 2);
        const bool class_with_ctor  = (n.int_value == 3);
        const bool placement_class  = (n.int_value == 4);
        if (placement_class) {
            if (n.children.empty() || !n.children[0])
                boom("placement-new: missing place pointer");
            Value place_v = eval(*n.children[0]);
            auto* tgt = std::get_if<Value*>(&place_v.payload);
            if (!tgt || !*tgt) boom("placement-new: null place pointer");
            Value* slot = *tgt;
            *slot = default_value(n.type->pointee);
            if (n.callee && n.callee->body) {
                std::vector<Value> args;
                Value this_arg; this_arg.type = n.type; this_arg.payload = slot;
                args.push_back(std::move(this_arg));
                for (std::size_t i = 1; i < n.children.size(); ++i)
                    if (n.children[i]) args.push_back(eval(*n.children[i]));
                run_function(*n.callee, args);
            }
            Value out; out.type = n.type; out.payload = slot; return out;
        }
        std::size_t count = 1;
        if (!scalar_with_init && !class_with_ctor
            && !n.children.empty() && n.children[0]) {
            std::int64_t c = to_int(eval(*n.children[0]));
            if (c < 0) boom("new[]: negative element count");
            count = static_cast<std::size_t>(c);
        }
        auto block = std::make_unique<std::vector<Value>>();
        block->reserve(count == 0 ? 1 : count);
        for (std::size_t i = 0; i < count; ++i)
            block->push_back(default_value(n.type->pointee));
        if (count == 0) block->push_back(default_value(n.type->pointee));
        if (scalar_with_init) {
            Value init_v = eval(*n.children[0]);
            init_v.type = n.type->pointee ? n.type->pointee : init_v.type;
            (*block)[0] = std::move(init_v);
        }
        Value* base = block->data();
        if (!scalar_with_init && !class_with_ctor && !n.children.empty())
            heap_array_count_[base] = count;
        heap_.push_back(std::move(block));
        if (class_with_ctor && n.callee && n.callee->body) {
            std::vector<Value> args;
            Value this_arg; this_arg.type = n.type; this_arg.payload = base;
            args.push_back(std::move(this_arg));
            for (const auto& c : n.children)
                if (c) args.push_back(eval(*c));
            run_function(*n.callee, args);
        }
        Value out; out.type = n.type; out.payload = base; return out;
    }

    // String literal → pointer to a materialised char-cell block.
    // Cells decode `n.text` little-endian, `elem_bits/8` bytes per code
    // unit (narrow/u8=1, u=2, L/U=4), plus a trailing null cell.
    Value eval_string_const(const IrNode& n) {
        auto it = string_pool_index_.find(&n);
        Value* base = nullptr;
        if (it != string_pool_index_.end()) {
            base = it->second;
        } else {
            auto cells = std::make_unique<std::vector<Value>>();
            TypePtr char_t = (n.type && n.type->pointee) ? n.type->pointee
                                                          : nullptr;
            int elem_bits = 8;
            if (char_t && char_t->kind == TypeKind::Int)
                elem_bits = char_t->int_.bits;
            else if (n.field_index > 0)
                elem_bits = static_cast<int>(n.field_index);
            const std::size_t elem_bytes =
                static_cast<std::size_t>(elem_bits / 8);
            if (elem_bytes == 0 || elem_bytes > 8)
                boom("StringConst: invalid element width");
            const std::size_t elem_count = n.text.size() / elem_bytes;
            cells->reserve(elem_count + 1);
            for (std::size_t i = 0; i < elem_count; ++i) {
                std::uint64_t code = 0;
                for (std::size_t b = 0; b < elem_bytes; ++b) {
                    const std::uint8_t byte =
                        static_cast<std::uint8_t>(n.text[i * elem_bytes + b]);
                    code |= static_cast<std::uint64_t>(byte) << (8 * b);
                }
                Value cell; cell.type = char_t;
                cell.payload = static_cast<std::int64_t>(code);
                cells->push_back(std::move(cell));
            }
            Value term; term.type = char_t; term.payload = std::int64_t{0};
            cells->push_back(std::move(term));
            base = cells->data();
            string_pool_.push_back(std::move(cells));
            string_pool_index_.emplace(&n, base);
        }
        Value v; v.type = n.type; v.payload = base; return v;
    }

    Value eval_delete(const IrNode& n) {
        if (n.children.empty()) boom("delete missing operand");
        Value ptr = eval(*n.children[0]);
        auto* target = std::get_if<Value*>(&ptr.payload);
        if (!target) boom("delete: operand is not a pointer");
        Value v; v.type = n.type;
        if (!*target) return v;   // delete nullptr — no-op
        Value* base = *target;
        std::size_t count = 1;
        if (n.int_value == 1) {   // array form
            auto it = heap_array_count_.find(base);
            if (it != heap_array_count_.end()) count = it->second;
        }
        for (std::size_t i = 0; i < count; ++i)
            run_complete_destruction(base + i);
        return v;   // V1: leak the storage
    }

    void run_complete_destruction(Value* cell) {
        if (!cell || !cell->type) return;
        if (cell->type->kind != TypeKind::Struct) return;   // trivial
        Class* dyn = cell->type->class_def;
        if (!dyn) return;
        auto find_own_dtor = [](Class* c) -> Function* {
            for (Function* m : c->methods)
                if (m && m->is_destructor && m->owning_class == c) return m;
            return nullptr;
        };
        auto invoke = [&](Function* d, Value* this_target) {
            if (!d || !d->body) return;
            Value this_arg;
            this_arg.type = d->params.empty() ? nullptr
                                              : d->params.front()->type;
            this_arg.payload = this_target;
            std::vector<Value> args = { std::move(this_arg) };
            run_function(*d, args);
        };
        invoke(find_own_dtor(dyn), cell);
        for (auto it = dyn->virtual_subobjects.rbegin();
             it != dyn->virtual_subobjects.rend(); ++it)
            if (*it) invoke(find_own_dtor(*it), cell);
    }

    // C10 / P2795 — reading an `[[indeterminate]]` slot before any write
    // is erroneous behaviour; trap it with the same diagnostic the
    // tree-interp emits (location/name come from the read's source node).
    Value read_through(const IrNode* src, Value* slot) {
        if (slot && slot->is_indeterminate) {
            std::string name;
            if (src && src->kind == IrKind::VarRef && src->var_ref)
                name = " '" + std::string(src->var_ref->name) + "'";
            throw std::runtime_error(
                "read of `[[indeterminate]]` variable" + name
                + " before any assignment ([P2795], C++26)");
        }
        return slot ? *slot : Value{};
    }

    // ---- recursive statement executor (slice 1) ----
    Flow exec(const IrNode& n, Value& ret) {
        switch (n.kind) {
            case IrKind::Block: {
                Flow fl = Flow::Normal;
                bool pending = false;
                PendingException caught_exc;
                try {
                    std::size_t i = 0;
                    while (i < n.children.size()) {
                        const auto& c = n.children[i];
                        if (!c) { ++i; continue; }
                        fl = exec(*c, ret);
                        if (fl == Flow::Goto) {
                            // Resume at a matching Label in THIS block (intra-
                            // block jump — locals stay in scope, no cleanup).
                            // Otherwise propagate up to an enclosing block.
                            std::size_t target = static_cast<std::size_t>(-1);
                            for (std::size_t j = 0; j < n.children.size(); ++j)
                                if (n.children[j]
                                    && n.children[j]->kind == IrKind::Label
                                    && n.children[j]->label_name == pending_goto_) {
                                    target = j; break;
                                }
                            if (target != static_cast<std::size_t>(-1)) {
                                fl = Flow::Normal; i = target; continue;
                            }
                            break;
                        }
                        if (fl != Flow::Normal) break;
                        ++i;
                    }
                } catch (PendingException& e) {
                    pending = true; caught_exc = std::move(e);
                }
                // Scope-exit cleanup (RAII dtors) runs on EVERY exit path —
                // Normal/Returned/Broke/Continued/Goto AND the exception
                // unwind path — so destruction is uniform. Skip a cleanup
                // whose primary VarRef target isn't live (a `return`/goto
                // past a never-run VarDecl).
                for (const auto& c : n.cleanup) {
                    if (!c) continue;
                    const IrNode* cur = c.get();
                    while (cur && cur->kind != IrKind::VarRef
                           && !cur->children.empty())
                        cur = cur->children[0].get();
                    if (cur && cur->kind == IrKind::VarRef && cur->var_ref
                        && frames_.back().env.find(cur->var_ref)
                               == frames_.back().env.end())
                        continue;
                    Value dummy;
                    exec(*c, dummy);   // dtor flow is status-neutral here
                }
                if (pending) throw caught_exc;
                return fl;
            }
            case IrKind::ExprStmt:
                if (!n.children.empty() && n.children[0]) eval(*n.children[0]);
                return Flow::Normal;
            case IrKind::Return:
                if (!n.children.empty() && n.children[0])
                    ret = eval(*n.children[0]);
                return Flow::Returned;
            case IrKind::VarDecl: {
                const Variable* v = n.var_ref;
                const bool no_init = n.children.empty() || !n.children[0];
                Value val = no_init
                    ? default_value(v ? v->type : nullptr)
                    : eval(*n.children[0]);
                // A reference-typed rvalue init (`int b = static_cast<int&&>(a)`
                // → `AddrOf(VarRef a)` typed `Reference(int)`) landing in a
                // non-reference slot must be dereffed: copy the value, not
                // the held pointer.
                if (val.type && val.type->kind == TypeKind::Reference
                    && v && v->type && v->type->kind != TypeKind::Reference) {
                    if (auto* target = std::get_if<Value*>(&val.payload);
                        target && *target)
                        val = **target;
                }
                if (v && v->type) val.type = v->type;
                // C10 / P2795 — poison the slot of `[[indeterminate]] T x;`
                // with no initializer so the first read traps.
                if (no_init && v && v->is_indeterminate)
                    val.is_indeterminate = true;
                frames_.back().env[v] = std::move(val);
                return Flow::Normal;
            }
            case IrKind::If: {
                bool c = to_bool(eval(*n.children[0]));
                if (c) return exec(*n.children[1], ret);
                if (n.children.size() >= 3 && n.children[2])
                    return exec(*n.children[2], ret);
                return Flow::Normal;
            }
            case IrKind::While: {
                while (to_bool(eval(*n.children[0]))) {
                    Flow fl = exec(*n.children[1], ret);
                    if (fl == Flow::Returned || fl == Flow::Goto) return fl;
                    if (fl == Flow::Broke) break;
                    // Continued / Normal: keep looping.
                }
                return Flow::Normal;
            }
            case IrKind::For: {
                Flow fl = exec(*n.children[0], ret);   // init
                if (fl == Flow::Returned || fl == Flow::Goto) return fl;
                while (to_bool(eval(*n.children[1]))) {  // cond
                    fl = exec(*n.children[3], ret);      // body
                    if (fl == Flow::Returned || fl == Flow::Goto) return fl;
                    if (fl == Flow::Broke) break;
                    // Step is normally an expr (`++i`); a comma step
                    // (`a++, b++`) lowers to a Block of ExprStmts — run
                    // that via exec, not eval.
                    if (n.children[2]) {
                        if (n.children[2]->kind == IrKind::Block) {
                            Value d; exec(*n.children[2], d);
                        } else {
                            eval(*n.children[2]);
                        }
                    }
                }
                return Flow::Normal;
            }
            case IrKind::Break:    return Flow::Broke;
            case IrKind::Continue: return Flow::Continued;
            case IrKind::Goto:
                pending_goto_ = n.label_name;
                return Flow::Goto;
            case IrKind::Label:
                // Marker the enclosing Block targets; run wrapped stmt.
                if (!n.children.empty() && n.children[0])
                    return exec(*n.children[0], ret);
                return Flow::Normal;
            case IrKind::Throw: {
                // Raise a host-side PendingException so unwinding rides
                // the C++ stack; each enclosing Block runs cleanup and
                // rethrows. Bare `throw;` rethrows the active exception.
                if (n.children.empty() || !n.children[0]) {
                    if (active_exceptions_.empty())
                        boom("`throw;` outside an active exception handler");
                    throw active_exceptions_.back();
                }
                Value v = eval(*n.children[0]);
                throw PendingException{std::move(v), n.children[0]->type};
            }
            case IrKind::Try:
                return exec_try(n, ret);
            case IrKind::Catch:
                return Flow::Normal;   // dispatched from Try
            case IrKind::ContractCheck:
                return exec_contract_check(n);
            default:
                boom(std::string("statement kind not yet supported: ")
                     + ir_kind_name(n.kind));
        }
    }

    // ---- explicit-stack EXPRESSION trampoline (the CEK core) ----
    Value eval(const IrNode& root) {
        std::vector<Step> ctrl;
        Value reg;            // value register
        Place reg_place;      // place register
        ctrl.push_back(Step::ev(&root));

        auto fail = [](const std::string& m) { boom(m); };

        while (!ctrl.empty()) {
            Step s = std::move(ctrl.back());
            ctrl.pop_back();
            switch (s.kind) {
                case Step::EvalRV: eval_rv(*s.node, ctrl, reg, reg_place); break;
                case Step::EvalPlace: eval_place(*s.node, reg_place); break;

                case Step::KConvert: reg = convert(reg, s.type, s.bitcast); break;
                case Step::KLToR: reg = read_through(s.node, reg_place.slot); break;

                case Step::KBinRhs:
                    // reg = lhs; now eval rhs, then combine.
                    ctrl.push_back(combine_step(s.binop, reg, s.type));
                    ctrl.push_back(Step::ev(s.node));   // rhs node
                    break;
                case Step::KBinCombine:
                    reg = apply_bin_op(s.binop, s.held, reg, s.type, fail);
                    break;

                case Step::KAndRhs:
                    if (!to_bool(reg)) { reg = bool_val(false, s.type); }
                    else { ctrl.push_back(fin_step(Step::KAndFin, s.type));
                           ctrl.push_back(Step::ev(s.node)); }
                    break;
                case Step::KAndFin: reg = bool_val(to_bool(reg), s.type); break;
                case Step::KOrRhs:
                    if (to_bool(reg)) { reg = bool_val(true, s.type); }
                    else { ctrl.push_back(fin_step(Step::KOrFin, s.type));
                           ctrl.push_back(Step::ev(s.node)); }
                    break;
                case Step::KOrFin: reg = bool_val(to_bool(reg), s.type); break;

                case Step::KUnaryVal:
                    reg = apply_unary_op(s.unop, reg, s.type, fail);
                    break;
                case Step::KIncDec:
                    reg = inc_dec(s.unop, reg_place, s.type);
                    break;

                case Step::KAssignDest:
                    // reg_place = dest; now eval rhs, then store.
                    {
                        Step store; store.kind = Step::KAssignStore;
                        store.place = reg_place;
                        ctrl.push_back(store);
                        ctrl.push_back(Step::ev(s.node));   // rhs node
                    }
                    break;
                case Step::KAssignStore: {
                    Value v = reg;
                    Value* dst = s.place.slot;
                    // Reference-typed rvalue into a non-reference slot:
                    // deref so we store the value, not the held pointer.
                    if (v.type && v.type->kind == TypeKind::Reference
                        && (!dst->type || dst->type->kind != TypeKind::Reference)) {
                        if (auto* target = std::get_if<Value*>(&v.payload);
                            target && *target)
                            v = **target;
                    }
                    *dst = v;
                    reg = v;   // assignment result is the stored value
                    break;
                }

                case Step::KTernary:
                    ctrl.push_back(Step::ev(to_bool(reg) ? s.node : s.else_node));
                    break;

                case Step::KAddrOf: {
                    Value v; v.type = s.type;
                    v.payload = reg_place.slot;
                    reg = v;
                    break;
                }
                case Step::KDeref: {
                    auto* p = std::get_if<Value*>(&reg.payload);
                    if (!p || !*p) boom("null pointer deref");
                    reg = **p;
                    break;
                }

                case Step::KCallArg:
                    s.args.push_back(reg);
                    if (s.idx + 1 < arg_count(*s.node)) {
                        std::size_t next = s.idx + 1;
                        const IrNode* call = s.node;
                        const Function* callee = s.callee;
                        std::vector<Value> acc = std::move(s.args);
                        Step k; k.kind = Step::KCallArg; k.node = call;
                        k.callee = callee; k.idx = next; k.args = std::move(acc);
                        ctrl.push_back(std::move(k));
                        ctrl.push_back(Step::ev(arg_node(*call, next)));
                    } else {
                        reg = run_function(*s.callee, s.args,
                                           s.node ? !s.node->ctor_subobject_call
                                                  : true);
                    }
                    break;
            }
        }
        return reg;
    }

    // --- trampoline helpers ---
    static Step combine_step(BinOp op, Value lhs, TypePtr t) {
        Step s; s.kind = Step::KBinCombine; s.binop = op; s.held = std::move(lhs);
        s.type = t; return s;
    }
    static Step fin_step(Step::Kind k, TypePtr t) {
        Step s; s.kind = k; s.type = t; return s;
    }
    static Value bool_val(bool b, TypePtr t) {
        Value v; v.type = t; v.payload = b; return v;
    }
    static std::size_t arg_count(const IrNode& call) {
        std::size_t n = 0;
        const std::size_t start = (call.callee == nullptr) ? 1 : 0;
        for (std::size_t i = start; i < call.children.size(); ++i)
            if (call.children[i]) ++n;
        return n;
    }
    static const IrNode* arg_node(const IrNode& call, std::size_t k) {
        const std::size_t start = (call.callee == nullptr) ? 1 : 0;
        std::size_t seen = 0;
        for (std::size_t i = start; i < call.children.size(); ++i) {
            if (!call.children[i]) continue;
            if (seen == k) return call.children[i].get();
            ++seen;
        }
        return nullptr;
    }

    Value convert(const Value& v, TypePtr t, bool bitcast) {
        Value out; out.type = t;
        if (!t) { out = v; out.type = t; return out; }
        // `__builtin_bit_cast`: bit-preserving reinterpretation for the
        // float ⇄ int pair of matching width (IEEE-754 host layout).
        if (bitcast) {
            const TypePtr src_t = v.type;
            if (t->kind == TypeKind::Int
                && src_t && src_t->kind == TypeKind::Float) {
                if (auto* d = std::get_if<double>(&v.payload)) {
                    if (src_t->float_.bits == 32) {
                        float f = static_cast<float>(*d);
                        std::uint32_t bits = 0;
                        std::memcpy(&bits, &f, sizeof(bits));
                        out.payload = static_cast<std::int64_t>(bits);
                    } else {
                        double dd = *d;
                        std::uint64_t bits = 0;
                        std::memcpy(&bits, &dd, sizeof(bits));
                        out.payload = static_cast<std::int64_t>(bits);
                    }
                    return out;
                }
            } else if (t->kind == TypeKind::Float
                && src_t && src_t->kind == TypeKind::Int) {
                if (auto* i = std::get_if<std::int64_t>(&v.payload)) {
                    if (t->float_.bits == 32) {
                        std::uint32_t bits = static_cast<std::uint32_t>(*i);
                        float f = 0;
                        std::memcpy(&f, &bits, sizeof(bits));
                        out.payload = static_cast<double>(f);
                    } else {
                        std::uint64_t bits = static_cast<std::uint64_t>(*i);
                        double d = 0;
                        std::memcpy(&d, &bits, sizeof(bits));
                        out.payload = d;
                    }
                    return out;
                }
            }
            // Unhandled bit_cast shape: fall through to value-preserving.
        }
        if (t->kind == TypeKind::Bool) { out.payload = to_bool(v); return out; }
        if (t->kind == TypeKind::Float) {
            if (auto* d = std::get_if<double>(&v.payload)) out.payload = *d;
            else out.payload = static_cast<double>(to_int(v));
            return out;
        }
        if (t->kind == TypeKind::Int) {
            std::int64_t i = to_int(v);
            // Mask to the target's bit-width; sign-extend back when signed
            // (so `(unsigned char)(-1)` lands as 255, not the int64 -1).
            const std::uint8_t bits = t->int_.bits ? t->int_.bits : 64;
            if (bits < 64) {
                const std::uint64_t mask = (std::uint64_t{1} << bits) - 1;
                std::uint64_t u = static_cast<std::uint64_t>(i) & mask;
                if (t->int_.sgn) {
                    const std::uint64_t sign_bit = std::uint64_t{1} << (bits - 1);
                    if (u & sign_bit) u |= ~mask;
                }
                i = static_cast<std::int64_t>(u);
            }
            out.payload = i;
            return out;
        }
        out.payload = v.payload;   // pointer / other: keep payload, restamp
        return out;
    }

    Value inc_dec(UnOp op, Place p, TypePtr resultType) {
        const std::int64_t delta =
            (op == UnOp::PreInc || op == UnOp::PostInc) ? 1 : -1;
        const bool is_pre = (op == UnOp::PreInc || op == UnOp::PreDec);
        // Pointer inc/dec advances by one Value cell (matches `p + 1`
        // in apply_bin_op). Without this, `++ptr` ran through the int
        // path and turned the pointer into an integer — an iterator
        // loop `for (; first != last; ++first)` then never terminated.
        if (p.slot->type && p.slot->type->kind == TypeKind::Pointer) {
            auto* curr = std::get_if<Value*>(&p.slot->payload);
            if (!curr) boom("inc/dec of pointer cell with non-pointer payload");
            Value* before = *curr;
            Value* after = before + delta;
            p.slot->payload = after;
            Value out; out.type = resultType;
            out.payload = is_pre ? after : before;
            return out;
        }
        std::int64_t prev = to_int(*p.slot);
        Value updated; updated.type = p.slot->type; updated.payload = prev + delta;
        *p.slot = updated;
        Value out; out.type = resultType;
        out.payload = is_pre ? (prev + delta) : prev;
        return out;
    }

    // --- expression dispatch (descend) ---
    void eval_rv(const IrNode& n, std::vector<Step>& ctrl,
                 Value& reg, Place& reg_place) {
        switch (n.kind) {
            case IrKind::IntConst:  reg.type = n.type; reg.payload = n.int_value; return;
            case IrKind::BoolConst: reg.type = n.type; reg.payload = n.bool_value; return;
            case IrKind::FloatConst: reg.type = n.type; reg.payload = n.float_value; return;
            case IrKind::NullPtrConst:
                reg.type = n.type; reg.payload = static_cast<Value*>(nullptr); return;
            case IrKind::VarRef: {
                Value* slot = var_slot(n.var_ref);
                if (n.var_ref && n.var_ref->type
                    && n.var_ref->type->kind == TypeKind::Reference) {
                    auto* target = std::get_if<Value*>(&slot->payload);
                    if (target && *target) { reg = **target; return; }
                }
                reg = *slot; return;
            }
            case IrKind::GlobalRef:
                reg = *global_slot(n.global_ref); return;
            case IrKind::FieldAccess:
            case IrKind::Subscript:
            case IrKind::Materialize: {
                // Bare lvalue in rvalue position (usually LValueToRValue
                // wraps these): take the place and read.
                Place p; eval_place(n, p);
                reg = read_through(&n, p.slot);
                return;
            }
            case IrKind::ExprBlock: {
                // Statement-list-with-trailing-expression: run all but the
                // last child as statements, the last yields the value.
                if (n.children.empty()) boom("ExprBlock empty");
                for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                    if (n.children[i]) { Value d; exec(*n.children[i], d); }
                reg = eval(*n.children.back());
                return;
            }
            case IrKind::LValueToRValue: {
                Step k; k.kind = Step::KLToR; k.node = n.children[0].get();
                ctrl.push_back(k);
                ctrl.push_back(Step::evp(n.children[0].get()));
                return;
            }
            case IrKind::Convert: {
                Step k; k.kind = Step::KConvert; k.type = n.type;
                k.bitcast = (n.int_value == 1);
                ctrl.push_back(k);
                ctrl.push_back(Step::ev(n.children[0].get()));
                return;
            }
            case IrKind::BinaryOp: {
                if (n.bin_op == BinOp::LogicalAnd || n.bin_op == BinOp::LogicalOr) {
                    Step k; k.type = n.type; k.node = n.children[1].get();
                    k.kind = (n.bin_op == BinOp::LogicalAnd) ? Step::KAndRhs
                                                             : Step::KOrRhs;
                    ctrl.push_back(k);
                    ctrl.push_back(Step::ev(n.children[0].get()));
                    return;
                }
                Step k; k.kind = Step::KBinRhs; k.binop = n.bin_op;
                k.type = n.type; k.node = n.children[1].get();
                ctrl.push_back(k);
                ctrl.push_back(Step::ev(n.children[0].get()));
                return;
            }
            case IrKind::UnaryOp: {
                switch (n.un_op) {
                    case UnOp::Neg: case UnOp::BitNot: case UnOp::LogicalNot: {
                        Step k; k.kind = Step::KUnaryVal; k.unop = n.un_op;
                        k.type = n.type;
                        ctrl.push_back(k);
                        ctrl.push_back(Step::ev(n.children[0].get()));
                        return;
                    }
                    case UnOp::PreInc: case UnOp::PreDec:
                    case UnOp::PostInc: case UnOp::PostDec: {
                        Step k; k.kind = Step::KIncDec; k.unop = n.un_op;
                        k.type = n.type;
                        ctrl.push_back(k);
                        ctrl.push_back(Step::evp(n.children[0].get()));
                        return;
                    }
                    case UnOp::AddrOf: {
                        Step k; k.kind = Step::KAddrOf; k.type = n.type;
                        ctrl.push_back(k);
                        ctrl.push_back(Step::evp(n.children[0].get()));
                        return;
                    }
                    case UnOp::Deref: {
                        Step k; k.kind = Step::KDeref; k.type = n.type;
                        ctrl.push_back(k);
                        ctrl.push_back(Step::ev(n.children[0].get()));
                        return;
                    }
                }
                boom("unary op not yet supported in slice 1");
            }
            case IrKind::Assign: {
                Step k; k.kind = Step::KAssignDest; k.node = n.children[1].get();
                ctrl.push_back(k);
                ctrl.push_back(Step::evp(n.children[0].get()));
                return;
            }
            case IrKind::Ternary: {
                // Eval cond, then descend into the chosen branch.
                ctrl.push_back(make_ternary_kont(n.children[1].get(),
                                                  n.children[2].get()));
                ctrl.push_back(Step::ev(n.children[0].get()));
                return;
            }
            case IrKind::StringConst: reg = eval_string_const(n); return;
            case IrKind::Construct:   reg = eval_construct(n);    return;
            case IrKind::New:         reg = eval_new(n);          return;
            case IrKind::Delete:      reg = eval_delete(n);       return;
            case IrKind::VirtualCall: reg = eval_virtual_call(n); return;
            case IrKind::FuncAddr:
                if (!n.callee) boom("FuncAddr with null callee");
                reg.type = n.type; reg.payload = n.callee; return;
            case IrKind::Call: {
                const Function* callee = n.callee;
                std::vector<Value> seed;
                if (callee == nullptr) {
                    // Indirect: resolve the fn-ptr from children[0].
                    if (n.children.empty())
                        boom("indirect call with no callee expr");
                    Value fp = eval(*n.children[0]);
                    auto* tgt = std::get_if<Function*>(&fp.payload);
                    if (!tgt || !*tgt) boom("indirect call through null fn-ptr");
                    callee = *tgt;
                    // Captureless lambda → fn-ptr: the operator() carries
                    // a synthetic `this` param the conversion never feeds;
                    // seed a null `this` (the body never reads it).
                    if (callee->owning_class && !callee->params.empty()
                        && callee->params[0]
                        && callee->params[0]->name == "this")
                        seed.push_back(Value{});
                }
                if (arg_count(n) == 0) {
                    reg = run_function(*callee, seed, !n.ctor_subobject_call);
                    return;
                }
                Step k; k.kind = Step::KCallArg; k.node = &n;
                k.callee = callee; k.idx = 0; k.args = std::move(seed);
                ctrl.push_back(std::move(k));
                ctrl.push_back(Step::ev(arg_node(n, 0)));
                return;
            }
            default:
                boom(std::string("expression kind not yet supported: ")
                     + ir_kind_name(n.kind));
        }
    }

    // Ternary needs to carry both branch nodes; encode via `node` (then)
    // and `callee`-repurposed pointer won't typecheck — use a small
    // struct field instead. We store else-node in `args[0]`'s... no:
    // dedicate `place.slot` is a Value*, also wrong type. So thread the
    // else node through a side field added to Step below.
    Step make_ternary_kont(const IrNode* then_n, const IrNode* else_n) {
        Step s; s.kind = Step::KTernary; s.node = then_n;
        s.else_node = else_n; return s;
    }

    void eval_place(const IrNode& n, Place& reg_place) {
        switch (n.kind) {
            case IrKind::VarRef: {
                Value* slot = var_slot(n.var_ref);
                // Reference variables/params hold a `Value*` aimed at the
                // referent's storage; auto-deref so every lvalue use of
                // the reference flows through to the bound object.
                if (n.var_ref && n.var_ref->type
                    && n.var_ref->type->kind == TypeKind::Reference) {
                    auto* target = std::get_if<Value*>(&slot->payload);
                    if (!target || !*target) boom("use of uninitialised reference");
                    reg_place.slot = *target;
                    return;
                }
                reg_place.slot = slot; return;
            }
            case IrKind::GlobalRef:
                reg_place.slot = global_slot(n.global_ref); return;
            case IrKind::FieldAccess: {
                Place parent; eval_place(*n.children[0], parent);
                if (!parent.slot) boom("FieldAccess on null place");
                auto* fields = std::get_if<ValueList>(&parent.slot->payload);
                if (!fields) boom("FieldAccess parent is not a struct value");
                // Polymorphic access: the IR's field_index is in the
                // STATIC class's layout, but at runtime the storage may be
                // a derived class's. Translate via the static slot's
                // identity (own field → by name, base slot → subobject
                // path) into the dynamic class's path.
                Class* stat = n.class_ref;
                Class* dyn = (parent.slot->type
                              && parent.slot->type->kind == TypeKind::Struct)
                                 ? parent.slot->type->class_def : nullptr;
                if (stat && dyn && stat != dyn
                    && n.field_index < stat->fields.size()) {
                    Class* origin = (n.field_index < stat->field_origin.size())
                                        ? stat->field_origin[n.field_index]
                                        : nullptr;
                    std::vector<std::size_t> dyn_path;
                    bool ok = false;
                    if (origin == stat)
                        ok = find_field_path_in(
                            dyn, stat->fields[n.field_index].name, dyn_path);
                    else if (origin)
                        ok = find_subobject_path_in(dyn, origin, dyn_path);
                    if (ok) {
                        Value* cur = parent.slot;
                        for (std::size_t step : dyn_path) {
                            auto* f = std::get_if<ValueList>(&cur->payload);
                            if (!f || step >= f->size())
                                boom("FieldAccess: runtime path step out of range");
                            cur = &(*f)[step];
                        }
                        // The resolved slot may itself be a reference field.
                        if (n.type && n.type->kind == TypeKind::Reference) {
                            auto* tgt = std::get_if<Value*>(&cur->payload);
                            if (!tgt || !*tgt)
                                boom("use of uninitialised reference field");
                            reg_place.slot = *tgt; return;
                        }
                        reg_place.slot = cur; return;
                    }
                    // Translation failed → fall through to direct index.
                }
                if (n.field_index >= fields->size())
                    boom("FieldAccess index out of range");
                Value* slot = &(*fields)[n.field_index];
                // Reference-typed fields (e.g. a `&x` lambda capture)
                // hold a `Value*` aimed at the bound storage — auto-deref
                // so reads/writes through the field land on the referent.
                if (n.type && n.type->kind == TypeKind::Reference) {
                    auto* target = std::get_if<Value*>(&slot->payload);
                    if (!target || !*target)
                        boom("use of uninitialised reference field");
                    reg_place.slot = *target;
                    return;
                }
                reg_place.slot = slot;
                return;
            }
            case IrKind::Subscript: {
                if (n.children.size() < 2) boom("Subscript missing parts");
                const IrNode& base_n = *n.children[0];
                std::int64_t idx = to_int(eval(*n.children[1]));
                TypePtr base_probe = base_n.type;
                if (base_probe && base_probe->kind == TypeKind::Reference
                    && base_probe->pointee)
                    base_probe = base_probe->pointee;
                if (base_probe && base_probe->kind == TypeKind::Array) {
                    Place base; eval_place(base_n, base);
                    if (!base.slot) boom("Subscript on null place");
                    auto* elems = std::get_if<ValueList>(&base.slot->payload);
                    if (!elems) boom("Subscript base isn't an array value");
                    if (idx < 0 || static_cast<std::size_t>(idx) >= elems->size())
                        boom("Subscript index out of range");
                    reg_place.slot = &(*elems)[static_cast<std::size_t>(idx)];
                    return;
                }
                // Pointer base: read the pointer, step `idx` contiguous cells.
                Value p = eval(base_n);
                auto* target = std::get_if<Value*>(&p.payload);
                if (!target || !*target) boom("Subscript on null pointer");
                reg_place.slot = *target + idx;
                return;
            }
            case IrKind::Materialize: {
                if (n.children.empty()) boom("materialize missing operand");
                if (!n.var_ref) boom("materialize without temp slot");
                Value v = eval(*n.children[0]);
                if (n.type) v.type = n.type;
                auto [it, _] = frames_.back().env.insert_or_assign(
                    n.var_ref, std::move(v));
                reg_place.slot = &it->second;
                return;
            }
            case IrKind::Call:
            case IrKind::VirtualCall: {
                // A call returning `T&` yields a `Value*` at the bound
                // storage — usable as an lvalue (`f(x) = v;`).
                if (!n.type || n.type->kind != TypeKind::Reference)
                    boom("non-reference call used as lvalue");
                Value v = eval(n);
                auto* target = std::get_if<Value*>(&v.payload);
                if (!target || !*target)
                    boom("reference-returning call yielded null");
                reg_place.slot = *target; return;
            }
            case IrKind::ExprBlock: {
                // Statement-list-with-trailing-lvalue: run leading stmts,
                // the last child denotes the place.
                if (n.children.empty()) boom("ExprBlock empty (lvalue)");
                for (std::size_t i = 0; i + 1 < n.children.size(); ++i)
                    if (n.children[i]) { Value d; exec(*n.children[i], d); }
                eval_place(*n.children.back(), reg_place);
                return;
            }
            case IrKind::UnaryOp:
                if (n.un_op == UnOp::Deref) {
                    Value p = eval(*n.children[0]);
                    auto* slot = std::get_if<Value*>(&p.payload);
                    if (!slot || !*slot) boom("null pointer deref");
                    reg_place.slot = *slot; return;
                }
                boom("lvalue unary op not supported in slice 1");
            default:
                boom(std::string("lvalue kind not yet supported: ")
                     + ir_kind_name(n.kind));
        }
    }

    const Module* module_ = nullptr;
    const SymbolTable* symbols_ = nullptr;
};

}  // namespace

void StackInterpBackend::compile_module(const Module& m) { module_ = &m; }

Value StackInterpBackend::evaluate(const Function& fn,
                                   const std::vector<Value>& args) {
    Machine machine(module_, symbols_);
    try {
        return machine.run_function(fn, args);
    } catch (const TerminateRequested&) {
        // Silent termination — empty message, non-zero exit (the contract
        // handler already printed). Matches tree-interp's top-level path.
        throw std::runtime_error("");
    } catch (const NoexceptViolation& e) {
        // A throw escaped a noexcept function → terminate (non-zero exit).
        throw std::runtime_error(
            "terminate called: noexcept function '" + e.fn_name + "' threw");
    } catch (const PendingException&) {
        // Uncaught throw escaped the entry function → terminate. Surface
        // as a generic runtime_error (NOT prefixed `stack-interp:`, which
        // is the harness's UNSUP marker) so the driver exits non-zero the
        // same way tree-interp's top-level terminate path does.
        throw std::runtime_error(
            "terminate called after throwing an uncaught exception");
    }
}

Value StackInterpBackend::evaluate_expr(const IrNode& expr) {
    // Standalone expression eval in an empty frame.
    Machine machine(module_, symbols_);
    // Wrap in a throwaway frame via a synthetic function-less run is
    // overkill; slice 1 only needs --execute, so route through a fresh
    // frame: not supported standalone yet.
    (void)machine; (void)expr;
    boom("evaluate_expr not yet supported by stack backend (slice 1)");
}

std::optional<std::string>
StackInterpBackend::evaluate_to_string(const IrNode&) {
    return std::nullopt;
}

}  // namespace ir
