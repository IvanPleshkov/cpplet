#pragma once

// On-use units (docs/design/on-use-units.md, #2241) — the identity of one
// piece of code C++ instantiates as a whole, on use ([temp.inst]/3): a
// body, a default member initializer, a default argument, a static data
// member's initialiser, a lambda's body. A deferred lowering diagnostic is
// filed under the unit its code belongs to and emitted only once that unit
// is proven used.

#include <cstddef>
#include <cstdint>
#include <functional>

namespace ir {

struct Function;
struct Class;
struct GlobalVar;

struct UnitKey {
    enum class Kind : std::uint8_t {
        None,        // lowered in no unit context: always instantiated
        Function,    // a body                    — entity: Function
        Nsdmi,       // a default member init     — entity: Class (origin), index: slot
        DefaultArg,  // a default argument        — entity: Function, index: parameter
        Global,      // a static member's init    — entity: GlobalVar
        Closure,     // a lambda's body           — entity: the closure Class
    };
    Kind kind = Kind::None;
    const void* entity = nullptr;
    int index = -1;

    static UnitKey none() { return {}; }
    static UnitKey function(const Function* f) {
        return f ? UnitKey{Kind::Function, f, -1} : UnitKey{};
    }
    static UnitKey nsdmi(const Class* c, int slot) {
        return c ? UnitKey{Kind::Nsdmi, c, slot} : UnitKey{};
    }
    static UnitKey default_arg(const Function* f, int param) {
        return f ? UnitKey{Kind::DefaultArg, f, param} : UnitKey{};
    }
    static UnitKey global(const GlobalVar* g) {
        return g ? UnitKey{Kind::Global, g, -1} : UnitKey{};
    }
    static UnitKey closure(const Class* c) {
        return c ? UnitKey{Kind::Closure, c, -1} : UnitKey{};
    }

    bool is_none() const { return kind == Kind::None; }
    const Function* as_function() const {
        return kind == Kind::Function || kind == Kind::DefaultArg
            ? static_cast<const Function*>(entity) : nullptr;
    }
    const Class* as_class() const {
        return kind == Kind::Nsdmi || kind == Kind::Closure
            ? static_cast<const Class*>(entity) : nullptr;
    }
    const GlobalVar* as_global() const {
        return kind == Kind::Global ? static_cast<const GlobalVar*>(entity)
                                    : nullptr;
    }
    bool operator==(const UnitKey& o) const {
        return kind == o.kind && entity == o.entity && index == o.index;
    }
    bool operator!=(const UnitKey& o) const { return !(*this == o); }
};

struct UnitKeyHash {
    std::size_t operator()(const UnitKey& u) const {
        std::size_t h = std::hash<const void*>{}(u.entity);
        h ^= (static_cast<std::size_t>(u.kind) + 0x9e3779b9u) + (h << 6) + (h >> 2);
        h ^= (static_cast<std::size_t>(u.index + 1) + 0x9e3779b9u) + (h << 6) + (h >> 2);
        return h;
    }
};

}  // namespace ir
