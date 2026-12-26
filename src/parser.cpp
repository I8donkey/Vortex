#include "parser.h"

#include <cctype>
#include <sstream>
#include <stdexcept>

#include "op_scan.h"
#include "op_table.h"

namespace vortex {

Parser::Parser(std::vector<Token> tokens) : toks_(std::move(tokens)) {
    // 有 import 的文件可能使用模块导出的自定义运算符；解析期无法预读模块，
    // 因此对未知自定义拼写放宽（按默认优先级 5），由运行/代码生成阶段校验。
    for (const auto& t : toks_) {
        if (t.type == TokenType::Kw_import || t.type == TokenType::Kw_from) {
            allow_unknown_ops_ = true;
            break;
        }
    }
}

const Token& Parser::peek(size_t off) const {
    size_t i = pos_ + off;
    return i < toks_.size() ? toks_[i] : toks_.back();
}
Token Parser::advance() { return toks_[pos_++]; }
bool Parser::match(TokenType t) {
    if (check(t)) {
        advance();
        return true;
    }
    return false;
}
Token Parser::expect(TokenType t, const std::string& what) {
    if (check(t)) return advance();
    std::ostringstream oss;
    oss << "[" << peek().line << ":" << peek().col << "] "
        << "Expected " << (what.empty() ? token_type_name_str(t) : what)
        << " but got '" << peek().text << "' (" << token_type_name_str(peek_t())
        << ")";
    error(oss.str());
    return {};
}

void Parser::error(const std::string& msg) {
    errors_.push_back(msg);
    throw std::runtime_error(msg);
}

// Statement terminator: an explicit ';' or an implicit end at a line break.
// This keeps semicolons optional for one-statement-per-line code while still
// rejecting two statements separated only by whitespace on the same line.
void Parser::end_stmt() {
    if (check(TokenType::Semicolon)) {
        advance();
        return;
    }
    if (check(TokenType::EndOfFile) || check(TokenType::RBrace)) return;
    if (pos_ > 0 && peek().line > toks_[pos_ - 1].line) return;
    std::ostringstream oss;
    oss << "[" << peek().line << ":" << peek().col << "] Expected ; but got '"
        << peek().text << "' (" << token_type_name_str(peek_t()) << ")";
    error(oss.str());
}

// operator 重载允许的内置符号 token（禁止集合见 op_table.h）。
static bool is_overloadable_op(TokenType t) {
    switch (t) {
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

bool Parser::token_spelling(const Token& t, std::string& out) const {
    if (t.type == TokenType::CustomOp || t.type == TokenType::WordOp) {
        out = t.text;
        return true;
    }
    if (is_overloadable_op(t.type)) {
        out = token_type_name_str(t.type);
        return true;
    }
    return false;
}

const Parser::OpDeclState* Parser::find_op_decl(const std::string& s) const {
    auto it = op_decls_.find(s);
    return it == op_decls_.end() ? nullptr : &it->second;
}

// ======= helpers =======
static bool is_assign_op(TokenType t) {
    switch (t) {
        case TokenType::Assign:
        case TokenType::PlusEq:
        case TokenType::MinusEq:
        case TokenType::StarEq:
        case TokenType::SlashEq:
        case TokenType::SlashSlashEq:
        case TokenType::PercentEq:
        case TokenType::StarStarEq:
        case TokenType::AmpEq:
        case TokenType::PipeEq:
        case TokenType::CaretEq:
        case TokenType::ShlEq:
        case TokenType::ShrEq:
            return true;
        default:
            return false;
    }
}

static std::string assign_op_str(TokenType t) { return token_type_name_str(t); }

// ======= statements =======
std::unique_ptr<Program> Parser::parse_program() {
    auto prog = std::make_unique<Program>();
    while (!check(TokenType::EndOfFile)) {
        try {
            Token start = peek();
            auto s = parse_stmt();
            if (s) {
                s->line = start.line;
                s->col = start.col;
                prog->stmts.push_back(std::move(s));
            }
        } catch (const std::runtime_error& e) {
            // Error recovery: skip until a semicolon or a closing brace.
            while (!check(TokenType::EndOfFile) &&
                   !check(TokenType::Semicolon) && !check(TokenType::RBrace))
                advance();
            // Always consume the stop token. Otherwise, when recovery lands on
            // a stray '}', the outer loop would re-parse from the same position
            // and spin forever.
            if (check(TokenType::Semicolon) || check(TokenType::RBrace))
                advance();
        }
    }
    return prog;
}

StmtPtr Parser::parse_stmt() {
    // 跳过多余分号
    while (match(TokenType::Semicolon)) {
    }
    if (check(TokenType::EndOfFile)) return nullptr;

    // if / for / while / def / import / try / return / break / continue / del /
    // const
    if (check(TokenType::Kw_if)) return parse_if();
    if (check(TokenType::Kw_for)) return parse_for();
    if (check(TokenType::Kw_while)) return parse_while();
    if (check(TokenType::Kw_assert)) return parse_assert();
    if (check(TokenType::Kw_match)) return parse_match();
    if (check(TokenType::Kw_class)) return parse_class();
    // `def operator(...)` is an overload declaration, not a plain function.
    if (check(TokenType::Kw_def) && peek_t(1) == TokenType::Kw_operator)
        return parse_operator_decl();
    if (check(TokenType::Kw_def)) return parse_function_def();
    if (check(TokenType::Kw_import) || check(TokenType::Kw_from))
        return parse_import();
    if (check(TokenType::Kw_try)) return parse_try();
    if (check(TokenType::Kw_raise)) return parse_raise();
    if (check(TokenType::Kw_extdef)) return parse_extdef();
    if (check(TokenType::Kw_break)) {
        advance();
        end_stmt();
        return std::make_unique<BreakStmt>();
    }
    if (check(TokenType::Kw_continue)) {
        advance();
        end_stmt();
        return std::make_unique<ContinueStmt>();
    }
    if (check(TokenType::Kw_return)) {
        advance();
        ExprPtr v;
        if (!check(TokenType::Semicolon)) v = parse_expr();
        end_stmt();
        return std::make_unique<ReturnStmt>(std::move(v));
    }
    if (check(TokenType::Kw_del)) return parse_del();
    if (check(TokenType::Kw_global)) return parse_global_decl();
    if (check(TokenType::Kw_const)) return parse_const_decl();
    if (check(TokenType::Kw_lambda)) {
        // 顶层 lambda 语句不常见，但允许
        auto e = parse_lambda();
        return parse_expr_as_stmt(std::move(e));
    }

    // operator 重载声明（只能顶层）：<类型> operator ...
    if ((is_type_keyword(peek_t()) || check(TokenType::Identifier)) &&
        peek_t(1) == TokenType::Kw_operator) {
        return parse_operator_decl();
    }
    // 带返回类型的函数定义：<类型> 名字 ( 形参 ) { 体 }（auto
    // 亦可，自动推导返回类型）
    // 泛型返回类型（pair<int, str> f(...)）会把 '(' 藏在参数表之后，因此先
    // 试探性解析类型再判断，必要时回退。
    if (is_type_keyword(peek_t())) {
        size_t save = pos_;
        (void)parse_type_spec();
        const bool is_fn_def = check(TokenType::Identifier) &&
                               peek_t(1) == TokenType::LParen;
        pos_ = save;
        if (is_fn_def) {
            auto ret = parse_type_spec();
            return parse_function_def_typed(std::move(ret));
        }
    }
    // 变量声明或表达式：检查下一个标识符后面是否是另一个标识符（声明形式:
    // typename x;） 或者是 type keyword 开头
    if (is_type_keyword(peek_t())) {
        return parse_decl_or_stmt();
    }
    // 普通语句 = 表达式 或 赋值 或 声明 int a=1;
    return parse_decl_or_stmt();
}

StmtPtr Parser::parse_decl_or_stmt() {
    // 可能：<type-keyword> [generic] <identifier> (, <identifier>)* [= init] ;
    // 或者：<identifier> = ... ;（赋值）
    // 或者：<expression> ;（表达式语句，如 call）
    // 为简单起见：先尝试解析一个表达式（可能是 type keyword
    // 做标识符的情况会失败回退） 策略：若第一个 token 是 type-keyword 且第二个
    // token 是 Identifier / type-keyword / '*'（删除所有）/ '(' / ','
    // 的情况下按声明走
    if (is_type_keyword(peek_t())) {
        TokenType first = peek_t();
        // 看第二个 token：若为 Identifier 或 '*' 或 ',' 或 '[' 则认为是声明
        TokenType nxt = peek_t(1);
        if (nxt == TokenType::Identifier || nxt == TokenType::Star ||
            nxt == TokenType::Comma || nxt == TokenType::LBrack ||
            nxt == TokenType::Tilde || nxt == TokenType::At ||
            is_type_keyword(nxt) || nxt == TokenType::Typ_object ||
            nxt == TokenType::Less) {
            // '<' starts a generic type (e.g. list<int> values), so this is a
            // declaration even though the token after '>' is the name.
            return parse_var_decl();
        }
        // 否则：作为标识符（如 str(...) 转型或调用）
        // 进入 parse_expr_as_stmt
    }
    // 用户类名声明：<ClassName> <var> (= ...) ;   （如 Point p = Point(3,4);）
    if (peek_t() == TokenType::Identifier &&
        peek(1).type == TokenType::Identifier) {
        std::string cls = peek().text;
        advance();  // 消费类名作为类型
        return parse_var_decl(std::make_unique<TypeSpec>(cls));
    }
    auto e = parse_expr();
    return parse_expr_as_stmt(std::move(e));
}

StmtPtr Parser::parse_expr_as_stmt(ExprPtr first_expr) {
    ExprPtr e = first_expr ? std::move(first_expr) : parse_expr();
    // 检查是否是赋值目标
    if (is_assign_op(peek_t())) {
        std::string op = assign_op_str(advance().type);
        auto v = parse_expr();
        e = std::make_unique<AssignOpExpr>(op, std::move(e), std::move(v));
    }
    end_stmt();
    // 如果根是 AssignOpExpr -> AssignStmt，否则 ExprStmt
    if (e && e->kind == ExprKind::AssignOp) {
        return std::make_unique<AssignStmt>(std::move(e));
    }
    return std::make_unique<ExprStmt>(std::move(e));
}

StmtPtr Parser::parse_var_decl(TypeSpecPtr type_hint) {
    TypeSpecPtr type;
    if (type_hint)
        type = std::move(type_hint);
    else
        type = parse_type_spec();
    const std::string tname = type ? type->base_name : std::string();

    auto stmt = std::make_unique<VarDeclStmt>();
    stmt->type = std::move(type);

    // 解构声明：auto [a, b, c] = 表达式;
    if (check(TokenType::LBrack)) {
        if (tname != "auto")
            error(
                "destructuring declaration requires 'auto' (e.g. auto [a, b] = "
                "expr;)");
        advance();
        while (true) {
            Token n = expect(TokenType::Identifier, "variable name");
            stmt->names.push_back({n.text, nullptr});
            if (!match(TokenType::Comma)) break;
        }
        expect(TokenType::RBrack);
        expect(TokenType::Assign);
        stmt->destructuring = true;
        stmt->unpack_init = parse_expr();
        end_stmt();
        return stmt;
    }

    // 读取多个 (name [= init])
    while (true) {
        if (check(TokenType::Star) && stmt->names.empty()) {
            // del *; 不是声明场景；这里不处理
        }
        // Reference ('~') / address ('@') sigil before the declared name.
        char sigil = 0;
        if (check(TokenType::Tilde)) {
            sigil = '~';
            advance();
        } else if (check(TokenType::At)) {
            sigil = '@';
            advance();
        }
        Token n = expect(TokenType::Identifier, "variable name");
        std::string name = n.text;
        ExprPtr init;
        if (match(TokenType::Assign)) {
            // Brace initializers for pair/tuple are positional element lists,
            // not set literals: pair<int, str> p = {42, "hello"};
            if ((tname == "pair" || tname == "tuple") &&
                check(TokenType::LBrace)) {
                advance();
                std::vector<ExprPtr> args;
                if (!check(TokenType::RBrace)) {
                    args.push_back(parse_expr());
                    while (match(TokenType::Comma)) {
                        if (check(TokenType::RBrace)) break;
                        args.push_back(parse_expr());
                    }
                }
                expect(TokenType::RBrace);
                const char* factory =
                    tname == "pair" ? "make_pair" : "make_tuple";
                init = std::make_unique<CallExpr>(
                    std::make_unique<IdentifierExpr>(factory),
                    std::move(args));
            } else {
                init = parse_expr();
            }
        }
        stmt->names.push_back({name, std::move(init)});
        stmt->sigils.push_back(sigil);
        if (!match(TokenType::Comma)) break;
    }
    end_stmt();
    // auto 必须有初值（类型由初值推导）
    if (tname == "auto") {
        for (auto& [nm, init] : stmt->names)
            if (!init)
                error("'auto' variable '" + nm + "' requires an initializer");
    }
    return stmt;
}

StmtPtr Parser::parse_const_decl() {
    expect(TokenType::Kw_const);
    auto stmt = std::make_unique<ConstDeclStmt>();
    // 支持两种写法：
    //   const <type> <name> = value;   （显式类型）
    //   const <name> = value;          （类型推导，省略类型）
    if (!(peek_t() == TokenType::Identifier &&
          peek(1).type == TokenType::Assign)) {
        stmt->type = parse_type_spec();
    }
    Token n = expect(TokenType::Identifier, "constant name");
    stmt->name = n.text;
    expect(TokenType::Assign);
    stmt->value = parse_expr();
    end_stmt();
    return stmt;
}

std::unique_ptr<BlockStmt> Parser::parse_block() {
    auto blk = std::make_unique<BlockStmt>();
    expect(TokenType::LBrace);
    while (!check(TokenType::RBrace) && !check(TokenType::EndOfFile)) {
        Token start = peek();
        auto s = parse_stmt();
        if (s) {
            s->line = start.line;
            s->col = start.col;
            blk->stmts.push_back(std::move(s));
        }
    }
    expect(TokenType::RBrace);
    return blk;
}

StmtPtr Parser::parse_if() {
    auto stmt = std::make_unique<IfStmt>();
    expect(TokenType::Kw_if);
    expect(TokenType::LParen);
    stmt->cond = parse_expr();
    expect(TokenType::RParen);
    stmt->then_body = parse_block();
    // `elif (...)` and `else if (...)` are equivalent chained conditions.
    for (;;) {
        if (match(TokenType::Kw_elif)) {
            IfStmt::Elif e;
            expect(TokenType::LParen);
            e.cond = parse_expr();
            expect(TokenType::RParen);
            e.body = parse_block();
            stmt->elif_list.push_back(std::move(e));
            continue;
        }
        if (match(TokenType::Kw_else)) {
            if (check(TokenType::Kw_if)) {
                advance();  // consume the 'if' of 'else if'
                IfStmt::Elif e;
                expect(TokenType::LParen);
                e.cond = parse_expr();
                expect(TokenType::RParen);
                e.body = parse_block();
                stmt->elif_list.push_back(std::move(e));
                continue;
            }
            stmt->else_body = parse_block();
        }
        break;
    }
    return stmt;
}

StmtPtr Parser::parse_for() {
    auto stmt = std::make_unique<ForInStmt>();
    expect(TokenType::Kw_for);
    expect(TokenType::LParen);
    Token n = expect(TokenType::Identifier, "loop variable");
    stmt->var = n.text;
    expect(TokenType::Kw_in);
    stmt->container = parse_expr();
    expect(TokenType::RParen);
    stmt->body = parse_block();
    return stmt;
}

StmtPtr Parser::parse_while() {
    auto stmt = std::make_unique<WhileStmt>();
    expect(TokenType::Kw_while);
    expect(TokenType::LParen);
    stmt->cond = parse_expr();
    expect(TokenType::RParen);
    stmt->body = parse_block();
    return stmt;
}

StmtPtr Parser::parse_assert() {
    auto stmt = std::make_unique<AssertStmt>();
    expect(TokenType::Kw_assert);
    bool paren = false;
    if (check(TokenType::LParen)) {
        advance();
        paren = true;
    }
    stmt->cond = parse_expr();
    if (match(TokenType::Comma)) {
        stmt->message = parse_expr();
    }
    if (paren) expect(TokenType::RParen);
    end_stmt();
    return stmt;
}

// match <expr> { case <pattern>: { body } ... [default: { body }] }
StmtPtr Parser::parse_match() {
    auto stmt = std::make_unique<MatchStmt>();
    expect(TokenType::Kw_match);
    if (match(TokenType::LParen)) {
        stmt->subject = parse_expr();
        expect(TokenType::RParen);
    } else {
        stmt->subject = parse_expr();
    }
    expect(TokenType::LBrace);
    while (!check(TokenType::RBrace) && !check(TokenType::EndOfFile)) {
        MatchStmt::Case cs;
        if (match(TokenType::Kw_default)) {
            cs.pattern = nullptr;  // 通配
        } else {
            expect(TokenType::Kw_case);
            cs.pattern = parse_expr();
        }
        expect(TokenType::Colon);
        cs.body = parse_block();
        stmt->cases.push_back(std::move(cs));
    }
    expect(TokenType::RBrace);
    return stmt;
}

// class Name(Father) { [type field;]* [def method(...){...}]* }
// Father 可省略；单继承
StmtPtr Parser::parse_class() {
    auto stmt = std::make_unique<ClassDeclStmt>();
    expect(TokenType::Kw_class);
    stmt->name = expect(TokenType::Identifier, "class name").text;
    // 可选父类：class Name(Father) { ... }
    if (match(TokenType::LParen)) {
        stmt->parent = expect(TokenType::Identifier, "parent class name").text;
        expect(TokenType::RParen);
    }
    expect(TokenType::LBrace);
    while (!check(TokenType::RBrace) && !check(TokenType::EndOfFile)) {
        if (check(TokenType::Kw_operator) ||
            ((is_type_keyword(peek_t()) || check(TokenType::Identifier)) &&
             peek_t(1) == TokenType::Kw_operator))
            error(
                "operator declarations cannot be written inside a class; put "
                "them at "
                "top level");
        if (check(TokenType::Kw_def)) {
            auto fn = parse_function_def();
            auto* fd = static_cast<FunctionDefStmt*>(fn.release());
            stmt->methods.push_back(std::unique_ptr<FunctionDefStmt>(fd));
        } else if (is_type_keyword(peek_t())) {
            // <返回类型> name(形参) { 体 } / auto name(形参) { 体 }
            // Generic return types hide the '(' behind the parameter list, so
            // probe the type spec first and rewind when it is a field.
            size_t save = pos_;
            (void)parse_type_spec();
            const bool is_method = check(TokenType::Identifier) &&
                                   peek_t(1) == TokenType::LParen;
            pos_ = save;
            if (is_method) {
                auto ret = parse_type_spec();
                auto fn = parse_function_def_typed(std::move(ret));
                auto* fd = static_cast<FunctionDefStmt*>(fn.release());
                stmt->methods.push_back(std::unique_ptr<FunctionDefStmt>(fd));
            } else {
                ClassDeclStmt::Field f;
                f.type = parse_type_spec()->base_name;
                f.name = expect(TokenType::Identifier, "field name").text;
                end_stmt();
                stmt->fields.push_back(std::move(f));
            }
        } else {
            // 字段声明: [type] name ;
            ClassDeclStmt::Field f;
            if (is_type_keyword(peek_t())) {
                f.type = parse_type_spec()->base_name;
            } else {
                f.type = "object";
            }
            f.name = expect(TokenType::Identifier, "field name").text;
            end_stmt();
            stmt->fields.push_back(std::move(f));
        }
    }
    expect(TokenType::RBrace);
    return stmt;
}

// 顶层 operator 重载声明
//   前缀：<返回类型> operator(<优先级>) [bind(...)] 运算符 类型 形参 { 体 }
//   二元：<返回类型> operator(<优先级>) [bind(...)] 类型 形参 运算符 类型 形参 { 体 }
//   后缀：<返回类型> operator(<优先级>) 类型 形参 运算符 { 体 }
//   方括号：<返回类型> operator(<优先级>) 类型 形参 [ 类型 形参 ] { 体 }
// `def operator(...)` 表示无显式返回类型；省略 (优先级) 时默认为 1。
static bool is_op_symbol_token(TokenType t) {
    return t == TokenType::CustomOp || t == TokenType::WordOp ||
           is_overloadable_op(t);
}

static const char* assoc_name(char a) {
    if (a == 'r') return "right";
    if (a == 'n') return "none";
    return "left";
}

// 能出现在"拼写位置"的任何 token（含禁止集合），用于给出准确诊断。
static bool any_spelling_token(const Token& t, std::string& out) {
    if (t.type == TokenType::CustomOp || t.type == TokenType::WordOp) {
        out = t.text;
        return true;
    }
    if (is_overloadable_op(t.type)) {
        out = token_type_name_str(t.type);
        return true;
    }
    switch (t.type) {
        case TokenType::Assign:
        case TokenType::PlusEq:
        case TokenType::MinusEq:
        case TokenType::StarEq:
        case TokenType::SlashEq:
        case TokenType::SlashSlashEq:
        case TokenType::PercentEq:
        case TokenType::StarStarEq:
        case TokenType::AmpEq:
        case TokenType::PipeEq:
        case TokenType::CaretEq:
        case TokenType::ShlEq:
        case TokenType::ShrEq:
        case TokenType::Tilde:
        case TokenType::At:
        case TokenType::Question:
        case TokenType::Colon:
        case TokenType::Arrow:
        case TokenType::Dot:
        case TokenType::Kw_and:
        case TokenType::Kw_or:
        case TokenType::Kw_not:
            out = t.text;
            return true;
        default:
            return false;
    }
}

static std::string forbidden_why(const std::string& sp) {
    std::string why;
    if (is_forbidden_op_spelling(sp, &why)) return why;
    return {};
}

void Parser::register_operator_decl(const OperatorDeclStmt* stmt,
                                    const Token& spelling_tok) {
    const std::string& sp = stmt->op;
    const char assoc = stmt->bind_assoc;
    auto it = op_decls_.find(sp);
    if (it == op_decls_.end()) {
        OpDeclState st;
        st.has_bind = stmt->has_bind;
        st.prec = stmt->bind_prec;
        st.assoc = assoc == 'r'   ? OpAssoc::Right
                   : assoc == 'n' ? OpAssoc::None
                                  : OpAssoc::Left;
        st.line = spelling_tok.line;
        st.col = spelling_tok.col;
        op_decls_[sp] = st;
    } else {
        OpDeclState& st = it->second;
        const bool conflict =
            st.has_bind != stmt->has_bind ||
            (stmt->has_bind && (st.prec != stmt->bind_prec ||
                                st.assoc != (assoc == 'r'   ? OpAssoc::Right
                                             : assoc == 'n' ? OpAssoc::None
                                                            : OpAssoc::Left)));
        if (conflict) {
            std::ostringstream oss;
            oss << "[" << spelling_tok.line << ":" << spelling_tok.col
                << "] conflicting precedence for '" << sp << "': ";
            if (stmt->has_bind)
                oss << "bind(" << stmt->bind_prec << ","
                    << assoc_name(stmt->bind_assoc) << ") here";
            else
                oss << "no bind here";
            oss << ", ";
            if (st.has_bind)
                oss << "bind(" << st.prec << ","
                    << assoc_name(st.assoc == OpAssoc::Right
                                      ? 'r'
                                      : st.assoc == OpAssoc::None ? 'n' : 'l')
                    << ") at " << st.line << ":" << st.col;
            else
                oss << "declared without bind at " << st.line << ":" << st.col;
            error(oss.str());
        }
    }
    OpDeclState& st = op_decls_[sp];
    switch (stmt->form) {
        case 'p':
            st.prefix = true;
            break;
        case 's':
            st.postfix = true;
            break;
        case 'x':
            st.index = true;
            break;
        default:
            st.infix = true;
            break;
    }

    const bool binary = (stmt->form == 'b' || stmt->form == 'x');
    std::string sig = sp + "#" + stmt->form + "#" +
                      canon_op_type_name(stmt->left_type);
    if (binary) sig += "#" + canon_op_type_name(stmt->right_type);
    auto pit = op_sig_pos_.find(sig);
    if (pit != op_sig_pos_.end()) {
        std::ostringstream oss;
        oss << "[" << spelling_tok.line << ":" << spelling_tok.col
            << "] duplicate operator declaration for '" << sp << "'("
            << stmt->left_type;
        if (binary) oss << "," << stmt->right_type;
        oss << "); first declared at " << pit->second.first << ":"
            << pit->second.second;
        error(oss.str());
    }
    op_sig_pos_[sig] = {spelling_tok.line, spelling_tok.col};
}

StmtPtr Parser::parse_operator_decl() {
    auto stmt = std::make_unique<OperatorDeclStmt>();
    if (check(TokenType::Kw_def)) {
        advance();
        stmt->ret_type = "object";  // no explicit return type
    } else {
        stmt->ret_type = parse_type_spec()->base_name;
    }
    expect(TokenType::Kw_operator, "operator");
    if (match(TokenType::LParen)) {
        Token p = expect(TokenType::IntLit, "operator priority");
        stmt->priority = (int)p.int_val;
        if (stmt->priority < 1) error("operator priority must be >= 1");
        expect(TokenType::RParen);
    }
    // bind(p[, assoc])：解析优先级/结合性，必须在拼写之前。
    if (check(TokenType::Identifier) && peek().text == "bind" &&
        peek(1).type == TokenType::LParen) {
        advance();  // bind
        advance();  // (
        Token p = expect(TokenType::IntLit, "bind priority");
        stmt->has_bind = true;
        stmt->bind_prec = (int)p.int_val;
        if (match(TokenType::Comma)) {
            Token a = expect(TokenType::Identifier, "bind associativity");
            if (a.text == "right")
                stmt->bind_assoc = 'r';
            else if (a.text == "none")
                stmt->bind_assoc = 'n';
            else if (a.text == "left")
                stmt->bind_assoc = 'l';
            else
                error("bind associativity must be left, right or none");
        }
        expect(TokenType::RParen);
    }

    Token spelling_tok;
    std::string sp;
    if (is_op_symbol_token(peek_t())) {
        // 前缀一元
        spelling_tok = advance();
        sp = spelling_tok.text;
        stmt->op = sp;
        stmt->unary = true;
        stmt->form = 'p';
        stmt->left_type = parse_type_spec()->base_name;
        stmt->left_name = expect(TokenType::Identifier, "operand name").text;
    } else {
        // 若这里已经是禁止拼写（如 `=` / `~` / `@`），直接给出 E3。
        std::string pre_sp;
        if (any_spelling_token(peek(), pre_sp)) {
            std::string why = forbidden_why(pre_sp);
            if (!why.empty()) {
                const Token& at = peek();
                error("[" + std::to_string(at.line) + ":" +
                      std::to_string(at.col) + "] operator '" + pre_sp +
                      "' cannot be overloaded (" + why + ")");
            }
        }
        stmt->left_type = parse_type_spec()->base_name;
        stmt->left_name = expect(TokenType::Identifier, "operand name").text;
        if (check(TokenType::LBrack)) {
            // 方括号二元形式：f[a]
            spelling_tok = advance();
            stmt->op = "[]";
            sp = "[]";
            stmt->form = 'x';
            stmt->right_type = parse_type_spec()->base_name;
            stmt->right_name =
                expect(TokenType::Identifier, "operand name").text;
            expect(TokenType::RBrack);
        } else {
            if (!is_op_symbol_token(peek_t())) {
                std::string bad_sp;
                if (any_spelling_token(peek(), bad_sp)) {
                    std::string why = forbidden_why(bad_sp);
                    if (!why.empty()) {
                        const Token& at = peek();
                        error("[" + std::to_string(at.line) + ":" +
                              std::to_string(at.col) + "] operator '" +
                              bad_sp + "' cannot be overloaded (" + why + ")");
                    }
                }
                error("expected an operator in operator declaration");
            }
            spelling_tok = advance();
            sp = spelling_tok.text;
            stmt->op = sp;
            if (check(TokenType::LBrace)) {
                // 后缀一元：操作数在后，后面直接是函数体
                stmt->unary = true;
                stmt->form = 's';
            } else {
                stmt->unary = false;
                stmt->form = 'b';
                stmt->right_type = parse_type_spec()->base_name;
                stmt->right_name =
                    expect(TokenType::Identifier, "operand name").text;
            }
        }
    }

    // ---- S4 声明校验 ----
    const std::string at_pos =
        "[" + std::to_string(spelling_tok.line) + ":" +
        std::to_string(spelling_tok.col) + "] ";
    if (spelling_tok.type == TokenType::WordOp && is_reserved_word(sp))
        error(at_pos + "`" + sp + "` cannot be used as an operator spelling");
    if (stmt->form != 'x') {
        std::string why = forbidden_why(sp);
        if (!why.empty())
            error(at_pos + "operator '" + sp + "' cannot be overloaded (" +
                  why + ")");
    }
    if (stmt->has_bind) {
        if (builtin_op_info(sp))
            error(at_pos + "built-in operator '" + sp +
                  "' has fixed precedence; 'bind' is only for custom "
                  "operators");
        if (stmt->form == 'p' || stmt->form == 's' || stmt->form == 'x')
            error(at_pos +
                  "'bind' is not allowed on prefix/postfix declarations "
                  "(position already fixes binding)");
        if (stmt->bind_prec < kMinBindPrec || stmt->bind_prec > kMaxBindPrec)
            error(at_pos + "bind priority " + std::to_string(stmt->bind_prec) +
                  " is out of range (3..14)");
    }
    register_operator_decl(stmt.get(), spelling_tok);

    stmt->body = parse_block();
    return stmt;
}

StmtPtr Parser::parse_del() {
    auto stmt = std::make_unique<DelStmt>();
    expect(TokenType::Kw_del);
    if (match(TokenType::Star)) {
        stmt->delete_all = true;
    } else {
        while (true) {
            // 目标：标识符或 ~x 解引用
            if (match(TokenType::Tilde)) {
                auto id = parse_atom();  // ~x 其实我们通过解析 Identifier
                                         // 包装成解引用
                auto e = std::make_unique<UnaryOpExpr>("~", std::move(id));
                stmt->targets.push_back(std::move(e));
            } else {
                Token n = expect(TokenType::Identifier, "variable to delete");
                stmt->targets.push_back(
                    std::make_unique<IdentifierExpr>(n.text));
            }
            if (!match(TokenType::Comma)) break;
        }
    }
    end_stmt();
    return stmt;
}

StmtPtr Parser::parse_global_decl() {
    expect(TokenType::Kw_global);
    // Documentation also uses `global name = initializer` as a module-level
    // declaration. Reuse ordinary declaration parsing in that form.
    if (check(TokenType::Identifier) && peek(1).type == TokenType::Assign) {
        Token name = advance();
        advance();  // '='
        ExprPtr init = parse_expr();
        end_stmt();
        auto decl = std::make_unique<VarDeclStmt>();
        decl->type = std::make_unique<TypeSpec>("auto");
        decl->names.push_back({name.text, std::move(init)});
        return decl;
    }
    auto stmt = std::make_unique<GlobalDeclStmt>();
    do {
        Token name = expect(TokenType::Identifier, "global variable name");
        stmt->names.push_back(name.text);
    } while (match(TokenType::Comma));
    end_stmt();
    return stmt;
}

// def name(形参) { 体 }
StmtPtr Parser::parse_function_def() {
    expect(TokenType::Kw_def);
    return parse_function_def_body(std::make_unique<FunctionDefStmt>());
}

// <返回类型> name(形参) { 体 } / auto name(形参) { 体 }（auto →
// 自动推导返回类型）
StmtPtr Parser::parse_function_def_typed(TypeSpecPtr ret) {
    auto stmt = std::make_unique<FunctionDefStmt>();
    stmt->ret_type = ret ? ret->base_name : std::string();
    stmt->ret_type_spec = std::move(ret);
    return parse_function_def_body(std::move(stmt));
}

// 函数定义公共部分：名字 + 形参 + 体
StmtPtr Parser::parse_function_def_body(std::unique_ptr<FunctionDefStmt> stmt) {
    Token n = expect(TokenType::Identifier, "function name");
    stmt->name = n.text;
    expect(TokenType::LParen);
    if (!check(TokenType::RParen)) {
        while (true) {
            stmt->params.push_back(parse_param_decl());
            if (!match(TokenType::Comma)) break;
        }
    }
    expect(TokenType::RParen);
    stmt->body = parse_block();
    return stmt;
}

ParamDeclPtr Parser::parse_param_decl() {
    auto p = std::make_unique<ParamDecl>();
    if (match(TokenType::Star)) {
        p->is_vararg = true;
        Token n = expect(TokenType::Identifier, "vararg name");
        p->name = n.text;
        return p;
    }
    // 支持两种写法：`type name`（首 token 为类型关键字）或 `name: type`
    if (is_type_keyword(peek_t())) {
        p->type = parse_type_spec();
        Token n = expect(TokenType::Identifier, "parameter name");
        p->name = n.text;
    } else {
        Token n = expect(TokenType::Identifier, "parameter name");
        p->name = n.text;
        if (match(TokenType::Colon)) {
            p->type = parse_type_spec();
        }
    }
    if (match(TokenType::Assign)) {
        p->default_value = parse_expr();
    }
    return p;
}

StmtPtr Parser::parse_import() {
    auto stmt = std::make_unique<ImportStmt>();
    if (match(TokenType::Kw_from)) {
        stmt->is_from = true;
        Token m = expect(TokenType::Identifier, "module name");
        stmt->module = m.text;
        expect(TokenType::Kw_import);
        while (true) {
            Token it = expect(TokenType::Identifier, "import item");
            stmt->items.push_back(it.text);
            if (!match(TokenType::Comma)) break;
        }
    } else {
        expect(TokenType::Kw_import);
        Token m = expect(TokenType::Identifier, "module name");
        stmt->module = m.text;
        if (match(TokenType::Kw_as)) {
            Token a = expect(TokenType::Identifier, "alias");
            stmt->alias = a.text;
        }
    }
    // 允许分号
    if (check(TokenType::Semicolon)) advance();
    return stmt;
}

StmtPtr Parser::parse_try() {
    auto stmt = std::make_unique<TryCatchStmt>();
    expect(TokenType::Kw_try);
    stmt->try_body = parse_block();
    if (match(TokenType::Kw_catch)) {
        if (match(TokenType::LParen)) {
            // catch (e) 或 catch (Type
            // e)：类型位接受内建类型关键字或用户/错误类名
            if (is_type_keyword(peek_t())) {
                stmt->exception_type = parse_type_spec()->base_name;
            } else if (check(TokenType::Identifier) &&
                       peek(1).type == TokenType::Identifier) {
                stmt->exception_type = advance().text;  // 类名作类型
            }
            Token var = expect(TokenType::Identifier, "exception var");
            stmt->exception_var = var.text;
            expect(TokenType::RParen);
        }
        stmt->catch_body = parse_block();
    }
    if (match(TokenType::Kw_finally)) {
        stmt->finally_body = parse_block();
    }
    return stmt;
}

// raise [表达式];  无表达式 = 重抛当前异常
StmtPtr Parser::parse_raise() {
    auto stmt = std::make_unique<RaiseStmt>();
    expect(TokenType::Kw_raise);
    if (!check(TokenType::Semicolon)) stmt->value = parse_expr();
    end_stmt();
    return stmt;
}

// extdef <c类型> <名字>(<c类型> <形参名>, ...) [from "库文件"];
//   c 类型：cint / cuint / clong / culong / cdouble / cstr / cptr
StmtPtr Parser::parse_extdef() {
    auto stmt = std::make_unique<ExtDefStmt>();
    expect(TokenType::Kw_extdef);
    auto ctype = [&]() -> std::string {
        if (check(TokenType::Identifier)) return advance().text;
        error(
            "expected a C type name "
            "(cint/cuint/clong/culong/cdouble/cstr/cptr)");
        return {};
    };
    stmt->ret_type = ctype();
    stmt->name = expect(TokenType::Identifier, "external function name").text;
    expect(TokenType::LParen);
    if (!check(TokenType::RParen)) {
        while (true) {
            std::string pt = ctype();
            std::string pn =
                expect(TokenType::Identifier, "parameter name").text;
            stmt->params.push_back({pt, pn});
            if (!match(TokenType::Comma)) break;
        }
    }
    expect(TokenType::RParen);
    if (match(TokenType::Kw_from))
        stmt->lib = expect(TokenType::StringLit, "library path").str_val;
    end_stmt();
    return stmt;
}

TypeSpecPtr Parser::parse_type_spec() {
    // 泛型支持 pair<a,b> / tuple<a,b,c>
    Token t;
    if (is_type_keyword(peek_t()))
        t = advance();
    else if (check(TokenType::Identifier))
        t = advance();  // 用户自定义
    else
        t = expect(TokenType::Typ_int, "type name");
    auto ts = std::make_unique<TypeSpec>(t.text);
    if (match(TokenType::Less)) {
        while (!check(TokenType::Greater) && !check(TokenType::EndOfFile)) {
            ts->params.push_back(parse_type_spec());
            if (!match(TokenType::Comma)) break;
        }
        expect(TokenType::Greater);
    }
    return ts;
}

// ======= 表达式解析（按优先级）=======
ExprPtr Parser::parse_expr() { return parse_assign(); }

ExprPtr Parser::parse_assign() {
    auto lhs = parse_ternary();
    if (is_assign_op(peek_t())) {
        std::string op = assign_op_str(advance().type);
        auto rhs = parse_assign();  // 右结合
        return std::make_unique<AssignOpExpr>(op, std::move(lhs),
                                              std::move(rhs));
    }
    return lhs;
}

ExprPtr Parser::parse_ternary() {
    auto cond = parse_binary(kMaxBindPrec);
    if (match(TokenType::Question)) {
        auto t = parse_expr();
        expect(TokenType::Colon);
        auto e = parse_ternary();
        return std::make_unique<TernaryOpExpr>(std::move(cond), std::move(t),
                                               std::move(e));
    }
    return cond;
}

bool Parser::bin_op_info(const Token& t, int& prec, OpAssoc& assoc,
                         std::string& sp) {
    if (t.type == TokenType::CustomOp || t.type == TokenType::WordOp) {
        sp = t.text;
        const OpDeclState* d = find_op_decl(sp);
        if (d) {
            if (!d->infix)
                error("operator '" + sp +
                      "' is not declared as an infix operator");
            prec = d->has_bind ? d->prec : kDefaultCustomPrec;
            assoc = d->assoc;
            return true;
        }
        if (allow_unknown_ops_) {
            // 可能由 import 的模块导出：按默认优先级 5。
            prec = kDefaultCustomPrec;
            assoc = OpAssoc::Left;
            return true;
        }
        if (t.type == TokenType::WordOp)
            error("[" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                  "] unknown word operator `" + sp +
                  "` (declare it with 'operator ... `" + sp + "` ...')");
        else
            error("[" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                  "] unknown operator '" + sp +
                  "' (no 'operator' declaration before use)");
        return false;
    }
    const OpInfo* info = builtin_op_info(token_type_name_str(t.type));
    if (!info || !info->binary) return false;
    sp = token_type_name_str(t.type);
    prec = info->prec;
    assoc = info->assoc;
    return true;
}

ExprPtr Parser::parse_binary(int min_prec) {
    // 刻度：数字越小绑定越紧（与 bind 一致）。min_prec 是"允许进入本层"
    // 的最大数字，因此遇到比阈值更松（数字更大）的运算就返回。
    ExprPtr lhs = parse_unary();
    while (true) {
        int prec = 0;
        OpAssoc assoc = OpAssoc::Left;
        std::string sp;
        if (!bin_op_info(peek(), prec, assoc, sp)) return lhs;
        if (prec > min_prec) return lhs;
        advance();  // operator token
        const int next_min =
            (assoc == OpAssoc::Right) ? prec : prec - 1;
        auto rhs = parse_binary(next_min);
        lhs = std::make_unique<BinaryOpExpr>(sp, std::move(lhs),
                                             std::move(rhs));
        if (assoc == OpAssoc::None) {
            int p2 = 0;
            OpAssoc a2 = OpAssoc::Left;
            std::string s2;
            if (bin_op_info(peek(), p2, a2, s2) && s2 == sp) {
                const Token& at = peek();
                error("[" + std::to_string(at.line) + ":" +
                      std::to_string(at.col) + "] non-associative operator '" +
                      sp + "' cannot be chained; add explicit parentheses");
            }
        }
    }
}

ExprPtr Parser::parse_unary() {
    if (check(TokenType::WordOp)) {
        Token t = advance();
        const std::string& sp = t.text;
        if (is_reserved_word(sp))
            error("[" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                  "] `" + sp + "` cannot be used as an operator spelling");
        const OpDeclState* d = find_op_decl(sp);
        if (d && !d->prefix)
            error("[" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                  "] operator `" + sp +
                  "` is not declared as a prefix operator");
        if (!d && !allow_unknown_ops_)
            error("[" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                  "] unknown word operator `" + sp +
                  "` (declare it with 'operator ... `" + sp + "` ...')");
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>(sp, std::move(operand));
    }
    if (check(TokenType::CustomOp)) {
        // User-defined prefix symbol, e.g. `$x`.
        Token t = advance();
        const OpDeclState* d = find_op_decl(t.text);
        if (d && !d->prefix)
            error("[" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                  "] operator '" + t.text +
                  "' is not declared as a prefix operator");
        if (!d && !allow_unknown_ops_)
            error("[" + std::to_string(t.line) + ":" + std::to_string(t.col) +
                  "] unknown operator '" + t.text +
                  "' (no 'operator' declaration before use)");
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>(t.text, std::move(operand));
    }
    if (match(TokenType::At)) {
        // 取地址 @x
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>("@", std::move(operand));
    }
    if (match(TokenType::Tilde)) {
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>("~", std::move(operand));
    }
    if (match(TokenType::Bang)) {
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>("!", std::move(operand));
    }
    if (check(TokenType::Kw_not)) {
        advance();
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>("!", std::move(operand));
    }
    if (match(TokenType::Minus)) {
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>("-", std::move(operand));
    }
    // 任意可重载运算符都可作前缀一元（如 `>x`）：语义由 operator 重载表决定，
    // 没有对应重载时在求值阶段报错
    if (is_overloadable_op(peek_t())) {
        Token t = advance();
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>(t.text, std::move(operand));
    }
    if (match(TokenType::Plus)) {
        auto operand = parse_unary();
        return std::make_unique<UnaryOpExpr>("+", std::move(operand));
    }
    return parse_postfix();
}

ExprPtr Parser::parse_postfix() {
    auto base = parse_atom();
    // get<index>(tuple) — compile-time indexed tuple access from the spec.
    if (base && base->kind == ExprKind::Identifier &&
        static_cast<IdentifierExpr*>(base.get())->name == "get" &&
        check(TokenType::Less)) {
        size_t save = pos_;
        advance();  // '<'
        if (check(TokenType::IntLit)) {
            Token idx_tok = advance();
            if (match(TokenType::Greater) && match(TokenType::LParen)) {
                auto tup = parse_expr();
                expect(TokenType::RParen);
                auto index = std::make_unique<LiteralExpr>();
                index->lit_kind = LiteralExpr::LitKind::Int;
                index->int_val = std::stoll(idx_tok.text);
                return std::make_unique<SubscriptExpr>(std::move(tup),
                                                       std::move(index));
            }
        }
        pos_ = save;
    }
    // pair<T,...>(args) / tuple<T,...>(args): discard the generic parameter
    // list here; the declaration/initializer context already records types.
    if (base && base->kind == ExprKind::Identifier) {
        const std::string& nm =
            static_cast<IdentifierExpr*>(base.get())->name;
        if ((nm == "pair" || nm == "tuple") && check(TokenType::Less)) {
            size_t save = pos_;
            advance();
            int depth = 1;
            while (depth > 0 && !check(TokenType::EndOfFile)) {
                if (check(TokenType::Less))
                    ++depth;
                else if (check(TokenType::Greater))
                    --depth;
                advance();
            }
            if (depth == 0 && check(TokenType::LParen)) {
                // Consume the following call as the factory invocation.
                advance();
                std::vector<ExprPtr> args;
                if (!check(TokenType::RParen)) {
                    do {
                        args.push_back(parse_expr());
                    } while (match(TokenType::Comma));
                }
                expect(TokenType::RParen);
                const char* factory =
                    nm == "pair" ? "make_pair" : "make_tuple";
                return std::make_unique<CallExpr>(
                    std::make_unique<IdentifierExpr>(factory),
                    std::move(args));
            }
            pos_ = save;
        }
    }
    while (true) {
        if (match(TokenType::LParen)) {
            // 调用
            std::vector<ExprPtr> args;
            std::vector<std::pair<std::string, ExprPtr>> kwargs;
            if (!check(TokenType::RParen)) {
                while (true) {
                    // 命名参数：name = expr
                    if (peek_t() == TokenType::Identifier &&
                        peek(1).type == TokenType::Assign) {
                        std::string kw = advance().text;
                        advance();  // 跳过 '='
                        kwargs.push_back({std::move(kw), parse_expr()});
                    } else {
                        args.push_back(parse_expr());
                    }
                    if (!match(TokenType::Comma)) break;
                }
            }
            expect(TokenType::RParen);
            // 类型转换：type-name(args)
            if (base && base->kind == ExprKind::Identifier) {
                auto& id = static_cast<IdentifierExpr&>(*base);
                if (args.size() == 1 &&
                    (id.name == "int" || id.name == "uint" ||
                     id.name == "long" || id.name == "ulong" ||
                     id.name == "float" || id.name == "double" ||
                     id.name == "bool" || id.name == "str" ||
                     id.name == "unistr" || id.name == "bin" ||
                     id.name == "char" || id.name == "unichar" ||
                     id.name == "extfloat")) {
                    // Cast
                    base =
                        std::make_unique<CastExpr>(id.name, std::move(args[0]));
                    continue;
                }
            }
            auto call =
                std::make_unique<CallExpr>(std::move(base), std::move(args));
            call->kwargs = std::move(kwargs);
            base = std::move(call);
            continue;
        }
        if (match(TokenType::Dot)) {
            // 成员名：标识符或关键字（如 regex.match 中 match 已是关键字）
            if (check(TokenType::Identifier) ||
                (peek_t() >= TokenType::Kw_def &&
                 peek_t() <= TokenType::Kw_not)) {
                Token m = advance();
                base =
                    std::make_unique<MemberAccessExpr>(std::move(base), m.text);
                continue;
            }
            error("Expected member name after '.'");
            continue;
        }
        if (match(TokenType::LBrack)) {
            auto idx = parse_expr();
            expect(TokenType::RBrack);
            base = std::make_unique<SubscriptExpr>(std::move(base),
                                                   std::move(idx));
            continue;
        }
        // User-defined postfix operator (`a++++`, ``x `incr` ``)：形态由声明表
        // 决定；同一拼写同时声明前后缀时保留"后面能否开始操作数"的启发式。
        if (check(TokenType::CustomOp) || check(TokenType::WordOp)) {
            const Token& t = peek();
            const std::string& sp = t.text;
            if (t.type == TokenType::WordOp && is_reserved_word(sp))
                error("[" + std::to_string(t.line) + ":" +
                      std::to_string(t.col) + "] `" + sp +
                      "` cannot be used as an operator spelling");
            const OpDeclState* d = find_op_decl(sp);
            if (!d) {
                if (t.type == TokenType::WordOp && !allow_unknown_ops_)
                    error("[" + std::to_string(t.line) + ":" +
                          std::to_string(t.col) + "] unknown word operator `" +
                          sp + "` (declare it with 'operator ... `" + sp +
                          "` ...')");
                // 符号拼写未声明：留给二元解析层给出 E1。
            } else if (d->postfix) {
                bool take = !d->infix;
                if (d->postfix && d->infix) {
                    TokenType next = peek(1).type;
                    bool operand_follows =
                        (next == TokenType::IntLit ||
                         next == TokenType::FloatLit ||
                         next == TokenType::ExtFloatLit ||
                         next == TokenType::StringLit ||
                         next == TokenType::UniStringLit ||
                         next == TokenType::CharLit ||
                         next == TokenType::UnicharLit ||
                         next == TokenType::TrueLit ||
                         next == TokenType::FalseLit ||
                         next == TokenType::NoneLit ||
                         next == TokenType::Identifier ||
                         next == TokenType::LParen ||
                         next == TokenType::LBrack ||
                         next == TokenType::Bang ||
                         next == TokenType::Tilde || next == TokenType::At ||
                         next == TokenType::Minus || next == TokenType::Plus ||
                         next == TokenType::Kw_not ||
                         next == TokenType::Kw_lambda ||
                         next == TokenType::CustomOp ||
                         next == TokenType::WordOp || is_type_keyword(next));
                    take = !operand_follows;
                }
                if (take) {
                    if (base->kind == ExprKind::Literal)
                        error("[" + std::to_string(t.line) + ":" +
                              std::to_string(t.col) + "] postfix operator '" +
                              sp + "' requires a variable operand");
                    advance();
                    auto e =
                        std::make_unique<UnaryOpExpr>(sp, std::move(base));
                    e->postfix = true;
                    base = std::move(e);
                    continue;
                }
            }
        }
        break;
    }
    return base;
}

ExprPtr Parser::parse_atom() {
    // 字面量
    if (check(TokenType::IntLit)) {
        Token t = advance();
        auto e = std::make_unique<LiteralExpr>();
        e->lit_kind = LiteralExpr::LitKind::Int;
        if (t.text.size() >= 2 && t.text[0] == '0' &&
            (t.text[1] == 'x' || t.text[1] == 'X')) {
            e->lit_kind = LiteralExpr::LitKind::Int;
        }
        e->int_val = t.int_val;
        e->uint_val = t.uint_val;
        e->str_val = t.text;
        return e;
    }
    if (check(TokenType::ExtFloatLit)) {
        Token t = advance();
        auto e = std::make_unique<LiteralExpr>();
        e->lit_kind = LiteralExpr::LitKind::ExtFloat;
        e->str_val = t.str_val;  // 原始十进制文本（保持精确）
        return e;
    }
    if (check(TokenType::FloatLit)) {
        Token t = advance();
        auto e = std::make_unique<LiteralExpr>();
        e->lit_kind = LiteralExpr::LitKind::Float;
        e->float_val = t.float_val;
        return e;
    }
    if (check(TokenType::TrueLit) || check(TokenType::FalseLit)) {
        Token t = advance();
        auto e = std::make_unique<LiteralExpr>();
        e->lit_kind = LiteralExpr::LitKind::Bool;
        e->bool_val = (t.type == TokenType::TrueLit);
        return e;
    }
    if (check(TokenType::NoneLit)) {
        advance();
        auto e = std::make_unique<LiteralExpr>();
        e->lit_kind = LiteralExpr::LitKind::None;
        return e;
    }
    if (check(TokenType::StringLit)) {
        Token t = advance();
        auto e = std::make_unique<LiteralExpr>();
        e->lit_kind = LiteralExpr::LitKind::String;
        e->str_val = t.str_val;
        return e;
    }
    if (check(TokenType::CharLit)) {
        Token t = advance();
        auto e = std::make_unique<LiteralExpr>();
        e->lit_kind = LiteralExpr::LitKind::Char;
        e->char_val = t.char_val;
        return e;
    }
    if (check(TokenType::LParen)) {
        advance();
        auto first = parse_expr();
        // 元组字面量 (a, b, c) → make_tuple(a, b, c)（两端均已支持该内建）
        if (match(TokenType::Comma)) {
            std::vector<ExprPtr> args;
            args.push_back(std::move(first));
            do {
                args.push_back(parse_expr());
            } while (match(TokenType::Comma));
            expect(TokenType::RParen);
            return std::make_unique<CallExpr>(
                std::make_unique<IdentifierExpr>("make_tuple"),
                std::move(args));
        }
        expect(TokenType::RParen);
        return first;
    }
    if (check(TokenType::LBrack)) {
        advance();
        auto lst = std::make_unique<ListInitExpr>();
        if (!check(TokenType::RBrack)) {
            // 可能为列表推导式 [expr for x in iterable if cond]
            ExprPtr first = parse_expr();
            if (match(TokenType::Kw_for)) {
                auto comp = std::make_unique<ListCompExpr>();
                comp->element = std::move(first);
                comp->var =
                    expect(TokenType::Identifier, "comprehension variable")
                        .text;
                expect(TokenType::Kw_in);
                comp->container = parse_expr();
                if (match(TokenType::Kw_if)) comp->cond = parse_expr();
                expect(TokenType::RBrack);
                return comp;
            }
            lst->elements.push_back(std::move(first));
            while (match(TokenType::Comma)) {
                lst->elements.push_back(parse_expr());
            }
        }
        expect(TokenType::RBrack);
        return lst;
    }
    if (check(TokenType::LBrace)) {
        advance();
        // 字典初始化（k:v, ...）或 set 字面量，或推导式 {k: v for ...}
        auto dict = std::make_unique<DictInitExpr>();
        std::vector<ExprPtr> set_list;
        bool is_dict = false;
        if (!check(TokenType::RBrace)) {
            auto first = parse_expr();
            if (match(TokenType::Colon)) {
                is_dict = true;
                auto second = parse_expr();
                if (match(TokenType::Kw_for)) {
                    // 字典推导式 {k: v for x in iterable if cond}
                    auto comp = std::make_unique<DictCompExpr>();
                    comp->key = std::move(first);
                    comp->value = std::move(second);
                    comp->var =
                        expect(TokenType::Identifier, "comprehension variable")
                            .text;
                    expect(TokenType::Kw_in);
                    comp->container = parse_expr();
                    if (match(TokenType::Kw_if)) comp->cond = parse_expr();
                    expect(TokenType::RBrace);
                    return comp;
                }
                dict->pairs.push_back({std::move(first), std::move(second)});
            } else {
                set_list.push_back(std::move(first));
            }
            while (match(TokenType::Comma)) {
                auto e = parse_expr();
                if (match(TokenType::Colon)) {
                    is_dict = true;
                    auto v = parse_expr();
                    dict->pairs.push_back({std::move(e), std::move(v)});
                } else {
                    set_list.push_back(std::move(e));
                }
            }
        }
        expect(TokenType::RBrace);
        if (is_dict) return dict;
        // set
        auto lst = std::make_unique<ListInitExpr>(std::move(set_list));
        // 包装为 set(x) 的调用形式：用标识符 "set_init_marker"
        // 加参数，由解释器通过 set 构造判定 更简单：使用特殊 Identifier + Call
        auto callee = std::make_unique<IdentifierExpr>("__set_literal__");
        std::vector<ExprPtr> args;
        args.push_back(std::move(lst));
        return std::make_unique<CallExpr>(std::move(callee), std::move(args));
    }
    if (check(TokenType::Kw_lambda)) {
        return parse_lambda();
    }
    if (check(TokenType::Identifier)) {
        Token t = advance();
        // 可能是 make_pair / make_tuple 等调用，但这里只是 Identifier
        return std::make_unique<IdentifierExpr>(t.text);
    }
    if (is_type_keyword(peek_t())) {
        Token t = advance();
        return std::make_unique<IdentifierExpr>(t.text);
    }
    // error
    std::ostringstream oss;
    oss << "[" << peek().line << ":" << peek().col << "] Unexpected token '"
        << peek().text << "' in expression";
    error(oss.str());
    return nullptr;
}

ExprPtr Parser::parse_lambda() {
    auto expr = std::make_unique<LambdaExpr>();
    expect(TokenType::Kw_lambda);
    expect(TokenType::LParen);
    if (!check(TokenType::RParen)) {
        while (true) {
            expr->params.push_back(parse_param_decl());
            if (!match(TokenType::Comma)) break;
        }
    }
    expect(TokenType::RParen);
    if (match(TokenType::Colon)) {
    }
    expect(TokenType::LBrace);
    while (!check(TokenType::RBrace) && !check(TokenType::EndOfFile)) {
        auto s = parse_stmt();
        if (s) expr->body.push_back(std::move(s));
    }
    expect(TokenType::RBrace);
    return expr;
}

}  // namespace vortex
