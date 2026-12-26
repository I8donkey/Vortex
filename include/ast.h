#ifndef VORTEX_AST_H
#define VORTEX_AST_H

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace vortex {

// ========== 前向声明 ==========
struct Expr;
struct Stmt;
struct TypeSpec;
struct ParamDecl;

using ExprPtr = std::unique_ptr<Expr>;
using StmtPtr = std::unique_ptr<Stmt>;
using TypeSpecPtr = std::unique_ptr<TypeSpec>;
using ParamDeclPtr = std::unique_ptr<ParamDecl>;

// ========== 类型规范 ==========
struct TypeSpec {
    std::string base_name;            // "int","str","list","pair",...
    std::vector<TypeSpecPtr> params;  // 泛型参数 pair<int,str>
    virtual ~TypeSpec() = default;
    TypeSpec() = default;
    TypeSpec(std::string n) : base_name(std::move(n)) {}
};

// ========== 参数声明 ==========
struct ParamDecl {
    TypeSpecPtr type;
    std::string name;
    ExprPtr default_value;   // 可为空
    bool is_vararg = false;  // *args
};

// ========== 表达式基类 ==========
enum class ExprKind {
    Literal,
    Identifier,
    UnaryOp,
    BinaryOp,
    TernaryOp,
    AssignOp,
    Call,
    MemberAccess,
    Subscript,
    ListInit,
    DictInit,
    Lambda,
    AddressOf,    // @x
    Dereference,  // ~x
    Cast,
    ListComp,
    DictComp,
};

struct Expr {
    ExprKind kind;
    virtual ~Expr() = default;

   protected:
    explicit Expr(ExprKind k) : kind(k) {}
};

// 字面量
struct LiteralExpr : Expr {
    enum class LitKind {
        Int,
        Float,
        ExtFloat,
        Char,
        Unichar,
        Bool,
        String,
        UniString,
        None
    };
    LitKind lit_kind;
    long long int_val = 0;
    unsigned long long uint_val = 0;
    double float_val = 0.0;
    int char_val = 0;
    std::string str_val;
    bool bool_val = false;

    LiteralExpr() : Expr(ExprKind::Literal) {}
};

// 标识符
struct IdentifierExpr : Expr {
    std::string name;
    explicit IdentifierExpr(std::string n)
        : Expr(ExprKind::Identifier), name(std::move(n)) {}
};

// 一元运算符
struct UnaryOpExpr : Expr {
    std::string op;  // "!", "+", "-", "~", "@" or a custom symbol like "++++"
    ExprPtr operand;
    bool postfix = false;  // true: `a++++` (operator written after the operand)
    UnaryOpExpr(std::string o, ExprPtr e)
        : Expr(ExprKind::UnaryOp), op(std::move(o)), operand(std::move(e)) {}
};

// 二元运算符
struct BinaryOpExpr : Expr {
    std::string
        op;  // "+", "-", "*", "/", "//", "%", "**", "&", "|", "^", "&&",
             // "||", ...
    ExprPtr left;
    ExprPtr right;
    BinaryOpExpr(std::string o, ExprPtr l, ExprPtr r)
        : Expr(ExprKind::BinaryOp),
          op(std::move(o)),
          left(std::move(l)),
          right(std::move(r)) {}
};

// 三目条件
struct TernaryOpExpr : Expr {
    ExprPtr cond;
    ExprPtr then_e;
    ExprPtr else_e;
    TernaryOpExpr(ExprPtr c, ExprPtr t, ExprPtr e)
        : Expr(ExprKind::TernaryOp),
          cond(std::move(c)),
          then_e(std::move(t)),
          else_e(std::move(e)) {}
};

// 赋值与复合赋值
struct AssignOpExpr : Expr {
    std::string op;  // "=", "+=", ...
    ExprPtr target;
    ExprPtr value;
    AssignOpExpr(std::string o, ExprPtr t, ExprPtr v)
        : Expr(ExprKind::AssignOp),
          op(std::move(o)),
          target(std::move(t)),
          value(std::move(v)) {}
};

// 函数调用
struct CallExpr : Expr {
    ExprPtr callee;
    std::vector<ExprPtr> args;
    std::vector<std::pair<std::string, ExprPtr>>
        kwargs;  // 命名参数 (name, value)
    CallExpr(ExprPtr c, std::vector<ExprPtr> a)
        : Expr(ExprKind::Call), callee(std::move(c)), args(std::move(a)) {}
};

// 成员访问 a.b
struct MemberAccessExpr : Expr {
    ExprPtr object;
    std::string member;
    MemberAccessExpr(ExprPtr o, std::string m)
        : Expr(ExprKind::MemberAccess),
          object(std::move(o)),
          member(std::move(m)) {}
};

// 下标访问 a[b]
struct SubscriptExpr : Expr {
    ExprPtr object;
    ExprPtr index;
    SubscriptExpr(ExprPtr o, ExprPtr i)
        : Expr(ExprKind::Subscript),
          object(std::move(o)),
          index(std::move(i)) {}
};

// 列表初始化 [1,2,3]
struct ListInitExpr : Expr {
    std::vector<ExprPtr> elements;
    ListInitExpr() : Expr(ExprKind::ListInit) {}
    explicit ListInitExpr(std::vector<ExprPtr> es)
        : Expr(ExprKind::ListInit), elements(std::move(es)) {}
};

// 字典初始化 {k1:v1, k2:v2} 或 [(k,v),...]
struct DictInitExpr : Expr {
    struct KV {
        ExprPtr key;
        ExprPtr value;
    };
    std::vector<KV> pairs;
    DictInitExpr() : Expr(ExprKind::DictInit) {}
};

// 列表推导式 [expr for var in iterable if cond]
struct ListCompExpr : Expr {
    ExprPtr element;
    std::string var;
    ExprPtr container;
    ExprPtr cond;  // optional
    ListCompExpr() : Expr(ExprKind::ListComp) {}
};

// 字典推导式 {k: v for var in iterable if cond}
struct DictCompExpr : Expr {
    ExprPtr key;
    ExprPtr value;
    std::string var;
    ExprPtr container;
    ExprPtr cond;  // optional
    DictCompExpr() : Expr(ExprKind::DictComp) {}
};

// Lambda
struct LambdaExpr : Expr {
    std::vector<ParamDeclPtr> params;
    std::vector<StmtPtr> body;
    LambdaExpr() : Expr(ExprKind::Lambda) {}
};

// 类型转换函数调用被视作 Cast 表达式
struct CastExpr : Expr {
    std::string target_type;  // "int","str",...
    ExprPtr value;
    CastExpr(std::string t, ExprPtr v)
        : Expr(ExprKind::Cast),
          target_type(std::move(t)),
          value(std::move(v)) {}
};

// ========== 语句基类 ==========
enum class StmtKind {
    VarDecl,
    ConstDecl,
    Assign,
    ExprStmt,
    Block,
    If,
    ForIn,
    While,
    Break,
    Continue,
    Return,
    Del,
    GlobalDecl,
    FunctionDef,
    Import,
    TryCatch,
    Assert,
    Match,
    ClassDecl,
    OperatorDecl,
    Raise,
    ExtDef,
};

struct Stmt {
    StmtKind kind;
    int line = 0;  // 源码位置（parser 记录；0=未知）
    int col = 0;
    virtual ~Stmt() = default;

   protected:
    explicit Stmt(StmtKind k) : kind(k) {}
};

// 变量声明（含 auto 推导与解构绑定）
struct VarDeclStmt : Stmt {
    TypeSpecPtr type;
    std::vector<std::pair<std::string, ExprPtr>> names;  // name, optional init
    // Per-name sigil: 0 = value, '~' = reference alias (int ~a = b),
    // '@' = address variable (int @a = b). Empty means all values.
    std::vector<char> sigils;
    bool destructuring = false;  // auto [a, b, c] = expr;
    ExprPtr unpack_init;         // 解构右值（destructuring 时有效）
    VarDeclStmt() : Stmt(StmtKind::VarDecl) {}
};

// 常量声明
struct ConstDeclStmt : Stmt {
    TypeSpecPtr type;
    std::string name;
    ExprPtr value;
    ConstDeclStmt() : Stmt(StmtKind::ConstDecl) {}
};

// 断言 assert <cond> [, <msg>];
struct AssertStmt : Stmt {
    ExprPtr cond;
    ExprPtr message;  // optional
    AssertStmt() : Stmt(StmtKind::Assert) {}
};

// 赋值语句（包装 AssignOpExpr）
struct AssignStmt : Stmt {
    ExprPtr assign;  // AssignOpExpr 或复合赋值
    explicit AssignStmt(ExprPtr a)
        : Stmt(StmtKind::Assign), assign(std::move(a)) {}
};

// match 语句 match <expr> { case <pattern>: <body> ... }
// pattern: 字面量 / 标识符(绑定到 subject) / None(pattern=nullptr 表示通配)
struct BlockStmt;
struct MatchStmt : Stmt {
    struct Case {
        ExprPtr pattern;  // 字面量或绑定标识符；nullptr = 通配
        std::unique_ptr<BlockStmt> body;
    };
    ExprPtr subject;
    std::vector<Case> cases;
    MatchStmt() : Stmt(StmtKind::Match) {}
};

// class 声明 class Name(Father) { [type field;]* [def method(self,...){...}]* }
struct FunctionDefStmt;
struct ClassDeclStmt : Stmt {
    struct Field {
        std::string type;
        std::string name;
    };
    std::string name;
    std::string parent;  // 父类名（空 = 无父类，单继承）
    std::vector<Field> fields;
    std::vector<std::unique_ptr<FunctionDefStmt>> methods;
    ClassDeclStmt() : Stmt(StmtKind::ClassDecl) {}
};

// operator 重载声明（只能写在顶层，不能写在 class 内）
//   一元： 返回类型 operator 运算符 类型 形参 { 体 }
//   二元： 返回类型 operator 类型 形参 运算符 类型 形参 { 体 }
struct OperatorDeclStmt : Stmt {
    std::string ret_type;  // 返回类型名
    std::string op;        // 运算符文本（如 "+" / "-" / ">" / "++++"）
    bool unary = false;    // prefix form (kept for codegen compatibility)
    // Form of the operator declaration:
    //   'p' prefix   `operator(1) $ int a`
    //   'b' infix    `operator(1) int a + int b`
    //   's' postfix  `operator(1) int a ++++`
    //   'x' bracket  `operator(1) float f [int a]`  (op == "[]")
    char form = 'b';
    int priority = 1;                    // smaller binds first (>= 1)
    // 解析优先级/结合性（bind 子句）；与 priority 是两个不同概念。
    bool has_bind = false;
    int bind_prec = 5;                   // 3..14，数字越小绑定越紧
    char bind_assoc = 'l';               // 'l' left / 'r' right / 'n' none
    std::string left_type, left_name;    // 左（一元时即唯一）操作数
    std::string right_type, right_name;  // 二元时的右操作数
    std::unique_ptr<BlockStmt> body;
    OperatorDeclStmt() : Stmt(StmtKind::OperatorDecl) {}
};

// 表达式语句
struct ExprStmt : Stmt {
    ExprPtr expr;
    explicit ExprStmt(ExprPtr e)
        : Stmt(StmtKind::ExprStmt), expr(std::move(e)) {}
};

// 语句块
struct BlockStmt : Stmt {
    std::vector<StmtPtr> stmts;
    BlockStmt() : Stmt(StmtKind::Block) {}
};

// If
struct IfStmt : Stmt {
    struct Elif {
        ExprPtr cond;
        std::unique_ptr<BlockStmt> body;
    };
    ExprPtr cond;
    std::unique_ptr<BlockStmt> then_body;
    std::vector<Elif> elif_list;
    std::unique_ptr<BlockStmt> else_body;
    IfStmt() : Stmt(StmtKind::If) {}
};

// for-in
struct ForInStmt : Stmt {
    std::string var;
    ExprPtr container;
    std::unique_ptr<BlockStmt> body;
    ForInStmt() : Stmt(StmtKind::ForIn) {}
};

// while
struct WhileStmt : Stmt {
    ExprPtr cond;
    std::unique_ptr<BlockStmt> body;
    WhileStmt() : Stmt(StmtKind::While) {}
};

struct BreakStmt : Stmt {
    BreakStmt() : Stmt(StmtKind::Break) {}
};
struct ContinueStmt : Stmt {
    ContinueStmt() : Stmt(StmtKind::Continue) {}
};

// return
struct ReturnStmt : Stmt {
    ExprPtr value;  // 可为空
    explicit ReturnStmt(ExprPtr v = nullptr)
        : Stmt(StmtKind::Return), value(std::move(v)) {}
};

// del
struct DelStmt : Stmt {
    bool delete_all = false;
    std::vector<ExprPtr> targets;  // Identifier or Dereference
    DelStmt() : Stmt(StmtKind::Del) {}
};

// global name[, ...]：在函数内把名字直接绑定到模块全局环境。
struct GlobalDeclStmt : Stmt {
    std::vector<std::string> names;
    GlobalDeclStmt() : Stmt(StmtKind::GlobalDecl) {}
};

// 函数定义：def name(...){...} / <返回类型> name(...){...} / auto
// name(...){...}
struct FunctionDefStmt : Stmt {
    std::string name;
    std::string ret_type;  // 声明的返回类型名；空或 "auto" = 自动推导
    TypeSpecPtr ret_type_spec;  // full generic return type, when declared
    std::vector<ParamDeclPtr> params;
    std::unique_ptr<BlockStmt> body;
    FunctionDefStmt() : Stmt(StmtKind::FunctionDef) {}
};

// raise 语句：raise [表达式];
//   无表达式 = 重抛当前异常
struct RaiseStmt : Stmt {
    ExprPtr value;
    RaiseStmt() : Stmt(StmtKind::Raise) {}
};

// 外部 C 函数声明（Lib-O3）：
//   extdef <c类型> <名字>(<c类型> <形参名>, ...) [from "库文件"];
//   c 类型：cint/cuint/clong/culong/cdouble/cstr/cptr
struct ExtDefStmt : Stmt {
    std::string ret_type;
    std::string name;
    std::vector<std::pair<std::string, std::string>> params;  // (类型, 形参名)
    std::string lib;  // from "..." 指定的库（空=默认搜索）
    ExtDefStmt() : Stmt(StmtKind::ExtDef) {}
};

// import
struct ImportStmt : Stmt {
    std::string module;
    std::string alias;
    std::vector<std::string> items;  // from import
    bool is_from = false;
    ImportStmt() : Stmt(StmtKind::Import) {}
};

// try-catch-finally
struct TryCatchStmt : Stmt {
    std::unique_ptr<BlockStmt> try_body;
    std::string exception_type;
    std::string exception_var;
    std::unique_ptr<BlockStmt> catch_body;
    std::unique_ptr<BlockStmt> finally_body;
    TryCatchStmt() : Stmt(StmtKind::TryCatch) {}
};

// 整个程序 = 语句列表
struct Program {
    std::vector<StmtPtr> stmts;
};

}  // namespace vortex

#endif  // VORTEX_AST_H
