#include "op_scan.h"

#include <cctype>

namespace vortex {

namespace {

bool is_symbol_spelling_token(const Token& t) {
    if (t.type == TokenType::CustomOp || t.type == TokenType::WordOp)
        return true;
    switch (t.type) {
        case TokenType::Plus:
        case TokenType::Minus:
        case TokenType::Star:
        case TokenType::Slash:
        case TokenType::SlashSlash:
        case TokenType::Percent:
        case TokenType::StarStar:
        case TokenType::Amp:
        case TokenType::Pipe:
        case TokenType::Caret:
        case TokenType::Shl:
        case TokenType::Shr:
        case TokenType::AmpAmp:
        case TokenType::PipePipe:
        case TokenType::EqEq:
        case TokenType::NotEq:
        case TokenType::Less:
        case TokenType::Greater:
        case TokenType::LessEq:
        case TokenType::GreaterEq:
        case TokenType::Bang:
            return true;
        default:
            return false;
    }
}

bool can_start_type(const Token& t) {
    return is_type_keyword(t.type) || t.type == TokenType::Identifier;
}

// 跳过一个（可能带泛型参数列表的）类型名，返回 false 表示不像类型。
bool skip_type(const std::vector<Token>& toks, size_t& j) {
    if (j >= toks.size() || !can_start_type(toks[j])) return false;
    ++j;
    if (j < toks.size() && toks[j].type == TokenType::Less) {
        int depth = 0;
        while (j < toks.size()) {
            if (toks[j].type == TokenType::Less)
                ++depth;
            else if (toks[j].type == TokenType::Greater)
                --depth;
            else if (toks[j].type == TokenType::Shr)
                depth -= 2;
            ++j;
            if (depth <= 0) break;
        }
    }
    return true;
}

}  // namespace

std::vector<OpDeclInfo> scan_operator_decls(const std::vector<Token>& toks) {
    std::vector<OpDeclInfo> out;
    int brace = 0;
    for (size_t i = 0; i < toks.size(); ++i) {
        const Token& t = toks[i];
        if (t.type == TokenType::LBrace) {
            ++brace;
            continue;
        }
        if (t.type == TokenType::RBrace) {
            if (brace > 0) --brace;
            continue;
        }
        if (brace != 0 || t.type != TokenType::Kw_operator) continue;

        // 前缀必须是类型名 / def（否则可能是表达式里的 operator 标识符）。
        if (i == 0) continue;
        const Token& prev = toks[i - 1];
        if (!(is_type_keyword(prev.type) || prev.type == TokenType::Identifier ||
              prev.type == TokenType::Kw_def))
            continue;

        size_t j = i + 1;
        // operator(INT)
        if (j < toks.size() && toks[j].type == TokenType::LParen) {
            ++j;
            if (j < toks.size() && toks[j].type == TokenType::IntLit) ++j;
            if (j < toks.size() && toks[j].type == TokenType::RParen) ++j;
        }
        // bind(INT[, assoc])
        OpDeclInfo d;
        d.tok = t;
        if (j < toks.size() && toks[j].type == TokenType::Identifier &&
            toks[j].text == "bind" && j + 1 < toks.size() &&
            toks[j + 1].type == TokenType::LParen) {
            d.has_bind = true;
            j += 2;
            if (j < toks.size() && toks[j].type == TokenType::IntLit) {
                d.bind_prec = static_cast<int>(toks[j].int_val);
                ++j;
            }
            if (j < toks.size() && toks[j].type == TokenType::Comma) {
                ++j;
                if (j < toks.size() && toks[j].type == TokenType::Identifier) {
                    if (toks[j].text == "right")
                        d.assoc = OpAssoc::Right;
                    else if (toks[j].text == "none")
                        d.assoc = OpAssoc::None;
                    ++j;
                }
            }
            if (j < toks.size() && toks[j].type == TokenType::RParen) ++j;
        }

        if (j < toks.size() && is_symbol_spelling_token(toks[j])) {
            // 前缀：spelling type IDENT
            d.form = 'p';
            d.spelling = toks[j].text;
            ++j;
            if (!skip_type(toks, j)) continue;
            if (j < toks.size() && toks[j].type == TokenType::Identifier) ++j;
            out.push_back(std::move(d));
            continue;
        }

        // 二元 / 后缀 / 方括号：type IDENT ...
        if (!skip_type(toks, j)) continue;
        if (j < toks.size() && toks[j].type == TokenType::Identifier)
            ++j;
        else
            continue;
        if (j < toks.size() && toks[j].type == TokenType::LBrack) {
            d.form = 'x';
            d.spelling = "[]";
            out.push_back(std::move(d));
            continue;
        }
        if (j < toks.size() && is_symbol_spelling_token(toks[j])) {
            d.spelling = toks[j].text;
            ++j;
            if (j < toks.size() && toks[j].type == TokenType::LBrace)
                d.form = 's';
            else
                d.form = 'b';
            out.push_back(std::move(d));
            continue;
        }
    }
    return out;
}

}  // namespace vortex
