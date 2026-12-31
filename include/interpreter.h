#ifndef VORTEX_INTERPRETER_H
#define VORTEX_INTERPRETER_H

#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "ast.h"
#include "value.h"

namespace vortex {

// 控制流信号
enum class CtrlFlow { None, Break, Continue, Return };

struct ControlSignal {
    CtrlFlow type = CtrlFlow::None;
    ValuePtr value;  // for return
};

// 作用域：Environment 实现一个链
class Environment {
   public:
    explicit Environment(Environment* parent = nullptr) : parent_(parent) {}

    // 定义变量（在当前作用域）
    void define(const std::string& name, ValuePtr value, bool is_const = false);
    // 定义引用别名：对该名字的读写都转发到 target_env 里的 target 变量
    void define_alias(const std::string& name, Environment* target_env,
                      const std::string& target);
    // 返回直接定义该名字的作用域（当前作用域或祖先），找不到返回 nullptr
    Environment* owner_of(const std::string& name);
    // 查找变量（向上递归）
    ValuePtr& lookup(const std::string& name);
    // 赋值：必须先存在
    void assign(const std::string& name, ValuePtr value);
    // Whether the name resolves to a const binding (aliases follow targets).
    bool is_const(const std::string& name) const;
    // 是否存在
    bool has(const std::string& name) const;
    // 删除
    void erase(const std::string& name);
    void clear_all();

    // 当前作用域定义的所有名字（用于 del *）
    std::vector<std::string> locals() const;
    // 整条作用域链可见的名字（去重），用于"did you mean"建议
    std::vector<std::string> all_names() const;

    Environment* parent() { return parent_; }
    void set_function_scope(bool v) { function_scope_ = v; }
    bool is_function_scope() const { return function_scope_; }

   private:
    Environment* parent_ = nullptr;
    bool function_scope_ = false;
    std::unordered_map<std::string, std::pair<ValuePtr, bool>>
        vars_;  // value, is_const
    // 引用别名：name -> (定义目标的作用域, 目标变量名)
    std::unordered_map<std::string, std::pair<Environment*, std::string>>
        aliases_;
};

class Interpreter {
   public:
    Interpreter();

    // 运行整个程序
    ValuePtr run(const Program& program);

    // 运行单条语句
    ControlSignal execute(const Stmt* stmt);
    // 求值表达式
    ValuePtr evaluate(const Expr* expr);

    // 获取全局环境
    Environment& globals() { return globals_; }

    // 模块搜索根目录（默认 cwd）；main 入口可设为脚本所在目录
    void set_module_path(const std::string& dir) { module_base_ = dir; }

    // 记录源码供运行时错误定位（path + 各行文本）；便于输出 file:line:col:
    // error: 上下文
    void set_source_for_errors(const std::string& path, const std::string& src);

    // 注册额外模块（供编辑器等注入出厂标配之外的模块，如 gui）
    void register_extra_module(const std::string& name, ValuePtr mod);

    // 输出输出接口（以便重定向）
    std::function<void(const std::string&)> print_output =
        [](const std::string& s) { fputs(s.c_str(), stdout); };
    std::function<std::string(const std::string&)> read_input =
        [](const std::string& p) {
            fputs(p.c_str(), stdout);
            fflush(stdout);
            std::string line;
            std::getline(std::cin, line);
            return line;
        };

    // 解析并执行字符串源
    void exec_source(const std::string& src);

    // run() 是否以未捕获的运行时错误结束（诊断已输出；调用方可据此返回非零退出码）
    bool had_runtime_error() const { return had_runtime_error_; }

    // 用户定义函数调用（供扩展模块在子线程/回调中调用用户函数）
    ValuePtr call_user_function(
        const FunctionValue* fn, const ValueVec& args,
        const std::unordered_map<std::string, ValuePtr>* kwargs = nullptr);
    ValuePtr call_user_function_with_env(
        const FunctionDefStmt* def, const ValueVec& args,
        Environment* parent_env,
        const std::unordered_map<std::string, ValuePtr>* kwargs = nullptr);

   private:
    Environment globals_;
    // Each OS thread has its own execution-environment slot. Worker threads
    // must never overwrite the main thread's current scope (which may point
    // into a stack-allocated block).
    Environment*& current_env_ref();

    // 运行时错误定位（gcc/clang 风格 file:line:col: error: 消息 + 源码上下文）
    int cur_line_ = 0, cur_col_ = 0;  // 当前正在执行的语句位置
    std::string err_path_;            // 源码文件路径（显示用）
    std::vector<std::string>
        err_lines_;  // 源码按行拆分（0 基，行号 = index+1）
    // 组装 "path:line:col: error: msg\n  | <src line>\n  | <caret>"，
    // 其后按 trace（"at fn (file:line)" 链）逐行输出；无源码行时退回纯消息。
    // line<=0 时用当前语句位置（cur_line_/cur_col_）。
    std::string format_error(const std::string& msg,
                             const std::vector<std::string>& trace = {},
                             int line = 0, int col = 0) const;

    // ---- 调用帧（阶段 1.1）----
    // 每个用户函数调用压入一帧：函数名 + 调用点 line/col。
    // 与 cur_exc_* 一样按线程隔离，避免主线程与 worker 线程互相干扰。
    struct CallFrame {
        std::string fn;
        int line = 0;
        int col = 0;
    };
    std::vector<CallFrame>& frames_ref();
    void push_frame(const std::string& fn);
    void pop_frame();
    // 当前帧栈快照，最内层在前，每项 "at fn (file:line)"
    std::vector<std::string> snapshot_frames();

    // call_user_function_with_env 的实际实现（外层包装负责压/弹调用帧并快照）
    ValuePtr call_user_function_impl(
        const FunctionDefStmt* def, const ValueVec& args, Environment* parent_env,
        const std::unordered_map<std::string, ValuePtr>* kwargs);
    // 顶层 run() 是否因未捕获的运行时错误而终止（供 main 决定退出码）
    bool had_runtime_error_ = false;

    // Named-keyword frames are per-thread because calls on the main thread
    // and worker threads must not pop each other's frames.
    std::vector<std::unordered_map<std::string, ValuePtr>>& kwarg_stack_ref();

    // 已注册的标准库模块（供 import 使用）
    std::unordered_map<std::string, ValuePtr> std_modules_;

    // 已加载的用户模块（.vt/.vtp 源码模块）。子解释器须保活：
    // 模块内函数闭包捕获其 globals_ 与 AST(def 指针)，销毁则悬空。
    std::unordered_map<std::string, std::unique_ptr<Interpreter>> user_modules_;

    // A .vtp package used as a namespace (`import pkg` -> pkg.a.f()) keeps one
    // interpreter per contained .vt module, so their globals/AST stay alive.
    std::vector<std::unique_ptr<Interpreter>> package_subs_;
    // Set when this interpreter runs a module that lives inside a .vtp archive:
    // further `import`s are resolved against the same archive first, so sibling
    // modules of a packaged library can import each other.
    std::string package_archive_;

    std::string module_base_;  // import 用户模块的搜索根（脚本目录 > cwd）

    // 由本解释器持有并执行的 Program（供模块导入复用，保活函数 def 指针）
    std::shared_ptr<Program> held_prog_;

    // 当前正在处理的异常（供 `raise;` 重抛）；每线程独立。
    // 除类型/消息外还保留原始调用栈与出错位置，重抛时可原样输出。
    struct ExcState {
        std::string type;
        std::string msg;
        std::vector<std::string> frames;
        int line = 0;
        int col = 0;
    };
    ExcState& cur_exc_ref();

    // 加载用户源码模块（import 未命中 std_modules_ 时）；失败抛 RuntimeError
    ValuePtr load_user_module(const std::string& module);
    // `import pkg` where pkg.vtp holds several .vt files: returns a module
    // whose members are those files, named after their basenames. Returns
    // nullptr when the archive is a plain single-module package (handled by
    // load_user_module).
    ValuePtr try_load_package_module(const std::string& module);
    // Parse + run one module source in a fresh sub-interpreter; returns its
    // Module value and moves the sub-interpreter into `keep` (or
    // user_modules_).
    ValuePtr build_module_from_source(
        const std::string& module, const std::string& src,
        const std::string& module_dir,
        std::vector<std::unique_ptr<Interpreter>>* keep,
        std::unique_ptr<Interpreter>* single_holder,
        const std::string& package_archive = "");

    // push/pop scope
    struct ScopeGuard {
        Interpreter* interp;
        Environment saved;
        explicit ScopeGuard(Interpreter* i, Environment* new_env) : interp(i) {
            interp->current_env_ref() = new_env;
        }
        ~ScopeGuard() {
            // 回到父作用域
            Environment*& env = interp->current_env_ref();
            if (env && env->parent())
                env = env->parent();
            else
                env = &interp->globals_;
        }
    };

    Environment* enter_scope();
    void leave_scope();

    // 执行辅助
    ControlSignal execute_block(const std::vector<StmtPtr>& stmts);

    // 语句执行分派
    ControlSignal exec_var_decl(const VarDeclStmt* s);
    ControlSignal exec_const_decl(const ConstDeclStmt* s);
    ControlSignal exec_if(const IfStmt* s);
    ControlSignal exec_for(const ForInStmt* s);
    ControlSignal exec_while(const WhileStmt* s);
    ControlSignal exec_del(const DelStmt* s);
    ControlSignal exec_function_def(const FunctionDefStmt* s);
    ControlSignal exec_import(const ImportStmt* s);
    ControlSignal exec_try(const TryCatchStmt* s);
    ControlSignal exec_raise(const RaiseStmt* s);
    ControlSignal exec_class(const ClassDeclStmt* s);
    // ---- operator 重载（只能顶层声明）----
    // 重载表：key = "op#左类型" (一元) 或 "op#左类型#右类型" (二元)
    // 每条记录还保存声明所在的模块作用域：导入模块声明的运算符在调用方执行时，
    // 函数体必须能解析该模块内的类名/全局名。
    struct OpOverload {
        const OperatorDeclStmt* decl = nullptr;
        Environment* env = nullptr;
        int priority = 1;
    };
    std::unordered_map<std::string, OpOverload> op_overloads_;
    // 已声明的 class：类名 -> class 值（供父链回退查找）
    std::unordered_map<std::string, ValuePtr> classes_;
    ControlSignal exec_operator_decl(const OperatorDeclStmt* s);
    // form: 'p' prefix / 's' postfix / 'b' infix / 'x' bracket (f[a])
    const OpOverload* find_operator(const std::string& op,
                                    const std::string& lt,
                                    const std::string& rt, char form) const;
    // When the left operand is a plain variable, its storage is passed via
    // lval_env/lval_name so a postfix operator body can mutate it in place.
    ValuePtr call_operator(const OpOverload& ov, const ValuePtr& l,
                           const ValuePtr& r, Environment* lval_env = nullptr,
                           const std::string& lval_name = "");
    // call_operator 的实际实现（外层负责压/弹调用帧并快照错误栈）
    ValuePtr call_operator_body(const OpOverload& ov, const ValuePtr& l,
                                const ValuePtr& r, Environment* lval_env,
                                const std::string& lval_name);
    // ---- 外部 C 函数（Lib-O3）----
    // extdef 表：名字 -> 声明（顶层声明；run 前预扫描以支持先调用后声明）
    std::unordered_map<std::string, const ExtDefStmt*> extdefs_;
    // 已加载库句柄缓存：库路径 -> 模块句柄（HMODULE / dlopen handle）
    std::unordered_map<std::string, void*> ext_handles_;
    ControlSignal exec_extdef(const ExtDefStmt* s);
    // 动态调用外部 C 函数（Windows：LoadLibrary + GetProcAddress；POSIX：dlopen/dlsym）
    ValuePtr call_extern(const ExtDefStmt* ed, const CallExpr* e);

    // 表达式求值分派
    ValuePtr eval_literal(const LiteralExpr* e);
    ValuePtr eval_identifier(const IdentifierExpr* e);
    ValuePtr eval_unary(const UnaryOpExpr* e);
    ValuePtr eval_binary(const BinaryOpExpr* e);
    ValuePtr eval_ternary(const TernaryOpExpr* e);
    ValuePtr eval_assign(const AssignOpExpr* e);
    ValuePtr eval_call(const CallExpr* e);
    ValuePtr eval_member(const MemberAccessExpr* e);
    ValuePtr eval_subscript(const SubscriptExpr* e);
    ValuePtr eval_list_init(const ListInitExpr* e);
    ValuePtr eval_dict_init(const DictInitExpr* e);
    ValuePtr eval_lambda(const LambdaExpr* e);
    ValuePtr eval_cast(const CastExpr* e);
    ValuePtr eval_list_comp(const ListCompExpr* e);
    ValuePtr eval_dict_comp(const DictCompExpr* e);

    // 辅助：赋值目标解析（返回可修改的引用）
    ValuePtr& resolve_lvalue(const Expr* target);
    ValuePtr& variable_ref(const std::string& name);

    // 内置函数
    ValuePtr call_builtin(const std::string& name, const ValueVec& args);
    bool is_builtin(const std::string& name) const;

    // 容器方法调用
    ValuePtr call_method(const ValuePtr& obj, const std::string& method,
                         const ValueVec& args);

    // 初始化全局内置函数
    void init_builtins();
    // 初始化标准库模块（math / time / random）
    void init_modules();

    // 左值地址保存（@var）
    // 解释器辅助：赋值
    void perform_assign(ValuePtr& target_ref, const std::string& op,
                        ValuePtr rhs);
};

}  // namespace vortex

#endif  // VORTEX_INTERPRETER_H
