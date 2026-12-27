#pragma once

// A7 of the consolidation wave (#1049) — the instance-key INSTRUMENT.
// Two pieces, both inert unless asked for, and neither of which may
// change a single spelled key, lookup result or golden byte.
//
//  * `KeyId` / `KeyInterner` — every registry key string is interned
//    once at `InstanceRegistry::add`, so "two keys that differ" is a
//    comparable integer instead of a string compare re-derived at each
//    of the 15 lookup sites. The registry keeps filing `std::string`
//    keys and `by_name_` is untouched; `KeyId` rides beside them
//    (`Instance::key`) and buys the one index that did not exist
//    before: `KeyInterner::by_head` — every key registered under the
//    same template head.
//
//  * `CPPLET_DBG_KEYS=1` — on a registry lookup MISS whose template
//    head DOES have registered instances, re-spell the same AST node
//    under every OTHER spelling contract in the tree today (the engine
//    `canonical::spell`, with and without the CB-212 alias-reduce
//    hook; overload_types.cpp's scope-walk `spell_tid_canonical` at both
//    `allow_ns_prefix` values plus its defaults-completing retry;
//    deduce_types.cpp's as-registered `spell_instance_key`) and print which
//    of them WOULD have hit. That names the drifted speller outright:
//    #989, #1024, #1027, #1040 and #1043 each cost a bisection for
//    want of exactly this line.

#include "target/target.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct Node;
class SymbolTable;
class InstanceRegistry;

// Stable handle for one interned registry key string. Comparable and
// hashable; `KeyId::None` is the "never interned" answer of a const
// lookup. Deliberately NOT the registry's index type — structural
// re-keying of `Scope` buckets and `ir::Class::name` is explicitly out
// of scope for this step (spellers.md, Q1).
enum class KeyId : std::uint32_t { None = 0 };

class KeyInterner {
public:
    // Interns `key`, creating an id on first sight. Never returns None.
    KeyId intern(std::string_view key);

    // Const probe: KeyId::None when `key` was never interned.
    KeyId find(std::string_view key) const;

    // "" for KeyId::None or an id from another interner.
    std::string_view str(KeyId id) const;

    // Number of DISTINCT keys interned (the `[inst-add]` measure).
    std::size_t size() const { return by_id_.size(); }

    // Every interned key sharing `key`'s head, in interning order.
    // Empty when the head has none. The head is the leaf name before
    // the first '<' with any `ns::` prefix dropped, so a bare and a
    // namespace-qualified spelling of the same template land in ONE
    // bucket — which is the whole point when hunting a drift.
    const std::vector<KeyId>& same_head(std::string_view key) const;

    static std::string_view head_of(std::string_view key);

private:
    // Stable storage: a deque never reallocates its existing elements,
    // so the string_views below stay valid for the interner's life.
    std::deque<std::string> storage_;
    std::unordered_map<std::string_view, KeyId> ids_;
    std::vector<std::string_view> by_id_;  // index = id - 1
    std::unordered_map<std::string_view, std::vector<KeyId>> heads_;
};

namespace keydbg {

// True iff CPPLET_DBG_KEYS is set (read once).
bool enabled();

// Names the AST node a nearby registry lookup was spelled from, so a
// miss inside `InstanceRegistry::find` can re-spell it under the other
// contracts. Scoped; nests (the innermost wins). Constructing one when
// the env var is unset costs a load and a branch, nothing else.
class Context {
public:
    Context(const Node* node, SymbolTable* st, const char* speller);
    ~Context();
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;

private:
    bool active_ = false;
};

// Called by `InstanceRegistry::find` on a HIT: the innermost Context's
// ladder found its instance, so its buffered misses were just the
// retry ladder doing its job and are dropped.
void note_hit();

// Called by `InstanceRegistry::find` on a miss.
// Buffers the miss on the innermost Context; the block is printed
// only if that Context dies without a hit, only if the asked key's
// template head has registered instances, and only once per distinct
// key. A miss with NO Context in scope is dropped unless
// `CPPLET_DBG_KEYS=all` (those are dominated by `materialize_one`
// asking "already instantiated?", whose miss is the normal answer).
void report_miss(const InstanceRegistry& reg, std::string_view asked);

// A5 (#1049) review note: a scope-walk spell that FAILED used to reach
// `report_miss` with its truncated text (`tuple<`, `function<R(`), which
// is how the A7 explainer surfaced "the scope-walk speller cannot spell
// this argument list" (a real contract gap A2 inherits). The probe is
// skipped now; this keeps the observation visible under CPPLET_DBG_KEYS.
void note_unspellable(std::string_view partial, const char* where);

// The non-engine spellers, exported for the explainer alone — each
// defined in the TU that owns it, right beside the speller, so the
// anonymous-namespace originals stay private and the two spelling
// CONTRACTS stay separate (CLAUDE.md landmine).
bool spell_scope_walk(const Node& n, bool allow_ns_prefix,
                      std::string& out,
                      const target::TargetInfo& ti);   // overload_types.cpp
bool spell_as_registered(const Node& n, bool strip_defaults,
                         std::string& out,
                         const target::TargetInfo& ti);   // deduce_types.cpp

}  // namespace keydbg
