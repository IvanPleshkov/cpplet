# Compiler blockers CB-141..CB-186 — **archived**

> **STATUS: archived / closed for new entries.** This file is the
> historical log of compiler limitations the std-implementation
> session tracked between CB-141 and CB-186. Nearly all entries are
> resolved; the few that remain open (CB-145, CB-178, CB-183) were
> migrated verbatim to the new active tracker
> [**open-blockers.md**](open-blockers.md) (CB-187+). New CB IDs go
> there.
>
> Resolved entries are kept here for git-blame context and so
> existing `.skip` files / commit messages that reference the old CB
> IDs still anchor to a real section.

---

## Open compiler blockers (CB-141+)

Active tracker for tree-interp / resolver limitations the std-
implementation session was working around between CB-141 and CB-186.

**Per project rules:** the std side does NOT route around these
with non-conformant hacks. Bodies stay `throw 0;` or correct-but-
blocked until the compiler session lifts the limitation.

New IDs at the time of this archive started at **CB-141**.

## Index

| ID | One-line | Severity |
|----|----------|----------|
| ~~[CB-141]~~ | ~~Variadic template recursion doesn't pick when first arg is non-fundamental.~~ **Resolved 2026-05-28.** Not a picker bug — a PARSE bug. `template<class T, class... Rest> f(const char* first, T t, Rest... rest)` never registered: the skeleton's `multi-decl` rule won the race on the interior `T t, Rest... rest` (forming the pointer/cv first-param type takes extra passes, delaying `param-list`) and mis-split the param list, so `f` wasn't a symbol and the call fell to the 0-arg overload. Fix in [`multi_decl.cpp`](../../src/parser/rules/multi_decl.cpp): inside a ParenGroup, bail when a `...` follows the next declarator name — an unambiguous parameter-pack signal. Bare `int`/`double` first params worked only because `param-list` folded them before `multi-decl` reached the pack. Golden: `cb141_variadic_compound_first_param.in`. | — |
| ~~[CB-142]~~ | ~~Variadic template fn calling function-typed param via `args...` doesn't lower.~~ **Resolved 2026-05-27** in [`deduce.cpp`](../../src/semantics/deduce.cpp). Root cause was not pack-related: template-argument deduction lacked function-to-pointer decay. `infer_type(NameRef dbl)` yields a bare `FunctionType`, but the param pattern is `PointerType(FunctionType(...))`; with no decay path the deduction returned false and the instance was never materialised — `f(args...)` in the body then resolved nowhere. Fix: in the `PointerType` arm of `deduce_pattern`, when pattern's pointee is `FunctionType` and the arg is `FunctionType`, peel-and-match (mirrors the array-to-pointer decay already there). The doc repro `template<class... Args> int call_via_ptr(int(*)(int), Args... args){ return f(args...); }` now returns 42. **Follow-on:** the harder `R(*)(Args...)` shape (pack INSIDE the fn-type pattern) needs separate pack-aware FunctionType param-list deduction in [`deduce.cpp:1755`](../../src/semantics/deduce.cpp#L1755) — that path still requires equal arity. Tracked as a slice of CB-142.b should `std::function<R(Args...)>` need it. | — |
| ~~[CB-143]~~ | ~~Overlapping template ctors `(It, size_type)` vs `(It, End)` — picker chose the more-general `(It, End)` for `(ptr, size_t)`.~~ **Resolved 2026-05-28.** Three coupled fixes: (1) `try_instantiate_ctor_template` ([`lower_class_init.cpp`](../../src/ir/lower_class_init.cpp)) gained a partial-ordering pass over arity-matching template ctors that deduce, picking the unique most-specialised ([temp.func.order]); (2) `extract_function_template_shape` ([`deduce.cpp`](../../src/semantics/deduce.cpp)) now handles ctor shapes so `is_more_specialized` works for ctors; (3) the real prerequisite — `denotes_size_t` in `deduce.cpp` recognises that a `size_t`/`size_type` param (which resolves through `using size_t = decltype(sizeof(0))`) is the same type as an `unsigned long` arg, so `(It, size_type)` actually deduces. The earlier "parse `(size_t)5`" theory was only the first layer. Golden: `cb143_overlapping_template_ctors.in`. | — |
| ~~[CB-144]~~ | ~~Free fn template can't deduce class-template pack `tuple<Types...>`.~~ **Resolved 2026-05-27** in [`deduce.cpp`](../../src/semantics/deduce.cpp). The TemplateId-vs-TemplateId arm of `deduce_pattern` required equal arity — pattern `tuple<Types...>` (1 child, a PackExpansion) against arg `tuple<int, double, char>` (3 children) failed the size check. Fix: detect `PackExpansion(NameRef pack-name)` as the last pattern arg; match leading non-pack slots positionally, then accumulate the remaining arg slots into `pack_mapping[pack-name]`. Pack mapping is now threaded through `deduce_pattern` (new optional pointer param) and propagated through the ReferenceType / QualifiedType peel branches. Critically, each accumulated arg is **deep-copied into `owned_storage`** before its pointer is stashed — otherwise the call-loop's stack-local `inferred` NodePtr destroys them on the next iteration, leaving the pack pointers dangling (substitute then reads garbage). `get_head(tuple<int, double, char>&)` now deduces and instantiates correctly. | — |
| ~~[CB-145]~~ | ~~No stable per-template-instantiation tag.~~ **Resolved 2026-05-27** in [`lower_stmt.cpp`](../../src/ir/lower_stmt.cpp) + [`tree_interp.cpp`](../../src/backends/tree_interp/tree_interp.cpp) + `Variable::is_static` in [`ir.h`](../../src/ir/ir.h). Root cause: `static` on a local var was silently dropped by the `DeclModifierList` handler — the variable lowered as a plain stack local, so `&x` differed per call. Fix: propagate `static` into a new `Variable::is_static` flag; tree-interp routes those slots through a `static_locals_` map keyed by `Variable*` with `unique_ptr<Value>` for address stability, and runs the initializer exactly once on first reach. The canonical per-T tag idiom `template<class T> const void* tag(){ static char x; return &x; }` now works: `tag<int>() == tag<int>()` and `tag<int>() != tag<double>()`. Approach B (`&h<T>::run`) was already working as an alternative. Approaches C/D (out-of-class static var def, fn-template address) remain blocked separately. | — |
| ~~[CB-146]~~ | ~~Instantiating `hash<basic_string>` trips string op= body.~~ **Resolved 2026-05-28.** Not a picker/op= bug — the doc's test built the string via copy-init `std::string s = "..."`, which lowered to a bare `VarDecl(StringConst)` (raw literal in the struct slot, NO ctor call). At interp time that mis-dispatched into the primary template's `operator=`/ctor body (unsubstituted `?` param) → "FieldAccess parent is not a struct value". Direct-init `string s("...")` always worked (so existing tests passed). Fix in [`lower_stmt.cpp`](../../src/ir/lower_stmt.cpp): copy-init from a LITERAL to a class type routes through the ctor-call path (converting ctor). `std::hash<basic_string>` un-stubbed with a real FNV-1a body. Golden: `cb146_copy_init_converting_ctor.in`, `string/hash_basic_string.in`. | — |
| ~~[CB-147]~~ | ~~Mixed `*` `/` `+` `-` precedence evaluates incorrectly.~~ **Resolved 2026-05-27** in [`binary_op.cpp`](../../src/parser/rules/binary_op.cpp). The dispatcher used to visit every Expr position in one pass, letting a same-precedence op further right fold first and producing a right-leaning tree. The rule now defers when the previous sibling is an unambiguous binop (`+`/`-`/`*`/`/`/`%`/`&`/`|`/`^`/`&&`/`||`/`==`/`!=`) of same-or-higher precedence — the left-fold commits first. `x*2 + x/4 - x/10 + 5` evaluates correctly to 220. Std side: 3 additional tests passed after the fix. | — |
| ~~[CB-148]~~ | ~~Virtual `const` method override not dispatched.~~ **Resolved 2026-05-27** in binary refresh — both pure-virtual and non-pure const overrides now dispatch correctly through `Base*`. Tested with templated `Impl<T>` subclass too. | — |
| ~~[CB-149]~~ | ~~Templated `new` / placement-`new` of templated type from template body fails.~~ **Resolved 2026-05-27** in [`new_delete.cpp`](../../src/parser/rules/new_delete.cpp) + [`lower_stmt.cpp`](../../src/ir/lower_stmt.cpp). Two distinct root causes uncovered: **(a)** `new T<U>(v)` inside a template body left the type slot as `Ambiguous(CallExpr, BinaryOp)` because the template-disambiguator couldn't decide between `T<U>(v)` as a template-id call vs `T < U > (v)` as a `<` / `>` comparison chain. The new-expr rule's `call_for_new` helper didn't peer through `Ambiguous`, so the rule never folded. Fix: extended the helper (and the corresponding child-move path) to pick the `CallExpr` alternative — `new` keyword commits to the call interpretation. **(b)** Placement `::new (buf) Box<T>(v);` inside a template body landed in the Block as a bare `NewExpr` with no `ExprStmt` wrapper, so `lower_stmt`'s switch defaulted to "unsupported statement kind". Fix: added a `NewExpr` case to `lower_stmt` that wraps it as an expression-statement (value-discard) on the fly. All three documented shapes (`new T(v)`, `new Box<T>(v)`, `::new (buf) Box<T>(v)`) now lower and execute correctly. SBO-based `any_lite` with templated ctor `::new (storage) T(v);` works end-to-end. | — |
| ~~[CB-150]~~ | ~~`__is_convertible_to` doesn't handle arithmetic conversions.~~ **Resolved 2026-05-27** in [`intrinsics.cpp`](../../src/semantics/intrinsics.cpp). The intrinsic now reports `true` for BuiltinType→BuiltinType when both sides are arithmetic kinds (bool, char family, integers, floats), in addition to the existing identity check. `is_convertible_v<int, double>` etc. now `true`. | — |
| ~~[CB-151]~~ | ~~Recursive partial spec on array rank isn't selected.~~ **Resolved 2026-05-27** — independently fixed (likely by the CB-147 left-assoc fix making `N - 1` reach the right partial spec). `extent_v<int[5][3], 1> == 3` and `rank_v<int[5][3]> == 2` both pass against the current std/type_traits. | — |
| ~~[CB-152]~~ | ~~`decltype(call-expr)` in template body doesn't lower.~~ **Resolved 2026-05-27** — independently fixed (most likely by the CB-142 function-to-pointer decay landing, which let `declval<int(*)(int)>()(declval<int>())` resolve its callee type). `std::invoke_result_t<int(*)(int), int>` and the Functor-receiver variant both lower and return correct types end-to-end against the canonical body. | — |
| ~~[CB-153]~~ | ~~Empty-pack fold expression doesn't lower.~~ **Resolved 2026-05-27** in [`substitute.cpp`](../../src/semantics/substitute.cpp). FoldExpr substitution now emits the spec's identity values when the pack is empty: `&&` → `true`, `\|\|` → `false`, `,` → `0`. `conjunction<>` / `disjunction<>` now use the canonical single-body fold; no empty-spec workaround needed. | — |
| ~~[CB-154]~~ | ~~Unary `!` in template-arg fold doesn't lower.~~ **Resolved 2026-05-27** in [`builtin_functional_cast.cpp`](../../src/parser/rules/builtin_functional_cast.cpp). Root cause: in TemplateArgList context the rule only accepted comma as an expression-introducer, so `bc<!bool(B::value)>` let `func-type-template-arg` grab `bool(B::value)` as `FunctionType(bool, ParamList(ParamDecl(QualifiedName)))`. Functional-cast now also accepts unary-prefix punctuators (`!`/`~`/`-`/`+`) — fires first and yields `CallExpr(bool, B::value)`. `negation` restored to the canonical `bool_constant<!bool(B::value)>`. | — |
| ~~[CB-155]~~ | ~~Per-T constant in template ctor bakes to first instantiation.~~ **Resolved 2026-05-27** in [`lower_class_init.cpp`](../../src/ir/lower_class_init.cpp) + `Function::is_template_instance` in [`ir.h`](../../src/ir/ir.h). Root cause: the first `any(42)` call instantiated `any::any<int>` via `try_instantiate_ctor_template`, baking `sizeof(int)=4` into the substituted body. The instance was added to `cls->methods` as a plain Function. On the second call `any(3.14)`, `pick_constructor` found this Function, scored `(double → int)` as a viable numeric conversion (score ≥ 0), and returned it — bypassing fresh instantiation for T=double. Fix: tag template-instantiated ctors with `is_template_instance=true`; `pick_constructor` rejects them unless the arg gives an exact-type match (score 0). Mismatches fall through to `try_instantiate_ctor_template` which builds a fresh per-T instance with the right `sizeof(T)` baked. `any b(42); any c(3.14);` now correctly stores 4 and 8 respectively. | — |
| ~~[CB-156]~~ | ~~Member template not found when called from free fn template.~~ **Resolved 2026-05-27** in [`lower_call.cpp`](../../src/ir/lower_call.cpp). Root cause: `MemberAccess(obj, TemplateId(NameRef, <args>))` had the TemplateId peeled to its bare NameRef before `find_method` lookup, so the search was for `cast_ptr` while the instantiated method is registered under the mangled name `cast_ptr<int>` (or `holder::cast_ptr<int>` for member-of-class-template). Fix: preserve the TemplateId pointer; on bare-name miss, rebuild `<name><args>` via `canonical::spell` and retry — first by bare mangled form, then by class-prefixed form. The canonical `template<class T> T any_cast(any& a){ return *(a.cast_ptr<T>()); }` shape now dispatches. | — |
| ~~[CB-157]~~ | ~~`const&` param binding to copy-ctor field doesn't propagate value.~~ **Resolved 2026-05-28.** Real trigger: an explicit conversion `(int)y` invoking `operator int()` was dropped to a no-op type-restamp when the operand was a REFERENCE (`const Y&` — a const-ref param, or a field read whose chain produced a reference). `inner->type` was `Reference(Struct)` not `Struct`, so the CB-127 conversion-operator dispatch was skipped and the struct payload was stuffed into the scalar slot. Fix in [`lower_expr.cpp`](../../src/ir/lower_expr.cpp) CastExpr: peel a `Reference(Struct)` operand, re-lower as an lvalue, dispatch `operator <target>()` on the referent. Golden: `cb157_cast_through_const_ref.in`. (The `<chrono>` by-value workarounds can now be reverted to const-ref at leisure.) | — |
| ~~[CB-158]~~ | ~~Paren-init vs curly-init asymmetry for classes with multiple ctors.~~ **Resolved 2026-05-28.** Not about ctor count — the trigger is a class whose member functions are named like the namespace TYPES used as its ctor's param types (`chrono::year year() const` inside `year_month_day`). The bare param type `year` was pinned by the resolver to the member function (it shadows the namespace type at class scope), and `lower_type`'s `resolve_class_decl` unconditionally stepped out to the function's owning class — so the `(year, month, day)` ctor's params all lowered to `year_month_day`, failing `pick_constructor` for paren-init. Curly worked via aggregate field-init. Fix in [`lower_type.cpp`](../../src/ir/lower_type.cpp): only step out to the owning class when the pinned function is a CONSTRUCTOR (name == class name); for a member fn shadowing a type, resolve the type from the class's enclosing scope. Golden: `cb158_paren_init_member_shadows_type.in`. | — |
| ~~[CB-159]~~ | ~~Conversion operator `operator T()` not dispatched implicitly.~~ **Resolved 2026-05-27** in [`lower_stmt.cpp`](../../src/ir/lower_stmt.cpp). The VarDecl init-lowering had a class→primitive UDC fallback (CB-54) but no class→class equivalent — `Days sd = ymd;` silently copied the Ymd lvalue into `sd`'s slot, producing garbage. Fix: after the class→primitive branch, added a parallel class→class branch that looks up `operator <DstName>` on the source class (matching by name and Struct return type pointing at the destination class), then emits `Call(op, &temp)`. Skipped when src and dst are the same class. The canonical `chrono` shape `sys_days sd = ymd;` (where Ymd has `operator sys_days() const`) now dispatches. | — |
| ~~[CB-160]~~ | ~~`auto` deduces wrong type for class-method return value.~~ **Resolved 2026-05-28** in [`deduce.cpp`](../../src/semantics/deduce.cpp). Root cause: in `infer_type` for `CallExpr`, when the callee's body lived inside a nested namespace (e.g. `namespace std { namespace chrono { class year_month_day { year year() const { ... } } } }`), the return-type AST was a `QualifiedName(chrono, year)` — using the **inner** namespace name as the first segment. Use-sites outside `std::chrono` (e.g. inside `std::chrono::clock_cast` template body in a different scope) saw `chrono::year` and resolved `chrono` to nothing, so `auto` clamped to the placeholder type. Fix: after deep-copying the return-type AST, when the first segment of the result matches the function's **innermost** enclosing namespace name, prepend the **outer** parent namespaces to qualify it fully (`std::chrono::year`). Bare-NameRef return types (template params) and unrelated QualifiedNames are left alone. | — |
| ~~[CB-161]~~ | ~~Static template member fn not dispatched via class name.~~ **Resolved 2026-05-28** in [`lower_collect.cpp`](../../src/ir/lower_collect.cpp). Root cause: when collecting a function instance whose canonical name was `Cls::make<int>` (a member template instance), the recursive `collect_one_function` call lifted modifiers from the substituted `FuncDef` only — but the substitution leaves the `DeclModifierList` (carrying `static`, `constexpr`, etc.) attached to the original template declaration inside the class body, not on the instance. So `Cls::make<int>` lost its `static` qualifier and the IR added an implicit `this` parameter, shifting the call-site args by one (`Cls::make<int>(42)` bound `42` to `this`, leaving `x` uninitialised). Fix: walk the class body for a `TemplateDecl` wrapping a same-base-name `FuncDef` (possibly through a `DeclModifierList`), read its mods via `collect_mods()`, and lift `is_static`/`is_constexpr`/`is_consteval`/`is_inline`/`is_virtual` into the mods passed to the recursive call. `Cls::make<int>` and clock-conversion paths (`utc_clock::to_sys<T>`, etc.) now dispatch correctly. | — |
| ~~[CB-162]~~ | ~~4-way ref-qualified `& / const& / && / const&&` member overload set trips "method not found".~~ **Resolved 2026-05-28.** The parser *discarded* the `&`/`&&` ref-qualifier, collapsing the four overloads into duplicate pairs. Now recorded ([`func_def.cpp`](../../src/parser/rules/func_def.cpp) → `FuncDef.punct_id` → `ir::Function::ref_qualifier`) and dispatched by the receiver's value category: a value-category classifier ([`lower_operators.cpp`](../../src/ir/lower_operators.cpp) `ast_receiver_is_rvalue`) feeds `find_method` (drops non-viable ref-quals, then const-matches), and the semantics member-call picker ([`overload.cpp`](../../src/semantics/overload.cpp) `narrow_ref_qualified_members`) narrows the template overload set so the right instance materialises. Non-template 4-way works for all value categories (lvalue→`&`, const→`const&`, rvalue→`&&`); template overloads work on non-const lvalue/rvalue receivers (the typical monadic-op shape). Golden: `cb162_ref_qualified_overloads.in`. **Adjacent limits (separate, pre-existing — not ref-qualifier bugs):** a *const* receiver calling a *template* member fails to resolve regardless of ref-qualifiers (const-qualified receiver type isn't stripped in `resolve_member_call`); and two instances of the same member-template specialization differing only by cv/ref-qualifier collide because the instance mangled name doesn't encode them. | — |
| ~~[CB-163]~~ | ~~Template fn default arg & inline enum arg dispatch fail.~~ **Resolved 2026-05-28** in [`param_list.cpp`](../../src/parser/rules/param_list.cpp) + [`deduce.cpp`](../../src/semantics/deduce.cpp). Three orthogonal causes were stacking up: **(a)** `template<class T> bool f(T, int = 0)` — the param-list rule's "bare NameRef-as-type" guard rejected the first unnamed `T` slot (added in CB-134 to protect call-arg disambiguation). Widened: accept bare NameRef when its `resolved_decl` is a `TemplateParam`, OR when the ParenGroup contains a raw `=` punctuator sibling (default-init signal — call-args never use raw `=`). **(b)** Unnamed default-arg params lowered to 2-child `ParamDecl(Type, Init)` while downstream readers expect `(Type, Name, Init)` with Init at children[2] (used by `param_count_min`'s `children.size() >= 3` check); null placeholders get tombstoned by the child-vector, so I synthesise a stub `NameRef` with empty text to occupy the name slot. **(c)** `infer_type` on unscoped-enum enumerators returned null because the Enumerator's `owning_scope` chain doesn't pass through the EnumDecl. Added an extra walk of the namespace body's AST children to find the containing EnumDecl, and now wrap the synthesised type in `QualifiedName(ns, E)` when the enum lives in a namespace so `conversion_rank` matches against the param's QualifiedName pattern. Both `f(x)` (default-arg) and `g(x, ns::X)` (inline enum literal) now dispatch correctly. | — |
| ~~[CB-164]~~ | ~~`vector<TemplateStruct<const T>>` destructor fails.~~ **Resolved 2026-05-28** in [`resolver.cpp`](../../src/semantics/resolver.cpp). The resolver's `spell_canonical` helper had no `QualifiedType` case — fell through to `default: return false`. So any const-qualified inner template-arg (`W<const int*>`) made canonical-key construction bail and the resolver couldn't pin `resolved_decl` on `std::allocator_traits<std::allocator<W<const int*>>>::deallocate`; the call-site then emitted "call target unresolved". Fix: added the `QualifiedType` case mirroring the instantiator's spelling (`"const T"`). `std::vector<W<const int*>>::push_back(...)` now works end-to-end. Diagnostic location 152:13 in the doc was actually `deallocate` inside `~vector`, not `destroy` — the `delete[]` inside `allocator::deallocate` was downstream of the unresolved call. | — |
| ~~[CB-165]~~ | ~~Non-template `(size_type, const T&)` ctor preferred over a better-matching `template<class It>(It, It)` for a `(ptr, ptr)` call.~~ **Resolved 2026-05-28.** `ctor_param_score` ([`lower_stmt.cpp`](../../src/ir/lower_stmt.cpp)) now rejects a pointer argument binding to an arithmetic parameter (no such implicit conversion in C++), so `pick_constructor` declines the `(size_type, const T&)` form and `try_instantiate_ctor_template` materialises the `(It, It)` template ctor (via the same CB-143 partial-ordering pass). Unblocks `vector(InputIt, InputIt)` / `vector::insert(it, first, last)`-style `(ptr, ptr)` shapes. Golden: `cb165_nontemplate_vs_template_ctor.in`. | — |
| ~~[CB-166]~~ | ~~Dependent default template parameter + multi-arg paren ctor fail.~~ **Resolved 2026-05-28** in [`lower_type.cpp`](../../src/ir/lower_type.cpp). Root cause: `lower_type` for `X<int*>` returned null because the registry has no concrete instance keyed under `X<int*, default-spelling>` — the dependent default `C = typename traits<B>::value_type` can't be folded to a stable canonical key. With v_ptr->type null, the `ParenGroup(ArgList(...))` 2-arg init path in `lower_var_decl` (all gated on `v_ptr->type->kind == Struct`) was skipped, and `lower_expr` fell through to "unsupported expression kind". 1-arg paren-init coincidentally worked because the parser folds it to `ParenExpr` and `lower_expr` lowers the inner expression directly. Fix: when class-template TemplateId can't be canonicalised, fall back to the PRIMARY template's IR Class in `lower_type` (same `?`-typed-fields shape the rest of the class-template clients already use). | — |
| ~~[CB-167]~~ | ~~`operator==` dispatch edge cases.~~ **Resolved 2026-05-28.** Four distinct failures fixed: **(1)** canonical-name asymmetry blocking default-container `std::queue<int>` comparisons (strip-defaults canonical retry in [`lower_type.cpp`](../../src/ir/lower_type.cpp) + `template_arg_is_default_filled` marker); **(2)** forward-declared free fn/operator binding to the body-less `FuncDecl` (re-run `drop_forward_redeclarations` after ADL merge + template-param-renaming-aware `function_param_lists_equal` + `prefer_definition_over_declaration` at IR bind, in [`overload.cpp`](../../src/semantics/overload.cpp) / [`bind_callsites.cpp`](../../src/ir/bind_callsites.cpp)); **(3)** inherited member `operator==` (base-class BFS in `try_member_operator`); **(4)** inherited `operator==` on a polymorphic base whose param type is shadowed by `~Base` (narrow derived-to-base-by-name fallback in `conversion_rank`). `std::queue` restored to the standard friend-template shape with `protected c`. Golden tests: `cb167_operator_dispatch.in`, `cb167_forward_decl_call.in`, expanded `queue/spaceship.in`. `std::type_info::operator==` stays `throw 0` (no runtime RTTI table). | — |
| ~~[CB-168]~~ | ~~CRITICAL REGRESSION: field-access on rvalue returned from templated member fn.~~ **Resolved 2026-05-28** in [`lower_call.cpp`](../../src/ir/lower_call.cpp). Root cause: in the ctor-as-call branch (line 1236), `pick_constructor` returned null for `expected(unexpected<E>(...))` because the matching ctor `template<class G> expected(const unexpected<G>&)` is a **member-template ctor** that wasn't materialised as a concrete instance. The branch fell through to the implicit-`this` call path, which silently invoked the ctor with the caller's `this` as receiver — reinitialising the caller's `*this` and yielding void as the return value. The outer caller's `r` then held garbage, tripping "FieldAccess parent is not a struct value" on the next member access. Fix: when `pick_constructor` returns null, fall through to `try_instantiate_ctor_template` (mirrors what `build_class_ctor_call_block` already does for the var-decl path). Both previously-skipped tests `tests/std/expected/monadic_ops.in` and `transform_error_regression.in` now pass. | — |
| ~~[CB-169]~~ | ~~Templated ctor in partial specialization not dispatched.~~ **Resolved 2026-05-28** in [`func_call.cpp`](../../src/parser/rules/func_call.cpp). Root cause was a parser issue, not a picker one: the partial-spec head `class C<R(A)>` had its template-arg `R(A)` mis-parsed as a value `CallExpr(R, ArgList(A))` (because `<` / `>` are bare punctuators and the surrounding context can't disambiguate at parse time). The picker then never saw the partial spec — the canonical key looked nothing like a function type. Fix: `func-call` rule defers when the silhouette to the left is `class Name <` (or `struct Name <`) — the unambiguous class-decl-head shape. Narrow enough that legitimate trait calls inside other template-arg contexts (e.g. `bool_constant<__is_trivially_constructible(T, const T&)>`) still fold as CallExpr. `C<int(int)>::C(T)` now dispatches. | — |
| ~~[CB-170]~~ | ~~Templated `new TT<T>()` inside templated ctor body.~~ **Resolved 2026-05-28.** `new H<T>(v)` in a templated member ctor body tripped "new: type didn't lower" because the ctor template was instantiated lazily by the IR layer (`try_instantiate_ctor_template`) AFTER the final `instantiate_all`, so the body's `new H<int>` never got `H<int>` instantiated + IR-collected (the non-ctor member-template path worked because it's instantiated during semantics and body-scanned). Fix in [`overload.cpp`](../../src/semantics/overload.cpp): a `walk()` hook (`maybe_instantiate_template_ctor`) instantiates the matching member-template ctor for a var-decl direct-/brace-init during semantics, seeding it into the registry before `instantiate_all#chain` body-scans it. Heap shape (`p_(new H<T>(v))`, direct + forwarding via free-fn-template helper, multiple T) now works. Golden: `cb170_templated_new_in_ctor.in`. (Placement-new SBO `::new (buf) H<T>(v)` now type-lowers but hits a separate SBO-buffer downstream issue — orthogonal.) | — |
| [CB-175](#cb-175--regression-forwarding-ref-cast-into-const-ref-ctor-param-reads-uninitialised) | **CRITICAL REGRESSION (binary refresh 2026-05-28 16:34).** A forwarding-ref template fn that casts its parameter with `static_cast<T&&>(t)` and passes it to a ctor taking `const U&` — the bound const-ref ctor param reads uninitialised ("use of uninitialised reference 'x'") and the field init `: first(x)` gets garbage. `make_pair(1, 2)` and everything that perfect-forwards an rvalue into a const-ref ctor param breaks. 63 std tests regressed (pair/tuple, vector emplace, stack/queue, memory/make_shared, set/map). By-value template param and direct non-template `P(static_cast<int&&>(a))` both work — only the forwarding-ref + cast + const-ref-ctor combo fails | critical |

---

## CB-141 — Variadic template fn with compound first param fails to parse — RESOLVED 2026-05-28

**Severity: MEDIUM.** **Status: resolved.** Originally filed as a
picker bug ("prefers the 0-arg overload when the first arg is non-
fundamental"), it turned out to be a **parser** bug: the function
template was never registered as a symbol, so the call fell through to
whatever 0-arg overload existed (or "call target unresolved" with no
competing overload).

```cpp
template<class T, class... Rest>
int fmt(const char* f, T t, Rest... rest) {
    if constexpr (sizeof...(Rest) > 0) return 1 + fmt(f, rest...);
    else return 1;
}
inline int fmt(const char* f) { return 100; }
int main() { return fmt("ab", 10, 20, 30); }   // now returns 3 ✓
```

### Root cause

The trigger is the **combination**: a COMPOUND concrete first param
(`const char*`, `int*`, `const int` — anything that takes more than one
skeleton pass to assemble into a `PointerType` / `QualifiedType`), a
deduced type param, and a parameter pack. The skeleton parser builds
types bottom-up; while the `const char*` first-param type is still
being assembled, `param-list` (which needs the ParenGroup's first child
to be a complete type) can't fire yet — so `multi-decl` (which also
runs inside ParenGroups) reaches the interior `T t, Rest... rest`
first. Its param-list disambiguation guard only bailed when the token
after the next declarator name was another NameRef (`T1 a, T2 b`); it
did NOT recognise a `...` pack marker (`T t, Rest... rest`), so it
mis-split the param list into VarDecls. The ParenGroup then never
folded into a `ParamList`, `func-def` never matched
(`is_func_param_paren` stayed false), and no `FuncDef`/symbol was
produced. Bare `int`/`double` first params worked only because their
type is complete on pass 1, letting `param-list` consume the whole
ParenGroup before `multi-decl` reached the pack.

### Fix

[`multi_decl.cpp`](../../src/parser/rules/multi_decl.cpp): inside a
ParenGroup, the param-list disambiguation guard now also bails when a
`...` (Ellipsis) follows the next declarator name — that's an
unambiguous parameter-pack signal, which only occurs in a function
parameter list, never a multi-declaration.

### Std-side surface

- **`std::format` / `format_to`** — the hand-unrolled fixed-arity
  overloads (0..8 args) stay, but now as a clarity choice rather than a
  forced workaround: `format` needs random access to the idx-th arg
  (`{1}` before `{0}`), which a head/tail recursion can't express
  without a pack-indexing helper. The CB-141 parse blocker is gone.

---

## CB-142 — Variadic template fn calling function-typed param via `args...` doesn't lower

**Severity: HIGH.** Inside a variadic template function body,
calling a function-pointer-typed parameter (or virtual member fn)
with `g(args...)` reports "call target unresolved". Same shape with
single non-variadic template arg works.

```cpp
template<class... Args>
int call_via_ptr(int (*f)(int), Args... args) {
    return f(args...);    // ❌ "call target unresolved"
}
int dbl(int x) { return x * 2; }
int main() {
    return call_via_ptr(dbl, 21);
}
```

```cpp
// Same issue with virtual through pointer:
template<class R, class... Args> struct VBase {
    virtual R call(Args... args) = 0;
};
// ... b->call(args...) — fails when Args is variadic.
```

### Std-side surface

- **`std::function::operator()(Args... args)`** — would dispatch to
  a virtual `__base::__call(args...)` on the type-erased impl.
  Blocked, stays `throw 0`.
- **`std::move_only_function`** — same shape, same blocker.
- Any type-erased variadic callable wrapper.

### Workaround

None standard-conformant. Distributions / fixed-arity wrappers can
work around for known arities, but `std::function<R(Args...)>`'s
spec requires the variadic shape.

---

## CB-143 — Partial ordering of overlapping template ctors ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** A class with two member-template ctors
`(It, size_type)` and `(It, End)`, called with `(ptr, count)`, must
pick the more-specialised `(It, size_type)`. Previously the IR ctor
picker couldn't partial-order two arity-2 deducible-first-param
template ctors and returned neither (paren-init → "unsupported
expression kind"); a naive "collect all that deduce" attempt instead
landed on `(It, End)` and ran `last - first` pointer subtraction.

```cpp
using size_t = decltype(sizeof(0));
template<class T> struct holder {
    using size_type = size_t;
    T* data_; size_type size_;
    template<class It> holder(It first, size_type count)
        : data_(first), size_(count) {}                  // A (wins)
    template<class It, class End> holder(It first, End last)
        : data_(first), size_(last - first) {}           // B
};
holder<int> h(arr, (unsigned long)5);   // now picks A
```

### Root cause — three coupled layers

The original "the `(size_t)5` C-cast mis-parses" theory was only the
first layer. The full chain:

1. **Parse** — `(size_t)5` (C-cast to a typedef) didn't parse as a
   cast. Fixed by the `cast-named-primary-ambig` parser rule
   ([`cast_named_primary_ambig.cpp`](../../src/parser/rules/cast_named_primary_ambig.cpp)):
   `(NameRef) primary` → `Ambiguous{CastExpr, ParenExpr}`, collapsed
   by the resolver via name lookup. (Independently useful.)

2. **Ctor partial ordering** — `try_instantiate_ctor_template`
   ([`lower_class_init.cpp`](../../src/ir/lower_class_init.cpp)) now
   runs two passes: a gated body-order pass for the reliable shapes
   (CB-72 single-param, CB-103 concrete-first-param), then a
   partial-ordering pass that collects every arity-matching template
   ctor that deduces and picks the unique most-specialised by
   [temp.func.order]. The two-pass split matters: an *unrestricted*
   partial-ordering pass over a rich ctor set (e.g. `span`'s seven
   ctors with const/ref-qualifier and conversion-rank differences)
   mis-selects, because template partial ordering alone isn't full
   overload resolution. `extract_function_template_shape`
   ([`deduce.cpp`](../../src/semantics/deduce.cpp)) gained ctor-shape
   support so `is_more_specialized` works for ctors.

3. **`size_t` deduction (the real wall)** — `<cstddef>` defines
   `using size_t = decltype(sizeof(0))`. So the concrete `size_type`
   param resolves to a `decltype` AST that deduction couldn't equate
   to an `unsigned long` argument; overload A silently failed to
   deduce, leaving only B. Fixed by `denotes_size_t` in `deduce.cpp`:
   a `size_t`/`size_type` alias chain (and the `decltype(sizeof(0))`
   it bottoms out in) is recognised as the same type as `unsigned
   long` at the `deduce_pattern` terminal. `unwrap_alias_step` also
   now peels classic `typedef`, not just `using` aliases.

### Std-side surface

- **`std::span(It first, size_type count)`** now works for `(ptr, n)`.
- Any class with parallel (It, count) / (It, end) ctor pairs.

Golden: `tests/unit/tree_interp/cb143_overlapping_template_ctors.in`.

(Note: a `holder<T, size_t Extent = size_t(-1)>`-style class whose
defaulted NTTP is a functional-cast expression still doesn't
canonicalise to a Struct type — a separate CB-166-family issue. The
real `std::span` uses `dynamic_extent` and is unaffected.)

---

## CB-144 — Free fn template can't deduce class-template pack `tuple<Types...>`

**Severity: HIGH.** A free function template that takes a class-
template instance with a parameter pack (`f(tuple<Types...>&)`) fails
to dispatch when called with a concrete instantiation. The picker
reports "call target unresolved". Works with non-pack parameters
(`f(triple<A,B,C>&)`).

```cpp
template<class... Types> struct tuple { ... };
template<class... Types>
auto& get_head(tuple<Types...>& t) { return t.head; }
int main() {
    tuple<int, double, char> t;
    get_head(t);   // ❌ "call target unresolved"
}
```

```cpp
// Works (non-pack):
template<class A, class B, class C> struct triple { A a; };
template<class A, class B, class C>
A& get_a(triple<A, B, C>& t) { return t.a; }
int main() { triple<int,double,char> t; get_a(t); }   // ✅
```

### Std-side surface

- **`std::get<I>(tuple<Types...>&)`** — primary access for tuples.
- **`std::tuple_cat`**, **`apply`**, **`make_from_tuple`** — all need
  to deduce `Types...` from `tuple<Types...>`.
- **`operator==`, `operator<=>`** on tuples.
- Any free function that pattern-matches a variadic class template.

### Workaround

None standard-conformant. Forcing the user to spell template args
breaks the standard API. Static dispatch via class-template helpers
(`getter<I>::at(t)`) also blocked — same pattern fails.

---

## CB-145 — No stable per-template-instantiation tag

**Severity: MEDIUM.** Type-erased containers (`std::any`,
`std::function`, etc.) need a per-T unique identifier so dispatch
can check the runtime type without RTTI. None of the standard idioms
produce a stable address in cpplet:

```cpp
// Approach A: static local in fn template. Different address per call.
template<class T> const void* tag() {
    static char x = 0; return &x;
}
tag<int>() != tag<int>();   // ❌ ti != ti2

// Approach B: static member fn-ptr identity. Same address for all T.
template<class T> struct h { static void run() {} };
&h<int>::run == &h<double>::run;  // ❌ folded to same fn

// Approach C: out-of-class static var def. Doesn't parse in lvalue.
template<class T> struct h { static char marker; };
template<class T> char h<T>::marker = 0;
char* p = &h<int>::marker;   // ❌ "qualified-name expression: unsupported decl kind"

// Approach D: take address of fn template. Doesn't parse.
template<class T> void tag_fn() {}
auto p = &tag_fn<int>;        // ❌ "unsupported template-id expr"
```

### Std-side surface

- **`std::any` + `any_cast<T>(any&)`** — `any_cast` must throw
  `bad_any_cast` on type mismatch. Without a per-T tag, can only
  return-unchecked, which silently corrupts on mismatch — worse than
  `throw 0` (no false positives). Kept as `throw 0`.
- **`std::function`** — type-erased payload + dispatch needs per-T
  tag (compounded by CB-142 for variadic call).
- **`std::shared_ptr<void>`** with type-checked recovery (custom
  deleter chained through type info).
- Any type-erased dispatch where the user might extract the value
  with a typed accessor.

### Workaround

Implementations can store the value, but type-checked `any_cast`
stays blocked. `std::any` retains the engaged-flag stub for
`has_value()` / `reset()` / `swap()`.

---

## CB-146 — Copy-init from a literal skipped the converting ctor ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** The symptom (instantiating a non-stub
`hash<basic_string<...>>` tripping "FieldAccess parent is not a
struct value", seemingly inside `basic_string::operator=`) was a
red herring. The real trigger was copy-init `T a = <literal>;` from
a type that needs a converting **constructor**
(`std::string s = "abc"` → `string(const char*)`, `S a = 5` →
`S(int)`). The lowerer emitted a bare `VarDecl(<literal>)` — the raw
literal stuffed into the struct slot, with no ctor call. At interp
time that mis-dispatched into the primary template's `operator=`/ctor
body (unsubstituted `?` param), tripping the FieldAccess error.
Direct-init `T a(literal)` always worked. The test driver built the
string via `string s = "..."` copy-init, so `hash<basic_string>`
inherited the crash.

**Fix** ([lower_stmt.cpp] `lower_var_decl`): for a class-typed var
copy-initialised from a LITERAL, wrap the literal in a 1-arg ArgList
and route through `build_class_ctor_call_block` (the ctor-call path).
Narrowed to literal init kinds (`StringLit`/`IntegerLit`/`FloatLit`/
`CharLit`/`BoolLit`) so same-class / forwarding-ref copy-init keeps
its existing handling (avoids regressing CB-72 forwarding-ref ctors).

With the fix, `std::hash<std::string>` and the four other
`basic_string` specializations (`u8`, `u16`, `u32`, `w`) were
un-stubbed in `std/string` with real FNV-1a bodies (offset basis
`14695981039346656037ull`, prime `1099511628211ull`), unblocking
`unordered_map<string, V>` / `unordered_set<string>`.

Golden: `tests/unit/tree_interp/cb146_copy_init_converting_ctor.in`,
`tests/std/string/hash_basic_string.in`.

---

## CB-147 — Mixed `*` `/` `+` `-` precedence evaluates incorrectly

**Severity: MEDIUM.** An expression that mixes multiplicative
(`*`, `/`) and additive (`+`, `-`) operators with three or more
terms evaluates with non-standard associativity:

```cpp
int x = 100;
int r = x * 2 + x / 4 - x / 10 + 5;
// expected: ((((x*2) + (x/4)) - (x/10)) + 5) = 220
// cpplet:    ((x*2) + (x/4)) - ((x/10) + 5)  = 210
```

The trailing `+ 5` is grouped into the right operand of the
preceding `-`. Standard C++ requires strict left-to-right
associativity for both binary `+` and binary `-`. The bug surfaces
whenever a `-` is followed later in the same expression by a `+`.

Shorter (no division) and shorter-division forms evaluate
correctly:

```cpp
int a = 10 + 20 - 5 + 3;        // ✅ 28
int b = x / 10 - x / 25 + 5;    // ✅ 11
int c = x * 2 + x / 4 - x / 10 + 5;  // ❌ 210
```

### Std-side surface

- **Howard Hinnant's days-from-civil** (`year_month_day → sys_days`)
  needs `era * 146097 + (int)doe - 719468` and similar inline
  arithmetic. Affected. Workaround: parenthesize every term
  individually.
- Any algorithm-heavy body with mixed-op arithmetic.

### Workaround

Parenthesize every term: `(x*2) + (x/4) - (x/10) + 5` evaluates
correctly. Worth doing inline rather than waiting for the compiler
fix — the user-visible failure mode is silent wrong answers, not
crashes.

---

## CB-148 — Virtual `const` method override not dispatched ✅ RESOLVED 2026-05-27

**Status: RESOLVED** in 13:42 binary refresh. Both pure-virtual and
non-pure const overrides now dispatch correctly through `Base*`,
including with templated `Impl<T>` subclass. Original repro now
returns 2 (derived) instead of 1 (base). The `std::function` /
`std::any` stubs that listed this as a dependency remain blocked
on the orthogonal templated-`new`/placement-`new` lifetime issue
(see notes below).

**Original (pre-fix) repro:** Marking both the base and override as `const`
causes virtual dispatch to fall through to the base body. Removing
`const` from both makes dispatch work normally.

```cpp
struct Base { virtual int f() const { return 1; } virtual ~Base() {} };
struct A : Base { int f() const override { return 2; } };
int main() {
    A a;
    Base* p = &a;
    return p->f();   // ❌ returns 1 (Base) instead of 2 (A)
}
```

```cpp
// Works (returns 2):
struct Base { virtual int f() { return 1; } virtual ~Base() {} };
struct A : Base { int f() override { return 2; } };
int main() { A a; Base* p = &a; return p->f(); }   // ✅ returns 2
```

### Std-side surface

- **`std::function::operator()(Args...) const`** — type-erased call
  dispatcher is `const`. Even sidestepping CB-142 (variadic args),
  the const-override-not-dispatched bug would silently call the
  abstract base, producing wrong results.
- **`std::any::type() const noexcept`** — would need to return
  per-T `type_info`; same dispatch shape.
- **`shared_ptr` deleter wrapping** — the deleter is invoked via
  const wrapper. Currently uses non-virtual path so unaffected.
- Any user-defined polymorphic helper with const dispatch.

### Workaround

Drop `const` from the dispatch member. This is a documented
departure from spec but lets the wrapper actually work. For
`std::function` we'd lose `const` on `operator()`, which is
non-conformant — kept stubbed for now.

---

## CB-149 — Templated `new` or placement-`new` of templated type from template body fails

**Severity: HIGH.** Three related shapes all fail with "unsupported
statement kind" or "call target unresolved" when invoked inside a
template body where the type is template-parameter-dependent:

```cpp
// 1) Plain `new T(args)`:
template<class T> T* alloc(T v) { return new T(v); }     // ❌

// 2) `new SomeTemplate<T>(args)` with deduced T:
template<class T> Box<T>* make_box(T v) { return new Box<T>(v); }   // ❌

// 3) Placement-new with deduced T:
template<class T> void put(char* buf, T v) {
    ::new (buf) Impl<T>(v);                              // ❌
}
```

All three forms work when `T` is a concrete type (not template
param). All three are needed for the canonical type-erasure
implementations of `std::any` / `std::function` / `std::move_only_function`.

### Std-side surface

- **`std::any(T value)`** — heap impl `new __any_impl<T>(v)` blocked;
  SBO impl `::new (buf) __any_impl<T>(v)` also blocked.
- **`std::function(F f)`** — same; even after CB-148 fixed virtual-
  const dispatch, the type-erased Impl can't be constructed.
- **`std::move_only_function`**, **`std::shared_ptr<T>(new T(args))`**
  in some template contexts.

### Workaround

For `make_shared` we can use a non-templated `__sp_block<T>` ctor
that takes the value by reference and copies. For `std::any` / 
`std::function` there's no standard-conformant workaround — they
inherently require templated ctors that build per-type wrappers.

Lifetime/storage already works for **concrete** types and for
plain placement-new outside template bodies:

```cpp
char buf[64];
::new (buf) Impl<int>(42);                  // ✅ works
template<class T> struct H { char b[32]; H(T v) { ::new (b) T(v); } };  // ✅ T-aware ctor (the T itself, not Impl<T>)
H<int> h(42);                                // ✅ works
```

The bug is specifically about constructing a *derived/templated*
type whose template arg is a function-template parameter.

---

## CB-150 — `__is_convertible_to` doesn't handle arithmetic conversions

**Severity: MEDIUM.** The compiler intrinsic `__is_convertible_to(From, To)`
returns `false` for standard built-in arithmetic conversions:

```cpp
static_assert(std::is_convertible_v<int, int>);     // ✅ true
static_assert(std::is_convertible_v<int, double>);  // ❌ false (should be true)
static_assert(std::is_convertible_v<double, int>);  // ❌ false (should be true)
static_assert(std::is_convertible_v<B*, A*>);       // ✅ true (derived→base ptr)
```

### Std-side surface

- **`std::is_convertible_v`** for arithmetic pairs — used heavily in
  concept definitions, ranges algorithms, and SFINAE chains.
- **`std::convertible_to`** concept in `<concepts>` — same intrinsic.
- Allocator / iterator concept checks.

### Workaround

None standard-conformant — std-side can't override the intrinsic.

---

## CB-151 — Recursive partial spec on array rank isn't selected

**Severity: LOW.** Multi-dimensional `extent<T, N>` and `rank` rely on
partial-spec recursion: `extent<T[I], N> : extent<T, N-1>`. The picker
doesn't recurse:

```cpp
static_assert(std::extent_v<int[5]> == 5);          // ✅ works
static_assert(std::extent_v<int[5][3], 0> == 5);    // ✅ works
static_assert(std::extent_v<int[5][3], 1> == 3);    // ❌ returns 0
static_assert(std::rank_v<int[5][3]> == 2);         // ❌ returns 1
```

### Std-side surface

- **`std::extent`**, **`std::rank`** for multi-dim arrays.
- Probably none of the std uses multi-dim arrays meaningfully so
  practical impact is low.

### Workaround

None standard-conformant. Could specialize for fixed depths (2/3/4)
but it's not worth the boilerplate.

---

## CB-152 — `decltype(call-expr)` in template body doesn't lower

**Severity: HIGH.** Computing the result type of a function call via
`decltype` from inside a template body trips "call target unresolved":

```cpp
template<class Fn, class... Args>
struct invoke_result {
    using type = decltype(declval<Fn>()(declval<Args>()...));  // ❌
};
```

The same expression at concrete-T scope works.

### Std-side surface

- **`std::invoke_result_t<F, Args...>`** — currently empty body; the
  canonical impl above doesn't compile.
- **`std::is_invocable`** via SFINAE — also blocked (same `decltype`
  on a call expression).
- **`std::common_type<T, U>`** — uses `decltype(true ? declval... : declval...)`
  which falls into the same family. Worked around with explicit
  arithmetic-promotion specializations (see CB-150 surface).
- Any trait that infers a result type from a callable.

### Workaround

For `invoke_result`, none standard-conformant — the answer literally
*is* the call-expr decltype. For `common_type`, use explicit arithmetic
specializations.

---

## CB-153 — Empty-pack fold expression doesn't lower

**Severity: LOW.** Per [expr.prim.fold]/3, only `&&` (identity `true`),
`||` (identity `false`), and `,` (identity `void()`) may fold over
an empty pack. cpplet rejects all of them:

```cpp
template<class... B> struct conjunction : bool_constant<(B::value && ...)> {};
// ❌ "unsupported expression kind" when instantiated with conjunction<>
```

### Std-side surface

- **`std::conjunction<>`**, **`std::disjunction<>`** — empty-arity
  identity values.

### Workaround

Explicit `template<>` specialization for the empty case:

```cpp
template<class... B> struct conjunction : bool_constant<(... && B::value)> {};
template<> struct conjunction<> : true_type {};  // identity for &&
```

---

## CB-154 — Unary `!` in template-arg fold doesn't lower

**Severity: LOW.** Using the `!` operator on a template-dependent
boolean in a template-argument constant-fold trips "qualified-name
unresolved":

```cpp
template<class B> struct negation : bool_constant<!bool(B::value)> {};
// ❌ "qualified-name: unresolved"
```

The `bool(...)` cast and `B::value` access both work in isolation;
combining with prefix-`!` breaks the fold.

### Std-side surface

- **`std::negation`** — the canonical body above.
- Any trait that negates another trait's value at template-arg time.

### Workaround

Use ternary: `bool_constant<B::value ? false : true>` folds cleanly
and produces the same result.

---

## CB-155 — Per-T constant in template ctor bakes to first instantiation

**Severity: HIGH.** Inside a template member ctor, expressions whose
value depends on the template parameter T are cached at the FIRST
instantiation. Subsequent instantiations reuse the cached value:

```cpp
class any {
    std::size_t type_size_;
public:
    template<class T>
    any(T v) : type_size_(sizeof(T)) {}
    std::size_t size() const { return type_size_; }
};

int main() {
    any b(42);        // type_size_ = sizeof(int) = 4 ✓
    any c(3.14);      // type_size_ = 4 (!), should be sizeof(double) = 8
    return (int)c.size();
}
```

Same expression in a *free* function template (`size_of(v) → sizeof(T)`)
works correctly. The bug is specific to template member ctors. Tested
with: `sizeof(T)`, `sizeof(v)`, variable template `size_v<T>` — all
exhibit the same caching.

### Std-side surface

- **`std::any`** type discriminator — even the imperfect "sizeof as
  discriminator" workaround for CB-145 is blocked here.
- **`std::variant`** discriminant index storage in template ctors.
- Any type-erased container that needs to record per-T metadata
  from a template member ctor.
- **`std::tuple`** element-type sizes stored in template ctors.

### Workaround

None standard-conformant. Could store the discriminator via a
non-template helper called from the ctor, but the helper itself
faces the same issue when it returns `sizeof(T)`. The value (not
the discriminator) DOES vary per-instantiation correctly — only
scalar bookkeeping derived from T is cached.

---

## CB-156 — Member template not found when called from free fn template

**Severity: HIGH.** A free function template that calls a member
template on its parameter trips "method not found":

```cpp
class any {
public:
    template<class T> T* cast_ptr() { return reinterpret_cast<T*>(...); }
};

template<class T>
T any_cast(any& a) {
    return *(a.cast_ptr<T>());   // ❌ "method not found"
}
```

The same member template called directly from non-template code (e.g.
`b.cast_ptr<int>()`) works fine.

### Std-side surface

- **`std::any_cast<T>(any&)`** — the canonical free-fn shape that
  delegates to a member template. Blocked.
- **`std::get<T>(variant&)`** — same shape.
- Any non-member visitor / accessor that goes through a member
  template.

### Workaround

Provide the accessor as a member function only:

```cpp
any b(42);
int x = b.cast<int>();   // ✅ member-template call works
```

Non-conformant — std users expect `any_cast<T>(b)` to work. For
cpplet V1 we can ship `b.cast<T>()` as a documented departure, or
keep `any_cast` as `throw 0` until CB-156 lifts.

---

## CB-157 — Explicit `(int)` cast on a reference operand dropped the conversion op ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** The symptom (a const-ref ctor param copied
into a field, then `operator int()` on the field tripping "FieldAccess
parent is not a struct value") was actually an explicit-conversion
bug, not a const-ref-binding bug. An explicit conversion `(int)y`
invoking a class's `operator int()` was dropped to a no-op
type-restamp when the operand was a REFERENCE (`const Y&` — a
const-ref ctor param, a const-ref free-fn param, or a field accessed
through one). `inner->type` was `Reference(Struct)` (not `Struct`),
so the CB-127 conversion-operator dispatch in CastExpr was skipped
and the struct payload was stuffed into the scalar slot — later
tripping "FieldAccess parent is not a struct value" / wrong values.
By-value params happened to mask it because they presented a bare
`Struct` operand.

**Fix** ([lower_expr.cpp] CastExpr): peel a `Reference(Struct)`
operand to find the class, re-lower the operand as an lvalue (not the
`to_rvalue`'d node — that loads the referent value, not the pointer),
then `materialize_if_class_prvalue` + `AddrOf` to build `this` and
dispatch `operator <target>()` (mirroring the binary-op path's
materialize + AddrOf handling).

The earlier `<chrono>` workaround (pass calendar types by value;
free-fn arithmetic operators by value) is no longer required for
correctness, though those signatures were left as-is.

Golden: `tests/unit/tree_interp/cb157_cast_through_const_ref.in`.

---

## CB-158 — Paren-init fails when member fns shadow ctor param types — RESOLVED 2026-05-28

**Severity: MEDIUM.** **Status: resolved.** Originally framed as a
paren-vs-curly / multi-ctor asymmetry, the real trigger is narrower: a
class whose **member functions are named the same as the namespace
TYPES used as its constructor's parameter types**.

```cpp
std::chrono::year_month_day ymd(y, m, d);   // was ❌ "unsupported expression kind"
std::chrono::year_month_day ymd{y, m, d};   // ✅ (always worked)
```

`year_month_day` declares accessors `chrono::year year() const`,
`chrono::month month() const`, `chrono::day day() const`. When
lowering the value ctor `year_month_day(year y, month m, day d)`'s
param types from inside the class scope, the bare type name `year` was
resolved by the resolver to the member FUNCTION `year()` (it shadows
the namespace type `chrono::year` at class scope). `lower_type`'s
`resolve_class_decl` then unconditionally stepped a Function-pinned
NameRef out to the function's owning class — so all three params
lowered to `year_month_day`. `pick_constructor` couldn't match the
`(year, month, day)` arg shape, `build_class_ctor_call_block` returned
null, and the paren-init `(y, m, d)` fell through to expression
lowering → "unsupported expression kind". Curly-init worked because it
lowers through aggregate field-init (`y_ = y; m_ = m; d_ = d;`),
bypassing the ctor entirely.

### Fix

[`lower_type.cpp`](../../src/ir/lower_type.cpp) `resolve_class_decl`:
the Function-pinned fallback now only steps out to the owning class
when the function is a CONSTRUCTOR (`d->name == owner->name` — a ctor
shares its class's name). For a regular member function that merely
shadows a same-named type, resolve the type from the owning class's
ENCLOSING scope chain instead (skipping the class scope where the
member fn lives).

### Std-side surface

- All chrono calendar types (`year_month_day`, etc.) now accept both
  paren-init `T(a, b, c)` and curly-init `T{a, b, c}`. The
  "use curly-init" note in `std/chrono` is removed.

---

## CB-159 — Conversion operator `operator T()` not dispatched implicitly

**Severity: HIGH.** A class with `operator sys_days() const` doesn't
have that conversion picked up via implicit conversion:

```cpp
class year_month_day {
    year y_; month m_; day d_;
public:
    constexpr operator sys_days() const noexcept {
        // ... compute days_from_civil ...
        return sys_days(days(12345));   // sentinel
    }
};
int main() {
    year_month_day ymd{year(2024), month(2), day(29)};
    sys_days sd = ymd;                    // ❌ does NOT call operator sys_days
    return sd.time_since_epoch().count();  // returns 2024, not 12345
}
```

Result is the *year* field's int value, not the operator's return
— picker appears to collapse the conversion to the class's first
int-convertible field.

Explicit `ymd.operator std::chrono::sys_days()` also trips.

### Std-side surface

- **`year_month_day → sys_days`**, **`year_month_day_last → sys_days`**,
  **`year_month_weekday → sys_days`**, **`year_month_weekday_last → sys_days`**.
- Same for `→ local_days<days>` variants.
- Any user-defined class with `operator T()`.

### Workaround

Users compute manually via `__days_from_civil`:

```cpp
int z = std::chrono::__days_from_civil((int)ymd.year(),
                                       (unsigned)ymd.month(),
                                       (unsigned)ymd.day());
std::chrono::sys_days sd{std::chrono::days(z)};
```

Documented in `tests/std/chrono/ymd_to_sys_days.in`.

---

## CB-160 — `auto` deduces wrong type for class-method return value

**Severity: MEDIUM.** `auto` doesn't deduce as the class-method's
declared return type:

```cpp
year_month_day ymd{year(2024), month(2), day(29)};
auto yy = ymd.year();
// `decltype(yy)` is NOT std::chrono::year, int, or unsigned —
// is_same_v static_assert fails against all three.
int v = (int)yy;   // ❌ returns 0 instead of 2024.

// Explicit type works:
std::chrono::year yy2 = ymd.year();
int v2 = (int)yy2;  // ✅ 2024
```

### Std-side surface

- Any caller using `auto` to receive a value-typed class getter
  (very common pattern: `auto y = ymd.year(); auto d = vec.size();`
  etc.). The size_t case works for built-ins; the class case fails.

### Workaround

Use the explicit type name when binding the result. Defensive
pattern for chrono: spell out `std::chrono::year` / `month` / `day`
instead of `auto`.

---

## CB-161 — Static template member fn not dispatched via class name

**Severity: MEDIUM.** Calling a static template member fn through
the class name with explicit template args trips
"call target unresolved":

```cpp
std::chrono::utc_time<std::chrono::seconds> u{seconds(100)};
auto s = std::chrono::utc_clock::to_sys<seconds>(u);   // ❌
auto s2 = std::chrono::utc_clock::to_sys(u);            // ❌ deduce mode same
```

`obj.method<T>()` on an instance works. The issue is specifically
the `ClassName::static_template_method<T>(args)` form.

### Std-side surface

- **`utc_clock::to_sys` / `from_sys`**, **`tai_clock::to_utc` / `from_utc`**,
  **`gps_clock::to_utc` / `from_utc`**.
- **`std::chrono::clock_cast<DestClock>(time_point)`** — generic
  shape blocked.
- Implementations for the to/from helpers are in place; just
  unreachable via the standard call syntax.

### Workaround

None standard-conformant — users can't avoid `ClockName::method(...)`.
Implementations stay in the header for the day the picker fixes
this dispatch.

---

## CB-162 — Ref-qualified member overload set dispatch ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** A class with the `optional`/`expected`
monadic-op shape (`foo() & / const& / && / const&&`) tripped "method
not found". Now dispatched by the receiver's value category.

```cpp
struct S {
    int foo() & { return 1; }
    int foo() const& { return 2; }
    int foo() && { return 3; }
    int foo() const&& { return 4; }
};
S s;        s.foo();        // → 1  (lvalue, non-const → &)
const S cs; cs.foo();       // → 2  (lvalue, const     → const&)
            make().foo();   // → 3  (rvalue            → &&)
```

### Root cause & fix

The parser **discarded** the `&`/`&&` ref-qualifier (it was a
parse-only model, CB-108), collapsing the four overloads into two
duplicate `foo()` / `foo() const` pairs — so the picker saw
duplicates and reported them as ambiguous (or, for templates, never
instantiated any). Cross-phase fix:

1. **Parser** ([`func_def.cpp`](../../src/parser/rules/func_def.cpp)):
   record the qualifier on `FuncDef.punct_id` (`Amp` = `&`,
   `LogicalAnd` = `&&`).
2. **IR** ([`ir.h`](../../src/ir/ir.h) / [`lower_collect.cpp`](../../src/ir/lower_collect.cpp)):
   carry it to `ir::Function::ref_qualifier` (None / Lvalue / Rvalue).
3. **Value category** ([`lower_operators.cpp`](../../src/ir/lower_operators.cpp)
   `ast_receiver_is_rvalue`): classify the receiver expression
   (named entities / `*p` / member-of-lvalue / subscript → lvalue;
   call / cast result → prvalue/xvalue → rvalue; `->` derefs to an
   lvalue).
4. **Selection**: `find_method` drops ref-qual-non-viable candidates
   ([over.match.funcs]/5 — `&` binds lvalues, `&&` binds rvalues),
   then const-matches. The semantics member-call picker
   ([`overload.cpp`](../../src/semantics/overload.cpp)
   `narrow_ref_qualified_members`) applies the same narrowing before
   `pick_best` so the correct *template* overload is materialised.

Non-template 4-way works for every value category; template overloads
work on non-const lvalue/rvalue receivers — the typical
`opt.and_then(f)` monadic-op shape.

### Std-side surface

- **`std::optional` / `std::expected` `and_then` / `or_else` /
  `transform` / `transform_error`** — the 4-way ref-qualified shape
  now dispatches for the common lvalue case.

Golden: `tests/unit/tree_interp/cb162_ref_qualified_overloads.in`.

### Adjacent issues found & resolved

- **[CB-173]** — a const receiver calling a template member failed to
  resolve (const-qualified receiver type wasn't stripped in
  `resolve_member_call`). Fixed.
- **[CB-174]** — a const-rvalue receiver mis-picked `&&` over
  `const&&` (value-category const-detection didn't inspect a call's
  return type). Fixed; all four value categories now dispatch. The
  suspected member-template instance-mangling collision was
  investigated under CB-174 and found to be a symptom of CB-173 (not
  a real bug — instances coexist keyed by AST node).

---

## CB-163 — Template fn default arg & inline enum arg dispatch fail

**Severity: HIGH.** Two related picker failures on free function
templates that together block the canonical `<regex>` algorithm
signatures:

### Facet (a) — default argument on template fn parameter

```cpp
template<class T>
bool f(T, int = 0) { return true; }

int main() { int x = 5; return f(x) ? 0 : 1; }
// ❌ "call target unresolved"
```

The picker doesn't apply the default and falls back to a 0-arg /
1-arg overload that doesn't exist. Same shape with non-template fn
dispatches fine. Adding a parallel 0-default overload (`bool f(T)
{ return f(x, 0); }`) is a workaround when allowed.

### Facet (b) — inline enum literal as template fn arg

```cpp
namespace ns { enum E : unsigned { X = 0 }; }

template<class T>
bool g(const T&, ns::E) { return true; }

int main() {
    int x = 5;
    return g(x, ns::X) ? 0 : 1;
}
// ❌ "call target unresolved"
```

Same shape with non-template fn (`bool g(const R&, ns::E)`) works.
Pre-binding the enum to a variable (`ns::E e = ns::X; g(x, e);`)
also fails for template fns. Only `static_cast<ns::E>(0)` after
binding to a parallel non-template fn works.

The same picker bug appears to underlie both: enum→param-type
conversion and default-fill both happen at the call site, after
the picker has already given up on matching the unadjusted arg list.

### Std-side surface

- **`std::regex_match` / `regex_search` / `regex_replace`** —
  spec declares 3-arg form with `regex_constants::match_flag_type
  flags = regex_constants::match_default`. Both facets bite:
  - Default-arg form `regex_match(s, re)` (most common usage) — facet (a)
  - Explicit-flag form `regex_match(s, re, regex_constants::match_default)` — facet (b)
- Any other std fn that:
  - takes a default-valued parameter in a template signature
  - takes an enum-typed (incl. `enum class`) parameter that callers
    pass via an inline literal

### Workaround

For `<regex>` algorithms: split into 2-arg and 3-arg overloads
(2-arg works via facet (a) workaround). The 3-arg form must be
called with either a `match_flag_type`-typed variable or
`static_cast<match_flag_type>(0)` — inline `regex_constants::match_default`
remains blocked. Documented in `std/regex` and tested in
`tests/std/regex/match_basic.in`.

---

## CB-164 — `vector<TemplateStruct<const T>>` destructor fails

**Severity: HIGH.** Instantiating `std::vector<W<const T>>` where `W`
is a class template trips "call target unresolved" at
`std/vector:136:13` (the `allocator_traits<Allocator>::destroy(_alloc,
_data + i)` line in `~vector`). The picker can't resolve the
destructor of `W<const T>` even though the same shape with `W<T>`
(non-const T) works:

```cpp
template<class T> struct W { T x; };
int main() {
    std::vector<W<int>>         v1;  // ✅ works
    std::vector<W<int*>>        v2;  // ✅ works
    std::vector<W<char*>>       v3;  // ✅ works
    std::vector<W<const int>>   v4;  // ❌ "call target unresolved" at vector:136
    std::vector<W<const int*>>  v5;  // ❌ same
    std::vector<W<const char*>> v6;  // ❌ same
    W<const char*> w; w.x = "abc";
    v6.push_back(w);                 // never reached — vector dtor already fails
}
```

The `const` qualifier on the template arg is the trigger. `~W<const T>()`
appears not to be deducible / dispatchable from
`p->~T()` inside `allocator_traits::destroy`. Adding an explicit
`~W() {}` or `~W() = default;` does not help.

### Std-side surface

- **`std::match_results`** — spec stores `vector<sub_match<BidirIt>>`,
  and `cmatch / wcmatch / smatch / wsmatch` all instantiate with
  `BidirIt = const char*` / `const wchar_t*` / `string::const_iterator`.
  At least the `const CharT*` variants are directly blocked. Fixed-
  size sub_match array workaround in place (capped at 16 captures).
- Any other std container of a templated holder where the holder is
  instantiated with a `const`-qualified type.

### Workaround

Fixed-size array of `sub_match` (capped capture count). Loses
unbounded growth — regexes with more than the cap captures will
silently truncate. Documented in `std/regex`.

---

## CB-165 — Non-template ctor preferred over a better-matching template ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** When a class exposes overlapping ctor/method
overload sets — one non-template `(size_type, const T&)` shape and a
`template<class It> (It, It)` shape — the picker selects the
non-template form for `(ptr, ptr)` calls. The non-template body
then tries to compare its `size_type n` parameter (which got bound
to a pointer) against integer literals and trips "unsupported
pointer binary op":

```cpp
template<class T> struct V {
    V(size_t n, const T& v) {
        if (n > 0) { /* ❌ "unsupported pointer binary op" — n is T* */ }
    }
    template<class It> V(It first, It last) { /* never reached */ }
};
int main() {
    int arr[5] = {1,2,3,4,5};
    V<int> v(arr, arr + 5);   // ❌ picks (size_t, const T&); n = int*
}
```

The same shape appears for member templates:

```cpp
struct V {
    void insert(const_iterator pos, size_type n, const T& v);
    template<class It> void insert(const_iterator pos, It first, It last);
};
V v; int arr[3] = {...};
v.insert(v.end(), arr, arr + 3);  // ❌ picks the size_type form
```

`assign(InputIt, InputIt)` works fine because there's no parallel
`assign(size_type, size_type)` overload — only `assign(size_type,
const T&)` which doesn't collide with a `(ptr, ptr)` call.

### Root cause & fix

`ctor_param_score` ([`lower_stmt.cpp`](../../src/ir/lower_stmt.cpp))
returned a lenient "different kinds, accept" score (30) for `int* →
size_t`, so `pick_constructor` (which runs before the template
fallback) accepted the concrete `(size_type, const T&)` ctor and the
better template was never reached. Fix: reject a pointer argument
binding to an arithmetic parameter (no such implicit conversion in
C++) — score −1. With the concrete ctor declined,
`try_instantiate_ctor_template` materialises the `(It, It)` template
ctor through its CB-143 partial-ordering pass (a single viable
template candidate is picked directly).

### Std-side surface

- **`std::vector(InputIt, InputIt)`** and
  **`vector::insert(const_iterator, InputIt, InputIt)`** — the
  `(ptr, ptr)` shape now reaches the iterator overload.
- Any container with an `(InputIt, InputIt)` + `(size_type, const
  T&)` overload pair.

Golden: `tests/unit/tree_interp/cb165_nontemplate_vs_template_ctor.in`.

---

## CB-166 — Dependent default template parameter + multi-arg paren ctor ✅ RESOLVED 2026-05-28

**Status: RESOLVED** (see the summary-table row for the fix). A
class template that defaults one of its template parameters to a
*dependent* type expression (`typename traits<B>::value_type`)
previously tripped "unsupported expression kind" at a ≥2-arg
paren-init site, because `lower_type` for `X<int*>` returned null
(no concrete instance keyed under the unfoldable dependent default)
and the Struct-gated ctor-call path was skipped. Fixed in
[`lower_type.cpp`](../../src/ir/lower_type.cpp) by falling back to
the PRIMARY template's IR Class when a class-template TemplateId
can't be canonicalised. Minimal repro (`X<int*> x(p, p)` with
`C = typename traits<B>::value_type`) now runs.

### Repro (historical)

```cpp
#include <iterator>
template<class B, class C = typename std::iterator_traits<B>::value_type>
struct X {
    B b_;
    X() {}
    X(B b)       : b_(b) {}   // ✅ X<int*> x(p)        works
    X(B b, B e)  : b_(b) {}   // ❌ X<int*> x(p, p)     trips
};
int main() {
    int* p = nullptr;
    X<int*> x(p, p);          // ❌ "unsupported expression kind"
}
```

Chaining the defaults — `class C = ..., class D = Wrap<C>` —
trips the same shape (a second class-template instance whose arg
references the first defaulted parameter).

### Std-side surface

- **`std::regex_iterator(BidirIt, BidirIt, const regex_type&)`** —
  spec is `template<class BidirIt, class CharT = typename
  iterator_traits<BidirIt>::value_type, class Traits =
  regex_traits<CharT>>`. The 3-arg ctor takes BidirIt + BidirIt +
  regex, which is ≥2 args → blocked.
- **`std::regex_token_iterator(BidirIt, BidirIt, regex_type, ...)`** —
  same template-default shape, same blocker.
- Any class template that follows the
  iterator-traits-default-CharT pattern (filesystem and ranges
  iterators are likely candidates once they land).

### Workaround

None standard-conformant for the spec signature. A subtype with
no dependent defaults (`class cregex_iterator { ... }` written
out separately rather than as `using cregex_iterator =
regex_iterator<const char*>`) would work but breaks the
`regex_iterator<BidirIt>` aliasing. Implementation bodies kept
in place so the class activates the moment CB-166 lifts.

---

## CB-167 — `operator==` dispatch edge cases — RESOLVED 2026-05-28

**Severity: MEDIUM.** **Status: fully resolved.** The original CB-167
was a cluster of four distinct `operator==` dispatch failures, all now
fixed with full golden coverage
(`tests/unit/tree_interp/cb167_operator_dispatch.in`,
`cb167_forward_decl_call.in`, and the expanded
`tests/std/queue/spaceship.in`). Suites: std 710/0, unit baseline.

### (1) Canonical-name asymmetry for nested default-filled TIDs

Shape: `std::queue<int>` (default `Container = deque<int>`) where
`deque<T, Allocator = allocator<T>>` is itself a multi-arg class
template. Inside the free-fn template `operator==(const queue<T,
Container>&, const queue<T, Container>&)` the param types lowered with
`class_def == nullptr`, so `a.c` tripped "member-access on non-class
type". Root cause: `class queue<int, deque<int>>` is registered (short
inner form) via [`instantiate.cpp`](../../src/semantics/instantiate.cpp)'s
`spell_canonical` while its `deque<int>` arg is still bare, but
`build_mapping` later *mutates* the operator== param's copy of that
arg in place to `deque<int, allocator<int>>`, so
[`lower_type`](../../src/ir/lower_type.cpp) canonicalised the param as
`queue<int, deque<int, allocator<int>>>` (long) and missed the
registered short name.

**Fix:** `build_mapping` records each default-filled arg node in its
pointer set, exposed via
[`template_arg_is_default_filled`](../../src/semantics/instantiate.h).
`lower_type`'s TemplateId lookup gained a
`canonicalize_template_id_strip_filled` fallback: when the regular +
with-defaults canonicals both miss, re-spell KEEPING all top-level args
but recursively DROPPING default-filled args inside nested TIDs —
yielding the mutation-independent short form that matches the registry.

### (2) Forward-declared free function/operator → body-less bind

A free function whose forward declaration precedes its definition
(`int f(int); int f(int){…}`, or the friend-template + out-of-line
definition shape) collected into two distinct IR Functions sharing the
name+signature — the declaration's `body` is null. The call could bind
the body-less declaration (first in source order; ADL re-added it after
`filter_functions` dropped it) → "function has no body" /
"call target unresolved" / flaky mis-resolution.

**Fix:** three coordinated changes in
[`overload.cpp`](../../src/semantics/overload.cpp) +
[`bind_callsites.cpp`](../../src/ir/bind_callsites.cpp):
- Re-run `drop_forward_redeclarations` after the ADL `dedupe_by_ast_node`
  merge (in both `resolve_callee` and `resolve_operator`), since ADL
  re-introduces the dropped forward decl.
- `function_param_lists_equal` now compares param types *modulo
  template-parameter renaming* (`tparam_index_map` +
  `types_equal_modulo_tparams`) gated by `tparam_kinds_match`, so the
  friend's `operator==(const Holder<U,D>&, …)` and the definition's
  `operator==(const Holder<T,C>&, …)` collapse to one candidate. (The
  param-KIND match keeps `std::get`'s by-index `<size_t I,…>` and
  by-type `<class T,…>` overloads distinct — no return-type check is
  used, which had over-rejected unordered_set redeclarations.)
- IR binding (`prefer_definition_over_declaration`): if a call still
  binds a body-less Function, redirect to its same-signature
  definition sibling.

### (3) Inherited `operator==` (member lookup through bases)

`D : Base` with `Base::operator==` and no `D::operator==` degraded to a
default struct compare — `try_member_operator` used `find_direct`,
which doesn't search bases.

**Fix:** `try_member_operator` walks base classes breadth-first via
`Declaration::bases`, stopping at the first level that declares the
operator (derived hides base, [class.member.lookup]).

### (4) Inherited `operator==` on a POLYMORPHIC base (virtual dtor)

With `virtual ~Base()`, looking up the param type `const Base&` from
inside `Base::operator==` was shadowed by the `~Base` entry in the
`Base` bucket, so `conversion_rank`'s `dp` (param class) came back null
and the derived-to-base rank failed → operator not selected.

**Fix:** `conversion_rank` adds a narrow derived-to-base fallback —
when `dp` is null and the arg class `da` has a transitive base whose
*name* matches the param's spelling, rank as a conversion. Narrow by
construction: only fires when `da` actually has such a base, so an
unrelated `T == T` whose `dp` merely failed to resolve (e.g.
`std::meta::info`, which has no base named `info`) is untouched — this
is what kept the earlier broad `resolve_class_decl` injected-name
fallback from regressing reflection.

### Std-side surface

- **`std::queue::operator==` / `std::queue::operator<=>`** — restored
  to the standard shape: `c` is `protected`, comparisons reach it via
  friend-template declarations. Works for both the explicit
  `queue<T, deque<T>>` form and the default `std::queue<int>` shorthand.
- **`std::type_info::operator==`** — body stays `throw 0`: `type_info`
  objects are produced by `typeid()` and the runtime has no real RTTI
  table to compare, so the operator is intentionally unreachable
  (orthogonal to the dispatch machinery, which now works).
- **`std::priority_queue` comparison ops** — same shape; can adopt the
  friend form when defined.

---

## CB-168 — REGRESSION: field-access on rvalue returned from templated member fn

**Severity: CRITICAL.** Introduced in the 2026-05-27 23:43 binary
refresh. Calling a getter on the value returned by a templated
member function trips "FieldAccess parent is not a struct value"
at the getter's `return <field>;` body. The picker treats the
returned rvalue as a non-struct.

### Repro

```cpp
#include <expected>
int main() {
    std::expected<int, int> err(std::unexpected<int>(-1));
    auto r = err.transform_error([](int er) { return er * 2; });
    if (r.has_value()) return 1;   // ❌ "FieldAccess parent is not a struct value" at std/expected:155
    if (r.error() != -2) return 2;
    return 0;
}
```

`std/expected:155` is the trivial `has_value()` body:
`constexpr bool has_value() const noexcept { return has_value_; }`.

The repro passed before the refresh. The failing test
`tests/std/expected/monadic_ops.in` exercises the exact shape (see
`transform_error_regression.in` skipped on CB-168 for the minimal
trigger).

### Std-side surface

- **`std::expected`** monadic ops (`and_then` / `or_else` /
  `transform` / `transform_error`) when followed by a member
  access on the returned value — at least the `transform_error`
  → error path is hit; the others may share the shape but the
  current tests didn't surface them.
- Likely any fluent / builder / factory API whose member fn
  returns by-value and the caller immediately reads a field.

### Workaround

None standard-conformant. Pre-binding the return value to a named
variable then reading via `auto& ref = r; ref.has_value();` may
help in some cases (untested). The skip-marker test
`tests/std/expected/transform_error_regression.in` activates the
moment CB-168 lifts.

---

## CB-169 — Templated ctor in partial specialization not dispatched

**Severity: HIGH.** A class template with a partial specialization
that declares a templated constructor — the canonical
type-erasure shape — trips the picker at the construction site:
"member is not a data field" on the partial-spec class. Same
templated ctor on a non-partial-spec class works.

### Repro

```cpp
template<class S> class C;
template<class R, class A>
class C<R(A)> {
public:
    int v_ = 0;
    template<class T> C(T t) : v_((int)t) {}
};
int main() {
    C<int(int)> c(42);   // ❌ "member is not a data field"
}
```

```cpp
// Works (non-partial-spec):
class C {
public:
    int v_ = 0;
    template<class T> C(T t) : v_((int)t) {}
};
C c(42);                  // ✅
```

### Std-side surface

- **`std::function<R(Args...)>::function(F)`** — the spec's
  canonical type-erasure entry point lives in the partial-spec
  for `R(Args...)`, blocked.
- **`std::move_only_function<R(Args...)>::move_only_function(F)`** —
  same shape.
- **`std::packaged_task<R(Args...)>`** — when implemented.
- Any user-side type-erased wrapper following the
  `class W<R(Args...)> { template<class F> W(F); };` pattern.

### Workaround

None standard-conformant. Even with CB-142 (variadic fn-ptr call)
and CB-149 (templated new) both resolved, `std::function` stays
stubbed pending CB-169 — the ctor can't be reached for the user
to register a callable.

---

## CB-170 — Templated `new TT<T>()` inside templated ctor body — RESOLVED 2026-05-28

**Severity: HIGH.** **Status: resolved (heap shape).** CB-149 unblocked
three shapes of templated `new`; the fourth — `new SomeTemplate<T>(v)`
*inside a templated member ctor body* — tripped "new: type didn't
lower".

```cpp
struct Base { virtual ~Base() = default; };
template<class T> struct H : Base { T v; H(T x) : v(x) {} };
class A {
public:
    Base* p_;
    template<class T> A(T v) : p_(new H<T>(v)) {}   // now works ✓
};
int main() { A a(42); }
```

### Root cause

A non-ctor member template (`void set(T) { p_ = new H<T>(v); }`) is
instantiated during the SEMANTICS phase (the C3 picker handles its
method call), so the subsequent `instantiate_all#chain` body-scan
materialises `H<int>` and `lower()` collects it via the once-run
global class passes. A member-template CONSTRUCTOR has no call
expression — `A a(42)` is a var-decl — so nothing instantiated it
during semantics. The IR layer instantiated it lazily
(`try_instantiate_ctor_template`) during body-lowering, AFTER the
final `instantiate_all` and after the global class-collection passes
(`flatten_class_fields` etc., which append non-idempotently and can't
be re-run). So the substituted ctor body's `new H<int>` had no
registered/collected `H<int>` to lower.

### Fix

[`overload.cpp`](../../src/semantics/overload.cpp): a `walk()` hook
(`maybe_instantiate_template_ctor`) runs during `resolve_overloads`
for every `VarDecl`. When the variable's type is a class with a
member-template ctor whose explicit-param arity matches the init's
argument count, it deduces the ctor's template args and
`instantiate_on_demand`s the ctor into the registry. That seeds the
ctor instance BEFORE `instantiate_all#chain`, whose body-scan then
materialises the nested `H<int>` exactly like the non-ctor path. The
IR layer's later `try_instantiate_ctor_template` hits the registry
cache, so there's no double-instantiation.

Covers direct-init `A a(42)`, brace-init `A a{42}`, forwarding through
a free-fn-template helper (`p_(make_h(v))`), and multiple distinct `T`.

### Std-side surface

- **`std::any(T)`** — the canonical heap layout
  `p_(new __any_holder<T>(v))` now lowers. (SBO via placement-new
  `::new (buf) H<T>(v)` from the ctor body now type-lowers too, but
  hits a separate SBO-buffer downstream issue — "FieldAccess parent is
  not a struct value" — orthogonal to CB-170's type-lowering core.)
- **`std::function<R(Args...)>::function(F)`** — the `new __fn_impl<F>(f)`
  shape is unblocked here; full `std::function` still needs CB-169-class
  work for the variadic call path.
- Any user-defined type-erasure container with a templated ctor that
  allocates a per-T heap payload.

---

## CB-171 — Namespaced class ctor with same-class param not resolved ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** Originally framed as "`std::any` is name
special-cased" — that diagnosis was **wrong**. The real trigger:
a class declared inside a namespace, with ≥2 constructors, whose
copy/converting ctor takes a parameter of its own class type
(`const W&`). The param type failed to resolve to the class →
"member-access on non-class type". Reproduces for any namespace and
any class name (`ns::Foo`, `foo::any`), and only when there are ≥2
ctors; a global class or a single-ctor class happened to work.

### Root cause

Constructors register as `Function` declarations under the class's
own name in the class scope. With ≥2 ctors, a type-position use of
the class name inside the body (the ctor param type `W`) saw the
ctor overload set (2 `Function`s) — `size != 1`, so the resolver's
single-candidate binding didn't fire, and its type-position
preference ([resolver.cpp]) had no `Type` candidate to pick because
the injected-class-name rule ([lookup.cpp] `walk_chain`) was gated
on the scope having *no* direct entry for the name (`!direct`). A
global class resolved only because unqualified lookup later fell
through to the enclosing scope and found the type there; a
namespaced class can't (the type lives in `ns`, not at global
scope). A single-ctor class worked via the `size == 1` binding path.

### Fix

[`lookup.cpp`](../../src/semantics/lookup.cpp) `walk_chain`: surface
the injected-class-name (a `Type`) whenever the class scope holds no
`Type`-kind entry for the name — i.e. only same-named ctors —
instead of requiring `!direct`. The class type then joins the
candidate set and the resolver's type-position preference binds it.

### Std-side surface

- **`std::any`** — the canonical type-erased layout
  (`__any_base* p_` + clone-on-copy) is unblocked. The copy ctor's
  `const any&` param now resolves; the clone-on-copy virtual call
  works. (Combined with CB-149/CB-170 templated-`new` and CB-145
  per-T tag, the full `any` + `any_cast<T>` shape is now available.)

Golden: `tests/unit/tree_interp/cb171_ns_class_ctor_self_param.in`.

(Note: a ctor taking its own class *by value* — `W(W o)` — still
doesn't resolve the param type, but that form is ill-formed C++
anyway; by-value params of a *different* class type resolve fine.)

---

## CB-172 — Method call on variadic partial-spec instance ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** Calling a method on an instance of a variadic
partial specialization `C<R(Args...)>` tripped "method not found".
The instance materialised as an empty class (only the implicit
dtor) because the spec `C<R(Args...)>` failed to match `C<int(int)>`
and the instantiator fell back to the primary (a forward
declaration with no body). Fixed-arity specs (`C<R(A)>`) worked.

### Root cause

Spec selection deduces the single spec arg `R(Args...)` — a
`FunctionType` whose `ParamList` ends in
`ParamDecl(PackExpansion(NameRef Args))` — against `int(int)`.
`deduce_pattern`'s FunctionType branch required exact param arity
and matched element-wise, so it ran
`deduce_pattern(PackExpansion(Args), int)`, which fell through to
`types_equal` → false. `Args` never bound, so the
"every spec template param must bind" check rejected the spec.

### Fix

- [`deduce.cpp`](../../src/semantics/deduce.cpp) FunctionType
  branch: detect a trailing function-parameter pack
  (`ParamDecl(PackExpansion(NameRef P))`); match leading params
  positionally and bind `P` to the remaining arg params via
  `pack_mapping`. Zero-arg (`int()`) binds an empty pack; multi-arg
  (`int(int,double,char)`) absorbs all.
- [`deduce.h`](../../src/semantics/deduce.h) / `deduce_pattern_public`:
  added an optional `SubstitutionPackMap*` out-param so the pack
  binding is threaded out.
- [`specialize.cpp`](../../src/semantics/specialize.cpp)
  `try_match_spec`: `match_at` passes `&out.spec_pack_mapping`, so
  the nested-pack binding reaches the spec's pack map and the
  all-bound check is satisfied.

### Std-side surface

- **`std::function<R(Args...)>`** and **`move_only_function`** /
  **`packaged_task`** — method dispatch on the variadic primary-as-
  partial-spec now works (combined with CB-170 the ctor side was
  already done).

Golden: `tests/unit/tree_interp/cb172_variadic_partial_spec_method.in`.

---

## CB-173 — `const`-qualified receiver + template member call not resolved ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** A `const` receiver calling a *template* member
function failed to resolve ("method not found"), independent of any
ref-qualifier — surfaced while validating CB-162.

```cpp
struct S { template<class F> int read(F m) const { return m; } };
const S cs;
cs.read(3L);   // was "method not found"
```

### Root cause & fix

`resolve_member_call` ([`overload.cpp`](../../src/semantics/overload.cpp))
infers the receiver type as `QualifiedType(const, S)`, but its
class-path extraction only handled `NameRef` / `QualifiedName` /
`TemplateId` — the `const` wrapper left the path empty and no
instance was materialised. Non-template const-member calls happened
to work via the IR-layer `find_method` fallback; template members
need the semantic resolution. Fix: a `strip_cv_ref` helper peels
cv-qualifiers / references off the receiver type before extracting
the class path (also covers a `const T*` arrow receiver after the
pointer strip).

Golden: `tests/unit/tree_interp/cb173_const_receiver_template_member.in`.

---

## CB-174 — Value category of a call-result receiver for ref-qualified dispatch ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** Completing the CB-162 value-category model: a
`const`-rvalue receiver (a prvalue from a `const T`-returning
function) mis-selected the non-const `&&` overload instead of
`const&&`, because the value-category const classifier only
recognised `const`-declared variables — not a call whose *return
type* is const-qualified.

### Fix

`ast_receiver_is_const` ([`lower_operators.cpp`](../../src/ir/lower_operators.cpp))
and `member_receiver_is_const`
([`overload.cpp`](../../src/semantics/overload.cpp)) now treat a
`CallExpr` result as `const` iff the callee's return type is
`const`-qualified. With this, all four value categories dispatch to
their matching ref-qualified overload (lvalue → `&`, const-lvalue →
`const&`, rvalue → `&&`, const-rvalue → `const&&`).

The separately-suspected **member-template instance mangling
collision** (two instances of the same specialization differing only
by cv/ref-qualifier) was investigated here and found to be a
*symptom of CB-173*, not a real bug: once the const receiver
resolves, instances differing by cv/ref coexist (keyed by AST node)
and `find_method` selects among them correctly — verified with one
callable type exercised across every value category.

Golden: `tests/unit/tree_interp/cb174_const_rvalue_ref_qualifier.in`.

---

## CB-175 — REGRESSION: forwarding-ref cast into const-ref ctor param ✅ RESOLVED 2026-05-28

**Status: RESOLVED.** This was a self-inflicted regression from an
intermediate fix attempt for the cb96 flaky spaceship bug
(`static_cast<T&&>(t) <=> …` on a forwarding-ref operand). That
attempt changed the `static_cast<T&&>` *lowering itself* (NamedCast /
`bind_ref` → yield the reference value), which is context-dependent
and wrong: the cast result is used both as a value (spaceship) AND as
a reference binding (forwarding/move). It broke 63 std tests +
class-move/forwarding unit tests by making every forwarded
`static_cast<T&&>` read the value instead of binding the referent.

**Fix.** Reverted the cast-lowering change and instead fixed cb96
narrowly at the *value-consumption* site: the builtin spaceship
([`lower_operators.cpp`](../../src/ir/lower_operators.cpp)) peels the
spurious `AddrOf(reference-lvalue)` that `static_cast<T&&>` emits for
binding, reading the referent value in the comparison. Move/forwarding
contexts keep the `AddrOf` (they bind, not read). cb96 is now
deterministically green and all 63 regressed std tests pass again
(std 712/0, unit 939/0). Repro `P p = mk(42)` returns 0.

### Original report (kept for reference)

A function template with a forwarding-ref parameter that
forwards via `static_cast<T&&>(t)` into a constructor taking
`const U&` causes the bound const-ref ctor parameter to read
uninitialised — the field initialised from it (`: first(x)`)
gets garbage, and the interpreter reports
"use of uninitialised reference 'x'".

### Repro

```cpp
struct P { int first; P(const int& x) : first(x) {} };
template<class T> P mk(T&& t) { return P(static_cast<T&&>(t)); }
int main() { P p = mk(42); return p.first == 42 ? 0 : 1; }
// ❌ use of uninitialised reference 'x'
```

### What works (isolating the trigger)

```cpp
// by-value template param → works
template<class T> P mk(T t) { return P(t); }

// direct rvalue cast, NON-template → works
int a = 42; P p(static_cast<int&&>(a));
```

Only the **forwarding-ref `T&&` + `static_cast<T&&>` + `const U&`
ctor param** combination fails.

### Std-side surface (63 tests regressed)

- **`std::make_pair`**, **`std::pair`** perfect-forwarding ctors
  (`utility/make_pair_basic`, `pair_long`, `move_into_pair`, …).
- **`std::vector::emplace_back`** / multi-ctor lifecycle.
- **`std::stack`**, **`std::queue`**, **`std::priority_queue`**
  (container-adapter ctors forward into the underlying container).
- **`std::make_shared`** / `construct_at` / `uninitialized_*`.
- **`std::set` / `multiset` / `flat_map` / `flat_set`**.
- **`std::optional::make_optional`**, **`std::any`**,
  **`std::functional` identity / ref_cref**.
- Anything routing an rvalue through a `const&`-taking ctor via a
  forwarding template — i.e. most of the value-semantics library.

### Workaround

None on the std side — this is a compiler regression in the
forwarding-ref → const-ref binding lower path. Reverting that
lowering change restores all 63 tests.

## CB-176 — Parser: unnamed param with default refused (single-slot ambiguity guard) ✅ RESOLVED 2026-05-31

`param-list`'s single-slot guard refused `(Type = init)` as a param
list to avoid mis-classifying C-style casts `(int)x`. But casts
never carry `= expr`, so the presence of a default initializer
unambiguously marks the ParenGroup as a function-declarator. Without
this the std headers' `void store(T, memory_order = memory_order_seq_cst);`
shape lowered to a Placeholder ("call target unresolved" / "method
not found").

**Repro (pre-fix):**
```cpp
struct A { int v; int load(int = 0) const { return v; } };
int main() { A a; a.v = 7; return a.load(); }     // → Placeholder
```

**Fix:** in `src/parser/rules/param_list.cpp`, the single-unnamed-slot
refusal now skips when `slots[0].init != kNoInit`. Verified suite
940/940 stays green; the std/atomic header's unnamed-default ops
(`store`/`load`/CAS/`fetch_*`) all parse and dispatch correctly.

## CB-177 — Template class `operator=(T)` vs deleted `operator=(const A&)` — wrong overload picked ✅ RESOLVED 2026-05-31

Discovered while bringing up `std::atomic<T>` (Phase 7). For a class
template with both the canonical deleted copy-assignment and a value
operator=, the lowerer picks the deleted `(const A&)` overload and
materialises the rhs as an `A<T>` — even when **no converting ctor
exists**, which means the deleted overload isn't actually viable.
Non-template classes with the same shape resolve correctly.

**Repro:**
```cpp
template<class T>
struct A {
    T v;
    A() noexcept : v(0) {}
    A(const A&) = delete;
    A& operator=(const A&) = delete;        // ← lowerer picks this
    T operator=(T x) noexcept { v = x; return x; }
};
int main() {
    A<int> a;
    a = 100;                                // → "function 'operator=' has no body"
    return a.v;
}
```

IR shows `(Call operator= (AddrOf a) (AddrOf (Materialize (IntConst 100))))`
— a Materialize(int → A<int>) with no converting ctor exists. The
viability check skips template-instance methods.

**Impact:** blocks `std::atomic`, `std::unique_ptr`, any std type with
the explicit `= delete` copy-assignment + value/move-assignment pair.

**Workaround:** none that's spec-faithful. Removing the `= delete`
deviates from the standard's observable API (`is_copy_assignable_v`
etc.). Fix the resolver: template-instance methods need the same
viability ranking as non-template ones.

## CB-178 — Class-template instantiator drops methods with multiple unnamed params ✅ WORKAROUND (named params)

Discovered while bringing up `std::atomic::compare_exchange_*` (Phase 7).
For a class template whose method has two adjacent unnamed parameters
(`bool f(T& e, T d, memory_order, memory_order)`), the instantiator
emits a malformed instance: the parameters escape into class scope as
loose `Decl Variable` entries and the method body becomes a bare
`Scope Block` under the class — the method itself disappears.

**Repro:**
```cpp
enum class O { x };
template<class T>
struct A {
    T v;
    bool f(T& e, T d, O, O) noexcept { return v == e; }
};
int main() {
    A<int> a; a.v = 7; int e = 7;
    return a.f(e, 100, O::x, O::x);   // → "method not found"
}
```
`--dump-instance-symbols` on `A<int>` shows the two `O` params dumped
loose at class scope; `f` is gone.

**Workaround:** name the parameters (spec-faithful — the C++ standard
names CES's mem-order params `success` / `failure`). Applied in
`std/atomic` for all `compare_exchange_*` four-arg overloads.

**Proper fix:** the class-template method instantiator needs to walk
ParamDecls of the source method even when name slots are absent and
preserve the method declaration shape.

## CB-179 — Reference-typed field mem-init: rvalues the init expression instead of binding ✅ RESOLVED 2026-05-31

Discovered while bringing up `std::lock_guard` (Phase 7 std/mutex). The
ctor mem-init prologue (`lower_bodies.cpp`) routed every single-arg
field init through `to_rvalue(lower_expr(init))` — fine for scalars
and class fields, but **wrong for reference fields**: a reference's
cell holds the referent's address (`Value*`), so the init must take
the address of the init lvalue, not LValueToRValue it.

**Repro (pre-fix):**
```cpp
struct M { int v; };
struct G {
    M& pm;
    G(M& m) : pm(m) {}
};
int main() { M m; m.v = 42; G g(m); return g.pm.v; }   // → "use of uninitialised reference field"
```

**Fix:** in `build_ctor_mem_init_prologue` (`src/ir/lower_bodies.cpp`),
when the target field's type is Reference, route the init through
`bind_ref(lower_expr(init), field_type, init)` instead of
`to_rvalue(...)`. Companion fix in `src/backends/cps_interp/cps_interp.cpp`
KFieldBase: an UNBOUND reference field (null payload) on first write
during mem-init now yields the slot itself so the assign can bind it
— previously the auto-deref boomed before the init store could fire.

Verified via `tests/unit/tree_interp/coop_lock_guard.in`: RAII unlock
via `std::lock_guard` correctly releases the mutex on scope exit.

## CB-180 — Self-class ctor param + non-struct arg picks deleted copy ctor over template ✅ RESOLVED 2026-05-30

Discovered while bringing up `std::thread` (Phase 7). The canonical
`std::thread` shape

```cpp
class thread {
    template<class F> explicit thread(F&& f)
        : tid_(__cpplet_thread_spawn(&__entry<F>, new F(static_cast<F&&>(f)))) {}
    thread(const thread&) = delete;
    thread(thread&& o) noexcept : tid_(o.tid_) { o.tid_ = -1; }   // user-defined body
};
```

made `std::thread t(&worker)` fail with **"call to deleted constructor 'thread'"**.
The picker chose the deleted copy ctor over the templated `thread(F&&)`. The
trigger combination: deleted copy ctor + user-defined (not `= default;`) move
ctor. `= default;` move ctor made the template win.

**Root cause** in `src/ir/lower_stmt.cpp::ctor_param_score`. The deleted copy
ctor's param `const thread&` has lowered type `Reference(nullptr)` (self-class
not lowered at ctor-decl time). After the reference-peel, `pt` is null → the
function falls into the AST-fallback. The fallback's NameRef branch only
matched when arg's type was `Struct` of the same class; for a non-struct
arg (function pointer, builtin, etc.) it dropped through to a conservative
`return 1` ("accept with low score"). That score-1 beat the templated
ctor's not-yet-instantiated state, so `pick_constructor` returned the
deleted copy ctor as the unique match. The duplicated user-defined move ctor
mattered only inasmuch as it gave the picker TWO 1-arg ctors to weigh —
the `= default;` move ctor must be excluded from arity-only scoring.

**Fix.** In the AST-fallback NameRef branch of `ctor_param_score`, after the
matching-class struct-arg check, reject when `pty->text` matches the ctor's
own class name (`ctor.owning_class->name`) and the arg is non-struct. Self-
class param + non-struct arg has no implicit conversion — no point letting it
score above template fallback.

**Verified:** unit suite still 944/944 after fix; std suite unchanged at
704/715. `std::thread t(fn)`, `std::thread t([]{ ... })` now compile past
overload resolution.

## CB-181 — `&fn<T>` / TemplateId in expression position doesn't lower to FuncAddr ✅ RESOLVED 2026-05-30

Discovered while bringing up `std::thread` (Phase 7). The canonical type-
erased thread entry-point shape `__cpplet_thread_spawn(&__entry<F>, …)`
inside the templated ctor body emitted `(UnaryOp AddrOf (Placeholder
"unsupported template-id expr"))` — the bare TemplateId
`__entry<F>` in expression context never resolved to its instantiated
Function, and `&` couldn't take a placeholder's address.

**Repro (pre-fix):**
```cpp
template<class T> void entry(void* p) {}
int main() {
    void (*fp)(void*) = &entry<int>;   // → "lvalue kind not yet supported: Placeholder"
    return fp ? 0 : 1;
}
```

**Root cause** in `src/ir/lower_expr.cpp`'s `TemplateId` case. The branch
only handled concept-id evaluation (returning a `BoolConst`); every other
TemplateId — including function-template instantiations sitting in
expression context — fell through to the catch-all
`placeholder(n, "unsupported template-id expr")`. The resolver doesn't
pin a `resolved_decl` on the TemplateId itself (only on the head NameRef
of the primary template), so the standard NameRef → FuncAddr decay path
in `lower_expr` for plain function names never fires for `name<args>`.

**Fix.** Two-tier resolution:
1. If `n.resolved_decl` IS pinned to a `DeclKind::Function`, look up
   the instantiated `Function*` in `fn_ast_to_ir_` and emit a FuncAddr.
2. Otherwise, fall back to mangled-name lookup over `module_->functions`:
   build `<head><arg, ...>` via `canonical::spell` (matching the
   instantiator's registration spelling) and match a Function whose
   `name` ends with that suffix — class-prefixed instances like
   `thread::__entry<void()*>` and bare ones like `entry<int>` both
   surface this way.

Companion fix in `std/thread`: simplified the ctor to take `F` by value
(deduction yields the decayed type directly — no need for
`remove_reference` in the body) and the `__entry` to copy `*p` into a
local before calling, sidestepping CB-181's residual `(*p)()`-where-
p-is-`F**` issue. Both forms are spec-compliant for callable types.

**Verified:** unit suite 946/946 after fix (`std_thread_basic.in`,
`std_thread_mutex.in` added); std suite unchanged at 704/715.
`std::thread t(worker)` (function name) and `std::thread t(fp)`
(function-pointer variable) both spawn and join cleanly under the
cooperative scheduler. Lambda form (`std::thread t([]{ ... })`)
remains blocked separately by a lambda-as-temporary lowering gap
unrelated to this CB.

## CB-182 — Paren-less lambda `[]{ body }` + IIFE call on a LambdaExpr ✅ RESOLVED 2026-05-30

Discovered while extending `std::thread` (Phase 7) to accept a lambda
ctor arg. Two coupled gaps surfaced together:

1. **Parser:** the lambda-expr rule required a `ParenGroup` between the
   capture-introducer and the body, refusing `[]{ body }`. Per
   [expr.prim.lambda]/3 the lambda-declarator is optional when the
   lambda has no parameters; `[]{ … }` is exactly equivalent to
   `[]() { … }`. Without this, `std::thread t([]{ … });`,
   `auto fn = []{ … };`, and `static_assert([]{ … }());` all left
   the BracketGroup / Block tokens unfolded — the surrounding
   var-decl / static_assert never recognised them.

2. **Lowerer:** the call-site dispatcher had a "prvalue-callable"
   branch for `T{args}(call-args)` / `make_obj()(call-args)` (callee
   is a CallExpr producing a class-typed value with `operator()`),
   but no symmetric branch for `LambdaExpr(call-args)` — the IIFE
   shape `[]{ … }()`. The callee fell through to
   `placeholder "call callee shape not yet lowered"`.

**Repro (pre-fix):**
```cpp
int g = 0;
int main() {
    auto fn = []{ g = 17; };        // — never folded (no params)
    int r = []{ return 5; }();      // — placeholder at call-site
    return g + r;
}
```

**Fix.**
- `src/parser/rules/lambda_expr.cpp`: when the node after the
  introducer (and optional explicit template-param list) is a `Block`
  or `TryStmt` rather than a `ParenGroup`, treat it as the body and
  synthesise an empty `ParamList`. Mirrors `[](){ body }` exactly
  downstream.
- `src/ir/lower_call.cpp`: add a `LambdaExpr` callee branch alongside
  the `CallExpr` branch. Lower the LambdaExpr as a prvalue, materialise
  to a temp via `materialize_if_class_prvalue`, dispatch the closure's
  `operator()` with an `AddrOf(temp)` `this` argument.

**Note** — the pre-existing test
`tests/unit/tree_interp/std_traits_via_intrinsics.in` contained
`static_assert([]{ … }());` shapes that pre-fix went unparsed (raw
`TokenKw static_assert + ParenGroup + ;` survived to AST), so the
static_assert evaluator silently skipped them — a false-pass. With
CB-182 those shapes now actually parse and constexpr-evaluate, and
they still hold.

**Verified:** unit suite 947/947 (`std_thread_lambda.in` added);
std suite unchanged at 704/715. `std::thread t([]{ … })` end-to-end.

## CB-183.a — Pack-expansion in instantiated body — forwarding `static_cast<Args&&>(args)...` ✅ RESOLVED 2026-05-30

Three distinct gaps surfaced together. The pure-variadic
`std::thread`'s canonical body shape unblocks them.

**1. Call-site AddrOf passed to non-reference param.** `lower_call_args`
emitted `AddrOf(VarRef args_i)` (typed `Reference(T)`) for
`static_cast<T&&>(args_i)`, and when the target's param was
non-reference the IR carried a `Value*` payload where the callee
expected a referent's value. Fix in `src/ir/lower_call.cpp`: peel the
AddrOf so `to_rvalue` reads through the inner lvalue. CB-175's
forwarding-ref / const-ref-ctor regression sat on top of the same
gap.

**2. Parser misreads `f(arg, expr_pack...)` as a parameter list.**
`f(in_place_type<T>, static_cast<Args&&>(args)...)` inside a return
statement folded as `ParenGroup(ParamList(ParamDecl, ParamDecl pack))`
because the second slot — a `PackExpansion(NamedCast)` — was
type-kind by NodeKind alone. Fix in
`src/parser/rules/param_list.cpp`: reject the slot when its
`PackExpansion` wraps an expression-kind child (NamedCast / CallExpr
/ etc.). Call-arg interpretation wins, the surrounding CallExpr
folds, and the body lowers.

**3. Canonical naming for unnamed primary `template<class> class fn;`.**
`std::function`, `std::move_only_function`, `std::function_ref` all
forward-declare with `template<class>` (no name). build_mapping
couldn't bind anything (no name key), `spell_canonical` /
`synth_template_id` skipped the slot, and `function<int(int)>`
canonicalised to `function<>` — collapsing every instantiation into a
single empty body that never matched the partial spec. Fix in
`src/semantics/instantiate.cpp`: build_mapping binds unnamed slots
under a synthetic `__cpplet_unnamed_t_<idx>` key; spell_canonical
and synth_template_id recover the bound arg via the same key. The
correct canonical name (`function<int(int)>`) now flows through, the
partial spec matches, and the spec's body is what gets substituted.

**Verified:** unit suite 948/948 (no regressions); std suite stays
713/715. `static_cast<Args&&>(args)...` forwarding works end-to-end
for non-class arg types; `function<int(int)>` / `function<int()>`
correctly instantiate the partial spec's body. The two remaining
std-suite failures (`any/any_cast`, `functional/function_basic`)
sit on deeper gaps:
  - `function::operator()` body is still `throw 0;` in
    `std/functional` — type-erased dispatch (vtable + clone) needs
    a real impl; runtime correctly invokes the operator now.
  - `any_cast` instantiation of `make_any<T>` /
    `emplace<T, Args...>` calls `any(in_place_type<T>, Args&&...)`
    whose ctor template-arg deduction (mixed `in_place_type_t<T>` +
    forwarding-pack) doesn't pick the matching member-template
    ctor.

## CB-183.b — Parser gaps for class-body shapes used by `std::function` ✅ RESOLVED 2026-05-30

Three parser-side issues blocked `std::function<R(Args...)>`'s
member layout from forming. With all three lifted, the
type-erased base + closure-class machinery laid down in
`std/functional` now lowers all members cleanly; the remaining
gap is template-instantiation-side (CB-183.c, below).

**1. `Cls(nullptr_t)` ctor mis-folds.** `paren-expr` collapses
`(nullptr_t)` to `ParenExpr(NameRef nullptr_t)` before
`ctor-def` sees the `(NameRef)`-as-parameter shape; `ctor-def`'s
`accepts_second_kind` only allowed `ParenGroup`. Fix in
`src/parser/rule_helpers.h` (`is_func_param_paren` /
`take_param_list_from`) + `src/parser/rules/ctor_def.cpp` +
`src/parser/rules/mem_init_list.cpp`: also accept ParenExpr
holding a single NameRef / QualifiedName as the parameter-list
shape, since paren-expr's wrapping doesn't disambiguate
type-vs-expression — the member-context already does.

**2. `T<Args...>* p_;` field declaration mis-folds.** Inside
`compose_types_at_scope`, `template-id-typed` ran BEFORE
`pack-expansion`, so `Args ...` siblings stayed unfolded and
`template-id-typed` bailed at the loose `...` TokenPunct. With
no TemplateId formed, `pointer-type` never saw the
`TemplateId + *` pair, and `binary-op` (main fixpoint, later)
grabbed the `*` as multiplication. Fix in
`src/parser/skeleton_compose.cpp`: register
`pack-expansion` in the composer chain BEFORE
`template-id-typed`. The variadic-class field-declarator path
now folds end-to-end during compose, so `pointer-type` claims
`Base<Args...>* p_;` as the field type.

**Verified:** unit 948/948, std 713/715 (no regressions). The
canonical `std::function<R(Args...)>` member layout —
`function(nullptr_t)`, `function(const function&)`,
`function(function&&)`, the `__fn_base<R, Args...>* p_` field,
the dtor's `delete p_;` — all lower correctly. `function_basic`
still fails because the templated `function(F)` ctor's
mem-init body `new __fn_holder<R, F, Args...>(f)` ends with
`Placeholder "new: type didn't lower"` — the nested-template
`__fn_holder<...>` instance isn't materialised from inside the
substituted templated-ctor body. That's a separate
instantiation-scan gap (CB-183.c, deferred).

## CB-183.c — Nested TemplateId in substituted member-ctor body never materialised ✅ RESOLVED (partial) 2026-05-30

Discovered while extending `std::function` after CB-183.b lifted the
parser gaps. The canonical type-erased ctor

```cpp
template<class F> function(F f)
    : p_(new __fn_holder<R, F, Args...>(f)) {}
```

instantiated for `function<int(int)>` + F=fn-ptr, but the
`__fn_holder<int, fn-ptr, int>` nested TemplateId in the
substituted body never produced an instance: the batch
`instantiate_all` pass had already finished, and the on-demand
caller from the IR layer (`try_instantiate_ctor_template`) didn't
drain transitive references. The `new __fn_holder<…>(f)` lowered
to `Placeholder "new: type didn't lower"`.

**Repro:** `tests/unit/tree_interp/cb183c_nested_template_in_ctor_body.in`
exercises a stripped-down shape:

```cpp
template<class T> struct Outer {
    Holder<T>* p;
    template<class U> Outer(U x) : p(new Holder<T>(static_cast<T>(x))) {}
};
Outer<int> o(3.5);   // → Placeholder "new: type didn't lower" pre-fix
```

**Fix.** Three coupled changes:

1. `src/semantics/instantiate.h` / `instantiate.cpp` — add
   `InstanceRegistry::set_root_ast` / `root_ast` so `instantiate_all`
   can cache the root AST, and expose
   `drain_pending_instances(SymbolTable&, InstanceRegistry&,
   Diagnostics&, …)`. The new public helper scans every fn-shape
   instance whose body hasn't yet been walked for nested explicit
   TemplateIds, materialises each, and recurses into the new
   instances' bodies. Fn-shape gate (`FuncDef` / `CtorDef` /
   `DtorDef` variants) keeps the helper away from cached class
   bodies that downstream passes haven't normalised — `std::queue<int>`
   default-container shorthand regressed when class trees went
   through this path.

2. `src/ir/lower_class_init.cpp::try_instantiate_ctor_template` —
   after `instantiate_on_demand` returns the new ctor instance,
   call `drain_pending_instances` to flush nested-class requests
   into the registry, then sweep `reg_.entries()` for any
   `ClassDecl` not yet in `class_ast_to_ir_` and IR-collect it:
   `collect_classes` + `flatten_class_fields` + `collect_functions`
   per new class so the `new` expression in the body finds a real
   `ir::Class` with fields and methods.

3. `src/ir/lower_collect.cpp::flatten_class_fields` —
   idempotency guard: skip classes whose `nv_fields` /
   `virtual_subobjects` are already populated, so the re-run from
   step 2 doesn't double-subobject existing classes.

**Verified.** Unit suite 950/950 with `cb183c_nested_template_in_ctor_body.in`
covering the simple-nested-ctor shape; std suite stays 713/715
(no regressions). The `std::function<int(int)>` build path now
lowers all members through to runtime — the `new __fn_holder<R, F,
Args...>(f)` resolves; what remains for the canonical
`function<R(Args...)>` path is **pack-aware substitution inside
member-function bodies of nested class instances** (e.g.
`Holder<R, F, Args...>::invoke(Args... args) { return f(args...); }`
where `args...` doesn't expand to the per-element params after
substitution). That's a separate gap — the new instance materialises
but its method bodies' pack expansions still land as
`Placeholder "unsupported expression kind"`. Tracking as CB-183.d
when revisited.

## CB-183.d — Pack-aware substitution in instance method bodies + nullptr_t/lambda assignment ✅ RESOLVED 2026-05-30

Final piece of the `std::function<R(Args...)>` runtime path. Three
coupled gaps surfaced together; each was a distinct fix but they're
filed under one ID because `tests/std/functional/function_basic.in`
needs all three to pass.

1. **Method-body pack expansion in nested class instances.** Method
   bodies of an instantiated nested class (e.g. `__fn_holder<R, F,
   Args...>::invoke(Args... args) { return f(args...); }`) carried
   raw `Args...` ParamDecls and `args...` PackExpansion exprs after
   class-level substitution — the pre-substitute pass only walked
   FuncDef/FuncDecl, never ClassDecl members. Fix in
   `src/semantics/instantiate.cpp::materialize_one`: extracted the
   per-fn pack expansion into a lambda and added a ClassDecl branch
   that walks ClassBody methods, peels any DeclModifierList wrapper
   (preserving `virtual`/`constexpr` modifiers — substituting the
   OUTER member, not the peeled inner, keeps the wrapper attached),
   and runs the pre-substitute per method.

2. **`f = nullptr` picks wrong op= overload.** Resolver fell back to
   `operator=(const function&)` because (a) the AssignmentExpr had
   no `resolved_decl` and (b) `find_method` returned ambiguous over
   the 3 same-arity op= overloads (the unnamed `nullptr_t` param's
   IR type lowers to null since `nullptr_t = decltype(nullptr)`
   doesn't map to a TypeKind). The wrong overload then materialised
   `nullptr` as a `function` temp via the converting ctor and bound
   `&Materialize(NullPtrConst)` to a Reference param — runtime
   read `o.p_` on a non-function struct → "FieldAccess parent is
   not a struct value". Fix in `src/ir/bind_callsites.cpp::
   resolve_binary_op_target`: when the RHS is `NullPtrLit`, prefer
   an op= candidate whose first AST param spelling is `NameRef
   nullptr_t`. AST-level detection because the IR param type is
   null. Same shape would affect any `unique_ptr<T> p; p = nullptr;`
   sequence.

3. **`r = lambda` skips converting ctor.** Resolver picked
   `operator=(const function&)` and `bind_ref` wrapped the lambda
   as `&Materialize(Construct __lambda_0)` typed Reference(function)
   — type mismatch — same "FieldAccess on non-function struct"
   crash inside the op= body. Fix in
   `src/ir/lower_operators.cpp::lower_overloaded_bin_op`: after
   detecting that the picked op= takes a Reference to class T but
   the RHS is a different struct class U, build an `ExprBlock(
   VarDecl(__tmp T), ExprStmt(Call(ctor, &__tmp, rhs)),
   Call(op=, &lhs, &__tmp))` where `ctor` is the templated
   converting ctor materialised via `try_instantiate_ctor_template`.
   `r = [](int x){...};` now converts the lambda to a `function`
   temp via the on-demand-instantiated `function(F)` ctor and
   move-assigns into `r`.

**Verified.** Unit suite 950/950; std suite 713/715 (no regressions;
the same 2 — `any/any_cast.in` and `functional/function_basic.in` —
remain). `function_basic.in` now passes cases 1–12 + 15–16 (swap);
the remaining `static_cast<std::function<int(int)>&&>(m)` shape
(case 13) blocks on a separate parser limitation: template-id with
a FunctionType arg followed by `*` / `&` / `&&` doesn't fold
correctly in expression position (`F<int(int)>* p;` fails the same
way). Tracking that as a follow-on parser blocker.

## CB-183 — Variadic `std::thread` ctor — pack-capture closure body not lowered

Open. Discovered while extending `std::thread` to the spec's
variadic-args form. The canonical libstdc++/libc++ implementation
packages the callable + args into a pack-capture lambda or a
`tuple` + `apply` machine; both paths leak into compiler gaps:

1. **Pack-capture lambda.** `[f, args...](){ f(args...); }` parses
   into a `LambdaExpr(Capture(f), Capture(PackExpansion(args)), …)`,
   and `synthesize_pack_capture_closures` materialises a per-instance
   closure class. But the synthesised closure's `operator()` body
   retains an unsubstituted `f(args...)` that lands as
   `Placeholder "call target unresolved"` at IR-lower time — the
   call's callee NameRef isn't re-resolved against the per-instance
   class fields, so the spawn runs against a placeholder.

2. **`tuple` + `apply`.** Both `std::tuple` and `std::apply` are
   `throw 0;` skeletons in this tree; lifting them out of skeleton
   form is its own multi-CB project (storage via recursive
   inheritance / index_sequence / fold-expression machinery), so
   the variadic-thread side can't ride that route either.

**Repro:**
```cpp
template<class F, class... Args>
auto wrap(F f, Args... args) {
    return [f, args...]() mutable { f(args...); };
}
void worker(int a, int b) { /*…*/ }
int main() { auto fn = wrap(worker, 1, 2); fn(); }
// → cps-interp: expression kind not yet supported: Placeholder
```

**Workaround (in `std/thread`):** explicit-arity ctor overloads
(0/1/2/3 args). Each is a distinct `template<class F, class A0, …>
thread(F, A0, …)` that copies F + each Arg into a namespace-scope
heap state struct (`__thread_state{1,2,3}`) and spawns a per-arity
entry point that reads the fields and invokes `f(args...)` directly.
Observable behaviour matches the spec's
`INVOKE(decay-copy(f), decay-copy(args)...)` exactly for arities ≤
3 — only the declared signature is split across overloads instead
of being a single pack. Extending past arity-3 is mechanical
(more overloads) and not motivated until variadic is genuinely
needed.

**Verified end-to-end:** unit suite 948/948 with
`std_thread_variadic.in` exercising arities 1, 2, 3 in
parallel; per-arity dispatch lowers cleanly and the cooperative
scheduler joins all three.

## CB-184 — Glvalue ternary lowered to rvalue → ref-returning `std::min` returned dangling temp ✅ RESOLVED 2026-05-30

Discovered while sweeping std-suite failures (5 algorithm tests:
`clamp_basic`, `min_max`, `min_max_clamp_compare`, `min_max_comp`,
`ranges_sort_min_max`). All shared the runtime error
`reference-returning call yielded null`.

**Root cause** in `src/ir/lower_expr.cpp::TernaryExpr` lowering. The
rule unconditionally `to_rvalue`-d both arms, so a body like

```cpp
const T& min(const T& a, const T& b) { return a < b ? a : b; }
```

lowered to `Ternary(LValueToRValue(VarRef a), LValueToRValue(VarRef b))`
typed as `T` (rvalue). The Return saw a non-lvalue, non-Reference
expression and routed through `bind_ref`'s "Prvalue of addressable
type — materialise" path: it built `AddrOf(Materialize(Ternary))`,
which spawns a fresh callee-local temp and returns its address.
That temp's storage dies when the function returns — the caller's
`LValueToRValue` of the result reads from a null/garbage place
and trips `KCallPlace`'s null-guard.

Per [expr.cond]/4-9, when both arms are glvalues of the same type
the ternary IS a glvalue and yields a reference to ONE of the arms
(not a fresh temp). cpplet's IR didn't model that.

**Fix.** Two coupled changes:
1. `lower_expr.cpp::TernaryExpr` — lower the arms WITHOUT to_rvalue
   first. If both arms are lvalue-kind (or are themselves glvalue
   ternaries — recursive case for `a < lo ? lo : (hi < v ? hi : v)`),
   keep them lvalues and stamp the Ternary's type as the arm type.
   Otherwise fall through to the original rvalue lowering.
2. `lower_internal.h::bind_ref` — when the expr to bind is itself a
   glvalue ternary, distribute `bind_ref` into both arms recursively:
   `Ternary(cond, bind_ref(a), bind_ref(b))`. Each arm's AddrOf
   evaluates an lvalue and yields a `Value*`; the ternary picks one
   at runtime.

**Verified:** unit suite stays 948/948; std suite +5 tests
(`algorithm/{clamp_basic, min_max, min_max_clamp_compare,
min_max_comp, ranges_sort_min_max}`) — 704 → 709.

## CB-185 — TemplateId callee at direct-call site doesn't resolve to instance ✅ RESOLVED 2026-05-30

Discovered while bringing up `std::any_cast<T>(p)` and
`std::function<int(int)>::operator()(x)` shapes. The TemplateId-
shaped callee — `f<T>(args)` whether bare or qualified
(`std::f<T>`, `obj.f<T>`) — never resolved to the instantiated
`Function*` and landed at `placeholder "call target unresolved"`.

**Root cause** in `src/ir/bind_callsites.cpp::resolve_call_target_free`.
For TemplateId callees the head NameRef's `resolved_decl` points at
the primary template (which never gets an IR Function — only
instances do), and `n.resolved_decl` on the TemplateId itself isn't
pinned. The map lookup in `fn_ast_to_ir_` therefore missed. The
name-fallback path also missed for the same reason — the primary's
`ast_node` has no IR Function.

**Fix.** When the callee is a `TemplateId` and earlier lookups
fail, rebuild the mangled spelling `<head><arg, ...>` via
`canonical::spell` (the same helper the instantiator uses to name
instances) and suffix-match in `module_->functions`. Skip class
members (`owning_class`, ctors, dtors) so a `reverse_iterator<T>`
ctor doesn't shadow a free function call. Anchor the suffix at a
name-segment boundary (`::` or whole-string) — without that anchor
a call to `reverse_iterator<int*>(i)` inside
`make_reverse_iterator<int*>`'s body would suffix-match the
enclosing function and call itself → SIGKILL via stack-overflow
recursion.

Mirrors CB-156's class-member-template fallback and CB-181's
FuncAddr fallback; same canonical-name routing.

**Verified:** unit suite stays 948/948; std suite +4 tests
(`iterator/reverse_iterator_ops` and other TemplateId-callee
sites). `any_cast` and `function_basic` still fail because their
bodies use `static_cast<Args&&>(args)...` pack expansion which is
a separate compiler gap (CB-183-class).

## CB-186 — `continue` inside `while`/`for` loop escapes function frame ✅ RESOLVED 2026-05-30

Discovered while sweeping std-suite failures (4 tests:
`format/brace_escape`, `queue/bfs_demo`, `regex/replace_basic`,
`stack/dfs_demo`). Even the trivial repro

```cpp
int sum = 0;
for (int i = 0; i < 10; ++i) {
    if (i % 2 == 0) continue;
    sum += i;
}
```

tripped `break/continue/goto escaped its function`. Break worked;
continue did not.

**Root cause** in `src/backends/cps_interp/cps_interp.cpp::unwind_one`.
The FLoop case handled `Unwind::Continue` by clearing `unwinding_`
and calling `push_loop_advance` — which pushes only `KLoopHead`.
But the FLoop entry itself was POPPED by `unwind_one` (the standard
unwind protocol), so the second iteration ran with NO FLoop marker
on the ctrl stack. The next `continue` then unwound past the
function's FActivation frame and tripped its catch-all.

**Fix.** In the Continue branch of FLoop's unwind, re-push a fresh
FLoop marker BEFORE `push_loop_advance`. Break stays as-is (we're
leaving the loop entirely; no need to re-arm).

**Verified:** unit suite stays 948/948; std suite +4 tests
(format/queue/regex/stack demos). 709 → 713.

