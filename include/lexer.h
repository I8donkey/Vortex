#ifndef VORTEX_LEXER_H
#define VORTEX_LEXER_H

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

namespace vortex {

enum class TokenType {
    // 字面量
    IntLit,
    FloatLit,
    ExtFloatLit,
    CharLit,
    UnicharLit,
    StringLit,
    UniStringLit,
    TrueLit,
    FalseLit,
    NoneLit,

    // 标识符 / 关键字
    Identifier,
    Kw_def,
    Kw_const,
    Kw_del,
    Kw_if,
    Kw_else,
    Kw_elif,
    Kw_for,
    Kw_while,
    Kw_break,
    Kw_continue,
    Kw_return,
    Kw_lambda,
    Kw_import,
    Kw_from,
    Kw_as,
    Kw_in,
    Kw_is,
    Kw_global,
    Kw_try,
    Kw_catch,
    Kw_finally,
    Kw_assert,
    Kw_match,
    Kw_case,
    Kw_default,
    Kw_class,
    Kw_operator,
    Kw_and,
    Kw_or,
    Kw_not,
    Kw_raise,
    Kw_extdef,

    // 类型关键字（用于声明）
    Typ_int,
    Typ_uint,
    Typ_short,
    Typ_ushort,
    Typ_long,
    Typ_ulong,
    Typ_float,
    Typ_double,
    Typ_char,
    Typ_unichar,
    Typ_memadr,
    Typ_bool,
    Typ_str,
    Typ_unistr,
    Typ_bin,
    Typ_list,
    Typ_stack,
    Typ_queue,
    Typ_set,
    Typ_undset,
    Typ_dict,
    Typ_pair,
    Typ_tuple,
    Typ_object,
    Typ_function,
    Typ_auto,
    Typ_extfloat,

    // 标点
    LParen,
    RParen,  // ( )
    LBrack,
    RBrack,  // [ ]
    LBrace,
    RBrace,  // { }
    Comma,
    Semicolon,
    Colon,
    Dot,
    At,
    Tilde,
    Bang,
    Question,
    Arrow,

    // 运算符（单/双/多字符）
    Plus,
    Minus,
    Star,
    Slash,
    SlashSlash,
    Percent,
    StarStar,
    Amp,
    Pipe,
    Caret,
    Shl,
    Shr,
    AmpAmp,
    PipePipe,
    EqEq,
    NotEq,
    Less,
    Greater,
    LessEq,
    GreaterEq,
    Assign,
    PlusEq,
    MinusEq,
    StarEq,
    SlashEq,
    SlashSlashEq,
    PercentEq,
    StarStarEq,
    AmpEq,
    PipeEq,
    CaretEq,
    ShlEq,
    ShrEq,
    // 自定义运算符符号（如 "++++"、"$"、"$$"）；text 保存完整符号
    CustomOp,
    // 字母（词形）运算符：`delta`；text 保存去反引号后的名字
    WordOp,

    // 特殊
    EndOfFile,
    Error,
};

struct Token {
    TokenType type;
    std::string text;     // 原始文本
    std::string str_val;  // 字符串字面量（已去引号转义）
    long long int_val = 0;
    unsigned long long uint_val = 0;
    double float_val = 0.0;
    int char_val = 0;
    bool bool_val = false;
    int line = 1;
    int col = 1;
};

class Lexer {
   public:
    explicit Lexer(std::string source);
    std::vector<Token> tokenize();

    // 宏替换列表等"片段"的裸词法扫描：不处理 $ 指令、不展开宏。
    // 供 tokenize() 内部展开宏时使用。
    std::vector<Token> tokenize_fragment();

    // 错误信息
    const std::vector<std::string>& errors() const { return errors_; }

   private:
    struct CondFrame {
        bool parent_active = true;
        bool active = true;
        bool taken = false;  // 本 if/elif 链是否已有分支命中
        int line = 1;
        int col = 1;
    };

    std::string src_;
    size_t pos_ = 0;
    int line_ = 1;
    int col_ = 1;
    size_t line_start_pos_ = 0;  // 当前逻辑行起点（用于识别行首 $ 指令）
    std::vector<std::string> errors_;

    // 编译期指令状态（按文件隔离：每个 Lexer 实例一份）
    std::unordered_map<std::string, std::string> macros_;
    std::unordered_map<std::string, std::pair<int, int>> macro_pos_;
    std::vector<CondFrame> cond_stack_;

    char peek(size_t off = 0) const;
    char advance();
    bool match(char c);
    void skip_whitespace_and_comments();
    void error(const std::string& msg);

    Token make(TokenType t, const std::string& text = {});
    Token make_number();
    Token make_string(char quote);
    Token make_char(char quote);
    Token make_identifier_or_keyword();
    Token make_word_op();
    Token make_symbol_run();
    Token scan_one_token();

    // ---- $ 指令 ----
    bool at_logical_line_start(size_t start_pos) const;
    bool active() const;
    void handle_directive_line(std::vector<Token>& out);
    bool eval_condition(const std::string& arg, int line, int col);
    void expand_identifier(const Token& tok, std::vector<Token>& out,
                           std::vector<std::string>& stack, int depth);
    void patch_custom_ops(std::vector<Token>& toks);
};

// 工具
std::string token_type_name(TokenType t);
bool is_type_keyword(TokenType t);
std::string token_type_name_str(TokenType t);

}  // namespace vortex

#endif  // VORTEX_LEXER_H
