#include "semantics/key_id.h"

#include "parser/ast.h"
#include "semantics/canonical_name.h"
#include "semantics/instantiate.h"
#include "semantics/overload.h"
#include "semantics/symbol_table.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

// ---------------------------------------------------------------- //
// KeyInterner
// ---------------------------------------------------------------- //

std::string_view KeyInterner::head_of(std::string_view key) {
    // Everything before the first '<' is the head; inside it, the leaf
    // after the last `::` is the bucket. `ns::X<int>` and `X<int>`
    // therefore share a bucket, which is precisely the pair a
    // qualification drift (#989 / #1040) splits apart.
    std::size_t lt = key.find('<');
    std::string_view head = lt == std::string_view::npos ? key : key.substr(0, lt);
    std::size_t sep = head.rfind("::");
    if (sep != std::string_view::npos) head = head.substr(sep + 2);
    return head;
}

KeyId KeyInterner::intern(std::string_view key) {
    auto it = ids_.find(key);
    if (it != ids_.end()) return it->second;
    // Own the bytes first; every view below points into this element,
    // which a deque keeps at a fixed address for the interner's life.
    storage_.emplace_back(key);
    std::string_view owned(storage_.back());
    KeyId id = static_cast<KeyId>(static_cast<std::uint32_t>(by_id_.size()) + 1);
    by_id_.push_back(owned);
    ids_.emplace(owned, id);
    heads_[head_of(owned)].push_back(id);
    return id;
}

KeyId KeyInterner::find(std::string_view key) const {
    auto it = ids_.find(key);
    return it == ids_.end() ? KeyId::None : it->second;
}

std::string_view KeyInterner::str(KeyId id) const {
    auto idx = static_cast<std::uint32_t>(id);
    if (idx == 0 || idx > by_id_.size()) return {};
    return by_id_[idx - 1];
}

const std::vector<KeyId>& KeyInterner::same_head(std::string_view key) const {
    static const std::vector<KeyId> kEmpty;
    auto it = heads_.find(head_of(key));
    return it == heads_.end() ? kEmpty : it->second;
}

// ---------------------------------------------------------------- //
// CPPLET_DBG_KEYS=1 miss explainer
// ---------------------------------------------------------------- //

namespace keydbg {
namespace {

// One in-flight lookup LADDER. Every registry consumer spells a key,
// probes, and on a miss re-spells two or three more ways (the retry
// ladders at overload.cpp :4911/:5282/:5530 exist precisely because
// the spellers disagree) — so an isolated miss is normal and only a
// ladder that ends without an instance is evidence. The Context frame
// buffers the misses and drops them if any probe under it hits.
struct Frame {
    const Node* node = nullptr;
    SymbolTable* st = nullptr;
    const char* speller = "?";
    const InstanceRegistry* registry = nullptr;
    bool resolved = false;
    std::vector<std::string> asked;
};

// A stack, so Context needs no storage of its own in the header (the
// Frame type is private to this TU).
thread_local std::vector<Frame> g_frames;
// Re-entrancy guard: the explainer probes the registry itself, and
// those probes must not explain their own misses.
thread_local bool g_reporting = false;
// One block per distinct asked key — the resolve fixpoint re-asks the
// same key on every round of every pass.
thread_local std::unordered_set<std::string> g_seen;

enum class Mode { Off, Ladders, All };

Mode mode() {
    static const Mode m = [] {
        const char* v = std::getenv("CPPLET_DBG_KEYS");
        if (!v || !*v) return Mode::Off;
        return std::strcmp(v, "all") == 0 ? Mode::All : Mode::Ladders;
    }();
    return m;
}

// One alternative spelling: which contract produced it, the string,
// and whether that string is in the registry.
struct Alt {
    const char* who;
    bool ok;
    std::string key;
    bool hit;
};

void add_alt(std::vector<Alt>& alts, const InstanceRegistry& reg,
             const char* who, bool ok, std::string key) {
    bool hit = ok && reg.find(key) != nullptr;
    alts.push_back(Alt{who, ok, std::move(key), hit});
}

// A key spelled from a subtree that still mentions a template
// parameter (`initializer_list<E>`, `reverse_iterator<Iter1>`) can
// never be in the registry — it is a lookup from inside an
// uninstantiated body, not a drift. This filter is what separates a
// quiet healthy run from 15 blocks of noise on a two-line
// `std::vector` program.
bool subtree_is_dependent(const Node& n) {
    if (n.is_dependent) return true;
    for (const NodePtr& c : n.children) {
        if (c && subtree_is_dependent(*c)) return true;
    }
    return false;
}

void emit(const InstanceRegistry& reg, const Frame& frame,
          const std::string& asked) {
    const bool all = mode() == Mode::All;
    // A head nobody instantiated is an ordinary "not materialised
    // yet", not a spelling disagreement.
    const std::vector<KeyId>& siblings = reg.keys().same_head(asked);
    if (siblings.empty()) return;
    if (!all && frame.node && subtree_is_dependent(*frame.node)) return;

    g_reporting = true;
    std::vector<Alt> alts;
    // The frame's own table names the target the keys are spelled for
    // (#2300 T2: there is no process-wide one); a frame without a node
    // has nothing to re-spell.
    if (frame.node && frame.st) {
        const target::TargetInfo& ti = frame.st->target_info();
        std::string t;
        // The engine — the REGISTRY KEY contract (peel any alias),
        // with and without the CB-212 alias-reduce hook that the
        // registration path itself uses.
        t.clear();
        add_alt(alts, reg, "engine spell", canonical::spell(*frame.node, t, ti), t);
        // The SCOPE-WALK contract at both `allow_ns_prefix` values —
        // the axis #989, #1040 and #1043 each drifted on — plus its
        // defaults-completing retry (#731).
        t.clear();
        add_alt(alts, reg, "scope-walk ns=0",
                spell_scope_walk(*frame.node, false, t, ti), t);
        t.clear();
        add_alt(alts, reg, "scope-walk ns=1",
                spell_scope_walk(*frame.node, true, t, ti), t);
        t.clear();
        add_alt(alts, reg, "scope-walk fill-defaults",
                spell_receiver_key_fill_defaults(*frame.node, t, ti), t);
        // The AS-REGISTERED contract (#405): no alias peeling at all.
        t.clear();
        add_alt(alts, reg, "as-registered",
                spell_as_registered(*frame.node, false, t, ti), t);
        t.clear();
        add_alt(alts, reg, "as-registered strip",
                spell_as_registered(*frame.node, true, t, ti), t);
    }
    g_reporting = false;

    bool any_spelled = false, drift = false;
    for (const Alt& a : alts) {
        any_spelled |= a.ok;
        drift |= a.hit;
    }
    // Nothing spelled: the node is unspellable by EVERY contract (an
    // `<expr>` arg, a function type), so there is no speller to name
    // and `asked` is whatever partial text the caller kept. Not a
    // drift report; `=all` still shows it.
    if (!all && frame.node && !any_spelled) return;
    if (!g_seen.insert(asked).second) return;

    std::string_view head = KeyInterner::head_of(asked);
    std::fprintf(stderr, "[key-miss] head=%.*s asked=%s (by %s)\n",
                 (int)head.size(), head.data(), asked.c_str(), frame.speller);
    if (!frame.node) {
        std::fprintf(stderr, "  (no node in scope — registered keys only)\n");
    }
    for (const Alt& a : alts) {
        if (!a.ok) {
            std::fprintf(stderr, "  %-28s (cannot spell)\n", a.who);
        } else {
            std::fprintf(stderr, "  %-28s %s  %s\n", a.who, a.key.c_str(),
                         a.hit ? "HIT" : "miss");
        }
    }
    std::size_t shown = 0;
    for (KeyId id : siblings) {
        if (shown++ == 8) {
            std::fprintf(stderr, "  ... %zu more registered\n",
                         siblings.size() - 8);
            break;
        }
        std::string_view k = reg.keys().str(id);
        std::fprintf(stderr, "  registered[%u] %.*s\n",
                     static_cast<std::uint32_t>(id), (int)k.size(), k.data());
    }
    if (drift) {
        std::fprintf(stderr, "  >>> DRIFT: another speller hits this key\n");
    }
}

}  // namespace

bool enabled() { return mode() != Mode::Off; }

Context::Context(const Node* node, SymbolTable* st, const char* speller) {
    if (!enabled()) return;
    active_ = true;
    g_frames.push_back(Frame{node, st, speller, nullptr, false, {}});
}

Context::~Context() {
    if (!active_ || g_frames.empty()) return;
    Frame frame = std::move(g_frames.back());
    g_frames.pop_back();
    // The ladder found its instance under some spelling: no drift to
    // report, however many intermediate spellings missed.
    if (frame.resolved || frame.asked.empty() || !frame.registry) return;
    for (const std::string& asked : frame.asked) emit(*frame.registry, frame, asked);
}

void note_hit() {
    // A probe hit from inside the explainer's own re-spelling must not mark
    // the enclosing Context resolved (review nit 1 on A7).
    if (g_reporting) return;
    if (!g_frames.empty()) g_frames.back().resolved = true;
}

void note_unspellable(std::string_view partial, const char* where) {
    if (!enabled()) return;
    std::fprintf(stderr, "[key-miss] scope-walk cannot spell (%s): `%.*s…`\n",
                 where, static_cast<int>(partial.size()), partial.data());
}

void report_miss(const InstanceRegistry& reg, std::string_view asked) {
    if (g_reporting || asked.empty()) return;
    if (g_frames.empty()) {
        // A lookup site with no Context: nothing to re-spell, and the
        // vast majority of these are `materialize_one` asking "is this
        // instantiated yet?". Only `=all` wants them.
        if (mode() == Mode::All) {
            Frame bare;
            bare.speller = "unattributed";
            emit(reg, bare, std::string(asked));
        }
        return;
    }
    Frame& frame = g_frames.back();
    frame.registry = &reg;
    std::string s(asked);
    for (const std::string& prev : frame.asked) {
        if (prev == s) return;
    }
    frame.asked.push_back(std::move(s));
}

}  // namespace keydbg
