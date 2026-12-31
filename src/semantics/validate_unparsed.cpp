#include "semantics/validate_unparsed.h"

#include "diagnostics/diagnostics.h"
#include "parser/ast.h"

#include <cstddef>
#include <cstdint>

namespace {

bool is_keyword(const Node& n, KeywordId k) { return n.kind == NodeKind::TokenKw && n.keyword_id == k; }

// A token, a name, a type, a group or an expression: no declaration.
bool is_remainder(const Node& n) {
    switch (n.kind) {
    case NodeKind::TokenPunct: return n.punct_id != PunctuatorId::Semicolon;
    case NodeKind::TokenKw: case NodeKind::TokenId: case NodeKind::TokenIntLit: case NodeKind::TokenFloatLit:
    case NodeKind::TokenStringLit: case NodeKind::TokenCharLit: case NodeKind::BuiltinType: case NodeKind::NameRef:
    case NodeKind::OperatorName: case NodeKind::IntegerLit: case NodeKind::StringLit: case NodeKind::ParenGroup:
    case NodeKind::BracketGroup: case NodeKind::Block: case NodeKind::PointerType: case NodeKind::MemberPointerType:
    case NodeKind::ReferenceType: case NodeKind::ArrayType: case NodeKind::QualifiedType: case NodeKind::ParenExpr:
    case NodeKind::UnaryOp: case NodeKind::BinaryOp: case NodeKind::QualifiedName: case NodeKind::TemplateId:
    case NodeKind::DecltypeExpr: case NodeKind::CallExpr: case NodeKind::TemplateParamList: case NodeKind::InitList:
    case NodeKind::MemInitList: case NodeKind::ParamList: case NodeKind::ArgList: return true;
    default: return false;
    }
}

// Words in front of a whole declaration: `inline` before a destructor, `const static int n = 1;`, `typename` before
// `Tr<T>::R operator*()`, `extern "C"` before a type, `template <…>` before an enumeration, `__thread`.  Only they are lost.
bool stands_before_a_declaration(const Node& n) {
    switch (n.kind) {
    case NodeKind::TokenKw:
        return n.keyword_id != KeywordId::Class && n.keyword_id != KeywordId::Struct && n.keyword_id != KeywordId::Union
            && n.keyword_id != KeywordId::Enum && n.keyword_id != KeywordId::Namespace && n.keyword_id != KeywordId::Typedef
            && n.keyword_id != KeywordId::Using && n.keyword_id != KeywordId::Operator;
    case NodeKind::NameRef: return n.text.substr(0, 2) == "__";
    case NodeKind::StringLit: case NodeKind::ParenExpr: case NodeKind::TemplateParamList: return true;
    default: return false;
    }
}

// `template struct O<int>::In;`, `template <> struct O<int>::In;`, `template <class T> friend struct O<T>::In;`: the name of
// a member class, which its template has declared.  Nothing is lost with it.
bool names_a_member_class(const Node& parent, std::size_t i) {
    const auto next = [&]() -> const Node* {
        while (i < parent.children.size() && !parent.children[i]) ++i;
        return i < parent.children.size() ? parent.children[i++].get() : nullptr;
    };
    const Node* n = next();
    while (n && (n->kind == NodeKind::TemplateParamList || is_keyword(*n, KeywordId::Template) || is_keyword(*n, KeywordId::Extern)
                 || is_keyword(*n, KeywordId::Friend))) n = next();
    if (!n || !(is_keyword(*n, KeywordId::Class) || is_keyword(*n, KeywordId::Struct) || is_keyword(*n, KeywordId::Union))) return false;
    n = next();
    if (!n || n->kind != NodeKind::QualifiedName) return false;
    n = next();
    return n && n->kind == NodeKind::TokenPunct && n->punct_id == PunctuatorId::Semicolon;
}

// `template O<int>::O(int);`, `template <> P::P(char, int);`, `extern template O<int>::operator int() const;`: a member function
// without a type in front.  Its class has declared it, and a definition is a declaration of its own.
bool names_a_member_function(const Node& parent, std::size_t i) {
    const auto next = [&]() -> const Node* {
        while (i < parent.children.size() && !parent.children[i]) ++i;
        return i < parent.children.size() ? parent.children[i++].get() : nullptr;
    };
    const auto is_punct = [](const Node* n, PunctuatorId p) { return n && n->kind == NodeKind::TokenPunct && n->punct_id == p; };
    const Node* n = next();
    if (n && is_keyword(*n, KeywordId::Extern)) n = next();
    if (!n || !(is_keyword(*n, KeywordId::Template) || (n->kind == NodeKind::TemplateParamList && n->children.empty()))) return false;
    n = next();
    while (n && n->kind == NodeKind::TemplateParamList) n = next();   // `template <> template <> O<int>::operator long() const;`
    const Node* const name = n && n->kind == NodeKind::CallExpr && !n->children.empty() ? n->children[0].get() : n;
    if (!name || (name->kind != NodeKind::QualifiedName && name->kind != NodeKind::TemplateId)) return false;
    bool a_list = n->kind == NodeKind::CallExpr, of_it = name->kind == NodeKind::QualifiedName;
    for (n = next(); n && !is_punct(n, PunctuatorId::Semicolon); n = next()) {
        const bool list = n->kind == NodeKind::ParenGroup || n->kind == NodeKind::ParamList;
        const bool of_the_name = !a_list && (n->kind == NodeKind::NameRef || is_punct(n, PunctuatorId::ScopeResolution) || is_punct(n, PunctuatorId::Tilde));
        const bool behind_the_list = a_list && (is_keyword(*n, KeywordId::Const) || is_keyword(*n, KeywordId::Volatile) || is_keyword(*n, KeywordId::Noexcept)
            || is_punct(n, PunctuatorId::Amp) || is_punct(n, PunctuatorId::LogicalAnd) || n->kind == NodeKind::NoexceptExpr || n->kind == NodeKind::BoolLit);   // `noexcept(false)` is folded
        if (!list && !of_the_name && !behind_the_list) return false;
        a_list = a_list || list;
        of_it = of_it || is_punct(n, PunctuatorId::ScopeResolution);
    }
    return n && a_list && of_it;
}

void read(Diagnostics& diag, const Node& n) {
    const bool declarations = n.kind == NodeKind::Root || n.kind == NodeKind::NamespaceBody || n.kind == NodeKind::ClassBody;
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        const Node* const first = n.children[i].get();
        if (!first) continue;
        if (!declarations || !is_remainder(*first)) {
            read(diag, *first);
            continue;
        }
        if (is_keyword(*first, KeywordId::Consteval) && i + 1 < n.children.size() && n.children[i + 1]
            && n.children[i + 1]->kind == NodeKind::Block) {   // `consteval { … }` is run where the reflections are read
            ++i;
            continue;
        }
        const bool a_member = names_a_member_class(n, i) || names_a_member_function(n, i);
        bool only_words = true, a_declaration_follows = false, an_asm_label = false;   // `int f() asm("name");`
        for (; i < n.children.size(); ++i) {
            const Node* const c = n.children[i].get();
            if (!c) continue;
            if (c->kind == NodeKind::TokenPunct && c->punct_id == PunctuatorId::Semicolon) break;
            if (!is_remainder(*c)) {
                a_declaration_follows = true;
                --i;
                break;
            }
            only_words = only_words && stands_before_a_declaration(*c);
            an_asm_label = an_asm_label || is_keyword(*c, KeywordId::Asm);
        }
        if ((a_declaration_follows && only_words) || an_asm_label || a_member || is_keyword(*first, KeywordId::Friend)) continue;
        DiagnosticLocation at;
        at.line = static_cast<std::uint32_t>(first->start_loc.line);
        at.column = static_cast<std::uint32_t>(first->start_loc.column);
        at.tu_index = first->tu_index;
        diag.error(at, "this is no declaration, or one that is not supported");
    }
}

}  // namespace

void validate_unparsed(Diagnostics& diag, const Node& root) { read(diag, root); }
