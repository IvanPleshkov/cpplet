#include "parser/ast.h"
#include "parser/literal_value.h"

#include "semantics/declaration.h"
#include "text_format.h"

#include <ostream>
#include <stdexcept>
#include <variant>

// CB-215: monotonic per-process Node identity counter.
// Compilation is single-threaded so a plain counter is sufficient. If
// the compiler ever goes multi-threaded, swap to `std::atomic`.
std::uint64_t node_next_serial() {
    static std::uint64_t counter = 0;
    return ++counter;
}

namespace {
std::uint64_t g_nodes_alive = 0;
std::uint64_t g_named_node_epoch = 0;   // #3296
}
NodeLiveTicket::NodeLiveTicket() noexcept { ++g_nodes_alive; }
NodeLiveTicket::NodeLiveTicket(const NodeLiveTicket&) noexcept { ++g_nodes_alive; }
NodeLiveTicket::NodeLiveTicket(NodeLiveTicket&& from) noexcept {
    ++g_nodes_alive;
    from.edited();
}
NodeLiveTicket& NodeLiveTicket::operator=(const NodeLiveTicket&) noexcept {
    edited();
    return *this;
}
NodeLiveTicket& NodeLiveTicket::operator=(NodeLiveTicket&& from) noexcept {
    edited();
    from.edited();
    return *this;
}
NodeLiveTicket::~NodeLiveTicket() {
    --g_nodes_alive;
    edited();
}
void NodeLiveTicket::edited() const noexcept {
    if (named_) ++g_named_node_epoch;
}
std::uint64_t nodes_alive() { return g_nodes_alive; }

namespace {
NodeKeeper* g_node_keeper = nullptr;
// The node has left the tree, as if it were deleted: what a cache read of it is stale.
void left_the_tree(const Node& n) {
    n.live_ticket_.edited();
    for (const NodePtr& c : n.children) if (c) left_the_tree(*c);
}
}
void NodeLink::tie() const noexcept {
    if (node_ && node_->named.count != 255) ++node_->named.count;
}
// After the run its nodes are gone, and a link that a cache of the process still holds must not touch one.
void NodeLink::untie() const noexcept {
    if (node_ && g_node_keeper && node_->named.count != 255) --node_->named.count;
}
NodeKeeper::NodeKeeper() noexcept : outer_(g_node_keeper) { g_node_keeper = this; }
NodeKeeper::~NodeKeeper() {
    g_node_keeper = nullptr;
    for (Node* n : kept_) delete n;
    g_node_keeper = outer_;
}
bool NodeKeeper::take(Node* n) {
    if (!g_node_keeper) return false;
    left_the_tree(*n);
    g_node_keeper->kept_.push_back(n);
    return true;
}
std::uint64_t named_node_epoch() { return g_named_node_epoch; }
void bump_named_node_epoch() { ++g_named_node_epoch; }

// #682: TU document order. Pre-order so that a node's number is
// smaller than every number in its subtree, and every node of an
// earlier sibling's subtree is smaller than the later sibling's.
// Iterative to keep deeply nested inputs (#298) off the native stack.
void stamp_tu_order(Node& root) {
    std::uint32_t next = 1;
    std::vector<Node*> stack{&root};
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        n->tu_order = next++;
        for (std::size_t i = n->children.size(); i-- > 0;) {
            if (n->children[i]) stack.push_back(n->children[i].get());
        }
    }
}

bool is_one_declaration(const Node& a, const Node& b) {
    if (a.start_loc.offset != b.start_loc.offset || a.start_loc.line != b.start_loc.line
        || a.start_loc.column != b.start_loc.column) return false;
    // The orders of two TUs, of a node that a pass has made and of a template and its function say nothing.
    return !a.tu_order || !b.tu_order || a.tu_index != b.tu_index || a.tu_order == b.tu_order
        || (a.kind == NodeKind::TemplateDecl) != (b.kind == NodeKind::TemplateDecl);
}

// #798: TU identity. Iterative for the same reason `stamp_tu_order` is.
void stamp_tu_index(Node& root, std::uint32_t index) {
    std::vector<Node*> stack{&root};
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        n->tu_index = index;
        for (std::size_t i = n->children.size(); i-- > 0;) {
            if (n->children[i]) stack.push_back(n->children[i].get());
        }
    }
}

std::uint8_t ChildList::kind_byte(const Node* n) {
    if (!n) return 0xFF;
    const auto k = static_cast<std::size_t>(n->kind);
    // 0xFF is the tombstone; any kind at or above `kNodeKindSlots`
    // would collide with it and read as a dead slot (#1064 — the
    // bound used to be a bare 128 and `Ambiguous` sat exactly there,
    // so the last enumerator was invisible to every rule).
    return k < kNodeKindSlots ? static_cast<std::uint8_t>(k) : 0xFF;
}

std::uint8_t ChildList::sub_byte(const Node* n) {
    if (!n) return 0xFF;
    if (n->kind == NodeKind::TokenPunct) {
        const auto p = static_cast<std::size_t>(n->punct_id);
        return p < 128 ? static_cast<std::uint8_t>(p) : 0xFF;
    }
    if (n->kind == NodeKind::TokenKw) {
        const auto kw = static_cast<std::size_t>(n->keyword_id);
        return kw < 128 ? static_cast<std::uint8_t>(kw) : 0xFF;
    }
    return 0xFF;
}

std::string_view node_kind_name(NodeKind kind) {
    switch (kind) {
        case NodeKind::TokenKw:        return "TokenKw";
        case NodeKind::TokenId:        return "TokenId";
        case NodeKind::TokenIntLit:    return "TokenIntLit";
        case NodeKind::TokenFloatLit:  return "TokenFloatLit";
        case NodeKind::TokenStringLit: return "TokenStringLit";
        case NodeKind::TokenCharLit:   return "TokenCharLit";
        case NodeKind::TokenPunct:     return "TokenPunct";
        case NodeKind::TokenEof:       return "TokenEof";
        case NodeKind::BuiltinType:    return "BuiltinType";
        case NodeKind::NameRef:        return "NameRef";
        case NodeKind::OperatorName:   return "OperatorName";
        case NodeKind::IntegerLit:     return "IntegerLit";
        case NodeKind::StringLit:      return "StringLit";
        case NodeKind::CharLit:        return "CharLit";
        case NodeKind::BoolLit:        return "BoolLit";
        case NodeKind::NullPtrLit:     return "NullPtrLit";
        case NodeKind::FloatLit:       return "FloatLit";
        case NodeKind::ParenGroup:   return "ParenGroup";
        case NodeKind::BracketGroup: return "BracketGroup";
        case NodeKind::Block:        return "Block";
        case NodeKind::ClassBody:    return "ClassBody";
        case NodeKind::PointerType:  return "PointerType";
        case NodeKind::MemberPointerType: return "MemberPointerType";
        case NodeKind::ReferenceType: return "ReferenceType";
        case NodeKind::QualifiedType: return "QualifiedType";
        case NodeKind::ParenExpr:    return "ParenExpr";
        case NodeKind::CastExpr:     return "CastExpr";
        case NodeKind::UnaryOp:      return "UnaryOp";
        case NodeKind::PostfixUnaryOp: return "PostfixUnaryOp";
        case NodeKind::MemberAccess: return "MemberAccess";
        case NodeKind::ThisExpr:     return "ThisExpr";
        case NodeKind::ParamDecl:    return "ParamDecl";
        case NodeKind::ParamList:    return "ParamList";
        case NodeKind::VariadicEllipsis: return "VariadicEllipsis";
        case NodeKind::PackExpansion: return "PackExpansion";
        case NodeKind::SizeofPack:    return "SizeofPack";
        case NodeKind::PackIndex:     return "PackIndex";
        case NodeKind::FoldExpr:      return "FoldExpr";
        case NodeKind::ArgList:      return "ArgList";
        case NodeKind::QualifiedName: return "QualifiedName";
        case NodeKind::BinaryOp:     return "BinaryOp";
        case NodeKind::TernaryExpr:  return "TernaryExpr";
        case NodeKind::SizeofExpr:   return "SizeofExpr";
        case NodeKind::SizeofType:   return "SizeofType";
        case NodeKind::ReflectionExpr: return "ReflectionExpr";
        case NodeKind::SpliceExpr:   return "SpliceExpr";
        case NodeKind::DecltypeExpr: return "DecltypeExpr";
        case NodeKind::SubscriptExpr: return "SubscriptExpr";
        case NodeKind::CallExpr:     return "CallExpr";
        case NodeKind::FunctionType: return "FunctionType";
        case NodeKind::CoAwaitExpr:  return "CoAwaitExpr";
        case NodeKind::CoYieldExpr:  return "CoYieldExpr";
        case NodeKind::CoReturnStmt: return "CoReturnStmt";
        case NodeKind::NoexceptExpr: return "NoexceptExpr";
        case NodeKind::TypeidExpr:   return "TypeidExpr";
        case NodeKind::ConstrainedAutoType: return "ConstrainedAutoType";
        case NodeKind::LambdaExpr:   return "LambdaExpr";
        case NodeKind::CaptureList:  return "CaptureList";
        case NodeKind::Capture:      return "Capture";
        case NodeKind::IfStmt:       return "IfStmt";
        case NodeKind::WhileStmt:    return "WhileStmt";
        case NodeKind::ForStmt:      return "ForStmt";
        case NodeKind::DoStmt:       return "DoStmt";
        case NodeKind::SwitchStmt:   return "SwitchStmt";
        case NodeKind::CaseLabel:    return "CaseLabel";
        case NodeKind::DefaultLabel: return "DefaultLabel";
        case NodeKind::BreakStmt:    return "BreakStmt";
        case NodeKind::ContinueStmt: return "ContinueStmt";
        case NodeKind::GotoStmt:     return "GotoStmt";
        case NodeKind::LabelStmt:    return "LabelStmt";
        case NodeKind::AsmStmt:      return "AsmStmt";
        case NodeKind::ReturnStmt:   return "ReturnStmt";
        case NodeKind::ExprStmt:     return "ExprStmt";
        case NodeKind::VarDecl:      return "VarDecl";
        case NodeKind::FieldDecl:    return "FieldDecl";
        case NodeKind::BitFieldDecl: return "BitFieldDecl";
        case NodeKind::StructuredBindingDecl: return "StructuredBindingDecl";
        case NodeKind::ClassDecl:    return "ClassDecl";
        case NodeKind::AccessSpec:   return "AccessSpec";
        case NodeKind::BaseSpec:     return "BaseSpec";
        case NodeKind::BaseSpecList: return "BaseSpecList";
        case NodeKind::FuncDef:      return "FuncDef";
        case NodeKind::FuncDecl:     return "FuncDecl";
        case NodeKind::DeclModifierList: return "DeclModifierList";
        case NodeKind::CtorDecl:     return "CtorDecl";
        case NodeKind::CtorDef:      return "CtorDef";
        case NodeKind::MemInitList:  return "MemInitList";
        case NodeKind::MemInit:      return "MemInit";
        case NodeKind::DtorDecl:     return "DtorDecl";
        case NodeKind::DtorDef:      return "DtorDef";
        case NodeKind::OutOfLineDtorDef: return "OutOfLineDtorDef";
        case NodeKind::ArrayType:    return "ArrayType";
        case NodeKind::InitList:     return "InitList";
        case NodeKind::DesignatedInit: return "DesignatedInit";
        case NodeKind::AttributeList: return "AttributeList";
        case NodeKind::EmptyStmt:    return "EmptyStmt";
        case NodeKind::RangeForStmt: return "RangeForStmt";
        case NodeKind::TemplateForStmt: return "TemplateForStmt";
        case NodeKind::NamespaceDecl: return "NamespaceDecl";
        case NodeKind::NamespaceBody: return "NamespaceBody";
        case NodeKind::TypedefDecl:  return "TypedefDecl";
        case NodeKind::UsingAliasDecl: return "UsingAliasDecl";
        case NodeKind::UsingDirective: return "UsingDirective";
        case NodeKind::UsingDecl: return "UsingDecl";
        case NodeKind::ConceptDecl:    return "ConceptDecl";
        case NodeKind::RequiresExpr:   return "RequiresExpr";
        case NodeKind::NoexceptSpec: return "NoexceptSpec";
        case NodeKind::RequiresClause: return "RequiresClause";
        case NodeKind::TryStmt:        return "TryStmt";
        case NodeKind::CatchClause:    return "CatchClause";
        case NodeKind::ThrowExpr:      return "ThrowExpr";
        case NodeKind::EnumDecl:     return "EnumDecl";
        case NodeKind::Enumerator:   return "Enumerator";
        case NodeKind::DeductionGuide: return "DeductionGuide";
        case NodeKind::TemplateDecl: return "TemplateDecl";
        case NodeKind::TemplateParamList: return "TemplateParamList";
        case NodeKind::TemplateTypeParam: return "TemplateTypeParam";
        case NodeKind::TemplateNonTypeParam: return "TemplateNonTypeParam";
        case NodeKind::TemplateTemplateParam: return "TemplateTemplateParam";
        case NodeKind::NewExpr:     return "NewExpr";
        case NodeKind::DeleteExpr:  return "DeleteExpr";
        case NodeKind::CommaExpr:   return "CommaExpr";
        case NodeKind::StaticAssertDecl: return "StaticAssertDecl";
        case NodeKind::ContractAssertStmt: return "ContractAssertStmt";
        case NodeKind::ContractClause: return "ContractClause";
        case NodeKind::TemplateId:   return "TemplateId";
        case NodeKind::TemplateArgList: return "TemplateArgList";
        case NodeKind::NamedCast:    return "NamedCast";
        case NodeKind::Root:        return "Root";
        case NodeKind::Ambiguous:   return "Ambiguous";
    }
    return "?";
}

// #472 — the one payload copy shared by all four copy sites. See the
// field x site census in ast.h.
void copy_node_payload(Node& dst, const Node& src, CopyResolvedDecl rd) {
    // Slices to the payload base on purpose: this is `NodePayload`'s
    // implicit copy-assignment, so it covers every payload field that
    // exists now or is added later, without a hand-maintained list.
    // `serial` / `children` / the driver marks live in `Node` and are
    // therefore untouchable from here by construction ([E2]-[E5]).
    static_cast<NodePayload&>(dst) = static_cast<const NodePayload&>(src);
    // [E1] Site 2 (`substitute.cpp`'s `walk`) re-resolves at instance
    // scope instead; it clears the pin here and then applies its own
    // DeclKind policy.
    if (rd == CopyResolvedDecl::No) {
        dst.resolved_decl = nullptr;
        dst.rewritten_zero_cmp = nullptr;   // pairs with resolved_decl
    }
}

NodePtr deep_copy(const Node& node) {
    auto out = std::make_unique<Node>();
    // C++ [temp.dep.candidate] / [temp.res]: non-dependent names in a
    // template are looked up at template definition time (phase-1) and
    // that binding is stable across instantiation. `CopyResolvedDecl::
    // Yes` preserves the captured Declaration* so substituted clones
    // inherit the phase-1 binding instead of re-resolving in the
    // (potentially different) instance scope.
    copy_node_payload(*out, node, CopyResolvedDecl::Yes);
    out->children.reserve(node.children.size());
    for (const auto& c : node.children) {
        // CB-212 / null-safety: some parser-recovery and
        // tombstone-aware AST mutations leave nullptr slots in
        // `children` (e.g. consumed-but-not-replaced spike-rule
        // children, post-fuse param-list gaps). Existing walkers in
        // semantics/ skip-on-null defensively; `deep_copy` must do
        // the same. Without this guard, any path that calls
        // `deep_copy` on a tree with tombstones (the
        // alias-template reducer is one such fresh entry point)
        // crashes with EXC_BAD_ACCESS at `*c`.
        if (!c) {
            out->children.push_back(nullptr);
            continue;
        }
        out->children.push_back(deep_copy(*c));
    }
    return out;
}

NodePtr wrap_token_as_node(const Token& token) {
    auto node = std::make_unique<Node>();
    node->start_loc = token.location;
    node->end_loc = token.location;  // no per-token end yet; aggregate later
    switch (token.kind) {
        case TokenKind::Keyword:
            node->kind = NodeKind::TokenKw;
            node->keyword_id = std::get<KeywordId>(token.payload);
            break;
        case TokenKind::Identifier:
            node->kind = NodeKind::TokenId;
            node->text = std::get<std::string_view>(token.payload);
            // GNU's `__alignof__(double)` is the alignment the target prefers, `alignof(double)` that of a member:
            // in the tree an `alignof` with this text.
            if (node->text == "__alignof__" || node->text == "__alignof") {
                node->kind = NodeKind::TokenKw;
                node->keyword_id = KeywordId::Alignof;
                node->text = "__alignof__";
            }
            // GNU's `__real__ x` stands where `~x` can: that operator with the function to call for a text.
            if (node->text == "__real__" || node->text == "__real" || node->text == "__imag__" || node->text == "__imag") {
                node->kind = NodeKind::TokenPunct;
                node->punct_id = PunctuatorId::Tilde;
                node->text = node->text[2] == 'r' ? "__cpplet_real" : "__cpplet_imag";
            }
            break;
        case TokenKind::IntegerLiteral: {
            node->kind = NodeKind::TokenIntLit;
            const auto& iv = std::get<IntegerValue>(token.payload);
            node->int_value = static_cast<std::int64_t>(iv.magnitude);
            node->ud_suffix = iv.ud_suffix;
            node->literal_magnitude_overflow = iv.magnitude_overflow;
            if (iv.ud_spelling_begin)
                node->text = std::string_view(iv.ud_spelling_begin,
                    static_cast<std::size_t>(iv.ud_suffix.data() - iv.ud_spelling_begin));
            // Carry the lexer's sign / width over to the AST node
            // so the picker and tree-interp can recover the
            // literal's static type. `0x80000000u` must round-trip
            // as `unsigned int` (otherwise template deduction
            // picks `int`, shifts go signed, `rotl(0x80000000u, 1)`
            // returns 2 instead of 1).
            std::uint8_t mods = 0;
            std::uint8_t form = 0;
            if (iv.is_unsigned) mods |= kTypeModUnsigned;
            switch (iv.width) {
                case IntegerValue::Width::Long:
                    mods |= kTypeModLong; break;
                case IntegerValue::Width::LongLong:
                    mods |= kTypeModLongLong; break;
                case IntegerValue::Width::SizeT:
                    // `z` / `Z` suffix: the `std::size_t` family, a
                    // TARGET fact — carried as a flag, typed by
                    // `semantics::integer_literal_kind_of` (T2, #2300).
                    form |= kIntLitSizeSuffix; break;
                default: break;
            }
            if (iv.non_decimal) form |= kIntLitNonDecimal;
            node->type_modifiers = mods;
            node->int_literal_form = form;
            break;
        }
        case TokenKind::Punctuator:
            node->kind = NodeKind::TokenPunct;
            node->punct_id = std::get<PunctuatorId>(token.payload);
            break;
        case TokenKind::StringLiteral: {
            node->kind = NodeKind::TokenStringLit;
            const auto& lc = std::get<LiteralContent>(token.payload);
            node->text = lc.content;
            node->ud_suffix = lc.ud_suffix;
            // Stash the prefix as a builtin-char-type keyword so
            // downstream passes (lower_type / StringConst lowering)
            // can pick the right element width without re-parsing
            // the source. `None` ≡ char (Default Char), `L` ≡
            // wchar_t, `u8` ≡ char (UTF-8 is byte-sized), `u` ≡
            // char16_t, `U` ≡ char32_t. The narrow-encoding default
            // matches C++ where unprefixed `"…"` and `u8"…"` are
            // both byte-element arrays.
            switch (lc.prefix) {
                case LiteralPrefix::L:  node->keyword_id = KeywordId::WCharT;  break;
                case LiteralPrefix::u:  node->keyword_id = KeywordId::Char16T; break;
                case LiteralPrefix::U:  node->keyword_id = KeywordId::Char32T; break;
                case LiteralPrefix::u8: node->keyword_id = KeywordId::Char8T;  break;
                default:                node->keyword_id = KeywordId::Char;    break;
            }
            break;
        }
        case TokenKind::CharacterLiteral: {
            node->kind = NodeKind::TokenCharLit;
            const auto& lc = std::get<LiteralContent>(token.payload);
            node->text = lc.content;
            node->ud_suffix = lc.ud_suffix;
            switch (lc.prefix) {
                case LiteralPrefix::L:  node->keyword_id = KeywordId::WCharT;  break;
                case LiteralPrefix::u:  node->keyword_id = KeywordId::Char16T; break;
                case LiteralPrefix::U:  node->keyword_id = KeywordId::Char32T; break;
                case LiteralPrefix::u8: node->keyword_id = KeywordId::Char8T;  break;
                default:                node->keyword_id = KeywordId::Char;    break;
            }
            break;
        }
        case TokenKind::EndOfFile:
            node->kind = NodeKind::TokenEof;
            break;
        case TokenKind::FloatingLiteral: {
            node->kind = NodeKind::TokenFloatLit;
            const auto& fv = std::get<FloatingValue>(token.payload);
            node->float_value = fv.value;
            node->set_float_spelling(fv.spelling);
            node->ud_suffix = fv.ud_suffix;
            if (fv.ud_spelling_begin)
                node->text = std::string_view(fv.ud_spelling_begin,
                    static_cast<std::size_t>(fv.ud_suffix.data() - fv.ud_spelling_begin));
            // Carry the lexer-detected width into the leaf so
            // infer_type / overload resolution can distinguish
            // `3.14f` (float) from `3.14` (double) and `3.14L`
            // (long double).
            switch (fv.width) {
                case FloatingValue::Width::Float:
                    node->keyword_id = KeywordId::Float;
                    // #1834 — [lex.fcon]/1: an `f`-suffixed literal
                    // has type `float`, so its VALUE is the float
                    // nearest the spelling, so `0.1f` compares equal to
                    // `float(0.1)` and unequal to `0.1`. #2300 T5: the
                    // lexer's binary32 reading of the spelling, rounded
                    // once (not the double rounded again).
                    node->float_value = fv.single_value;
                    break;
                case FloatingValue::Width::LongDouble:
                    node->keyword_id = KeywordId::Double;
                    node->type_modifiers = kTypeModLong;
                    break;
                // #2300 T6 S4 — every suffix names its type ([lex.fcon]/1
                // table 7; the GNU `q`): they were all read as `double`.
                // An `f32`'s value is the binary32 reading (its type is
                // `float` on every description, builtin_kinds).
                case FloatingValue::Width::Float16:
                    node->keyword_id = KeywordId::Float16;
                    break;
                case FloatingValue::Width::Float32:
                    node->keyword_id = KeywordId::Float32;
                    node->float_value = fv.single_value;
                    break;
                case FloatingValue::Width::Float64:
                    node->keyword_id = KeywordId::Float64;
                    break;
                case FloatingValue::Width::Float128:
                    node->keyword_id = KeywordId::Float128;
                    break;
                case FloatingValue::Width::BFloat16:
                    node->keyword_id = KeywordId::BFloat16;
                    break;
                case FloatingValue::Width::GnuFloat128:
                    node->keyword_id = KeywordId::GnuFloat128;
                    break;
                case FloatingValue::Width::Double:
                    node->keyword_id = KeywordId::Double;
                    break;
            }
            break;
        }
        // `Invalid` reaches us only when the lexer already emitted a
        // diagnostic; keep the placeholder so the AST still builds.
        case TokenKind::Invalid:
            node->kind = NodeKind::TokenEof;
            break;
    }
    return node;
}

std::string_view keyword_spelling(KeywordId id) {
    switch (id) {
        case KeywordId::Int:    return "int";
        case KeywordId::Return: return "return";
        case KeywordId::Void:   return "void";
        case KeywordId::Bool:   return "bool";
        case KeywordId::Char:   return "char";
        case KeywordId::Float:  return "float";
        case KeywordId::Double: return "double";
        case KeywordId::Short:  return "short";
        case KeywordId::Long:   return "long";
        case KeywordId::Signed: return "signed";
        case KeywordId::Unsigned: return "unsigned";
        case KeywordId::Auto:   return "auto";
        case KeywordId::If:     return "if";
        case KeywordId::Else:   return "else";
        case KeywordId::While:  return "while";
        case KeywordId::Struct: return "struct";
        case KeywordId::Class:  return "class";
        case KeywordId::Union:  return "union";
        case KeywordId::Public: return "public";
        case KeywordId::Private: return "private";
        case KeywordId::Protected: return "protected";
        case KeywordId::Const:  return "const";
        case KeywordId::Namespace: return "namespace";
        case KeywordId::True:   return "true";
        case KeywordId::False:  return "false";
        case KeywordId::Nullptr: return "nullptr";
        case KeywordId::For:    return "for";
        case KeywordId::Do:     return "do";
        case KeywordId::Switch: return "switch";
        case KeywordId::Case:   return "case";
        case KeywordId::Default: return "default";
        case KeywordId::Break:  return "break";
        case KeywordId::Continue: return "continue";
        case KeywordId::Sizeof: return "sizeof";
        case KeywordId::Template: return "template";
        case KeywordId::Typename: return "typename";
        case KeywordId::Typedef: return "typedef";
        case KeywordId::Using:  return "using";
        case KeywordId::Enum:   return "enum";
        case KeywordId::Concept: return "concept";
        case KeywordId::Requires: return "requires";
        case KeywordId::Noexcept: return "noexcept";
        case KeywordId::Alignas: return "alignas";
        case KeywordId::Alignof: return "alignof";
        case KeywordId::Try: return "try";
        case KeywordId::Catch: return "catch";
        case KeywordId::Throw: return "throw";
        case KeywordId::Static: return "static";
        case KeywordId::Virtual: return "virtual";
        case KeywordId::Inline: return "inline";
        case KeywordId::Extern: return "extern";
        case KeywordId::Friend: return "friend";
        case KeywordId::Explicit: return "explicit";
        case KeywordId::Operator: return "operator";
        case KeywordId::New:    return "new";
        case KeywordId::Delete: return "delete";
        case KeywordId::Constexpr: return "constexpr";
        case KeywordId::Consteval: return "consteval";
        case KeywordId::Constinit: return "constinit";
        case KeywordId::Mutable: return "mutable";
        case KeywordId::StaticCast: return "static_cast";
        case KeywordId::DynamicCast: return "dynamic_cast";
        case KeywordId::ConstCast: return "const_cast";
        case KeywordId::ReinterpretCast: return "reinterpret_cast";
        case KeywordId::Volatile: return "volatile";
        case KeywordId::Goto:    return "goto";
        case KeywordId::This:    return "this";
        case KeywordId::Decltype: return "decltype";
        case KeywordId::Typeid:  return "typeid";
        case KeywordId::CoAwait: return "co_await";
        case KeywordId::CoYield: return "co_yield";
        case KeywordId::CoReturn: return "co_return";
        case KeywordId::Char8T:  return "char8_t";
        case KeywordId::Char16T: return "char16_t";
        case KeywordId::Char32T: return "char32_t";
        case KeywordId::WCharT:  return "wchar_t";
        case KeywordId::ThreadLocal: return "thread_local";
        case KeywordId::Register: return "register";
        case KeywordId::Asm:     return "asm";
        case KeywordId::Export:  return "export";
        case KeywordId::ContractAssert: return "contract_assert";
        case KeywordId::StaticAssert: return "static_assert";
        // The extended floating types: each its own spelling, because a
        // template key is spelled from it (canonical_name.cpp) — before
        // #2300 T6 S4's review they all read "<kw>", one key for six types.
        case KeywordId::Float16: return "_Float16";
        case KeywordId::Float32: return "_Float32";
        case KeywordId::Float64: return "_Float64";
        case KeywordId::Float128: return "_Float128";
        case KeywordId::BFloat16: return "__bf16";
        case KeywordId::GnuFloat128: return "__float128";
        case KeywordId::Int128: return "__int128";
        case KeywordId::Invalid: return "<kw>";
    }
    // Exhaustive above (no `default`: -Wswitch names a new keyword that
    // has no spelling); a value outside the enumeration is a bug.
    throw std::logic_error("keyword_spelling: not a KeywordId");
}

std::string_view punct_spelling(PunctuatorId id) {
    switch (id) {
        case PunctuatorId::Amp:          return "&";
        case PunctuatorId::Tilde:        return "~";
        case PunctuatorId::Dot:          return ".";
        case PunctuatorId::Arrow:        return "->";
        case PunctuatorId::Plus:         return "+";
        case PunctuatorId::Minus:        return "-";
        case PunctuatorId::Star:         return "*";
        case PunctuatorId::Slash:        return "/";
        case PunctuatorId::Percent:      return "%";
        case PunctuatorId::LessOperator:
        case PunctuatorId::Less:         return "<";
        case PunctuatorId::GreaterOperator:
        case PunctuatorId::Greater:      return ">";
        case PunctuatorId::LessEqual:    return "<=";
        case PunctuatorId::GreaterEqual: return ">=";
        case PunctuatorId::Equal:        return "==";
        case PunctuatorId::NotEqual:     return "!=";
        case PunctuatorId::LogicalAnd:   return "&&";
        case PunctuatorId::LogicalOr:    return "||";
        case PunctuatorId::LogicalNot:   return "!";
        case PunctuatorId::Pipe:         return "|";
        case PunctuatorId::Caret:        return "^";
        case PunctuatorId::LeftShift:    return "<<";
        case PunctuatorId::RightShiftOperator:
        case PunctuatorId::RightShift:   return ">>";
        case PunctuatorId::Spaceship:    return "<=>";
        case PunctuatorId::Question:     return "?";
        case PunctuatorId::Ellipsis:     return "...";
        case PunctuatorId::PlusPlus:     return "++";
        case PunctuatorId::MinusMinus:   return "--";
        case PunctuatorId::PlusAssign:   return "+=";
        case PunctuatorId::MinusAssign:  return "-=";
        case PunctuatorId::StarAssign:   return "*=";
        case PunctuatorId::SlashAssign:  return "/=";
        case PunctuatorId::PercentAssign: return "%=";
        case PunctuatorId::AmpAssign:    return "&=";
        case PunctuatorId::PipeAssign:   return "|=";
        case PunctuatorId::CaretAssign:  return "^=";
        case PunctuatorId::LeftShiftAssign: return "<<=";
        case PunctuatorId::RightShiftAssign: return ">>=";
        case PunctuatorId::ArrowStar:    return "->*";
        case PunctuatorId::DotStar:      return ".*";
        case PunctuatorId::Assign:       return "=";
        case PunctuatorId::Semicolon:    return ";";
        case PunctuatorId::Comma:        return ",";
        case PunctuatorId::Colon:        return ":";
        case PunctuatorId::ScopeResolution: return "::";
        case PunctuatorId::LeftParen:    return "(";
        case PunctuatorId::RightParen:   return ")";
        case PunctuatorId::LeftBrace:    return "{";
        case PunctuatorId::RightBrace:   return "}";
        case PunctuatorId::LeftBracket:  return "[";
        case PunctuatorId::RightBracket: return "]";
        default: return "<punct>";
    }
}

namespace {

void dump(const Node& n, std::ostream& out, int indent) {
    for (int k = 0; k < indent; ++k) out.put(' ');
    out.put('(');
    out << node_kind_name(n.kind);
    // Per-kind payload formatting.
    switch (n.kind) {
        case NodeKind::TokenKw:
        case NodeKind::ClassDecl:
        case NodeKind::ClassBody:
        case NodeKind::AccessSpec:
        case NodeKind::QualifiedType:
            out << ' ' << keyword_spelling(n.keyword_id);
            break;
        case NodeKind::BuiltinType: {
            // Render the full builtin spec: modifiers (signed /
            // unsigned / short / long / long long) followed by the
            // primary keyword. Modifier-only types (`unsigned`,
            // `long long`) still print the implicit `int`.
            const std::uint8_t m = n.type_modifiers;
            if (m == 0) {
                out << ' ' << keyword_spelling(n.keyword_id);
            } else {
                out << ' ';
                bool first = true;
                auto emit = [&](std::string_view s) {
                    if (!first) out << ' ';
                    out << s;
                    first = false;
                };
                if (m & kTypeModUnsigned) emit("unsigned");
                else if (m & kTypeModSigned) emit("signed");
                if (m & kTypeModShort) emit("short");
                if (m & kTypeModLongLong) emit("long long");
                else if (m & kTypeModLong) emit("long");
                emit(keyword_spelling(n.keyword_id));
            }
            break;
        }
        case NodeKind::BaseSpec:
            // Access keyword may be Invalid (omitted in source) — only
            // emit when present so the dump stays clean.
            if (n.int_value) out << " virtual";
            if (n.keyword_id != KeywordId::Invalid) {
                out << ' ' << keyword_spelling(n.keyword_id);
            }
            break;
        case NodeKind::FuncDef:
        case NodeKind::FuncDecl:
            // Optional qualifier on member functions; emit it as a
            // visible chip only when present (mostly `const`).
            if (n.keyword_id != KeywordId::Invalid) {
                out << ' ' << keyword_spelling(n.keyword_id);
            }
            break;
        case NodeKind::FunctionType:
            // #1983 — a member function type's cv-qualifier-seq and
            // ref-qualifier (same carriers as a member FuncDef's), then
            // the exception spec. Bare `R(Params)` stays bare.
            if (n.keyword_id == KeywordId::Const) out << " const";
            if (n.is_volatile_method) out << " volatile";
            if (n.punct_id == PunctuatorId::Amp) out << " &";
            else if (n.punct_id == PunctuatorId::LogicalAnd) out << " &&";
            if (n.is_noexcept) out << " noexcept";
            break;
        case NodeKind::CaptureList:
            // Default-capture mode for `[=]` / `[&]`. Shown as a
            // single-character chip so the dump distinguishes the
            // three forms — none / by-value-default / by-ref-default.
            if (n.punct_id == PunctuatorId::Assign) out << " =";
            else if (n.punct_id == PunctuatorId::Amp) out << " &";
            break;
        case NodeKind::Capture:
            // `&` chip for by-ref captures; `this` chip for the
            // this-capture form (no inner NameRef).
            if (n.keyword_id == KeywordId::This) out << " this";
            else if (n.is_pack) out << " &";
            break;
        case NodeKind::EnumDecl:
            // `enum class` shows up as `EnumDecl class`; unscoped stays bare.
            if (n.keyword_id != KeywordId::Invalid) {
                out << ' ' << keyword_spelling(n.keyword_id);
            }
            break;
        case NodeKind::UsingDirective:
        case NodeKind::UsingDecl:
            // `using namespace X` / `using enum X` show the kind keyword;
            // plain `using X;` (using-declaration) stays bare.
            if (n.keyword_id != KeywordId::Invalid) {
                out << ' ' << keyword_spelling(n.keyword_id);
            }
            break;
        case NodeKind::NamespaceDecl:
            // `inline namespace X` shows the inline marker; ordinary stays bare.
            if (n.keyword_id != KeywordId::Invalid) {
                out << ' ' << keyword_spelling(n.keyword_id);
            }
            break;
        case NodeKind::CatchClause:
            // `catch (...)` shows `CatchClause ...`; typed handlers
            // (`catch (T)` / `catch (T e)`) carry their ParamDecl as
            // a child and punct_id stays Invalid.
            if (n.punct_id == PunctuatorId::Ellipsis) {
                out << " ...";
            }
            break;
        case NodeKind::TemplateTypeParam:
        case NodeKind::NamedCast:
            out << ' ' << keyword_spelling(n.keyword_id);
            break;
        case NodeKind::TokenId:
        case NodeKind::NameRef:
            out << ' ' << n.text;
            break;
        case NodeKind::OperatorName:
            // `operator+`, `operator<<`, `operator()`, `operator new`,
            // `operator new[]`, `operator int`, `operator MyClass`,
            // `operator""_kg`, …
            if (n.keyword_id != KeywordId::Invalid) {
                out << " operator ";
                const std::uint8_t m = n.type_modifiers;
                if (m & kTypeModUnsigned) out << "unsigned ";
                else if (m & kTypeModSigned) out << "signed ";
                if (m & kTypeModShort) out << "short ";
                if (m & kTypeModLongLong) out << "long long ";
                else if (m & kTypeModLong) out << "long ";
                out << keyword_spelling(n.keyword_id);
                // Array form: `operator new[]` / `operator delete[]`
                // — the parser records the trailing `[]` via
                // `punct_id = LeftBracket` on top of the `New` /
                // `Delete` keyword. CB-130.
                if (n.punct_id == PunctuatorId::LeftBracket) {
                    out << "[]";
                }
            } else if (!n.ud_suffix.empty()
                        && n.punct_id == PunctuatorId::Invalid) {
                // User-defined literal (`operator""_kg`).
                out << " operator\"\"" << n.ud_suffix;
            } else if (conv_target_of_operator_name(n)) {
                // #814 / #1217 — the whole conversion-type-id rides as
                // the ONE child, which the child dump below prints, so
                // the name itself is just `operator`. Without this arm
                // the node falls through to the punctuator spelling
                // and dumps `operator<punct>` for a `punct_id` that is
                // deliberately Invalid — the field being blank is
                // exactly what `conv_target_of_operator_name` keys on,
                // so the fix is here and NOT a stamp on the node.
                out << " operator";
            } else if (n.punct_id == PunctuatorId::LeftParen) {
                out << " operator()";
            } else if (n.punct_id == PunctuatorId::LeftBracket) {
                out << " operator[]";
            } else {
                out << " operator" << punct_spelling(n.punct_id);
            }
            break;
        case NodeKind::TokenStringLit:
        case NodeKind::StringLit:
            out << " \"" << n.text << '"';
            break;
        case NodeKind::TokenCharLit:
        case NodeKind::CharLit:
            out << " '" << n.text << '\'';
            break;
        case NodeKind::BoolLit:
            out << ' ' << keyword_spelling(n.keyword_id);
            break;
        case NodeKind::TokenIntLit:
        case NodeKind::IntegerLit:
            out << ' ' << n.int_value;
            break;
        case NodeKind::TokenFloatLit:
        case NodeKind::FloatLit: {
            out << ' ' << text_format::general(n.float_value);
            break;
        }
        case NodeKind::TokenPunct:
        case NodeKind::BinaryOp:
        case NodeKind::UnaryOp:
        case NodeKind::PostfixUnaryOp:
        case NodeKind::MemberAccess:
            out << ' ' << punct_spelling(n.punct_id);
            break;
        default: break;
    }
    // Slice-2 dependent-name marker — rendered after the kind-specific
    // payload (e.g. `(NameRef T dependent)`).
    if (n.is_dependent) out << " dependent";
    // #1242 — the leading `::` the `global-qualifier` rule stripped.
    // Printed so a dump can tell `::f` from `f`, which is the whole
    // difference between the global function and a member of the same
    // name.
    if (n.is_global_qualified) out << " global-qualified";
    // `is_pack` on Capture nodes is repurposed as a by-ref marker
    // (rendered above as " &"); don't print the generic " pack" chip
    // for that case to avoid the duplicate "& pack" suffix.
    if (n.is_pack && n.kind != NodeKind::Capture
        && n.kind != NodeKind::TokenPunct) out << " pack";
    // Slice-5 overload-resolution marker — `-> name@line:col` chip on
    // callee NameRefs / QualifiedNames that the overload pass tied
    // to a specific Declaration. The `@line:col` disambiguates when
    // two declarations share a name (template + mangled instance,
    // shadows from re-opened namespaces, etc.).
    if (n.resolved_decl) {
        out << " -> " << n.resolved_decl->name
            << '@' << n.resolved_decl->location.line
            << ':' << n.resolved_decl->location.column;
    }
    if (n.children.empty()) {
        out << ')';
        return;
    }
    out << '\n';
    for (std::size_t i = 0; i < n.children.size(); ++i) {
        dump(*n.children[i], out, indent + 2);
        if (i + 1 < n.children.size()) out << '\n';
    }
    out << ')';
}

}  // namespace

void print_ast(const Node& node, std::ostream& out) {
    dump(node, out, 0);
    out << '\n';
}

const Node* conv_target_of_operator_name(const Node& op) {
    if (op.kind != NodeKind::OperatorName) return nullptr;
    // Every NON-conversion operator name keeps its identity in these
    // fields, so requiring them all empty is what keeps this from
    // claiming an `operator+` / `operator new` / `operator""_kg`.
    if (op.punct_id != PunctuatorId::Invalid) return nullptr;
    if (op.keyword_id != KeywordId::Invalid) return nullptr;
    if (!op.text.empty() || !op.ud_suffix.empty()) return nullptr;
    if (op.children.size() != 1) return nullptr;
    const Node* t = op.children[0].get();
    // #814 spelled a cv-QUALIFIED target this way; #1217 added the two
    // shapes that equally cannot be flattened into `text` — a
    // TEMPLATE-ID (`operator W<int>`) and a QUALIFIED name, which may
    // itself end in one (`operator std::string`, `operator
    // ns::W<int>`). Dropping their tail into `text` is what left the
    // conversion filed under a bare head and never matched.
    // #1223 added the ptr-operator wrappers: `conversion-op-decl`
    // re-rides the WHOLE conversion-type-id (`W&`, `const char*`,
    // `T**`) here once it has absorbed the declarator, so the key
    // carries the `&` that tells `operator W&` from `operator W`.
    // #1223 r2 — and the two BARE targets, which the operator-name
    // rule used to flatten into `keyword_id` + `type_modifiers`
    // (`operator unsigned long`) and `text` (`operator MyClass`):
    // they ride as the child too now, so every conversion name has
    // ONE encoding and `spell_conversion_target` is its one speller.
    if (!t) return nullptr;
    if (t->kind != NodeKind::BuiltinType
        && t->kind != NodeKind::NameRef
        && t->kind != NodeKind::QualifiedType
        && t->kind != NodeKind::TemplateId
        && t->kind != NodeKind::QualifiedName
        && t->kind != NodeKind::PointerType
        && t->kind != NodeKind::MemberPointerType
        && t->kind != NodeKind::ReferenceType
        && t->kind != NodeKind::DecltypeExpr) return nullptr;
    return t;
}

bool same_operator_name(const Node& a, const Node& b) {
    if (a.kind != NodeKind::OperatorName
        || b.kind != NodeKind::OperatorName) return false;
    if (a.punct_id != b.punct_id) return false;
    const Node* ca = conv_target_of_operator_name(a);
    const Node* cb = conv_target_of_operator_name(b);
    if (ca || cb) {
        // A conversion function's identity IS its spelled name — the
        // very string `scope_builder` files it under — so the question
        // "same member?" is asked through the same speller.
        if (!ca || !cb) return false;
        std::string sa, sb;
        return spell_conversion_target(*ca, sa)
            && spell_conversion_target(*cb, sb) && sa == sb;
    }
    // `operator new` / `operator delete[]` (keyword + punct) and the
    // literal operators (`ud_suffix`).
    return a.keyword_id == b.keyword_id && a.ud_suffix == b.ud_suffix;
}

namespace {
// Every node of an expression that has no spelling of its own here. Two that differ get two names.
void spell_any_expression(const Node& e, std::string& out) {
    out += '#';
    out += std::to_string(static_cast<int>(e.kind));
    for (const int part : {static_cast<int>(e.punct_id), static_cast<int>(e.keyword_id)}) out += '.' + std::to_string(part);
    if (e.int_value != 0) out += '=' + std::to_string(e.int_value);
    out.append(e.text.data(), e.text.size());
    out.append(e.float_spelling().data(), e.float_spelling().size());
    for (const auto& c : e.children) {
        out += '(';
        if (c) spell_any_expression(*c, out);
        out += ')';
    }
}
}  // namespace

bool spell_conversion_target(const Node& target, std::string& out) {
    const Node* t = &target;
    // A cv-qualified POINTER (`operator int* const&`, `operator int C::*
    // const`; the ptr-operator's own cv-qualifier-seq): the qualifier
    // follows the `*`. Spelled in front it would read `const int*`, the name
    // of `operator const int*` — a different conversion function (wave-d10
    // residue).
    {
        const Node* base = t;
        while (base->kind == NodeKind::QualifiedType
               && base->children.size() == 1 && base->children[0])
            base = base->children[0].get();
        if (base != t && (base->kind == NodeKind::PointerType
                          || base->kind == NodeKind::MemberPointerType)) {
            if (!spell_conversion_target(*base, out)) return false;
            for (const Node* q = t; q != base; q = q->children[0].get()) {
                if (q->keyword_id == KeywordId::Const) out += " const";
                else if (q->keyword_id == KeywordId::Volatile) out += " volatile";
                else return false;
            }
            return true;
        }
    }
    // cv-qualifiers, outermost first — `const volatile int` reaches
    // here as QualifiedType(const, QualifiedType(volatile, int)).
    while (t->kind == NodeKind::QualifiedType) {
        if (t->keyword_id == KeywordId::Const) out += "const ";
        else if (t->keyword_id == KeywordId::Volatile) out += "volatile ";
        else return false;
        if (t->children.size() != 1 || !t->children[0]) return false;
        t = t->children[0].get();
    }
    if (t->kind == NodeKind::NameRef) {
        if (t->text.empty()) return false;
        out.append(t->text.data(), t->text.size());
        return true;
    }
    // #1217 — the two composite spellings a conversion-type-id can
    // have. Both recurse through THIS function, so the symbol-table
    // key (`scope_builder`) and the IR handle (`lower_collect`) keep
    // sharing one speller no matter how deep the target nests.
    // #1223 — overload_initialization.cpp's `user_defined_conversion`, the only other
    // reader of a conversion-function NAME, asks THIS speller too; its
    // hand-rolled `conversion_op_name` (which answered `{}` for a
    // TemplateId, cv-qualified, pointer and reference target) is gone.
    // The Pointer / Reference arms below are reached since #1223: the
    // `*` / `&` / `&&` of `operator W&()` used to live on the FuncDecl's
    // return type only, and `conversion-op-decl` now also rides them on
    // the OperatorName's child, so `operator W&` and `operator W` stop
    // sharing one key ([class.conv.fct]/1 — the declarator is part of
    // the conversion-type-id).
    if (t->kind == NodeKind::QualifiedName) {
        if (t->children.empty()) return false;
        for (std::size_t i = 0; i < t->children.size(); ++i) {
            if (!t->children[i]) return false;
            if (i) out += "::";
            if (!spell_conversion_target(*t->children[i], out)) return false;
        }
        return true;
    }
    if (t->kind == NodeKind::TemplateId) {
        if (t->children.size() != 2 || !t->children[0] || !t->children[1]) {
            return false;
        }
        if (!spell_conversion_target(*t->children[0], out)) return false;
        const Node& args = *t->children[1];
        if (args.kind != NodeKind::TemplateArgList) return false;
        out += '<';
        for (std::size_t i = 0; i < args.children.size(); ++i) {
            if (!args.children[i]) return false;
            if (i) out += ", ";
            // `sizeof(T)`, `2.5`, `int[3]`: an argument with no spelling here is no reason to lose the declaration.
            if (const std::size_t mark = out.size(); !spell_conversion_target(*args.children[i], out)) {
                out.resize(mark);
                spell_any_expression(*args.children[i], out);
            }
        }
        out += '>';
        return true;
    }
    if (t->kind == NodeKind::PackExpansion && t->children.size() == 1 && t->children[0]) {   // `operator P<B...>()`
        if (!spell_conversion_target(*t->children[0], out)) return false;
        out += "...";
        return true;
    }
    if (t->kind == NodeKind::PointerType) {
        if (t->children.size() != 1 || !t->children[0]) return false;
        if (!spell_conversion_target(*t->children[0], out)) return false;
        out += '*';
        return true;
    }
    if (t->kind == NodeKind::MemberPointerType) {
        if (t->children.size() != 2 || !t->children[0] || !t->children[1]) return false;
        if (!spell_conversion_target(*t->children[0], out)) return false;
        out += ' ';
        if (!spell_conversion_target(*t->children[1], out)) return false;
        out += "::*";
        return true;
    }
    if (t->kind == NodeKind::ReferenceType) {
        if (t->children.size() != 1 || !t->children[0]) return false;
        if (!spell_conversion_target(*t->children[0], out)) return false;
        // The `&` / `&&` discriminator is `punct_id` (never a separate
        // node kind); an UNSTAMPED node is undefined, so refuse it
        // rather than guess a spelling the two readers disagree on.
        if (t->punct_id == PunctuatorId::Amp) out += '&';
        else if (t->punct_id == PunctuatorId::LogicalAnd) out += "&&";
        else return false;
        return true;
    }
    // #1223 — a NON-TYPE template argument (`operator W<3>`). An
    // `IntegerLit` carries no `text` at all (the leaf rule copies
    // `int_value` only), so the pre-#1223 arm here — which spelled
    // `text` and refused it empty — could never answer, and the
    // parser's `spellable_conversion_target` probe declined the whole
    // conversion. Spell the VALUE, the way the canonical engine spells
    // these literals in an argument position (canonical_name.cpp:
    // `IntegerLit` → `int_value`, `CharLit` → its code-unit value,
    // `BoolLit` → `true` / `false`), so `W<3>` / `W<'A'>` / `W<true>`
    // read the same here as in a registry key.
    if (t->kind == NodeKind::UnaryOp && t->children.size() == 1
        && t->children[0]) {
        std::string_view op = punct_spelling(t->punct_id);
        if (op.empty()) return false;
        out.append(op.data(), op.size());
        return spell_conversion_target(*t->children[0], out);
    }
    // `operator W<N - 1>*()`: every operand in parentheses, for the node has lost those of the source.
    if (t->kind == NodeKind::BinaryOp && t->children.size() == 2 && t->children[0] && t->children[1]) {
        const std::string_view op = punct_spelling(t->punct_id);
        if (op.empty()) return false;
        out += '(';
        if (!spell_conversion_target(*t->children[0], out)) return false;
        out += ' ';
        out.append(op.data(), op.size());
        out += ' ';
        if (!spell_conversion_target(*t->children[1], out)) return false;
        out += ')';
        return true;
    }
    if (t->kind == NodeKind::ParenExpr && t->children.size() == 1
        && t->children[0]) {
        out += '(';
        if (!spell_conversion_target(*t->children[0], out)) return false;
        out += ')';
        return true;
    }
    if (t->kind == NodeKind::IntegerLit) {
        out += std::to_string(t->int_value);
        return true;
    }
    if (t->kind == NodeKind::CharLit) {
        if (!t->ud_suffix.empty()) return false;
        // The code unit, zero-extended: this speller has no target (a
        // character's signedness is a target fact), and the conversion-
        // function-id it spells is compared only with itself (#1223).
        const auto value = ast_literals::character_code_unit(*t);
        if (!value) return false;
        out += std::to_string(*value);
        return true;
    }
    if (t->kind == NodeKind::BoolLit) {
        out += (t->keyword_id == KeywordId::True || t->int_value != 0)
                   ? "true" : "false";
        return true;
    }
    // #1223 r3 — a DEDUCED conversion-type-id ([class.conv.fct]/8:
    // `operator auto()`, `operator decltype(auto)()`). The NAME is the
    // placeholder as written, not the type it deduces to: the
    // conversion-function-id of `operator auto() { return 1; }` is
    // `operator auto`, and it is spelled at scope-build time, before
    // any body is deduced — so the symbol-table key (`scope_builder`)
    // and the IR handle (`lower_collect`) agree because both spell the
    // SAME node through this function, and the deduced type lives
    // where every conversion is matched: `Function::return_type`
    // (`apply_user_conversion` selects by return type, never by name).
    // Before r2 lower_collect spelled the RETURN type's `auto` keyword
    // (its local `spell_builtin` had the arm); r2 routed every target
    // here, and the missing arm DROPPED the function from the class.
    // Ordinary decltype targets also retain their written expression.
    // #2537 — a FUNCTION TYPE, reached as a template argument of the
    // target (`operator std::function<int()>&` in an instance of
    // `reference_wrapper<function<int()>>`'s `operator T&()`): the
    // return type, the parenthesised parameter types, then the
    // qualifiers that are part of the type ([dcl.fct]/1), in the order
    // canonical_name.cpp's FunctionType arm writes them. Without the arm
    // the whole conversion function was refused and never collected.
    if (t->kind == NodeKind::FunctionType) {
        if (t->children.empty() || !t->children[0]) return false;
        if (!spell_conversion_target(*t->children[0], out)) return false;
        out += '(';
        if (t->children.size() >= 2 && t->children[1]) {
            const Node& params = *t->children[1];
            if (params.kind != NodeKind::ParamList) return false;
            // [dcl.fct]/4 — `R(void)` is `R()`.
            const Node* p0 = params.children.size() == 1
                ? params.children[0].get() : nullptr;
            const bool sole_void = p0 && p0->kind == NodeKind::ParamDecl
                && p0->children.size() == 1 && p0->children[0]
                && p0->children[0]->kind == NodeKind::BuiltinType
                && p0->children[0]->keyword_id == KeywordId::Void;
            bool first = true;
            for (std::size_t i = 0; !sole_void && i < params.children.size(); ++i) {
                const Node* pc = params.children[i].get();
                if (!pc) return false;
                if (!first) out += ", ";
                first = false;
                if (pc->kind == NodeKind::VariadicEllipsis) {
                    out += "...";
                    continue;
                }
                if (pc->kind != NodeKind::ParamDecl || pc->is_pack
                    || pc->children.empty() || !pc->children[0])
                    return false;
                if (!spell_conversion_target(*pc->children[0], out)) return false;
            }
        }
        out += ')';
        if (t->keyword_id == KeywordId::Const) out += " const";
        if (t->is_volatile_method) out += " volatile";
        if (t->punct_id == PunctuatorId::Amp) out += " &";
        else if (t->punct_id == PunctuatorId::LogicalAnd) out += " &&";
        if (t->is_noexcept) out += " noexcept";
        return true;
    }
    if (t->kind == NodeKind::NullPtrLit) {   // `operator decltype(nullptr)()`
        out += "nullptr";
        return true;
    }
    if (t->kind == NodeKind::DecltypeExpr) {
        if (t->children.size() != 1 || !t->children[0]) return false;
        out += "decltype(";
        const std::size_t operand = out.size();
        if (!spell_conversion_target(*t->children[0], out)) {   // `operator decltype(f(1))()`
            out.resize(operand);
            spell_any_expression(*t->children[0], out);
        }
        out += ')';
        return true;
    }
    if (t->kind != NodeKind::BuiltinType) return false;
    // Same modifier order `scope_builder`'s builtin arm uses, so
    // `operator const unsigned long*` and `operator unsigned long*`
    // differ only by the leading `const `. The NAME is an identity (an
    // in-class `operator signed int` and its out-of-line `operator int`
    // definition are one function), so it spells the IDENTITY bits:
    // [basic.fundamental]/1 keeps `signed` only on `char` (#1872).
    const std::uint8_t m =
        builtin_identity_modifiers(t->keyword_id, t->type_modifiers);
    if (m & kTypeModUnsigned) out += "unsigned ";
    else if (m & kTypeModSigned) out += "signed ";
    if (m & kTypeModShort) out += "short ";
    if (m & kTypeModLongLong) out += "long long ";
    else if (m & kTypeModLong) out += "long ";
    switch (t->keyword_id) {
        case KeywordId::Int:      out += "int"; return true;
        case KeywordId::Bool:     out += "bool"; return true;
        case KeywordId::Char:     out += "char"; return true;
        case KeywordId::Float:    out += "float"; return true;
        case KeywordId::Double:   out += "double"; return true;
        case KeywordId::Float16:
        case KeywordId::Float32:
        case KeywordId::Float64:
        case KeywordId::Float128:
        case KeywordId::BFloat16:
        case KeywordId::GnuFloat128:
        case KeywordId::Int128:
            out += keyword_spelling(t->keyword_id);
            return true;
        case KeywordId::Void:     out += "void"; return true;
        case KeywordId::WCharT:   out += "wchar_t"; return true;
        case KeywordId::Char8T:   out += "char8_t"; return true;
        case KeywordId::Char16T:  out += "char16_t"; return true;
        case KeywordId::Char32T:  out += "char32_t"; return true;
        case KeywordId::Auto:
            // #1223 r3 — see the DecltypeExpr arm above.
            if (t->type_modifiers != 0) return false;
            out += "auto";
            return true;
        default: break;
    }
    // A bare `const unsigned*` / `const long*` spells its modifiers
    // with no base keyword at all; trim the trailing space so the key
    // is stable rather than rejecting a legitimate target.
    if (m != 0) {
        while (!out.empty() && out.back() == ' ') out.pop_back();
        return true;
    }
    return false;
}

const Node* template_head_constraint(const Node& template_decl) {
    if (template_decl.children.size() < 3) return nullptr;
    const Node* rc = template_decl.children[1].get();
    if (!rc || rc->kind != NodeKind::RequiresClause) return nullptr;
    if (rc->children.empty()) return nullptr;
    return rc->children[0].get();
}

const Node* template_wrapped_decl(const Node& template_decl) {
    if (template_decl.children.size() < 2) return nullptr;
    std::size_t idx = 1;
    if (template_decl.children.size() >= 3
        && template_decl.children[1]->kind == NodeKind::RequiresClause) {
        idx = 2;
    }
    if (idx >= template_decl.children.size()) return nullptr;
    const Node* w = template_decl.children[idx].get();
    // Variable / function templates with modifier prefixes
    // (`template<...> constexpr T foo = …;` /
    // `template<...> constexpr int f(...) { … }`) wrap the actual
    // declaration in a `DeclModifierList`. Peel that wrapper so
    // every consumer sees the bare FuncDef / FuncDecl / VarDecl /
    // ClassDecl — keeps the existing `wrapped.kind == FuncDef` etc.
    // dispatches in scope_builder, instantiate, etc. unchanged.
    if (w && w->kind == NodeKind::DeclModifierList
        && !w->children.empty()) {
        for (std::size_t i = w->children.size(); i > 0; --i) {
            const Node* c = w->children[i - 1].get();
            if (!c) continue;
            if (c->kind == NodeKind::VarDecl
                || c->kind == NodeKind::FuncDef
                || c->kind == NodeKind::FuncDecl
                || c->kind == NodeKind::ClassDecl
                || c->kind == NodeKind::CtorDecl
                || c->kind == NodeKind::CtorDef
                || c->kind == NodeKind::TypedefDecl
                || c->kind == NodeKind::UsingAliasDecl
                || c->kind == NodeKind::ConceptDecl) {
                return c;
            }
        }
    }
    return w;
}
