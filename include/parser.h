#ifndef VORTEX_PARSER_H
#define VORTEX_PARSER_H

#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "ast.h"
#include "lexer.h"
#include "op_table.h"

namespace vortex {

class Parser {
   public:
    explicit Parser(std::vector<Token> tokens);

    std::unique_ptr<Program> parse_program();

    const std::vector<std::string>& errors() const { return errors_; }

   private:
    struct OpDeclState {
        bool has_bind = false;
        int prec = kDefaultCustomPrec;
        OpAssoc assoc = OpAssoc::Left;
        bool prefix = false;
        bool infix = false;
        bool postfix = false;
        bool index = false;
        int line = 0;
        int col = 0;
    };

    std::vector<Token> toks_;
    size_t pos_ = 0;
    std::vector<std::string> errors_;

    // 已解析到的 operator 声明（拼写 -> 形态/bind），以及重复签名位置。
    std::unordered_map<std::string, OpDeclState> op_decls_;
    std::unordered_map<std::string, std::pair<int, int>> op_sig_pos_;
    bool allow_unknown_ops_ = false;

    const OpDeclState* find_op_decl(const std::string& spelling) const;
    void register_operator_decl(const OperatorDeclStmt* stmt,
                                const Token& spelling_tok);
    bool token_spelling(const Token& t, std::string& out) const;

    const Token& peek(size_t off = 0) const;
    TokenType peek_t(size_t off = 0) const { return peek(off).type; }
    Token advance();
    bool check(TokenType t) const { return peek_t() == t; }
    bool match(TokenType t);
    Token expect(TokenType t, const std::string& what = {});
    // Statement terminator: an explicit ';' or an implicit end at a line break.
    void end_stmt();
    [[noreturn]] void error(const std::string& msg);

    // ==== 语句 ====
    StmtPtr parse_stmt();
    StmtPtr parse_decl_or_stmt();  // 可能以 type keyword 开头
    std::unique_ptr<BlockStmt> parse_block();
    std::vector<StmtPtr> parse_stmt_list_until(
        TokenType end);  // 直到 } 或 EOF，但不消费
    StmtPtr parse_var_decl(TypeSpecPtr type_hint = nullptr);
    StmtPtr parse_const_decl();
    StmtPtr parse_if();
    StmtPtr parse_for();
    StmtPtr parse_while();
    StmtPtr parse_assert();
    StmtPtr parse_match();
    StmtPtr parse_class();
    StmtPtr parse_del();
    StmtPtr parse_global_decl();
    StmtPtr parse_operator_decl();
    StmtPtr parse_function_def();
    // <返回类型> name(形参){体} / auto name(形参){体}（auto
    // 则自动推导返回类型）
    StmtPtr parse_function_def_typed(TypeSpecPtr ret);
    // 函数定义公共部分：名字 + 形参 + 体
    StmtPtr parse_function_def_body(std::unique_ptr<FunctionDefStmt> stmt);
    StmtPtr parse_import();
    StmtPtr parse_try();
    StmtPtr parse_raise();
    StmtPtr parse_extdef();
    StmtPtr parse_expr_as_stmt(ExprPtr first_expr = nullptr);

    // ==== 表达式（优先级爬升） ====
    ExprPtr parse_expr();
    ExprPtr parse_assign();   // =, +=, ... (lowest)
    ExprPtr parse_ternary();  // ?:
    ExprPtr parse_binary(int min_prec);  // 内置 + 自定义（bind 驱动）
    bool bin_op_info(const Token& t, int& prec, OpAssoc& assoc,
                     std::string& spelling);
    ExprPtr parse_unary();    // @ ~ ! - + 自定义前缀
    ExprPtr parse_postfix();  // () [] . 自定义后缀
    ExprPtr parse_primary();
    ExprPtr parse_atom();  // 括号、字面量、标识符、列表、字典初始化

    // 类型解析
    TypeSpecPtr parse_type_spec();
    ParamDeclPtr parse_param_decl();

    // lambda
    ExprPtr parse_lambda();
};

}  // namespace vortex

#endif  // VORTEX_PARSER_H
