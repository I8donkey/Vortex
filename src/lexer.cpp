#include "lexer.h"

#include <algorithm>
#include <cctype>
#include <iostream>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "op_scan.h"
#include "op_table.h"

namespace vortex {

static const std::unordered_map<std::string, TokenType> KEYWORDS = {
    {"def", TokenType::Kw_def},
    {"const", TokenType::Kw_const},
    {"del", TokenType::Kw_del},
    {"if", TokenType::Kw_if},
    {"else", TokenType::Kw_else},
    {"elif", TokenType::Kw_elif},
    {"for", TokenType::Kw_for},
    {"while", TokenType::Kw_while},
    {"break", TokenType::Kw_break},
    {"continue", TokenType::Kw_continue},
    {"return", TokenType::Kw_return},
    {"lambda", TokenType::Kw_lambda},
    {"import", TokenType::Kw_import},
    {"from", TokenType::Kw_from},
    {"as", TokenType::Kw_as},
    {"in", TokenType::Kw_in},
    {"is", TokenType::Kw_is},
    {"global", TokenType::Kw_global},
    {"try", TokenType::Kw_try},
    {"catch", TokenType::Kw_catch},
    {"finally", TokenType::Kw_finally},
    {"assert", TokenType::Kw_assert},
    {"match", TokenType::Kw_match},
    {"case", TokenType::Kw_case},
    {"default", TokenType::Kw_default},
    {"class", TokenType::Kw_class},
    {"operator", TokenType::Kw_operator},
    {"and", TokenType::Kw_and},
    {"or", TokenType::Kw_or},
    {"not", TokenType::Kw_not},
    {"raise", TokenType::Kw_raise},
    {"extdef", TokenType::Kw_extdef},
    {"true", TokenType::TrueLit},
    {"false", TokenType::FalseLit},
    {"None", TokenType::NoneLit},

    {"int", TokenType::Typ_int},
    {"uint", TokenType::Typ_uint},
    {"short", TokenType::Typ_short},
    {"ushort", TokenType::Typ_ushort},
    {"long", TokenType::Typ_long},
    {"ulong", TokenType::Typ_ulong},
    {"float", TokenType::Typ_float},
    {"double", TokenType::Typ_double},
    {"char", TokenType::Typ_char},
    {"unichar", TokenType::Typ_unichar},
    {"memadr", TokenType::Typ_memadr},
    {"bool", TokenType::Typ_bool},
    {"str", TokenType::Typ_str},
    {"unistr", TokenType::Typ_unistr},
    {"bin", TokenType::Typ_bin},
    {"list", TokenType::Typ_list},
    {"stack", TokenType::Typ_stack},
    {"queue", TokenType::Typ_queue},
    {"set", TokenType::Typ_set},
    {"undset", TokenType::Typ_undset},
    {"dict", TokenType::Typ_dict},
    {"pair", TokenType::Typ_pair},
    {"tuple", TokenType::Typ_tuple},
    {"object", TokenType::Typ_object},
    {"function", TokenType::Typ_function},
    {"auto", TokenType::Typ_auto},
    {"extfloat", TokenType::Typ_extfloat},
};

std::string token_type_name_str(TokenType t) {
    switch (t) {
        case TokenType::IntLit:
            return "IntLit";
        case TokenType::FloatLit:
            return "FloatLit";
        case TokenType::ExtFloatLit:
            return "ExtFloatLit";
        case TokenType::CharLit:
            return "CharLit";
        case TokenType::UnicharLit:
            return "UnicharLit";
        case TokenType::StringLit:
            return "StringLit";
        case TokenType::UniStringLit:
            return "UniStringLit";
        case TokenType::TrueLit:
            return "true";
        case TokenType::FalseLit:
            return "false";
        case TokenType::NoneLit:
            return "None";
        case TokenType::Identifier:
            return "Identifier";
        case TokenType::Kw_assert:
            return "assert";
        case TokenType::LParen:
            return "(";
        case TokenType::RParen:
            return ")";
        case TokenType::LBrack:
            return "[";
        case TokenType::RBrack:
            return "]";
        case TokenType::LBrace:
            return "{";
        case TokenType::RBrace:
            return "}";
        case TokenType::Comma:
            return ",";
        case TokenType::Semicolon:
            return ";";
        case TokenType::Colon:
            return ":";
        case TokenType::Dot:
            return ".";
        case TokenType::At:
            return "@";
        case TokenType::Tilde:
            return "~";
        case TokenType::Bang:
            return "!";
        case TokenType::Question:
            return "?";
        case TokenType::Arrow:
            return "=>";
        case TokenType::Plus:
            return "+";
        case TokenType::Minus:
            return "-";
        case TokenType::Star:
            return "*";
        case TokenType::Slash:
            return "/";
        case TokenType::SlashSlash:
            return "//";
        case TokenType::Percent:
            return "%";
        case TokenType::StarStar:
            return "**";
        case TokenType::Amp:
            return "&";
        case TokenType::Pipe:
            return "|";
        case TokenType::Caret:
            return "^";
        case TokenType::Shl:
            return "<<";
        case TokenType::Shr:
            return ">>";
        case TokenType::AmpAmp:
            return "&&";
        case TokenType::PipePipe:
            return "||";
        case TokenType::EqEq:
            return "==";
        case TokenType::NotEq:
            return "!=";
        case TokenType::Less:
            return "<";
        case TokenType::Greater:
            return ">";
        case TokenType::LessEq:
            return "<=";
        case TokenType::GreaterEq:
            return ">=";
        case TokenType::Assign:
            return "=";
        case TokenType::PlusEq:
            return "+=";
        case TokenType::MinusEq:
            return "-=";
        case TokenType::StarEq:
            return "*=";
        case TokenType::SlashEq:
            return "/=";
        case TokenType::SlashSlashEq:
            return "//=";
        case TokenType::PercentEq:
            return "%=";
        case TokenType::StarStarEq:
            return "**=";
        case TokenType::AmpEq:
            return "&=";
        case TokenType::PipeEq:
            return "|=";
        case TokenType::CaretEq:
            return "^=";
        case TokenType::ShlEq:
            return "<<=";
        case TokenType::ShrEq:
            return ">>=";
        case TokenType::CustomOp:
            return "custom operator";
        case TokenType::WordOp:
            return "word operator";
        case TokenType::EndOfFile:
            return "EOF";
        default:
            break;
    }
    return "?";
}

std::string token_type_name(TokenType t) { return token_type_name_str(t); }

bool is_type_keyword(TokenType t) {
    return t >= TokenType::Typ_int && t <= TokenType::Typ_extfloat;
}

// ========== Lexer 实现 ==========
Lexer::Lexer(std::string source) : src_(std::move(source)) {}

char Lexer::peek(size_t off) const {
    return pos_ + off < src_.size() ? src_[pos_ + off] : '\0';
}
char Lexer::advance() {
    char c = src_[pos_++];
    if (c == '\n') {
        ++line_;
        col_ = 1;
        line_start_pos_ = pos_;
    } else {
        ++col_;
    }
    return c;
}
bool Lexer::match(char c) {
    if (peek() == c) {
        advance();
        return true;
    }
    return false;
}
void Lexer::error(const std::string& msg) {
    std::ostringstream oss;
    oss << "[Lexer " << line_ << ":" << col_ << "] " << msg;
    errors_.push_back(oss.str());
}
Token Lexer::make(TokenType t, const std::string& text) {
    Token tok;
    tok.type = t;
    tok.line = line_;
    tok.col = col_;
    tok.text = text.empty() ? std::string(1, peek() ? peek() : ' ') : text;
    return tok;
}

void Lexer::skip_whitespace_and_comments() {
    while (pos_ < src_.size()) {
        char c = peek();
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            advance();
        } else if (c == '#') {
            while (pos_ < src_.size() && peek() != '\n') advance();
        } else {
            break;
        }
    }
}

Token Lexer::make_number() {
    int start_line = line_, start_col = col_;
    size_t start_pos = pos_;
    Token tok;
    tok.line = start_line;
    tok.col = start_col;

    // 检测进制
    int base = 10;
    if (peek() == '0') {
        char n = peek(1);
        if (n == 'b' || n == 'B') {
            advance();
            advance();
            base = 2;
        } else if (n == 'o' || n == 'O') {
            advance();
            advance();
            base = 8;
        } else if (n == 'x' || n == 'X') {
            advance();
            advance();
            base = 16;
        }
    }

    auto is_digit = [base](char c) -> bool {
        if (c == '\0') return false;
        if (base == 2) return c == '0' || c == '1';
        if (base == 8) return c >= '0' && c <= '7';
        if (base == 16) return std::isxdigit((unsigned char)c);
        return std::isdigit((unsigned char)c);
    };

    std::string num_str;
    while (is_digit(peek())) {
        num_str += advance();
    }

    bool is_float = false;
    bool is_ext = false;  // extfloat 字面量后缀
    if (base == 10 && peek() == '.') {
        is_float = true;
        num_str += advance();
        while (std::isdigit((unsigned char)peek())) num_str += advance();
    }
    // extfloat 字面量：0.1ext / 123ext（后缀后不能紧跟标识符字符）
    if (base == 10 && peek() == 'e' && peek(1) == 'x' && peek(2) == 't' &&
        !(std::isalnum((unsigned char)peek(3)) || peek(3) == '_')) {
        advance();
        advance();
        advance();
        is_ext = true;
    } else if (base == 10 && (peek() == 'e' || peek() == 'E')) {
        is_float = true;
        num_str += advance();
        if (peek() == '+' || peek() == '-') num_str += advance();
        while (std::isdigit((unsigned char)peek())) num_str += advance();
    }
    // 十六进制浮点 0x1.2p3
    if (base == 16 && peek() == '.') {
        is_float = true;
        num_str += advance();
        while (std::isxdigit((unsigned char)peek())) num_str += advance();
    }
    if (base == 16 && (peek() == 'p' || peek() == 'P')) {
        is_float = true;
        num_str += advance();
        if (peek() == '+' || peek() == '-') num_str += advance();
        while (std::isdigit((unsigned char)peek())) num_str += advance();
    }

    tok.text = src_.substr(start_pos, pos_ - start_pos);
    if (is_ext) {
        tok.type = TokenType::ExtFloatLit;
        tok.str_val = num_str;  // 仅数字与小数点，供精确十进制解析
    } else if (is_float) {
        tok.type = TokenType::FloatLit;
        try {
            tok.float_val = std::stod(tok.text);
        } catch (...) {
            tok.float_val = 0.0;
        }
    } else {
        tok.type = TokenType::IntLit;
        try {
            unsigned long long v =
                std::stoull(num_str.empty() ? "0" : num_str, nullptr, base);
            tok.uint_val = v;
            tok.int_val = (long long)v;
        } catch (...) {
            tok.int_val = 0;
            tok.uint_val = 0;
        }
    }
    return tok;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

Token Lexer::make_string(char quote) {
    int start_line = line_, start_col = col_;
    size_t start_pos = pos_ - 1;  // include opening quote
    std::string val;
    while (pos_ < src_.size()) {
        char c = advance();
        if (c == quote) break;
        if (c == '\\') {
            char e = advance();
            switch (e) {
                case 'n':
                    val += '\n';
                    break;
                case 't':
                    val += '\t';
                    break;
                case 'r':
                    val += '\r';
                    break;
                case '\\':
                    val += '\\';
                    break;
                case '"':
                    val += '"';
                    break;
                case '\'':
                    val += '\'';
                    break;
                case '0':
                    val += '\0';
                    break;
                case 'x': {
                    int v = 0;
                    for (int i = 0; i < 2; ++i) {
                        int h = hex_val(advance());
                        if (h < 0) break;
                        v = (v << 4) | h;
                    }
                    val += (char)v;
                    break;
                }
                default:
                    val += e;
                    break;
            }
        } else {
            val += c;
        }
    }
    Token tok;
    tok.type = TokenType::StringLit;
    tok.line = start_line;
    tok.col = start_col;
    tok.text = src_.substr(start_pos, pos_ - start_pos);
    tok.str_val = val;
    return tok;
}

Token Lexer::make_char(char quote) {
    int start_line = line_, start_col = col_;
    size_t start_pos = pos_ - 1;
    int value = 0;
    char c = advance();
    if (c == '\\') {
        char e = advance();
        switch (e) {
            case 'n':
                value = '\n';
                break;
            case 't':
                value = '\t';
                break;
            case 'r':
                value = '\r';
                break;
            case '0':
                value = '\0';
                break;
            case '\\':
                value = '\\';
                break;
            case '\'':
                value = '\'';
                break;
            case '"':
                value = '"';
                break;
            case 'x': {
                int v = 0;
                for (int i = 0; i < 2; ++i) {
                    int h = hex_val(advance());
                    if (h < 0) break;
                    v = (v << 4) | h;
                }
                value = v;
                break;
            }
            default:
                value = e;
                break;
        }
    } else {
        value = (unsigned char)c;
    }
    advance();  // skip closing quote
    Token tok;
    tok.type = TokenType::CharLit;
    tok.line = start_line;
    tok.col = start_col;
    tok.text = src_.substr(start_pos, pos_ - start_pos);
    tok.char_val = value;
    tok.int_val = value;
    return tok;
}

Token Lexer::make_identifier_or_keyword() {
    int start_line = line_, start_col = col_;
    size_t start_pos = pos_;
    while (pos_ < src_.size()) {
        char c = peek();
        if (std::isalnum((unsigned char)c) || c == '_')
            advance();
        else
            break;
    }
    std::string word = src_.substr(start_pos, pos_ - start_pos);
    Token tok;
    tok.line = start_line;
    tok.col = start_col;
    tok.text = word;
    auto it = KEYWORDS.find(word);
    if (it != KEYWORDS.end()) {
        tok.type = it->second;
        if (it->second == TokenType::TrueLit) {
            tok.bool_val = true;
            tok.int_val = 1;
        } else if (it->second == TokenType::FalseLit) {
            tok.bool_val = false;
            tok.int_val = 0;
        }
    } else {
        tok.type = TokenType::Identifier;
    }
    return tok;
}

// Characters eligible for user-defined operator symbols.
static bool is_custom_op_char(char c) {
    switch (c) {
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '&':
        case '|':
        case '^':
        case '<':
        case '>':
        case '=':
        case '!':
        case '?':
        case '~':
        case '@':
        case '$':
            return true;
        default:
            return false;
    }
}

// 历史行为：同一字符重复 >=2 且不是内置拼写时整体作为自定义符号保留。
static bool is_legacy_custom_char(char c) {
    switch (c) {
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '&':
        case '|':
        case '^':
        case '<':
        case '>':
        case '=':
        case '!':
        case '$':
            return true;
        default:
            return false;
    }
}

static bool is_legacy_custom_run(const std::string& s) {
    if (s.size() < 2 || !is_legacy_custom_char(s[0])) return false;
    for (char c : s)
        if (c != s[0]) return false;
    return true;
}

// 精确的内置拼写 -> token 类型映射（用于符号串切分）。
static bool map_builtin_symbol(const std::string& s, TokenType& out) {
    static const std::unordered_map<std::string, TokenType> kMap = {
        {"+", TokenType::Plus},
        {"-", TokenType::Minus},
        {"*", TokenType::Star},
        {"/", TokenType::Slash},
        {"//", TokenType::SlashSlash},
        {"%", TokenType::Percent},
        {"**", TokenType::StarStar},
        {"&", TokenType::Amp},
        {"&&", TokenType::AmpAmp},
        {"|", TokenType::Pipe},
        {"||", TokenType::PipePipe},
        {"^", TokenType::Caret},
        {"<<", TokenType::Shl},
        {">>", TokenType::Shr},
        {"<", TokenType::Less},
        {">", TokenType::Greater},
        {"<=", TokenType::LessEq},
        {">=", TokenType::GreaterEq},
        {"==", TokenType::EqEq},
        {"!=", TokenType::NotEq},
        {"=", TokenType::Assign},
        {"+=", TokenType::PlusEq},
        {"-=", TokenType::MinusEq},
        {"*=", TokenType::StarEq},
        {"/=", TokenType::SlashEq},
        {"//=", TokenType::SlashSlashEq},
        {"%=", TokenType::PercentEq},
        {"**=", TokenType::StarStarEq},
        {"&=", TokenType::AmpEq},
        {"|=", TokenType::PipeEq},
        {"^=", TokenType::CaretEq},
        {"<<=", TokenType::ShlEq},
        {">>=", TokenType::ShrEq},
        {"=>", TokenType::Arrow},
        {"!", TokenType::Bang},
        {"~", TokenType::Tilde},
        {"@", TokenType::At},
        {"?", TokenType::Question},
        {":", TokenType::Colon},
    };
    auto it = kMap.find(s);
    if (it == kMap.end()) return false;
    out = it->second;
    return true;
}

static std::string trim_str(std::string s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace((unsigned char)s[b])) ++b;
    while (e > b && std::isspace((unsigned char)s[e - 1])) --e;
    return s.substr(b, e - b);
}

Token Lexer::make_symbol_run() {
    int sl = line_, sc = col_;
    size_t sp = pos_;
    while (pos_ < src_.size() && is_custom_op_char(peek())) advance();
    std::string run = src_.substr(sp, pos_ - sp);
    Token t;
    t.line = sl;
    t.col = sc;
    t.text = run;
    TokenType tt;
    if (map_builtin_symbol(run, tt))
        t.type = tt;
    else
        t.type = TokenType::CustomOp;
    return t;
}

Token Lexer::make_word_op() {
    Token t;
    t.type = TokenType::WordOp;
    t.line = line_;
    t.col = col_;
    std::string name;
    while (pos_ < src_.size() &&
           (std::isalnum((unsigned char)peek()) || peek() == '_'))
        name += advance();
    if (name.empty() || peek() != '`') {
        error("unterminated word operator (missing closing '`')");
        while (pos_ < src_.size() && peek() != '\n') advance();
        Token e;
        e.type = TokenType::Error;
        e.line = t.line;
        e.col = t.col;
        e.text = "`" + name;
        return e;
    }
    advance();  // closing backtick
    t.text = name;
    return t;
}

// 扫描一个非空白 token；调用前 pos_ 位于 token 起始处。
Token Lexer::scan_one_token() {
    char c = peek();
    if (std::isdigit((unsigned char)c)) return make_number();
    if (std::isalpha((unsigned char)c) || c == '_')
        return make_identifier_or_keyword();
    if (c == '"') {
        int sl = line_, sc = col_;
        advance();
        Token t = make_string('"');
        t.line = sl;
        t.col = sc;
        return t;
    }
    if (c == '\'') {
        int sl = line_, sc = col_;
        advance();
        Token t = make_char('\'');
        t.line = sl;
        t.col = sc;
        return t;
    }
    if (c == '`') {
        int sl = line_, sc = col_;
        advance();
        Token t = make_word_op();
        t.line = sl;
        t.col = sc;
        return t;
    }
    if (is_custom_op_char(c)) return make_symbol_run();

    int sl = line_, sc = col_;
    Token tok;
    tok.line = sl;
    tok.col = sc;
    auto push = [&](TokenType tt, const std::string& s) {
        tok.type = tt;
        tok.text = s;
        return tok;
    };
    switch (c) {
        case '(':
            advance();
            return push(TokenType::LParen, "(");
        case ')':
            advance();
            return push(TokenType::RParen, ")");
        case '[':
            advance();
            return push(TokenType::LBrack, "[");
        case ']':
            advance();
            return push(TokenType::RBrack, "]");
        case '{':
            advance();
            return push(TokenType::LBrace, "{");
        case '}':
            advance();
            return push(TokenType::RBrace, "}");
        case ',':
            advance();
            return push(TokenType::Comma, ",");
        case ';':
            advance();
            return push(TokenType::Semicolon, ";");
        case ':':
            advance();
            return push(TokenType::Colon, ":");
        case '.':
            advance();
            return push(TokenType::Dot, ".");
        default: {
            std::ostringstream oss;
            oss << "Unexpected character: '" << c << "' (ASCII "
                << (int)(unsigned char)c << ")";
            error(oss.str());
            advance();
            Token err;
            err.type = TokenType::Error;
            err.line = sl;
            err.col = sc;
            err.text = std::string(1, c);
            return err;
        }
    }
}

bool Lexer::at_logical_line_start(size_t start_pos) const {
    for (size_t i = line_start_pos_; i < start_pos; ++i) {
        char c = src_[i];
        if (c != ' ' && c != '\t' && c != '\r') return false;
    }
    return true;
}

bool Lexer::active() const {
    return cond_stack_.empty() ? true : cond_stack_.back().active;
}

void Lexer::expand_identifier(const Token& tok, std::vector<Token>& out,
                              std::vector<std::string>& stack, int depth) {
    auto it = macros_.find(tok.text);
    if (it == macros_.end()) {
        out.push_back(tok);
        return;
    }
    if (depth >= 64) {
        std::ostringstream oss;
        oss << "[Preprocess] " << tok.line << ":" << tok.col
            << ": error: macro expansion exceeded 64 steps (cycle involving '"
            << tok.text << "'?)";
        errors_.push_back(oss.str());
        out.push_back(tok);
        return;
    }
    if (std::find(stack.begin(), stack.end(), tok.text) != stack.end()) {
        std::ostringstream oss;
        oss << "[Preprocess] " << tok.line << ":" << tok.col
            << ": error: macro expansion exceeded 64 steps (cycle involving '"
            << tok.text << "'?)";
        errors_.push_back(oss.str());
        out.push_back(tok);
        return;
    }
    stack.push_back(tok.text);
    Lexer sub(it->second);
    auto body = sub.tokenize_fragment();
    for (auto& bt : body) {
        Token t = bt;
        t.line = tok.line;
        t.col = tok.col;
        if (t.type == TokenType::Identifier && macros_.count(t.text)) {
            if (t.text == tok.text) {
                // `$define A A`：替换列表内的同名 token 不再展开。
                out.push_back(t);
            } else {
                expand_identifier(t, out, stack, depth + 1);
            }
        } else {
            out.push_back(t);
        }
    }
    stack.pop_back();
}

bool Lexer::eval_condition(const std::string& raw, int line, int col) {
    std::string arg = trim_str(raw);
    auto fail = [&](const std::string& msg) {
        std::ostringstream oss;
        oss << "[Preprocess] " << line << ":" << col << ": error: " << msg;
        errors_.push_back(oss.str());
        return false;
    };
    if (arg.size() > 9 && arg.compare(0, 8, "defined(") == 0 &&
        arg.back() == ')') {
        std::string name = trim_str(arg.substr(8, arg.size() - 9));
        return macros_.count(name) != 0;
    }
    if (arg.size() > 10 && arg.compare(0, 9, "!defined(") == 0 &&
        arg.back() == ')') {
        std::string name = trim_str(arg.substr(9, arg.size() - 10));
        return macros_.count(name) == 0;
    }
    size_t eq = arg.find("==");
    if (eq != std::string::npos) {
        std::string lhs = trim_str(arg.substr(0, eq));
        std::string rhs = trim_str(arg.substr(eq + 2));
        if (lhs.empty() || rhs.empty() || rhs.find_first_of(" \t") != std::string::npos)
            return fail("invalid condition; '$if NAME == TOKEN' expects one token");
        auto it = macros_.find(lhs);
        if (it == macros_.end()) return false;
        return trim_str(it->second) == rhs;
    }
    return fail(
        "invalid '$if' condition; expected defined(NAME), !defined(NAME) or "
        "NAME == TOKEN");
}

void Lexer::handle_directive_line(std::vector<Token>& out) {
    (void)out;  // 指令行不产生 token
    int dl = line_, dc = col_;
    advance();  // '$'
    std::string name;
    while (pos_ < src_.size() &&
           (std::isalnum((unsigned char)peek()) || peek() == '_'))
        name += advance();
    // 读取行内参数（保留字符串里的 '#'）
    std::string rest;
    bool in_str = false;
    char quote = 0;
    while (pos_ < src_.size() && peek() != '\n') {
        char ch = advance();
        if (in_str) {
            rest += ch;
            if (ch == '\\' && pos_ < src_.size() && peek() != '\n') {
                rest += advance();
            } else if (ch == quote) {
                in_str = false;
            }
        } else if (ch == '#') {
            while (pos_ < src_.size() && peek() != '\n') advance();
            break;
        } else {
            if (ch == '"' || ch == '\'') {
                in_str = true;
                quote = ch;
            }
            rest += ch;
        }
    }
    std::string arg = trim_str(rest);

    auto pp_error = [&](const std::string& msg) {
        std::ostringstream oss;
        oss << "[Preprocess] " << dl << ":" << dc << ": error: " << msg;
        errors_.push_back(oss.str());
    };

    if (name == "if") {
        CondFrame f;
        f.parent_active = active();
        f.line = dl;
        f.col = dc;
        bool cond = eval_condition(arg, dl, dc);
        f.active = f.parent_active && cond;
        f.taken = f.active;
        cond_stack_.push_back(f);
        return;
    }
    if (name == "elif") {
        if (cond_stack_.empty()) {
            pp_error("'$elif' without matching '$if'");
            return;
        }
        CondFrame& f = cond_stack_.back();
        if (!f.parent_active || f.taken) {
            f.active = false;
        } else {
            bool cond = eval_condition(arg, dl, dc);
            f.active = cond;
            if (cond) f.taken = true;
        }
        return;
    }
    if (name == "else") {
        if (cond_stack_.empty()) {
            pp_error("'$else' without matching '$if'");
            return;
        }
        CondFrame& f = cond_stack_.back();
        f.active = f.parent_active && !f.taken;
        f.taken = true;
        return;
    }
    if (name == "endif") {
        if (cond_stack_.empty()) {
            pp_error("'$endif' without matching '$if'");
            return;
        }
        cond_stack_.pop_back();
        return;
    }

    // 其余指令在未激活分支中不生效。
    if (!active()) return;

    if (name == "define") {
        size_t k = 0;
        while (k < arg.size() &&
               (std::isalnum((unsigned char)arg[k]) || arg[k] == '_'))
            ++k;
        std::string mname = arg.substr(0, k);
        if (mname.empty() ||
            !(std::isalpha((unsigned char)mname[0]) || mname[0] == '_')) {
            pp_error("expected a macro name after '$define'");
            return;
        }
        if (k < arg.size() && arg[k] == '(') {
            pp_error("function-like macros are not supported");
            return;
        }
        if (is_reserved_word(mname)) {
            pp_error("'" + mname + "' cannot be used as a macro name");
            return;
        }
        std::string body = trim_str(arg.substr(k));
        if (!body.empty() && body.back() == ';') {
            body.pop_back();
            body = trim_str(body);
        }
        auto it = macros_.find(mname);
        if (it != macros_.end() && it->second != body) {
            auto pit = macro_pos_.find(mname);
            std::ostringstream oss;
            oss << "[Preprocess] " << dl << ":" << dc << ": error: macro '"
                << mname
                << "' redefined with a different body (first defined at "
                << (pit != macro_pos_.end() ? pit->second.first : 0) << ":"
                << (pit != macro_pos_.end() ? pit->second.second : 0) << ")";
            errors_.push_back(oss.str());
            return;
        }
        macros_[mname] = body;
        if (macro_pos_.find(mname) == macro_pos_.end())
            macro_pos_[mname] = {dl, dc};
        return;
    }
    if (name == "undef") {
        std::string mname = trim_str(arg);
        if (mname.empty() || !macros_.count(mname)) {
            pp_error("'$undef " + mname + "': macro is not defined");
            return;
        }
        macros_.erase(mname);
        macro_pos_.erase(mname);
        return;
    }
    if (name == "error" || name == "warning") {
        Lexer sub(arg);
        auto ts = sub.tokenize_fragment();
        if (ts.size() != 1 || ts[0].type != TokenType::StringLit) {
            pp_error("'$" + name + "' expects a string literal message");
            return;
        }
        const std::string& msg = ts[0].str_val;
        if (name == "warning") {
            std::cerr << "[Preprocess] " << dl << ":" << dc
                      << ": warning: " << msg << "\n";
        } else {
            pp_error(msg);
        }
        return;
    }
    if (name == "use_op") {
        pp_error("'$use_op' is not supported yet (planned for V1.1)");
        return;
    }
    if (name == "pragma") {
        pp_error("'$pragma' is not supported yet");
        return;
    }
    pp_error("unknown directive '$" + name +
             "'; expected "
             "$define/$undef/$if/$elif/$else/$endif/$error/$warning");
}

void Lexer::patch_custom_ops(std::vector<Token>& toks) {
    std::set<std::string> declared;
    for (const auto& d : scan_operator_decls(toks)) declared.insert(d.spelling);

    std::vector<Token> out;
    out.reserve(toks.size());
    for (const auto& t : toks) {
        if (t.type != TokenType::CustomOp) {
            out.push_back(t);
            continue;
        }
        if (declared.count(t.text) || t.text == "$" ||
            is_legacy_custom_run(t.text)) {
            out.push_back(t);
            continue;
        }
        // 未声明：按内置拼写贪心最长切分（保证 a=-1 / a<<-1 等既有写法不变）。
        size_t i = 0;
        while (i < t.text.size()) {
            bool matched = false;
            for (size_t len = 3; len >= 1; --len) {
                if (i + len > t.text.size()) continue;
                std::string seg = t.text.substr(i, len);
                TokenType tt;
                if (map_builtin_symbol(seg, tt)) {
                    Token nt;
                    nt.type = tt;
                    nt.text = seg;
                    nt.line = t.line;
                    nt.col = t.col + static_cast<int>(i);
                    out.push_back(nt);
                    i += len;
                    matched = true;
                    break;
                }
                if (len == 1) break;
            }
            if (!matched) {
                Token nt;
                nt.type = TokenType::CustomOp;
                nt.text = t.text.substr(i, 1);
                nt.line = t.line;
                nt.col = t.col + static_cast<int>(i);
                out.push_back(nt);
                ++i;
            }
        }
    }
    toks.swap(out);
}

std::vector<Token> Lexer::tokenize_fragment() {
    std::vector<Token> out;
    pos_ = 0;
    line_ = 1;
    col_ = 1;
    line_start_pos_ = 0;
    while (pos_ < src_.size()) {
        skip_whitespace_and_comments();
        if (pos_ >= src_.size()) break;
        out.push_back(scan_one_token());
    }
    return out;
}

std::vector<Token> Lexer::tokenize() {
    std::vector<Token> toks;
    pos_ = 0;
    line_ = 1;
    col_ = 1;
    line_start_pos_ = 0;
    errors_.clear();
    macros_.clear();
    macro_pos_.clear();
    cond_stack_.clear();
    while (pos_ < src_.size()) {
        skip_whitespace_and_comments();
        if (pos_ >= src_.size()) break;
        size_t start_pos = pos_;
        char c = peek();

        // 行首 '$' + 字母 => 编译期指令行（不产生 token）。
        if (c == '$' && at_logical_line_start(start_pos) &&
            (std::isalpha((unsigned char)peek(1)) || peek(1) == '_')) {
            handle_directive_line(toks);
            continue;
        }

        Token tok = scan_one_token();
        if (!active()) continue;  // 未激活分支：不产出 token
        if (tok.type == TokenType::Identifier && macros_.count(tok.text)) {
            std::vector<std::string> stack;
            expand_identifier(tok, toks, stack, 0);
        } else {
            toks.push_back(tok);
        }
    }
    if (!cond_stack_.empty()) {
        const CondFrame& f = cond_stack_.front();
        std::ostringstream oss;
        oss << "[Preprocess] " << f.line << ":" << f.col
            << ": error: unterminated '$if' (opened at " << f.line << ":"
            << f.col << ")";
        errors_.push_back(oss.str());
    }
    patch_custom_ops(toks);
    Token eof;
    eof.type = TokenType::EndOfFile;
    eof.line = line_;
    eof.col = col_;
    eof.text = "EOF";
    toks.push_back(eof);
    return toks;
}

}  // namespace vortex
