#include "parser/parser.h"

#include "parser/driver.h"
#include "parser/rule.h"

NodePtr parse_tokens_spike(const std::vector<Token>& tokens) {
    auto root = std::make_unique<Node>();
    root->kind = NodeKind::Root;
    if (!tokens.empty()) {
        root->start_loc = tokens.front().location;
        root->end_loc = tokens.back().location;
    }
    for (const Token& tok : tokens) {
        if (tok.kind == TokenKind::EndOfFile) continue;
        root->children.push_back(wrap_token_as_node(tok));
    }
    TreeRewriter rewriter(spike_rules());
    rewriter.run(*root);
    return root;
}
