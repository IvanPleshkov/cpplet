#pragma once

// ONE predicate for "can a reference of type `param_ref` bind an argument
// of type `arg_type`, and how?" — [dcl.init.ref]/5 over AST type nodes.
//
// Before this header the question was answered inline by the reference
// arm of overload_conversions.cpp's `conversion_rank`, as a set of guards and rank
// penalties whose meaning was only visible from the numbers they
// returned (a forbidden binding read as `inner + 100`, a temporary
// binding and a direct one were indistinguishable). The arm now asks
// `ref_binding` and maps its verdict onto the rank ladder; a later
// consumer that needs the same answer (the IR ctor picker, the
// unviable-call diagnostics) calls this instead of re-deriving it.
//
// The verdict is the semantic answer; `rank` is what the overload
// ranker charges for it:
//   Direct        [dcl.init.ref]/5.1, /5.3.1 — the reference binds the
//                 argument (or its materialised prvalue) itself.
//                 `rank` = the referent conversion's rank.
//   ViaTemporary  /5.4.1-/5.4.2 — a temporary of the referent type is
//                 copy-initialised from the argument and the reference
//                 binds it. `rank` = the referent conversion's rank.
//   NotViable     ill-formed binding: the ranker rejects the candidate
//                 (kRankIncompat; `hard` is always set). Until refbind
//                 S3 the `[soft]` reasons below still paid a finite
//                 penalty (`kSubRefBindInvalid` in overload_internal.h) and the
//                 candidate stayed in the set.
//   Unknown       not decidable on these inputs (`reason` says why);
//                 `rank` is the ranker's historical answer, verbatim.
//
// ONE-SIDED like `classify_reference_binding`, which supplies the
// reference-related / reference-compatible test ([dcl.init.ref]/4): a
// class referent at the top (derived → base, a conversion function or
// converting constructor) is not read structurally, so its relation is
// inferred from the referent conversion's rank band only where that
// band admits one reading (identity modulo cv; a user-defined
// conversion, which only an UNRELATED pair needs) and is `Unknown`
// otherwise.
//
// Census: `CPPLET_DBG_REFBIND=1` prints the per-verdict / per-reason
// counts of every query at teardown (stderr); any other value names a
// file the one-line summary is APPENDED to, so a whole suite can be
// tallied without touching its goldens.

struct Node;
struct Scope;
class SymbolTable;

namespace refbind {

// The argument expression's value category, as far as the caller can
// PROVE it. Every `conversion_rank` caller states it (refbind S2): the
// ranking entry points through overload_conversions.cpp's `arg_category` (`LValue`
// by the lvalue shape rule, `XValue` / `PRValue` only on a proof — a
// literal, a call or cast to `T&&` or to a non-reference, a temporary
// `P{}`, a built-in `&x`), the `is_convertible` reader from `From`, a
// conversion function's result from its return type; a caller ranking a
// bare TYPE passes `Unknown`. The predicate answers
// `Unknown(UnknownCategory)` wherever an lvalue and an rvalue reading
// would disagree and the category is `Unknown`.
enum class Category { LValue, XValue, PRValue, Unknown };

enum class Verdict { Direct, ViaTemporary, NotViable, Unknown };

enum class Reason {
    None,
    // ---- Direct ----------------------------------------------------
    Compatible,            // reference-compatible, category fits (/5.1, /5.3.1)
    // ---- ViaTemporary ----------------------------------------------
    TempUnrelated,         // not reference-related (/5.4.1-2)
    TempRelatedNotCompat,  // similar types, no qualification conversion
    TempUserConversion,    // class pair joined by a user-defined conversion
    // ---- NotViable -------------------------------------------------
    CvDrop,                // related, referent less cv-qualified (/5.4.4, /5.1)
    NonConstLrefNeedsTemp, // a temporary to `T&` / `volatile T&` (/5.2)
    VolatileLrefFromRvalue,// an rvalue to `[const] volatile T&` (/5.2)
    RelatedLvalueToRref,   // related lvalue to `T&&` (/5.4.4)
    LvalueToRref,          // compatible lvalue to `T&&` (/5.4.4)     [soft]
    ConvertedLvalueToRref, // what a conversion function returns, to `T&&` (/5.4.1)
                           //   — the same class, or (S3) a base of it
    RvalueToNonConstLref,  // proven rvalue to a non-const `T&` (/5.2) [soft]
    ArrayExtent,           // two known, different array extents
    IncompatibleReferent,  // no conversion from the argument to the referent
    // ---- Unknown ---------------------------------------------------
    DependentReferent,     // the referent is still dependent / unresolved
    AliasTemplate,         // an alias-template id: cv lives in its target
    AliasedReferent,       // a refusal the referent's alias spelling could
                           // overturn: it may name a reference (collapse,
                           // [dcl.ref]/6) or hide its own `const`
    OpaqueReferent,        // no referent conversion, and the referent is a
                           // concrete shape the reject does not read (a
                           // pointer, a specialisation): penalty, not reject
    UnknownCategory,       // the answer differs for an lvalue and an rvalue
    ClassConversionNotModelled, // class referent, relation not read
    CvNotCompared,         // S6 review — the argument is more cv-qualified
                           // than the referent, but the referents are not
                           // concrete enough for the [dcl.init.ref]/5 cv
                           // guard to read: a reference-RELATED binding
                           // (Direct, or a related temporary) cannot be
                           // asserted
    Count_
};

struct Result {
    Verdict verdict = Verdict::Unknown;
    Reason reason = Reason::None;
    int rank = -1;
    bool hard = false;   // NotViable only: rejected outright
};

// `arg_type` is the argument's type node as the ranker sees it (cv
// still on it, possibly wrapped in one ReferenceType); `arg_cv` its
// top-level cv bits (1 const, 2 volatile — overload_internal.h's kCv*);
// `param_ref` a ReferenceType node (`punct_id` Amp / LogicalAnd — an
// unstamped one reads as `&`, as lower_type.cpp does). `scope` is the
// call site's scope, `param_scope` the candidate's; `allow_udc` is
// forwarded to the referent conversion.
Result ref_binding(const Node& arg_type, unsigned arg_cv, Category category,
                   const Node& param_ref, SymbolTable& st,
                   const Scope* scope, const Scope* param_scope,
                   bool allow_udc);

const char* verdict_name(Verdict v);
const char* reason_name(Reason r);

}  // namespace refbind
