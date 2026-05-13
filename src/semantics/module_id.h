#pragma once

#include <cstddef>
#include <functional>
#include <string_view>

// Module attachment of a declaration. Every declaration is in some module;
// non-module code lives in the "global module". We carry this on every
// Declaration and Scope from day one so the lookup pipeline doesn't need
// retrofitting when proper modules ship (step 8+).
//
// For now only `Global` is ever produced. The `Named` variant — together
// with `name` / `partition` — is the slot the parser will fill when
// `export module foo;` or `import bar:baz;` is recognised. Lookup will
// then gain a visibility filter that consults `ModuleId`.
struct ModuleId {
    enum class Kind {
        Global,
        Named,
    };

    Kind kind = Kind::Global;
    std::string_view name;       // empty for Global
    std::string_view partition;  // empty when not a partition

    bool is_global() const { return kind == Kind::Global; }

    friend bool operator==(const ModuleId& a, const ModuleId& b) {
        return a.kind == b.kind && a.name == b.name && a.partition == b.partition;
    }
    friend bool operator!=(const ModuleId& a, const ModuleId& b) {
        return !(a == b);
    }
};
