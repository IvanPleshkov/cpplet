#pragma once

#include "ir/allocation.h"
#include "ir/constant_evaluator.h"
#include "ir/ir.h"
#include "ir/object_init.h"
#include "lir/builder.h"
#include "target/cxx_abi.h"
#include "target/target.h"

#include <array>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

// The Tree IR -> LIR builder. `ModuleBuilder` (builder.cpp) numbers
// functions and data objects as they are first used and works through the
// functions; `FunctionBuilder` translates one body: build_stmt.cpp
// (control flow, declarations), build_scope.cpp (what the end of a scope
// destroys), build_expr.cpp (values and places), build_object.cpp (class
// objects and arrays: initialisation, copies, destruction, `new` and
// `delete`), build_poly.cpp (virtual functions and bases, RTTI),
// build_member_ptr.cpp (pointers to members), build_scalar.cpp (arithmetic
// and conversions, the rules of interp_ops.cpp).
//
// Operands are emitted in the order the interpreter evaluates them.
//
// The calling convention: a scalar travels in a register; an object of
// class type by the address of an object the caller owns, a result of class
// type as a first parameter, the address it is built at. `this` follows it,
// and in a constructor or destructor of a class with virtual bases the
// construction table (build_poly.cpp). A pointer to member function travels
// as a class object does.
namespace lir {

using ir::IrKind;
using ir::IrNode;
using ir::TypeKind;
using ir::TypePtr;

struct Unsupported {
    const IrNode* at;           // may be null
    std::string what;
};
[[noreturn]] void unsupported(const IrNode* at, std::string what);

// A value in a register. An integer remembers its signedness (LIR's
// integers have none). `ref` set: the register holds the address of an
// object of that type, the value of a reference-typed expression.
struct Val {
    Reg reg = kNoReg;
    bool sgn = false;
    TypePtr ref = nullptr;
    bool flag = false;          // an I8 known to be 0 or 1
};
inline Val flag(Reg r) { Val v; v.reg = r; v.flag = true; return v; }

// An object: a variable that lives in a register, or the bytes at
// `addr + off`.
struct Place {
    Reg var = kNoReg;
    Reg addr = kNoReg;
    std::int64_t off = 0;
    TypePtr type = nullptr;
    // A bit-field: `bits` bits from bit `shift` of the byte at `off`.
    unsigned bits = 0;
    unsigned shift = 0;
    // A base or member subobject: bytes past its data may be another's.
    bool sub = false;
    bool base = false;                      // a base subobject
    const ir::Variable* object = nullptr;   // the variable this is, whole
    // `c ? a : b` with a bit-field among them: which one is known at run
    // time, and there is no address to join. Only `type` holds here.
    Reg chosen = kNoReg;
    std::shared_ptr<const Place> yes, no;
};
inline bool same_object(const Place& a, const Place& b) {
    return (a.object && a.object == b.object)
           || (a.addr != kNoReg && a.addr == b.addr && a.off == b.off && a.bits == b.bits);
}

// What the end of a scope runs for one object: `stmt`, or `run`. `built`
// holds at run time what `state` knows at build time.
struct Cleanup {
    const IrNode* stmt = nullptr;
    const IrNode* only_if = nullptr;          // `stmt` runs if this holds
    std::function<void()> run;
    const ir::Variable* target = nullptr;     // null: always runs
    const ir::Variable* progress = nullptr;   // built when this construction
    int index = 0;                            // step completes
    enum class State { No, Yes, Maybe } state = State::No;
    Reg built = kNoReg;
    Reg returned = kNoReg;   // it is the result of the `return` in progress
    bool tested[2] = {false, false};   // some [jump, exception] that leaves
                                       // the scope finds it not built
    // It stands in two scopes that share `built`: in that of the
    // full-expression, and among the parts of an object whose initialiser
    // makes it (`temporaries_of`).
    bool shared = false;
};
struct Scope {
    const IrNode* block = nullptr;            // the statement it spans; null:
                                              // a full-expression
    std::vector<Cleanup> items;               // in the order of destruction
    unsigned depth = 0;                       // `conditional_` at its start
    bool unwind_only = false;                 // only an exception runs them
    // Jumps out of it go through one copy of its cleanup, exceptions
    // through another: `chain[i]` runs the items from i on, and `selector`
    // says where to go after that.
    struct Exits {
        std::vector<BlockId> chain;
        Reg selector = kNoReg;
        std::vector<BlockId> to;
        std::map<std::pair<std::size_t, std::size_t>, BlockId> entries;
    } exits[2];                               // [jumps, exceptions]
};
// Where an exception goes: the scopes from `scopes` on end, then `dispatch`.
struct Unwind {
    std::size_t scopes = 0;
    BlockId dispatch = kNoBlock;       // made at its first use
    enum Kind {
        Handlers,      // of a `try`; `dispatch` is there
        Leave,         // out of the function
        EndProgram,    // std::terminate, once the scopes have ended
        EndAtOnce,     // std::terminate: it left a cleanup of another
    } kind = Leave;
    const ir::Function* noexcept_function = nullptr;   // named by EndProgram
    bool used = false;
};

// The rest of an expression that ends the program (a Placeholder) or throws
// is never executed: thrown to the enclosing statement or condition, with
// the current block unreachable.
struct NeverReached {};

TypePtr strip_ref(TypePtr t);
bool is_member_function_pointer(TypePtr t);
bool is_data_member_pointer(TypePtr t);
inline bool is_member_pointer(TypePtr t) { return t && t->member_of; }
bool by_address(TypePtr t);     // a class object or a pointer to member function
inline bool is_object(TypePtr t) { return by_address(t) || (t && t->kind == TypeKind::Array); }
inline const ir::Class* class_of(TypePtr t) { return t && t->kind == TypeKind::Struct ? t->class_def : nullptr; }
inline TypePtr element_of(TypePtr t) {
    while (t && t->kind == TypeKind::Array) t = t->array.elem;
    return t;
}
bool is_base_slot(const ir::Class* c, std::size_t i);
bool has_virtual_bases(const ir::Class* c);
bool names_this(const IrNode& n);
bool takes_table(const ir::Function& f);   // the construction table
// Does evaluating `n` as a value read the object it names? (Every other
// node of reference type yields the address.)
bool reads_object(const IrNode& n);
// Does this Assign bind a reference member (a mem-initialiser)?
bool binds_member(const IrNode& assign);

// One step of the program's initialisation: a call, or a global whose
// initialisation is complete.
struct InitStep { std::uint32_t call = kNoReg; const ir::GlobalVar* completed = nullptr; };

class FunctionBuilder;

class ModuleBuilder {
public:
    ModuleBuilder(const ir::Module& m, ir::ConstantEvaluator& ev, std::vector<Problem>& problems);
    std::unique_ptr<Module> run();

    const ir::Module& ir;
    const ::target::Target& tg;
    const ::target::TargetInfo& ti;
    ir::ConstantEvaluator& evaluator;
    std::unique_ptr<Module> out;

    // The machine type of a scalar; Ty::None for anything else.
    Ty scalar(TypePtr t) const;
    Ty format(::target::FloatKind k) const;
    bool is_signed(TypePtr t) const;
    std::uint64_t size_of(TypePtr t, const IrNode* at) const;
    std::uint64_t align_of(TypePtr t) const;
    bool has_layout(TypePtr t) const;
    // The bytes that are a subobject's own: none of an empty class's, and
    // not the tail padding a derived class may use.
    std::uint64_t own_size(TypePtr t, bool base, const IrNode* at) const;

    // Facts of classes and functions, computed once.
    bool has_defaults(TypePtr t, ir::NsdmiMode mode, bool as_base = false);
    bool wants_zero(TypePtr t);            // a constructor zeroes a part
    bool does_nothing(const ir::Function& dtor);
    bool does_nothing(const IrNode& stmt);
    bool asks_constant_evaluated(const IrNode& n);
    const ir::Function* destructor(const ir::Class* c) const;
    const ir::ReplacedAllocFns replaced;
    const ir::AllocationRules alloc;

    // Ids, assigned on first use.
    std::uint32_t function(const ir::Function& f, const IrNode* at);
    // What a pointer to `f` holds: `f`, or for a member function called as
    // a plain one (a captureless closure's) a function without `this`.
    std::uint32_t function_value(const ir::Function& f, const IrNode* at);
    // The function that destroys the static object `key` (a Variable or a
    // GlobalVar) at exit; kNoReg: nothing does.
    std::uint32_t exit_function(const void* key);
    // The once-flag that says when `v` is initialised (null: the
    // declaration itself does).
    const ir::Variable* exit_guard(const ir::Variable* v) const;
    bool is_exit_guard(const ir::Variable* v) const { return exit_guards_.count(v) != 0; }
    std::uint32_t global(const ir::GlobalVar& g, const IrNode* at);
    // The function to call before a use of the thread_local `g`; kNoReg:
    // none, its bytes are ready.
    std::uint32_t thread_init(const ir::GlobalVar& g) const;
    std::uint32_t string(const IrNode& literal, TypePtr elem);
    std::uint32_t static_local(const ir::Variable& v, const IrNode* at, bool per_thread = false);
    std::uint32_t static_guard(const ir::Variable& v) { return guard(&v, v.name, v.is_thread_local); }
    std::uint32_t thread_guard(const ir::GlobalVar& g) { return guard(&g, leaf(g.name), true); }
    // Null when the bytes of the thread_local `g` are its initial value;
    // else why evaluating its constant initialiser failed, or empty.
    const std::string* initialised_by_code(const ir::GlobalVar& g) const {
        const auto it = coded_.find(&g);
        return it == coded_.end() ? nullptr : &it->second;
    }
    std::uint32_t text(const std::string& s);   // characters, no terminator

    // The bits of a constant of type `t`; empty when it is no constant this
    // can compute. `failure` gets the reason when evaluating it failed.
    std::optional<Wide> constant(const IrNode& n, TypePtr t, std::string* failure = nullptr);
    // Writes the constant initialiser `n` into `d`; false (`d` unchanged)
    // when it is none.
    bool constant_data(const IrNode& n, TypePtr t, std::uint32_t d, bool required);
    // `required`: a `constexpr` or `constinit` variable. Its arithmetic
    // initialiser is evaluated whatever it contains, and `failure` says why
    // it is no constant expression.
    bool required_constant(const IrNode& n, TypePtr t, std::uint32_t d, std::string& failure);

    // ---- build_poly.cpp ----
    struct VTables {
        std::uint32_t data = 0;
        ::target::VTableLayout layout;
    };
    const VTables& vtables(const ir::Class* complete, const ir::Class* c, std::int64_t offset, const IrNode* at);
    std::uint32_t construction_table(const ir::Class* complete, const ir::Class* c, std::int64_t offset,
                                     const IrNode* at);
    std::int64_t vptr_offset(const ::target::VTable& t, const IrNode* at);
    std::int64_t vbase_position(const ir::Class* c, const ir::Class* vbase, const IrNode* at) const;
    // `type_info`: the class `std::type_info` (null: looked up by name).
    std::uint32_t rtti(const std::string& name, const ir::Class* type_info, const IrNode* at);

    // ---- build_coroutine.cpp ----
    // The operations of a coroutine whose frame is a `c`: its data.
    std::uint32_t coroutine_operations(const ir::Class* c, const IrNode* at);
    // The function that resumes, or destroys, the coroutine of a handle.
    std::uint32_t coroutine_function(bool destroys);

    // ---- build_exception.cpp ----
    // What the runtime knows of an exception object of type `t`.
    std::uint32_t thrown_type(TypePtr t);
    // Which thrown types `handler` catches and what it binds; filled by
    // `fill_handlers`, when every `throw` has been seen.
    std::uint32_t handler_table(const IrNode& handler);
    void fill_handlers();

    // ---- build_member_ptr.cpp ----
    bool holds_data_member_pointer(TypePtr t);
    bool virtual_bit_in_adj(const IrNode* at) const;
    // The two words of `&C::f`, `f` virtual.
    std::array<std::int64_t, 2> virtual_member_words(const ir::Function& f, const IrNode* at) const;

    std::string where(const IrNode& n) const;
    void report(const Unsupported& u, const std::string& function);

private:
    static std::string leaf(std::string_view name);
    std::uint32_t guard(const void* object, std::string_view name, bool per_thread);
    struct Job {
        std::uint32_t id;
        std::function<Function(FunctionBuilder&)> build;
        Unwind::Kind kind;
    };
    std::uint32_t add_function(Function shell, std::function<Function(FunctionBuilder&)> build,
                               Unwind::Kind kind = Unwind::Leave);
    Function signature(const ir::Function& f, const IrNode* at, bool with_this, bool with_table = true);
    void word(Data& d, std::uint64_t at, std::int64_t v) const;   // pointer-wide
    void address(Data& d, std::uint64_t at, bool function, std::uint32_t id, std::int64_t offset = 0);
    std::uint32_t reserve_data(std::string name, std::uint64_t size);   // read-only
    void fill_data(std::uint32_t id, Data d);
    std::uint32_t vtable_function(const ::target::VTableEntry& e, const IrNode* at);
    std::array<std::int64_t, 2> member_words(const ::target::MemberPointer& v, const IrNode* at) const;
    bool constant_member(const IrNode& n, TypePtr t, Data& d, std::uint64_t at);
    void null_members(Data& d, TypePtr t, std::uint64_t at);
    bool constant_class(const IrNode& n, TypePtr t, Data& d, std::uint64_t at);
    bool constant_bytes(const IrNode& n, TypePtr t, Data& d, std::uint64_t at);
    void write(Data& d, std::uint64_t at, Ty t, const Wide& bits) const;
    bool constant_address(const IrNode& n, Reloc& r);
    std::uint32_t add_data(std::string name, TypePtr t, std::int64_t align, const IrNode* at);
    void build_init();
    void initialise(const ir::GlobalVar& g, std::vector<InitStep>& order);
    std::unordered_set<const ir::GlobalVar*> initialised_;
    std::unordered_set<const void*> walked_;       // functions and classes
    // The exit entries of each object with one.
    std::unordered_map<const void*, std::vector<const ir::Module::StaticLocalDtor*>> exit_entries_;

    std::vector<Problem>& problems_;
    std::unordered_set<std::string> reported_;
    std::deque<Job> jobs_;
    std::unordered_map<const ir::Function*, std::uint32_t> functions_;
    std::unordered_map<const ir::GlobalVar*, std::uint32_t> globals_;
    std::unordered_map<const ir::GlobalVar*, std::uint32_t> init_functions_;
    std::unordered_map<const ir::GlobalVar*, std::uint32_t> thread_inits_;
    std::unordered_map<const IrNode*, std::uint32_t> strings_;
    std::unordered_map<const ir::Variable*, std::uint32_t> statics_;
    std::unordered_map<const void*, std::uint32_t> guards_;
    std::unordered_map<const ir::GlobalVar*, std::string> coded_;   // thread_local ones
    bool required_constant_ = false;   // of the object that `constant_data` fills
    std::unordered_set<const ir::Variable*> exit_guards_;
    std::unordered_map<const ir::Function*, std::uint32_t> plain_;
    std::unordered_map<const void*, std::uint32_t> exits_;
    mutable std::unordered_map<const ir::Class*, bool> has_layout_;
    std::map<std::pair<const ir::Class*, int>, bool> has_defaults_;
    std::unordered_map<const ir::Class*, bool> wants_zero_;
    std::unordered_map<const ir::Function*, bool> does_nothing_;
    std::unordered_map<const ir::Class*, bool> holds_member_pointer_;
    using Subobject = std::tuple<const ir::Class*, const ir::Class*, std::int64_t>;
    std::map<Subobject, VTables> vtables_;
    std::map<Subobject, std::uint32_t> tables_;
    std::map<std::string, std::uint32_t> trap_functions_;
    std::map<std::tuple<const ir::Function*, const ir::Function*, int, std::int64_t, std::int64_t, std::int64_t>,
             std::uint32_t> entries_;
    std::unordered_map<const ::target::RecordShape*, const ir::Class*> by_shape_;
    std::unordered_map<std::string, const ir::Class*> classes_by_name_;
    std::unordered_map<std::string, std::uint32_t> rtti_;
    std::vector<std::pair<TypePtr, std::uint32_t>> thrown_;
    std::map<const IrNode*, std::uint32_t> handlers_;
    std::unordered_map<const ir::Class*, std::uint32_t> destroyers_;
    std::unordered_map<const ir::Class*, std::uint32_t> coroutines_;
    std::uint32_t coroutine_functions_[2] = {kNoReg, kNoReg};
};

// unwind.cpp: calls that let no exception out lose their edge, what only
// those reached goes, and so do registers and slots without a use.
// `bookkeeping[k]`: registers of function k that are dropped when nothing
// reads them.
void settle(Module& m, const std::unordered_map<std::uint32_t, std::unordered_set<Reg>>& bookkeeping);

class FunctionBuilder {
public:
    // `kind`: what an exception that leaves the function does.
    FunctionBuilder(ModuleBuilder& mb, Function shell, Unwind::Kind kind = Unwind::EndProgram)
        : mb_(mb), f_(std::move(shell)), unwinds_{{0, kNoBlock, kind}} {}
    Function body(const ir::Function& f);
    Function global_init(const ir::GlobalVar& g);
    // The call of `f` with a null `this`.
    Function without_this(const ir::Function& f);
    Function run_at_exit(const std::vector<const ir::Module::StaticLocalDtor*>& entries);
    // Initialises the calling thread's `all` on its first call.
    Function thread_init(const std::vector<const ir::GlobalVar*>& all);
    Function trap_only(std::string text);
    // What the vtable entry `e` holds when it is not `f` itself: `f` with
    // `this` and the result adjusted, or a complete or deleting destructor.
    Function vtable_entry(const ir::Function& f, const ::target::VTableEntry& e, const ir::Function* slot);
    // The program's initialiser: a call of each function, in order, and
    // the registration of the objects destroyed at exit.
    Function initialise_all(const std::vector<InitStep>& steps);
    // Destroys the `t` its parameter points to.
    Function destroyer(TypePtr t);
    Function coroutine_operation(const ir::Class* c, bool destroys);
    Function coroutine_handle_function(bool destroys);
    std::unordered_set<Reg> bookkeeping() { return std::move(bookkeeping_); }

private:
    // ---- instructions ----
    Reg reg(Ty t);
    Ty ty(Reg r) const { return f_.regs[r]; }
    Inst& emit(Op op, Ty ty, Reg dst, Reg a = kNoReg, Reg b = kNoReg);
    Reg op(Op op, Ty ty, Reg a, Reg b = kNoReg);
    Reg compare(Op op, Reg a, Reg b);
    Reg constant(Ty t, Wide bits);
    Reg constant(Ty t, std::int64_t v) { return constant(t, Wide::from_i64(v)); }
    // With a constant on the right. Two arguments that both write
    // instructions have no order in C++, and the output must have one.
    Reg op_const(Op o, Ty t, Reg a, std::int64_t v) { return op(o, t, a, constant(t, v)); }
    Reg compare_const(Op o, Reg a, std::int64_t v) { return compare(o, a, constant(ty(a), v)); }
    BlockId block();
    void at(BlockId b) { cur_ = b; }
    void jump(BlockId b);
    void branch(Reg cond, BlockId yes, BlockId no);
    void trap(std::string text);
    void contract_check(const IrNode& n);
    void contract_violated(const IrNode& n, bool predicate_threw);
    void call_contract_handler(const IrNode& n, const ir::Function& h, bool predicate_threw);
    void trap_if(Reg cond, std::string text);
    Function finish();
    void call_runtime(const char* name, std::vector<Reg> args);

    // ---- build_stmt.cpp ----
    void stmt(const IrNode& n);
    void stmt_body(const IrNode& n);
    void statement_or_value(const IrNode* n);
    void var_decl(const IrNode& n);
    void initialise(const Place& p, const IrNode& init, const ir::Variable* owned = nullptr);
    void zero(const Place& p, const IrNode* at);
    void loop(const IrNode& n);
    void return_value(const IrNode& n, const IrNode& e);
    void find_addressed(const IrNode& n);
    enum class Use { Value, Direct, Address };
    void find_addressed(const IrNode& n, Use use);

    // ---- build_scope.cpp ----
    void open_scope(const IrNode* block, const std::vector<const IrNode*>& cleanup, bool unwind_only = false);
    void close_scope();
    void choose_exit(const Scope::Exits& out);
    // `v` exists now (`progress`: the construction step `n` is stamped
    // for has completed).
    void built(const ir::Variable* v);
    void completed(const IrNode& n);
    void set_built(Scope& s, Cleanup& c);
    void run_cleanup(const Cleanup& c);
    void run_if_built(const Cleanup& c, BlockId rest);
    // The block to jump to that ends the scopes from `keep` on, as they
    // are now, and goes on at `to`.
    BlockId leave(std::size_t keep, BlockId to, bool unwinding = false);
    void go(std::string_view label);
    void expect_built_in(const IrNode& loop);
    // Runs `body`, a full-expression, then `cleanup` (a Block of
    // destructor calls, or null).
    void initialise_global(const ir::GlobalVar& g);
    void full_expression(const IrNode* cleanup, const std::function<void()>& body);
    void at_exit(const void* key, bool per_thread);
    void guard_set(const ir::Variable& guard);

    // ---- build_runtime.cpp ----
    Val intrinsic(const ir::Function& f, const std::vector<Reg>& args, const IrNode& n);
    Val allocation_function(const ir::Function& f, const std::vector<Reg>& args, const IrNode* n);
    Val runtime_call(const char* name, std::string_view types, std::vector<Reg> args, const ir::Function& f,
                     bool throws, const IrNode& n);
    Val float_call(std::string name, std::string types, std::vector<Reg> args, std::size_t at,
                   const ir::Function& f, const IrNode& n);

    // ---- build_coroutine.cpp ----
    Val coroutine_intrinsic(const ir::Function& f, const std::vector<Reg>& args, const IrNode& n);

    // ---- build_exception.cpp ----
    [[noreturn]] void throw_(const IrNode& n);
    Reg exception_storage(TypePtr t, TypePtr thrown, const IrNode* at);
    void try_(const IrNode& n);
    void handler(const IrNode& h, Reg found, BlockId done);
    void null_pointer(const Place& p, const IrNode* at);
    // The register of the exception being unwound.
    Reg exception();
    // Where an exception that is there goes from here, and where a call
    // goes that left one pending.
    BlockId unwind_target();
    BlockId landing();
    [[noreturn]] void unwind(Reg thrown);
    // Runs `body`, statements that must let no exception out: it would end
    // the program.
    void contained(const std::function<void()>& body);
    // Runs `body`; an exception out of it runs `undo`.
    void guarded(std::function<void()> undo, const std::function<void()>& body);
    // The same for objects built one after the other: `undo[k]` destroys
    // one, the last built first; `body` calls `done(k)` when it is built.
    using Done = std::function<void(std::size_t)>;
    void guarded_parts(std::vector<std::function<void()>> undo, const std::function<void(const Done&)>& body);
    // (`steps`: in the order in which they are built; `done` counts those that have a `run`)
    void guarded_steps(std::vector<Cleanup> steps, const std::function<void(const Done&)>& body);
    // What destroys the temporaries that `init` makes, the first made first.
    std::vector<Cleanup> temporaries_of(const IrNode& init);
    bool in_two_scopes(const std::vector<Cleanup>& temporaries) const;
    bool needs_destruction(TypePtr t);
    Reg own_flag();
    void result_exists();
    bool destroyed_alone(const ir::Class* c, std::size_t i);
    Reg throwing_runtime(const char* name, Ty result, std::vector<Reg> args);

    // ---- build_object.cpp ----
    void build_object(const Place& p, const IrNode& n, const ir::Variable* owned);
    void lend(const IrNode* n, const Place& p, const ir::Variable* owned,
              std::vector<const ir::Variable*>& lent);
    void copy_object(const Place& to, Place from, const IrNode* at);
    Place temporary(TypePtr t, const IrNode* at);
    Place object_value(const IrNode& n);       // of class or array type
    bool discard_object(const IrNode& n);      // false: `n` is no object
    Place construct(const IrNode& n);
    void aggregate(const Place& p, const IrNode& n);
    // `complete`: the object is no base subobject.
    Place member(const Place& object, const ir::Class* c, std::size_t i, const IrNode* at, bool complete = false);
    void set_storage(const Place& p, ir::NsdmiMode mode, bool zeroed, const IrNode* at);
    void defaults(const Place& p, ir::NsdmiMode mode, bool as_base, const IrNode* at);
    void member_initialiser(const Place& object, const ir::Class* c, std::size_t i, const IrNode* at);
    void initialise_member(const Place& m, const IrNode& init);
    void each_element(Reg base, TypePtr elem, Reg from, Reg to, bool backwards, const IrNode* at,
                      const std::function<void(const Place&)>& body);
    void destroy(const Place& p, const IrNode* at);
    void destroy_elements(Reg base, TypePtr elem, Reg from, Reg to, const IrNode* at);
    void call_constructor(const ir::Function& f, Reg object, const IrNode& n, std::size_t first);
    Val new_object(const IrNode& n);
    Val new_array(const IrNode& n);
    void array_tail(const IrNode& n, Reg first, Reg count);
    void free_array(const IrNode& n, Reg first, Reg count);
    Val braced_new_array(const IrNode& n);
    void delete_object(const IrNode& n);
    Reg allocate(Reg size, TypePtr t);
    void release(Reg p);
    void call_deallocation(const ir::Deallocation& d, Reg p, Reg size, TypePtr t, const IrNode* at);
    Reg convert_to_param(Reg v, const ir::Function& f, std::size_t i);

    // ---- build_poly.cpp ----
    Reg data_address(std::uint32_t id, std::int64_t offset = 0);
    Reg load_at(Ty t, Reg p, std::int64_t offset);
    Reg moved(Reg p, std::int64_t by);
    Reg unless_null(Reg p, const std::function<Reg()>& f);
    void enter_table(const ir::Function& f, Reg self, Reg table);
    void store_vptrs(Reg self, const ir::Class* c, const IrNode* n);
    const IrNode* base_access(const IrNode& call);
    Reg table_argument(const IrNode& call, const ir::Function& f);
    Reg virtual_base(Reg object, const ir::Class* c, const ir::Class* vbase, const IrNode* n);
    Reg to_base(Reg p, const ir::Class* from, const ir::Class* to, const IrNode* n);
    Val convert_to_virtual_base(const IrNode& n, const IrNode& e);
    Val virtual_call(const IrNode& n, const Place* built_at = nullptr);
    void delete_virtual(Reg p, const ir::Function& dtor, const IrNode& n);
    // `::delete p`: the complete destructor, then the global function.
    void delete_virtual_globally(Reg p, const ir::Function& dtor, TypePtr t, const IrNode& n);
    Val type_id(const IrNode& n);
    Val dynamic_cast_(const IrNode& n);

    // ---- build_member_ptr.cpp ----
    struct MemberFn { Reg code = kNoReg; Reg adj = kNoReg; };
    MemberFn load_member_fn(const Place& p);
    void store_member_fn(const Place& p, const MemberFn& m);
    Reg names_member_fn(const MemberFn& m, const IrNode* n);
    bool build_member_fn(const Place& p, const IrNode& n);
    void null_members(const Place& p, const IrNode* n);
    Val convert_data_member(const IrNode& n, const IrNode& e);
    Reg member_truth(const IrNode& n);
    Val compare_members(const IrNode& n, const IrNode& l, const IrNode& r);
    Place member_access(const IrNode& n, const IrNode& object, const IrNode& pointer);
    Val member_call(const IrNode& n, const Place* built_at);

    // ---- build_expr.cpp ----
    Val value(const IrNode& n);         // may be a reference's address
    Val scalar(const IrNode& n);        // the value itself
    Reg condition(const IrNode& n);     // an I8: 0 or 1
    Reg address(const IrNode& n);       // what a reference binds to
    void discard(const IrNode& n);
    Place place(const IrNode& n);
    Place variable(const ir::Variable& v, const IrNode* at);
    Reg address_of(const Place& p);
    Val load(const Place& p, const IrNode* at);
    void store(const Place& p, Val v, const IrNode* at);
    Place chosen(const IrNode& n);
    void each_choice(const Place& p, const std::function<void(const Place&)>& f);
    Place assign(const IrNode& n, Val& stored);
    Place step(const IrNode& n, Val& result);
    // `built_at`: where a result of class type is built.
    Val call(const IrNode& n, const Place* built_at = nullptr);
    // A result by address goes first; the value of the finished call `i`.
    void result_argument(TypePtr result, std::vector<Reg>& args, const Place* built_at, const IrNode& n);
    Val returned(Inst& i, TypePtr result);
    // (a constructor or destructor of a complete object, or any other
    // function that returns nothing)
    void emit_call(const ir::Function& f, std::vector<Reg> args, const IrNode* at);
    Val fit(const Place& p, Val v);     // the value a bit-field then holds
    Val load_bits(const Place& p);
    void store_bits(const Place& p, Reg v);
    Val ternary(const IrNode& n);
    [[noreturn]] void never_reached(const IrNode& n);
    Reg argument(const IrNode& n, TypePtr param);
    Val constant_value(TypePtr t, Wide bits);

    // ---- build_scalar.cpp ----
    Val convert(Val v, TypePtr to, const IrNode* at);
    Val convert_float(Val v, Ty to);
    Val resize(Val v, Ty to, bool sgn);
    Reg truth(Val v);
    Val binary(ir::BinOp op, Val l, TypePtr lt, Val r, TypePtr rt, TypePtr result, const IrNode& n);
    Val pointer_binary(ir::BinOp op, Val l, TypePtr lt, Val r, TypePtr rt, TypePtr result, const IrNode& n);
    Val unary(const IrNode& n);
    Val bit_cast(Val v, TypePtr to, const IrNode& n);
    Reg scaled(Val index, std::int64_t size);
    std::int64_t step_of(TypePtr pointer, const IrNode& n);

    ModuleBuilder& mb_;
    Function f_;
    BlockId cur_ = 0;
    TypePtr returns_ = nullptr;
    struct Loop { BlockId brk; BlockId cont; std::size_t scopes; };
    std::vector<Loop> loops_;
    std::unordered_map<std::string_view, BlockId> labels_;
    // For a label ahead: the `Cleanup::built` of the objects that a `goto` to it
    // finds not built, as the `break` in `case 1: break; default: S s;` finds `s`.
    std::unordered_map<std::string_view, std::unordered_set<Reg>> unbuilt_at_;
    std::unordered_map<const ir::Variable*, Reg> var_regs_;
    std::unordered_map<const ir::Variable*, std::uint32_t> var_slots_;
    std::unordered_set<const ir::Variable*> addressed_;
    std::vector<Reg> entry_zeros_;
    std::vector<Scope> scopes_;
    std::vector<Unwind> unwinds_;                    // the innermost last
    Reg exc_ = kNoReg;                               // see `exception`
    std::map<std::tuple<BlockId, Reg, bool>, BlockId> landings_;
    BlockId resume_ = kNoBlock;                      // leaves with it pending
    // Set while the objects of a `return` are destroyed: the result exists
    // already and an exception destroys it too ([except.ctor]/2).
    Reg result_built_ = kNoReg;
    bool leaving_ = false;
    unsigned conditional_ = 0;   // how many conditions the code being built
                                 // depends on
    struct Conditional {
        explicit Conditional(unsigned& n) : n_(n) { ++n_; }
        ~Conditional() { --n_; }
        Conditional(const Conditional&) = delete;
        Conditional& operator=(const Conditional&) = delete;
        unsigned& n_;
    };
    // In a constructor or destructor of a class with virtual bases: the
    // class, its construction table, and the one the caller gave.
    const ir::Class* class_ = nullptr;
    Reg table_ = kNoReg;
    Reg given_table_ = kNoReg;
    const IrNode* complete_base_ = nullptr;   // an access to a virtual base
                                              // of a complete object
    // Registers of the builder's own; what writes one nobody reads goes.
    std::unordered_set<Reg> bookkeeping_;
    std::unordered_set<const ir::Variable*> params_;
    // Variables whose object is not in a slot of its own.
    std::unordered_map<const ir::Variable*, Place> placed_;
    Place result_;                                   // of class type
    const ir::Variable* result_slot_ = nullptr;      // built at `result_`
    Reg return_reg_ = kNoReg;
    BlockId return_block_ = kNoBlock;
    bool static_temporaries_ = false;    // they live as long as the program
    bool thread_temporaries_ = false;    // or the thread
    std::unordered_set<const ir::Variable*> zero_filled_;   // by a `ZeroFill`
    std::unordered_map<const ir::Variable*, int> guard_sets_;
    std::vector<const ir::Variable*> reached_statics_;
    std::vector<const ir::Variable*> initialising_;   // the static objects being initialised, innermost last
    struct ArrayTail { const IrNode* allocation; Reg first; Reg count; };
    std::vector<ArrayTail> array_tails_;             // braced array news
};

}  // namespace lir
