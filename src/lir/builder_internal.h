#pragma once

#include "ir/constant_evaluator.h"
#include "ir/ir.h"
#include "lir/builder.h"
#include "target/target.h"

#include <deque>
#include <optional>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

// The Tree IR -> LIR builder. `ModuleBuilder` (builder.cpp) numbers
// functions and data objects as they are first used and works through the
// functions; `FunctionBuilder` translates one body: build_stmt.cpp
// (control flow, declarations), build_expr.cpp (values and places),
// build_scalar.cpp (arithmetic and conversions, the rules of
// interp_ops.cpp).
//
// Operands are emitted in the order the interpreter evaluates them.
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
};

// The rest of an expression that ends the program (a Placeholder) is never
// executed: thrown to the enclosing statement or condition, with the
// current block unreachable.
struct NeverReached {};

TypePtr strip_ref(TypePtr t);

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

    // Ids, assigned on first use.
    std::uint32_t function(const ir::Function& f, const IrNode* at);
    std::uint32_t global(const ir::GlobalVar& g, const IrNode* at);
    std::uint32_t string(const IrNode& literal, TypePtr elem);
    std::uint32_t static_local(const ir::Variable& v, const IrNode* at);
    std::uint32_t static_guard(const ir::Variable& v);
    std::uint32_t text(const std::string& s);   // characters, no terminator

    // The bits of a constant of type `t`; empty when it is no constant this
    // can compute. `failure` gets the reason when evaluating it failed.
    std::optional<Wide> constant(const IrNode& n, TypePtr t, std::string* failure = nullptr);
    // Writes the constant initialiser `n` into `d`; false (`d` unchanged)
    // when it is none.
    bool constant_data(const IrNode& n, TypePtr t, std::uint32_t d);
    // `required`: a `constexpr` or `constinit` variable. Its arithmetic
    // initialiser is evaluated whatever it contains, and `failure` says why
    // it is no constant expression.
    bool required_constant(const IrNode& n, TypePtr t, std::uint32_t d, std::string& failure);
    std::string where(const IrNode& n) const;
    void report(const Unsupported& u);

private:
    struct Job {
        std::uint32_t id;
        const ir::Function* body;     // one of the two
        const ir::GlobalVar* init;
        std::string trap;             // `init` ends the program with this
    };
    bool constant_bytes(const IrNode& n, TypePtr t, Data& d, std::uint64_t at);
    void write(Data& d, std::uint64_t at, Ty t, const Wide& bits) const;
    bool constant_address(const IrNode& n, Reloc& r);
    std::uint32_t add_data(std::string name, TypePtr t, std::int64_t align, const IrNode* at);
    void build_init();
    void initialise_early(const ir::GlobalVar* g, std::unordered_set<const ir::GlobalVar*>& early,
                          std::vector<std::uint32_t>& order);

    std::vector<Problem>& problems_;
    std::unordered_set<std::string> reported_;
    std::deque<Job> jobs_;
    std::unordered_map<const ir::Function*, std::uint32_t> functions_;
    std::unordered_map<const ir::GlobalVar*, std::uint32_t> globals_;
    std::unordered_map<const ir::GlobalVar*, std::uint32_t> init_functions_;
    std::unordered_map<const IrNode*, std::uint32_t> strings_;
    std::unordered_map<const ir::Variable*, std::uint32_t> statics_;
    std::unordered_map<const ir::Variable*, std::uint32_t> guards_;
};

class FunctionBuilder {
public:
    FunctionBuilder(ModuleBuilder& mb, Function shell) : mb_(mb), f_(std::move(shell)) {}
    Function body(const ir::Function& f);
    Function global_init(const ir::GlobalVar& g);
    Function trap_only(std::string text);
    // The program's initialiser: a call of each function, in order.
    Function call_all(const std::vector<std::uint32_t>& ids);

private:
    // ---- instructions ----
    Reg reg(Ty t);
    Ty ty(Reg r) const { return f_.regs[r]; }
    Inst& emit(Op op, Ty ty, Reg dst, Reg a = kNoReg, Reg b = kNoReg);
    Reg op(Op op, Ty ty, Reg a, Reg b = kNoReg);
    Reg compare(Op op, Reg a, Reg b);
    Reg constant(Ty t, Wide bits);
    Reg constant(Ty t, std::int64_t v) { return constant(t, Wide::from_i64(v)); }
    BlockId block();
    void at(BlockId b) { cur_ = b; }
    void jump(BlockId b);
    void branch(Reg cond, BlockId yes, BlockId no);
    void trap(std::string text);
    void trap_if(Reg cond, std::string text);
    Function finish();

    // ---- build_stmt.cpp ----
    void stmt(const IrNode& n);
    void stmt_body(const IrNode& n);
    void statement_or_value(const IrNode* n);
    void var_decl(const IrNode& n);
    void initialise(const Place& p, const IrNode& init);
    void zero(const Place& p, const IrNode* at);
    void loop(const IrNode& n);
    void find_addressed(const IrNode& n);
    enum class Use { Value, Direct, Address };
    void find_addressed(const IrNode& n, Use use);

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
    Place assign(const IrNode& n, Val& stored);
    Place step(const IrNode& n, Val& result);
    Val call(const IrNode& n);
    Val intrinsic(const ir::Function& f, const std::vector<Reg>& args, const IrNode& n);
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
    struct Loop { BlockId brk; BlockId cont; };
    std::vector<Loop> loops_;
    std::unordered_map<std::string_view, BlockId> labels_;
    std::unordered_map<const ir::Variable*, Reg> var_regs_;
    std::unordered_map<const ir::Variable*, std::uint32_t> var_slots_;
    std::unordered_set<const ir::Variable*> addressed_;
    std::vector<Reg> entry_zeros_;
};

}  // namespace lir
