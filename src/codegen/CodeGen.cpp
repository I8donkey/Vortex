// ============================================================
// CodeGen.cpp — vortex LLVM 后端（P1 子集）
//
// 支持：int/float/bool/str 字面量与变量、算术/比较/逻辑运算、
//       if/while、用户 def 函数（int/double 参数）、print、math 初值。
// 标量直通原生寄存器；字符串经 VStr*（引用计数运行时）收发。
// ============================================================
#include "codegen/CodeGen.h"

#include <cmath>
#include <limits>

#include "../suggest.h"
#include "codegen/ModuleLoader.h"
#include "diagnostics.h"
#include "interpreter.h"
#include "lexer.h"
#include "parser.h"
#include "stdlib_decl.h"

// LLVM
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>

// LLVM 大版本间的 API 差异（CI 上可能拿到 17，本地/macOS/Windows 为
// 23，需同时兼容）：
//   * 17 起 Host/Triple 头文件从 llvm/Support/ 迁到 llvm/TargetParser/
//   * 18 起 CodeGenOptLevel 取代 CodeGenOpt::Level（17 及更早没有该枚举）
//   * 18 起 CodeGenFileType 变为 enum class（成员名 ObjectFile；更早为
//   CGFT_ObjectFile）
//   * 较新版本（约 22 起）lookupTarget/createTargetMachine 首参改为 const
//   llvm::Triple&
#if LLVM_VERSION_MAJOR >= 17
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/Triple.h>
#else
#include <llvm/Support/Host.h>
#include <llvm/Support/Triple.h>
#endif

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace vortex {
namespace cg {

// 可靠地判断基本块是否已含终止指令（遍历，避免 getTerminator
// 在空块上的不可靠行为）
static bool block_has_term(llvm::BasicBlock* bb) {
    if (!bb) return false;
    for (auto& I : *bb)
        if (I.isTerminator()) return true;
    return false;
}

// ==================== operator 重载辅助 ====================
static std::string canon_type_name(const std::string& n);

// Overload key matching the interpreter: op#form#Type[#RightType].
static std::string op_key(const std::string& op, const std::string& lt,
                          const std::string& rt, char form) {
    std::string key = op + "#" + form + "#" + canon_type_name(lt);
    if (form == 'b' || form == 'x') key += "#" + canon_type_name(rt);
    return key;
}

// 类型名规范化：把别名映射为解释器使用的基础类型名（class 名原样保留）
static std::string canon_type_name(const std::string& n) {
    if (n == "float" || n == "double" || n == "f32" || n == "f64")
        return "float";
    if (n == "str" || n == "string" || n == "unistr") return "str";
    if (n == "bool") return "bool";
    if (n == "int" || n == "long" || n == "uint" || n == "ulong") return "int";
    return n;
}

// 运算符助记名：生成唯一函数名，避免符号字符出现在 LLVM 标识符中
static std::string op_mnemonic(const std::string& op) {
    if (op == "+") return "add";
    if (op == "-") return "sub";
    if (op == "*") return "mul";
    if (op == "/") return "div";
    if (op == "//") return "idiv";
    if (op == "%") return "mod";
    if (op == "**") return "pow";
    if (op == "&") return "band";
    if (op == "|") return "bor";
    if (op == "^") return "bxor";
    if (op == "<<") return "shl";
    if (op == ">>") return "shr";
    if (op == "&&") return "land";
    if (op == "||") return "lor";
    if (op == "==") return "eq";
    if (op == "!=") return "ne";
    if (op == "<") return "lt";
    if (op == ">") return "gt";
    if (op == "<=") return "le";
    if (op == ">=") return "ge";
    if (op == "!") return "not";
    return "unk";
}

// 内建错误类型名（raise Error("...") / catch (Type e)）
static bool is_builtin_error_type(const std::string& n) {
    static const char* k[] = {
        "Error",          "TypeError",         "ValueError", "IndexError",
        "KeyError",       "ZeroDivisionError", "NameError",  "RuntimeError",
        "AssertionError", "SintaxError",       "SyntaxError"};
    for (const char* s : k)
        if (n == s) return true;
    return false;
}

// ==================== 静态类型 ====================
enum class VType {
    Int,
    UInt,
    Float,
    Bool,
    Str,
    Bin,
    Json,
    Char,
    Unichar,
    List,
    StrList,
    StrListList,
    Dict,
    Set,
    UndSet,
    Stack,
    Queue,
    Pair,
    Tuple,
    Object,
    Ref,
    Optional,
    None,
    Closure,
    ExtFloat,
    Void
};

struct LVal {
    VType type;
    llvm::Value* val = nullptr;   // 值 (标量) 或指针 (Str)
    llvm::Value* slot = nullptr;  // 变量槽（alloca 或模块全局，用于读写）
    VType ref_pointee =
        VType::Void;  // type==Ref 时的被引用变量类型（Void 表未知/非引用）
    std::string obj_class;  // type==Object 时的静态类名（供字段/方法静态解析）
    std::string
        type_desc;  // type() 用的静态类型描述（元组等；空 = 由类型推导）
    // For Ref values: pointee types from the immediate target outward.
    // E.g. @int -> {Int}; @address_var -> {Ref, Int}.
    std::vector<VType> ref_chain;
    // Lambda AST when this slot was initialized with a lambda expression.
    const LambdaExpr* lambda = nullptr;
    // True for const bindings; Ref values carry the ultimate target's flag.
    bool is_const = false;
    bool ref_const = false;
    // Element type for typed homogeneous lists (StrList etc.).
    VType elem_type = VType::Void;
    // Element parameters: pair=(first,second), tuple=(fields),
    // dict=(key,value).
    std::vector<VType> elem_params;
    // Per-element source types for heterogeneous list literals (JSON).
    std::vector<VType> elem_arg_types;
    // Optional runtime "deleted by del ~p" flag associated with this slot.
    llvm::Value* deleted_slot = nullptr;
    // Address expression carries the target's deletion flag through @/~.
    llvm::Value* ref_deleted_slot = nullptr;
    // Dynamic flag on a loaded value: print as None after del ~address.
    llvm::Value* deleted_dynamic = nullptr;
    // Shared per-name liveness flag used by closure captures.
    llvm::Value* live_slot = nullptr;
    // True after `del name`; lookup skips it but redeclaration can reuse slot.
    bool binding_deleted = false;
    // True for variables bound by a typed catch (`catch (ValueError e)`): in the
    // interpreter that variable is an Error object keeping the original
    // origin/trace, so `raise e;` rethrows the caught record instead of a fresh one.
    bool is_caught_error = false;
};

// ==================== 代码生成器 ====================
class Gen {
   public:
    Gen(const Program& p, const BuildConfig& cfg, std::string source_path = {})
        : prog_(p), cfg_(cfg), source_path_(std::move(source_path)) {
        fns_["print"] = std::make_pair(VType::Void, Builtin::Print);
        fns_["math.pow"] = std::make_pair(VType::Float, Builtin::Pow);
        fns_["math.sqrt"] = std::make_pair(VType::Float, Builtin::Sqrt);
        fns_["math.fabs"] = std::make_pair(VType::Float, Builtin::Fabs);
    }

    // 生成整个 module；返回错误（空=成功）
    std::string run(llvm::Module& mod);

   private:
    enum class Builtin { Print, Pow, Sqrt, Fabs, None };
    const Program& prog_;
    const BuildConfig& cfg_;
    std::string source_path_;  // 脚本源码路径（嵌入产物供运行期诊断使用）
    llvm::Module* mod_ = nullptr;
    llvm::IRBuilder<>* B = nullptr;

    // 当前函数的变量表: name -> (type, alloca 指针)
    std::vector<std::unordered_map<std::string, LVal>> scopes_;
    // scopes_ indices that belong to function/lambda bodies (not blocks).
    std::vector<size_t> function_scope_indices_;
    // 是否位于顶层(全局)作用域：为 true
    // 时变量提升为模块全局，供函数跨作用域访问
    bool top_level_ = false;
    // 当前函数返回类型
    VType fn_ret_ = VType::Void;
    // 每函数推断出的返回类型（key=LLVM 函数名，如用户模块 "foo.add"）
    std::unordered_map<std::string, VType> fn_ret_map_;
    // 每函数的形参底型（key 同上）。在生成函数体之前预注册，使调用点可以
    // 按签名转换实参（例如未标注的参数默认 i64，而字符串实参是 ptr）。
    std::unordered_map<std::string, std::vector<VType>> fn_param_types_;
    // Generic element/field types for parameters and return values.
    std::unordered_map<std::string, std::vector<std::vector<VType>>>
        fn_param_elem_params_;
    std::unordered_map<std::string, std::vector<VType>> fn_ret_elem_params_;
    // 与 fn_param_types_ 平行：该形参是否未写类型（可由调用点/用法反推）。
    std::unordered_map<std::string, std::vector<bool>> fn_param_unknown_;
    // Top-level function declarations retain default-value AST nodes.
    std::unordered_map<std::string, const FunctionDefStmt*> fn_defs_;
    std::unordered_set<std::string> deleted_fns_;
    std::unordered_map<const LambdaExpr*, VType> lambda_ret_types_;
    std::unordered_map<const LambdaExpr*, std::vector<VType>> lambda_param_types_;
    // Contextual element-type hints supplied before generating a lambda body.
    std::unordered_map<const LambdaExpr*, std::vector<VType>> lambda_param_hints_;
    // Variable name -> lambda initializers observed during the scan pass.
    std::unordered_map<std::string, std::vector<const LambdaExpr*>>
        lambda_var_decls_;
    // Lightweight top-level variable types for default expressions.
    std::unordered_map<std::string, VType> top_level_types_;
    // 调用点扫描期间所在的函数定义（用于从函数体用法反推形参类型）。
    const FunctionDefStmt* scan_fn_ = nullptr;
    llvm::Function* cur_fn_ = nullptr;
    // Stack of loop continuation and exit blocks for break/continue.
    std::vector<llvm::BasicBlock*> continue_blocks_;
    std::vector<llvm::BasicBlock*> break_blocks_;
    // lambda 序列号（生成唯一匿名函数名）
    int lam_seq_ = 0;
    // 异常清理栈（当前函数内按词法嵌套顺序）：nullptr = vor_ex_pop()（活跃 try），
    // 非空 = vor_ex_end_catch(guard)（活跃 catch）。供 return/break/continue 在非
    // 正常跳出 try/catch 时成对释放 handler/恢复异常上下文。
    std::vector<llvm::Value*> eh_cleanups_;
    std::vector<size_t> loop_eh_marks_;  // 每层循环入口对应的 eh_cleanups_ 下标
    // 内建函数表
    std::unordered_map<std::string, std::pair<VType, Builtin>> fns_;

    // ---- class 声明（单继承；运行时装箱 + 静态方法解析）----
    // 类表：类名 -> 父类 / 自有字段 / 方法（方法声明在 Program 内保活）
    struct ClassInfo {
        std::string name;
        std::string parent;  // 空 = 无父类
        std::vector<std::pair<std::string, std::string>>
            fields;  // (类型, 字段名)，仅自有
        std::vector<const FunctionDefStmt*> methods;
    };
    std::unordered_map<std::string, ClassInfo> classes_;
    // 预处理：扫描顶层 class 声明，构建 classes_
    void collect_classes();
    const ClassInfo* find_class(const std::string& n) const;
    // 沿父链查找方法（子类优先）；owner 回传定义所在类名
    const FunctionDefStmt* find_method(const std::string& cls,
                                       const std::string& name,
                                       std::string* owner = nullptr) const;
    // 取/建某 class 的运行时类对象全局 g_cls_<name>
    llvm::GlobalVariable* class_global(const std::string& name);
    // 常量 C 字符串（字段名/方法名/类名用）
    llvm::Value* cstr(const std::string& s);
    // 生成一个 class：运行时登记（类/父类/自有字段）+ 生成各方法函数
    void gen_class(const ClassDeclStmt* cd);
    // 生成一个方法函数：签名 (self, 形参...) → 推断返回类型
    void gen_method_fn(const std::string& cls, const FunctionDefStmt* fd);
    // 构造实例：vor_obj_new + 沿父链调用 init
    LVal gen_construct(const std::string& cls, const CallExpr* c);
    // 实例方法调用：静态解析目标 + 直接调用（自动前置 self）
    LVal gen_method_call(const LVal& obj, const std::string& name,
                         const CallExpr* c);
    // 推导函数/方法返回实例的类名（显式返回类型或 return 构造/转发调用）
    std::string ret_class_of(const FunctionDefStmt* fd, int depth = 0) const;
    // 实例字段读取
    LVal gen_obj_field_read(const LVal& obj, const std::string& member);
    // 把实参规整为目标形参类型
    llvm::Value* coerce_arg(LVal v, VType target);
    // Bind positional and keyword arguments and emit omitted defaults.
    // `param_offset` skips an implicit receiver parameter.
    struct BoundArg {
        LVal value;
        size_t param_index = 0;
    };
    std::vector<BoundArg> bind_call_args(
        const std::vector<std::unique_ptr<ParamDecl>>& params,
        const std::vector<ExprPtr>& positional,
        const std::vector<std::pair<std::string, ExprPtr>>& kwargs,
        size_t param_offset, const std::string& owner_desc);
    // 把值规整为字符串值（raise 的消息 / 字符串拼接复用）
    llvm::Value* to_vstr(LVal v);
    // 常量 C 字符串 -> VStr*
    llvm::Value* vstr_const(const std::string& s);

    // ---- operator 重载（顶层声明；静态分派）----
    // 重载表：key = op_key(op, lt, rt, unary) -> 声明（声明在 Program 内保活）
    std::unordered_map<std::string, const OperatorDeclStmt*> op_overloads_;
    // 预处理：扫描顶层 operator 声明，构建 op_overloads_
    void collect_operators();
    // 类型名 -> VType（class 名 -> Object）
    VType type_from_name(const std::string& n) const;
    VType param_type(const ParamDecl& p);
    // LVal 的静态类型名（class 实例 -> 类名，其余 -> 基础类型名；未知 -> ""）
    std::string lval_type_name(const LVal& v) const;
    // operator 函数名（唯一、可打印）
    std::string op_fn_name(const OperatorDeclStmt* od) const;
    // 生成一个 operator 函数
    void gen_operator_fn(const OperatorDeclStmt* od);
    // Look up an overload by declaration form, then class ancestry.
    const OperatorDeclStmt* find_operator_decl(const std::string& op,
                                               const std::string& lt,
                                               const std::string& rt,
                                               char form) const;
    // 调用重载：构造实参并按声明返回类型收尾
    LVal call_operator_fn(const OperatorDeclStmt* od, const LVal& l,
                          const LVal& r);

    // ---- 外部 C 函数（Lib-O3）----
    // extdef 表：名字 -> 声明（声明在 Program 内保活）
    std::unordered_map<std::string, const ExtDefStmt*> extdefs_;
    // 预处理：扫描顶层 extdef 声明，构建 extdefs_
    void collect_extdefs();
    // C 类型名 -> LLVM
    // 类型（cint/cuint→i32、clong/culong→i64、cdouble→f64、cstr/cptr→ptr）
    llvm::Type* c_abi_type(const std::string& n) const;
    // 发射 extdef 的 LLVM 函数声明（外部链接）
    void gen_extdef(const ExtDefStmt* ed);
    // 外部函数调用：实参/返回值按 C ABI 转换
    LVal gen_ext_call(const ExtDefStmt* ed, const CallExpr* c);

    // ---- auto 解构绑定 ----
    // auto [a, b, c] = 表达式;  元素按位置绑定为
    // int（tuple/pair/list/实例字段）
    void gen_destructure(const VarDeclStmt* vd);

    // ---- type() 静态类型描述 ----
    // 表达式 -> 类型名（元组为
    // auto_generated_class(元素类型,...)，与解释器口径一致）
    std::string type_desc_of_expr(const Expr* e);
    // 静态类型 -> 类型名字符串（对齐解释器 Value::type_name）
    static std::string vtype_desc(VType t);

    // ---- 调试信息（P3，DIBuilder 发射 DWARF） ----
    llvm::DIBuilder* DB = nullptr;
    llvm::DICompileUnit* CU = nullptr;
    llvm::DIFile* DIF = nullptr;
    llvm::DISubprogram* cur_sp_ = nullptr;
    unsigned dbg_line_ = 0;
    bool debug_on() const { return cfg_.debug; }

    // 运行时函数声明缓存
    llvm::Function* declare_runtime(const char* name, llvm::Type* ret,
                                    std::vector<llvm::Type*> params,
                                    bool vararg = false);
    llvm::Value* decl_vor(const char* name, VType ret,
                          std::vector<VType> params);

    // 表达式/语句生成
    LVal gen_expr(const Expr* e);
    void gen_stmt(const Stmt* s);
    void gen_const_decl(const ConstDeclStmt* s);
    void gen_del(const DelStmt* s);
    void gen_block(const std::vector<StmtPtr>& body);
    // 闭包（P3）：生成 lambda 匿名函数并构造闭包值
    LVal gen_lambda(const LambdaExpr* le);
    void gen_return(const ReturnStmt* s);
    // 运行期坐标/调用帧/异常清理发射辅助
    void emit_frame_push(const std::string& name);
    void emit_frame_pop();
    void emit_eh_cleanups(size_t base);

    // 变量
    llvm::AllocaInst* make_alloca(VType t, llvm::Function* f, const char* nm);
    llvm::Type* llvm_type(VType t) const;
    bool lookup_var(const std::string& n, LVal& out) const;
    // Lazily allocate the deletion flag for an addressable binding.
    llvm::Value* ensure_deleted_flag(const std::string& name, LVal& target);
    // Ensure a binding has a shared liveness flag for closure captures.
    llvm::Value* ensure_live_flag(const std::string& name, LVal& target);

    // 二进制运算
    LVal gen_binop(const BinaryOpExpr* b);
    // 精确十进制二元/比较运算（任一操作数为 extfloat）
    LVal gen_ext_binop(const std::string& op, LVal l, LVal r);

    // 内置函数调用
    LVal gen_call(const CallExpr* c);
    // 阶段 3 声明表通用发射与查表（仅匹配 CgMode::Generic 行；未命中不产码回落旧链）
    const stdlib::FnDecl* find_stdlib_generic(const std::string& fname,
                                              const CallExpr* c);
    LVal gen_stdlib_generic(const stdlib::FnDecl* d, const CallExpr* c);
    llvm::Value* to_fp_val(const LVal& v);
    llvm::Value* val_to_str_val(const LVal& v);
    LVal nothing_val();
    // 输出一个值到 stdout
    void emit_any(LVal v);
    void emit_any_live(LVal v);
    // 把值规整为 i64 槽位（布尔零扩展、浮点按位拷贝）
    llvm::Value* to_i64(LVal v);
    // Convert a scalar value to a runtime string pointer.
    llvm::Value* to_str_value(LVal v);
    // Convert any dynamically typed value to the i1 condition used by branches.
    llvm::Value* gen_truthiness(const LVal& v);
    // Emit a compound assignment into an i64-backed object/container slot.
    llvm::Value* gen_i64_compound(const std::string& op, llvm::Value* old,
                                  llvm::Value* rhs, const std::string& tag);
    // 用户函数推断返回类型（P1 简化：返回最后 return 的类型/当前记录）
    VType fn_ret_of(const std::string& fnname);
    // 第一遍扫描顶层函数：登记形参类型、显式返回类型，并为 auto/def 函数
    // 迭代推断返回类型。这样前向调用和跨模块调用都能取得正确签名。
    void register_top_level_signatures();
    // 扫描所有调用点，用实参类型反推未标注形参的底型（如字符串参数）。
    void scan_calls_in_stmt(const Stmt* s);
    void scan_calls_in_expr(const Expr* e);
    void note_call(const CallExpr* c);
    // 静态推断一个表达式的大致类型（供函数返回类型推断；不发射代码）
    VType infer_expr_type(const Expr* e);
    // 推断函数的返回类型（遍历 return 语句），未知→Int
    VType infer_fn_ret(const FunctionDefStmt* fd);
    VType infer_block_ret(const std::vector<StmtPtr>& body);
    // 收集可用于"did you mean"的标识符候选（作用域 + 内建 + 常见模块名）
    std::vector<std::string> ident_candidates() const;

    // ---- 调试信息辅助（P3） ----
    void dbg_begin(llvm::Module& mod);  // 创建 DIBuilder/CU/DIFile
    void dbg_end();                     // finalize + 释放 DIBuilder
    llvm::DISubprogram* dbg_begin_func(llvm::Function* f, const char* nm);
    void dbg_step_line();            // 推进近似行号并设置 DebugLoc
    void dbg_locate(unsigned line);  // 以给定行号设置 DebugLoc(作用域=cur_sp_)
    void dbg_declare(const std::string& nm, VType t, llvm::Value* slot);
    llvm::DIType* dbg_dtype(VType t);

    // 控制流引用
    llvm::BasicBlock* cur_bb() const { return B->GetInsertBlock(); }
};

// ---------- LLVM 类型映射 ----------
llvm::Type* Gen::llvm_type(VType t) const {
    switch (t) {
        case VType::Int:
        case VType::UInt:
            return B->getInt64Ty();
        case VType::Float:
            return B->getDoubleTy();
        case VType::Bool:
            return B->getInt1Ty();
        case VType::Str:
            return B->getPtrTy();  // VStr*
        case VType::Bin:
            return B->getPtrTy();  // VBin*
        case VType::Json:
            return B->getPtrTy();  // canonical JSON text (VStr*)
        case VType::Char:
        case VType::Unichar:
            return B->getInt64Ty();
        case VType::List:
            return B->getPtrTy();  // VList*
        case VType::StrList:
            return B->getPtrTy();  // VList*（字符串列表）
        case VType::StrListList:
            return B->getPtrTy();  // VList*（嵌套字符串列表）
        case VType::Dict:
            return B->getPtrTy();  // VDict*
        case VType::Set:
        case VType::UndSet:
            return B->getPtrTy();  // VList* (sets reuse the runtime list)
        case VType::Stack:
        case VType::Queue:
            return B->getPtrTy();  // VList*（栈/队列复用动态数组）
        case VType::Pair:
            return B->getPtrTy();  // VPair*
        case VType::Tuple:
            return B->getPtrTy();  // VTuple*
        case VType::Object:
            return B->getPtrTy();  // VObj*（class 实例）
        case VType::ExtFloat:
            return B->getPtrTy();  // VStr*（规范十进制文本）
        case VType::Closure:
            return B->getPtrTy();  // RT_Closure*
        case VType::Ref:
            return B->getPtrTy();  // address of a variable slot
        case VType::Optional:
            return B->getPtrTy();  // nullable boxed channel value
        case VType::Void:
            return B->getVoidTy();
        case VType::None:
            return B->getInt64Ty();
    }
    return B->getVoidTy();
}

// ---------- 调试信息（P3：DIBuilder 发射 DWARF） ----------
void Gen::dbg_begin(llvm::Module& mod) {
    DB = new llvm::DIBuilder(mod);
    dbg_line_ = 0;
    cur_sp_ = nullptr;
    // 伪源文件名：扩展名不影响 DWARF 使用（gdb 可据此定位）
    DIF = DB->createFile("vortex.vt", ".");
    CU = DB->createCompileUnit(llvm::dwarf::DW_LANG_C99, DIF, "vtcc", false, "",
                               0);
}

void Gen::dbg_end() {
    if (!DB) return;
    DB->finalize();
    delete DB;
    DB = nullptr;
}

// 函数级 DI：为每个函数创建 DISubprogram，并把 DebugLoc 作用域切到该函数
llvm::DISubprogram* Gen::dbg_begin_func(llvm::Function* f, const char* nm) {
    if (!DB) return nullptr;
    ++dbg_line_;
    llvm::DISubroutineType* st = DB->createSubroutineType(
        DB->getOrCreateTypeArray(llvm::ArrayRef<llvm::Metadata*>()));
    llvm::DISubprogram* sp = DB->createFunction(
        DIF, nm, f->getName(), DIF, dbg_line_, st, dbg_line_,
        llvm::DINode::FlagZero, llvm::DISubprogram::SPFlagDefinition);
    f->setSubprogram(sp);
    cur_sp_ = sp;
    // 函数入口基本块指令定位到本函数行
    if (B)
        B->SetCurrentDebugLocation(
            llvm::DILocation::get(B->getContext(), dbg_line_, 0, sp));
    return sp;
}

// 推进近似行号并设置 DebugLoc（AST 未携带行号，用单调计数器近似）
void Gen::dbg_step_line() {
    if (!DB) return;
    ++dbg_line_;
    dbg_locate(dbg_line_);
}

void Gen::dbg_locate(unsigned line) {
    if (!DB || !cur_sp_) {
        return;
    }
    B->SetCurrentDebugLocation(
        llvm::DILocation::get(B->getContext(), line, 0, cur_sp_));
}

llvm::DIType* Gen::dbg_dtype(VType t) {
    if (!DB) return nullptr;
    switch (t) {
        case VType::Int:
            return DB->createBasicType("int", 64, llvm::dwarf::DW_ATE_signed);
        case VType::UInt:
            return DB->createBasicType("uint", 64,
                                       llvm::dwarf::DW_ATE_unsigned);
        case VType::Float:
            return DB->createBasicType("float", 64, llvm::dwarf::DW_ATE_float);
        case VType::Bool:
            return DB->createBasicType("bool", 1, llvm::dwarf::DW_ATE_boolean);
        case VType::Str:
            return DB->createBasicType("str", 64, llvm::dwarf::DW_ATE_unsigned);
        case VType::Void:
            return DB->createBasicType("void", 0, llvm::dwarf::DW_ATE_unsigned);
        default:
            return DB->createBasicType("ptr", 64, llvm::dwarf::DW_ATE_unsigned);
    }
}

void Gen::dbg_declare(const std::string& nm, VType t, llvm::Value* slot) {
    // 注：本 LLVM 23 构建的 SelectionDAG 无法低调度旧式 llvm.dbg.declare 内建
    // （会走 visitTargetIntrinsic 崩溃），且新调试信息格式无经典开关。因此此处
    // 仅保留函数级 DISubprogram 与 DILocation（行号/断点/调用栈可用），逐变量
    // 声明由函数级信息替代，暂不发射 if it存在声明冲突。
    (void)nm;
    (void)t;
    (void)slot;
}

// ---------- 运行时函数 ----------
llvm::Function* Gen::declare_runtime(const char* name, llvm::Type* ret,
                                     std::vector<llvm::Type*> params,
                                     bool vararg) {
    // 复用已声明的同名函数，避免 LLVM 自动追加 .1/.2 编号导致符号名不匹配
    if (llvm::Function* existing = mod_->getFunction(name); existing)
        return existing;
    llvm::FunctionType* FT = llvm::FunctionType::get(ret, params, vararg);
    return llvm::Function::Create(FT, llvm::Function::ExternalLinkage, name,
                                  mod_);
}

llvm::Value* Gen::decl_vor(const char* name, VType ret,
                           std::vector<VType> params) {
    std::vector<llvm::Type*> pts;
    for (auto& p : params) pts.push_back(llvm_type(p));
    return declare_runtime(name, llvm_type(ret), pts);
}

// ---------- 变量表 ----------
bool Gen::lookup_var(const std::string& n, LVal& out) const {
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto f = it->find(n);
        if (f != it->end() && !f->second.binding_deleted) {
            out = f->second;
            return true;
        }
    }
    return false;
}

llvm::Value* Gen::ensure_deleted_flag(const std::string& name, LVal& target) {
    if (target.deleted_slot) return target.deleted_slot;
    if (!target.slot) return nullptr;
    llvm::Value* flag = make_alloca(VType::Bool, cur_bb()->getParent(),
                                    ("deleted_" + name).c_str());
    B->CreateStore(B->getFalse(), flag);
    target.deleted_slot = flag;
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            found->second.deleted_slot = flag;
            break;
        }
    }
    return flag;
}

llvm::Value* Gen::ensure_live_flag(const std::string& name, LVal& target) {
    if (target.live_slot) return target.live_slot;
    llvm::Function* F =
        top_level_ && cur_fn_ ? cur_fn_ : cur_bb()->getParent();
    if (!F) return nullptr;
    llvm::Value* flag =
        make_alloca(VType::Bool, F, ("live_" + name).c_str());
    B->CreateStore(B->getTrue(), flag);
    target.live_slot = flag;
    for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
        auto found = it->find(name);
        if (found != it->end()) {
            found->second.live_slot = flag;
            break;
        }
    }
    return flag;
}

llvm::AllocaInst* Gen::make_alloca(VType t, llvm::Function* f, const char* nm) {
    llvm::IRBuilderBase::InsertPointGuard guard(*B);
    llvm::BasicBlock& entry = f->getEntryBlock();
    B->SetInsertPoint(&entry, entry.begin());
    return B->CreateAlloca(llvm_type(t), nullptr, nm);
}

// ==================== 表达式 ====================
LVal Gen::gen_expr(const Expr* e) {
    switch (e->kind) {
        case ExprKind::Literal: {
            auto* l = static_cast<const LiteralExpr*>(e);
            switch (l->lit_kind) {
                case LiteralExpr::LitKind::Int:
                    // Hex literals carry unsigned semantics in the
                    // interpreter (e.g. 0xFFFFFFFFFFFFFFFF).
                    if (l->str_val.size() >= 2 && l->str_val[0] == '0' &&
                        (l->str_val[1] == 'x' || l->str_val[1] == 'X'))
                        return {VType::UInt, B->getInt64(l->int_val)};
                    return {VType::Int, B->getInt64(l->int_val)};
                case LiteralExpr::LitKind::Float:
                    return {VType::Float, llvm::ConstantFP::get(
                                              B->getDoubleTy(), l->float_val)};
                case LiteralExpr::LitKind::ExtFloat: {
                    // 精确十进制字面量：按原始文本交给运行时解析（不经
                    // double，避免精度损失）
                    llvm::Value* fn = decl_vor("vor_ext_from_cstr",
                                               VType::ExtFloat, {VType::Str});
                    return {VType::ExtFloat,
                            B->CreateCall(
                                llvm::cast<llvm::Function>(fn),
                                {B->CreateGlobalString(l->str_val, "ext")})};
                }
                case LiteralExpr::LitKind::Bool:
                    return {VType::Bool, B->getInt1(l->bool_val)};
                case LiteralExpr::LitKind::Char:
                    return {VType::Char, B->getInt64(l->char_val & 0xFF)};
                case LiteralExpr::LitKind::Unichar:
                    return {VType::Unichar, B->getInt64(l->char_val)};
                case LiteralExpr::LitKind::String: {
                    llvm::Value* fn =
                        decl_vor("vor_str_from_cstr", VType::Str, {VType::Str});
                    llvm::Value* cstr = B->CreateGlobalString(
                        l->str_val,
                        "str");  // LLVM 23: 原 CreateGlobalStringPtr
                    return {
                        VType::Str,
                        B->CreateCall(llvm::cast<llvm::Function>(fn), {cstr})};
                }
                default:
                    break;
            }
            if (l->lit_kind == LiteralExpr::LitKind::None)
                return {VType::None, B->getInt64(0)};
            break;
        }
        case ExprKind::Identifier: {
            LVal v;
            const std::string iname =
                static_cast<const IdentifierExpr*>(e)->name;
            if (!lookup_var(iname, v)) {
                // 若是某用户模块对象的裸引用（存在 <iname>.<符号>
                // 成员），不算未声明： 编译端模块对象仅是占位（成员经 foo.x /
                // foo.f 专有路径访问）
                std::string pref = iname + ".";
                bool isModule = false;
                for (const auto& frame : scopes_)
                    for (const auto& kv : frame)
                        if (kv.first.size() > iname.size() &&
                            kv.first.compare(0, pref.size(), pref) == 0) {
                            isModule = true;
                            break;
                        }
                if (!isModule)
                    for (const llvm::Function& F : mod_->getFunctionList()) {
                        std::string s = F.getName().str();
                        if (s.size() > iname.size() &&
                            s.compare(0, pref.size(), pref) == 0) {
                            isModule = true;
                            break;
                        }
                    }
                if (isModule)
                    return {VType::Int,
                            B->getInt64(0)};  // 模块对象占位（无实义值）
                // 真·未声明标识符：明确报错并给拼写建议
                throw std::runtime_error(
                    "'" + iname + "' was not declared in this scope" +
                    vortex::suggest::did_you_mean(iname, ident_candidates()));
            }
            // Reload through the slot on every read so aliases and assignments
            // are observed immediately. Preserve Ref pointee metadata.
            if (v.slot) {
                LVal loaded{v.type, B->CreateLoad(llvm_type(v.type), v.slot),
                            nullptr, v.ref_pointee, v.obj_class, v.type_desc};
                loaded.ref_chain = v.ref_chain;
                loaded.is_const = v.is_const;
                loaded.ref_const = v.ref_const;
                loaded.lambda = v.lambda;
                loaded.elem_type = v.elem_type;
                loaded.elem_params = v.elem_params;
                loaded.elem_arg_types = v.elem_arg_types;
                loaded.deleted_slot = v.deleted_slot;
                loaded.ref_deleted_slot = v.ref_deleted_slot;
                loaded.live_slot = v.live_slot;
                if (v.live_slot) {
                    llvm::Value* alive = B->CreateLoad(
                        B->getInt1Ty(), v.live_slot, "capture.alive");
                    llvm::BasicBlock* okay = llvm::BasicBlock::Create(
                        B->getContext(), "capture.ok", cur_bb()->getParent());
                    llvm::BasicBlock* gone = llvm::BasicBlock::Create(
                        B->getContext(), "capture.gone", cur_bb()->getParent());
                    B->CreateCondBr(alive, okay, gone);
                    B->SetInsertPoint(gone);
                    B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_throw_typed", VType::Void,
                            {VType::Str, VType::Str})),
                        {vstr_const("RuntimeError"),
                         vstr_const("Undefined variable: '" + iname + "'")});
                    B->CreateUnreachable();
                    B->SetInsertPoint(okay);
                }
                if (v.deleted_slot)
                    loaded.deleted_dynamic = B->CreateLoad(
                        B->getInt1Ty(), v.deleted_slot, "var.is_deleted");
                return loaded;
            }
            return v;
        }
        case ExprKind::Cast: {
            auto* ce = static_cast<const CastExpr*>(e);
            std::string t = ce->target_type;
            LVal sv = gen_expr(ce->value.get());
            // bin(x): strings are copied byte-wise; integers become their
            // 8-byte little-endian representation.
            if (t == "bin") {
                if (sv.type == VType::Bin) return sv;
                if (sv.type == VType::Str) {
                    llvm::Value* fn = decl_vor("vor_bin_from_str", VType::Bin,
                                               {VType::Str});
                    return {VType::Bin,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {sv.val})};
                }
                llvm::Value* fn = decl_vor("vor_bin_from_i64", VType::Bin,
                                           {VType::Int});
                return {VType::Bin,
                        B->CreateCall(llvm::cast<llvm::Function>(fn),
                                      {to_i64(sv)})};
            }
            // 精确十进制转换（与解释器口径一致）
            if (sv.type == VType::ExtFloat) {
                if (t == "extfloat") return sv;
                if (t == "int" || t == "long" || t == "uint" || t == "ulong" ||
                    t == "char" || t == "unichar")
                    return {VType::Int,
                            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                              "vor_ext_to_i64", VType::Int,
                                              {VType::ExtFloat})),
                                          {sv.val}, "ext.i64")};
                if (t == "float" || t == "double")
                    return {VType::Float,
                            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                              "vor_ext_to_f64", VType::Float,
                                              {VType::ExtFloat})),
                                          {sv.val}, "ext.f64")};
                if (t == "str" || t == "unistr") return {VType::Str, sv.val};
                if (t == "bool") {
                    llvm::Value* f = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_ext_to_f64", VType::Float, {VType::ExtFloat})),
                        {sv.val}, "ext.b");
                    return {VType::Bool,
                            B->CreateFCmpUNE(
                                f, llvm::ConstantFP::get(B->getDoubleTy(), 0.0),
                                "ext.nz")};
                }
            }
            if (t == "extfloat") {
                // 从 int/float/bool/str 转精确十进制
                if (sv.type == VType::Str) {
                    llvm::Value* fn = decl_vor("vor_ext_from_vstr",
                                               VType::ExtFloat, {VType::Str});
                    return {VType::ExtFloat,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {sv.val})};
                }
                if (sv.type == VType::Float) {
                    llvm::Value* fn = decl_vor("vor_ext_from_f64",
                                               VType::ExtFloat, {VType::Float});
                    return {VType::ExtFloat,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {sv.val})};
                }
                llvm::Value* iv =
                    (sv.type == VType::Bool)
                        ? B->CreateZExt(sv.val, B->getInt64Ty(), "e.b2i")
                        : to_i64(sv);
                llvm::Value* fn =
                    decl_vor("vor_ext_from_i64", VType::ExtFloat, {VType::Int});
                return {VType::ExtFloat,
                        B->CreateCall(llvm::cast<llvm::Function>(fn), {iv})};
            }
            if (t == "int" || t == "long") {
                if (sv.type == VType::Int) return sv;
                if (sv.type == VType::UInt)
                    return {VType::Int, sv.val};
                if (sv.type == VType::Char || sv.type == VType::Unichar)
                    return {VType::Int, sv.val};
                if (sv.type == VType::Bool)
                    return {VType::Int, B->CreateZExt(sv.val, B->getInt64Ty())};
                if (sv.type == VType::Float)
                    return {VType::Int,
                            B->CreateFPToSI(sv.val, B->getInt64Ty(), "i.cast")};
                if (sv.type == VType::Str) {
                    llvm::Value* fn =
                        decl_vor("vor_cast_i64", VType::Int, {VType::Str});
                    return {VType::Int,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {sv.val})};
                }
                return {VType::Int, to_i64(sv)};
            }
            if (t == "uint" || t == "ulong" || t == "ushort") {
                if (sv.type == VType::UInt) return sv;
                if (sv.type == VType::Str) {
                    llvm::Value* fn = decl_vor("vor_cast_u64", VType::UInt,
                                               {VType::Str});
                    return {VType::UInt,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {sv.val})};
                }
                llvm::Value* iv = to_i64(sv);
                if (t == "ushort")
                    iv = B->CreateAnd(iv, B->getInt64(0xFFFF), "u16.cast");
                else if (t == "uint")
                    iv = B->CreateZExt(
                        B->CreateTrunc(iv, B->getInt32Ty(), "u32.trunc"),
                        B->getInt64Ty(), "u32.cast");
                return {VType::UInt, iv};
            }
            if (t == "float" || t == "double") {
                if (sv.type == VType::Float) return sv;
                if (sv.type == VType::Str) {
                    llvm::Value* fn =
                        decl_vor("vor_cast_f64", VType::Float, {VType::Str});
                    return {VType::Float,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {sv.val})};
                }
                if (sv.type == VType::Bool)
                    return {VType::Float,
                            B->CreateUIToFP(sv.val, B->getDoubleTy())};
                return {VType::Float,
                        B->CreateSIToFP(to_i64(sv), B->getDoubleTy())};
            }
            if (t == "bool")
                return {VType::Bool, gen_truthiness(sv)};
            if (t == "char" || t == "unichar") {
                llvm::Value* iv = to_i64(sv);
                if (t == "char")
                    iv = B->CreateAnd(iv, B->getInt64(0xFF), "char.byte");
                return {t == "char" ? VType::Char : VType::Unichar, iv};
            }
            if (t == "str" || t == "unistr") {
                if (sv.type == VType::Str) return sv;
                if (sv.type == VType::Bin)
                    return {VType::Str,
                            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                              "vor_bin_decode", VType::Str,
                                              {VType::Bin})),
                                          {sv.val})};
                if (sv.type == VType::None || sv.type == VType::Void) {
                    llvm::Value* fn = decl_vor(
                        "vor_str_from_cstr", VType::Str, {VType::Str});
                    return {VType::Str,
                            B->CreateCall(
                                llvm::cast<llvm::Function>(fn),
                                {B->CreateGlobalString("None", "str_none")})};
                }
                if (sv.type == VType::Char || sv.type == VType::Unichar) {
                    llvm::Value* fn = decl_vor(
                        sv.type == VType::Char ? "vor_char_to_str"
                                               : "vor_unichar_to_str",
                        VType::Str, {VType::Int});
                    return {VType::Str,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {sv.val})};
                }
                llvm::Value* fn = nullptr;
                if (sv.type == VType::Int)
                    fn = decl_vor("vor_i64_to_str", VType::Str, {VType::Int});
                else if (sv.type == VType::UInt)
                    fn = decl_vor("vor_u64_to_str", VType::Str, {VType::UInt});
                else if (sv.type == VType::Float)
                    fn = decl_vor("vor_double_to_str", VType::Str,
                                  {VType::Float});
                else if (sv.type == VType::List ||
                         sv.type == VType::StrList ||
                         sv.type == VType::Stack ||
                         sv.type == VType::Queue || sv.type == VType::Set ||
                         sv.type == VType::UndSet ||
                         sv.type == VType::Dict ||
                         sv.type == VType::Pair || sv.type == VType::Tuple)
                    return {VType::Str, to_vstr(sv)};
                else
                    fn = decl_vor("vor_bool_to_str", VType::Str, {VType::Int});
                return {VType::Str,
                        B->CreateCall(
                            llvm::cast<llvm::Function>(fn),
                            {sv.type == VType::Float ? sv.val : to_i64(sv)})};
            }
            return {VType::Int, to_i64(sv)};
        }
        case ExprKind::BinaryOp:
            return gen_binop(static_cast<const BinaryOpExpr*>(e));
        case ExprKind::UnaryOp: {
            auto* u = static_cast<const UnaryOpExpr*>(e);
            if (u->op == "@") {
                // @x：取变量槽地址，返回 Ref
                if (u->operand->kind != ExprKind::Identifier) break;
                std::string anm =
                    static_cast<const IdentifierExpr*>(u->operand.get())->name;
                LVal t;
                if (lookup_var(anm, t) && t.slot) {
                    LVal ref;
                    ref.type = VType::Ref;
                    ref.val = t.slot;
                    if (t.type == VType::Ref) {
                        ref.ref_pointee = VType::Ref;
                        ref.ref_chain.push_back(VType::Ref);
                        ref.ref_chain.insert(ref.ref_chain.end(),
                                             t.ref_chain.begin(),
                                             t.ref_chain.end());
                        ref.ref_const = t.ref_const;
                    } else {
                        ref.ref_pointee = t.type;
                        ref.ref_chain.push_back(t.type);
                        ref.ref_const = t.is_const;
                    }
                    ref.ref_deleted_slot = ensure_deleted_flag(anm, t);
                    return ref;
                }
                break;
            }
            if (u->op == "~") {
                // ~: dereference a Ref; otherwise bitwise complement.
                LVal v = gen_expr(u->operand.get());
                if (v.type == VType::Ref && v.ref_pointee != VType::Void) {
                    if (v.ref_pointee == VType::Ref) {
                        // The target itself is an address variable: one load
                        // yields its stored address, preserving Ref metadata.
                        llvm::Value* addr =
                            B->CreateLoad(B->getPtrTy(), v.val, "ref.addr");
                        LVal out{VType::Ref, addr, nullptr, VType::Void};
                        out.ref_deleted_slot = v.ref_deleted_slot;
                        if (!v.ref_chain.empty()) {
                            out.ref_chain.assign(v.ref_chain.begin() + 1,
                                                 v.ref_chain.end());
                            if (!out.ref_chain.empty())
                                out.ref_pointee = out.ref_chain.front();
                        }
                        return out;
                    }
                    LVal out{v.ref_pointee,
                             B->CreateLoad(llvm_type(v.ref_pointee), v.val)};
                    if (v.ref_deleted_slot)
                        out.deleted_dynamic = B->CreateLoad(
                            B->getInt1Ty(), v.ref_deleted_slot,
                            "deref.is_deleted");
                    return out;
                }
                if (v.type == VType::Int || v.type == VType::UInt)
                    return {v.type,
                            B->CreateXor(v.val, B->getInt64(-1))};
                break;
            }
            // Postfix operators need the original storage so that mutations
            // through the parameter are visible in the caller.
            LVal v;
            if (u->postfix && u->operand->kind == ExprKind::Identifier) {
                LVal storage;
                const std::string& nm =
                    static_cast<const IdentifierExpr*>(u->operand.get())->name;
                if (lookup_var(nm, storage) && storage.slot) v = storage;
            }
            if (!v.val) v = gen_expr(u->operand.get());
            const char form = u->postfix ? 's' : 'p';
            if (const OperatorDeclStmt* od =
                    find_operator_decl(u->op, lval_type_name(v), "", form))
                return call_operator_fn(od, v, LVal{VType::Void, nullptr});
            if (u->postfix)
                throw std::runtime_error("unknown postfix operator '" + u->op +
                                         "'");
            if (v.type == VType::ExtFloat) {
                if (u->op == "+") return v;
                if (u->op == "-")
                    return {VType::ExtFloat,
                            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                              "vor_ext_neg", VType::ExtFloat,
                                              {VType::ExtFloat})),
                                          {v.val}, "ext.neg")};
                if (u->op == "!") {
                    llvm::Value* f = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_ext_to_f64", VType::Float, {VType::ExtFloat})),
                        {v.val}, "ext.t");
                    llvm::Value* nz = B->CreateFCmpUNE(
                        f, llvm::ConstantFP::get(B->getDoubleTy(), 0.0),
                        "ext.nz");
                    return {VType::Bool, B->CreateNot(nz)};
                }
            }
            if (u->op == "!") return {VType::Bool, B->CreateNot(v.val)};
            if (u->op == "-") {
                if (v.type == VType::Int)
                    return {VType::Int, B->CreateNeg(v.val)};
                if (v.type == VType::UInt)
                    // value_neg(UInt) returns a signed int in the interpreter.
                    return {VType::Int, B->CreateNeg(v.val)};
                if (v.type == VType::Float)
                    return {VType::Float, B->CreateFNeg(v.val)};
            }
            break;
        }
        case ExprKind::AssignOp: {
            auto* a = static_cast<const AssignOpExpr*>(e);
            // Instance field assignment, including compound assignment used
            // by postfix operator bodies such as `a.v += 1`.
            if (a->target->kind == ExprKind::MemberAccess) {
                auto* m = static_cast<const MemberAccessExpr*>(a->target.get());
                LVal obj = gen_expr(m->object.get());
                if (obj.type == VType::Object) {
                    LVal v = gen_expr(a->value.get());
                    llvm::Value* iv = to_i64(v);
                    if (v.type == VType::Float)
                        iv = B->CreateFPToSI(v.val, B->getInt64Ty(), "f2i");
                    if (a->op != "=") {
                        llvm::Function* getFn = llvm::cast<llvm::Function>(
                            declare_runtime("vor_obj_get", B->getInt64Ty(),
                                            {B->getPtrTy(), B->getPtrTy()}));
                        llvm::Value* old = B->CreateCall(
                            getFn, {obj.val, cstr(m->member)}, "field.old");
                        iv = gen_i64_compound(a->op, old, iv, "field");
                    }
                    llvm::Function* setFn =
                        llvm::cast<llvm::Function>(declare_runtime(
                            "vor_obj_set", B->getVoidTy(),
                            {B->getPtrTy(), B->getPtrTy(), B->getInt64Ty()}));
                    B->CreateCall(setFn, {obj.val, cstr(m->member), iv});
                    return {VType::Int, iv};
                }
            }
            // Container subscript assignment and integer compound assignment.
            if (a->target->kind == ExprKind::Subscript) {
                auto* sub = static_cast<const SubscriptExpr*>(a->target.get());
                LVal obj = gen_expr(sub->object.get());
                if (obj.type == VType::Str) {
                    LVal idx = gen_expr(sub->index.get());
                    LVal v = gen_expr(a->value.get());
                    std::string recv_name;
                    llvm::Value* slot = nullptr;
                    if (sub->object->kind == ExprKind::Identifier) {
                        recv_name = static_cast<const IdentifierExpr*>(
                                         sub->object.get())
                                         ->name;
                        LVal target;
                        if (lookup_var(recv_name, target) && target.slot)
                            slot = target.slot;
                    }
                    if (a->op != "=")
                        throw std::runtime_error(
                            "compound assignment to a string index is not "
                            "supported by vtcc");
                    llvm::Value* r = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_str_set_char", VType::Str,
                            {VType::Str, VType::Int, VType::Int})),
                        {obj.val, to_i64(idx), to_i64(v)});
                    if (slot) B->CreateStore(r, slot);
                    return {VType::Int, to_i64(v)};
                }
                if (obj.type == VType::Bin) {
                    LVal idx = gen_expr(sub->index.get());
                    LVal v = gen_expr(a->value.get());
                    llvm::Value* rhs = to_i64(v);
                    llvm::Value* result = rhs;
                    if (a->op != "=") {
                        llvm::Function* getFn = llvm::cast<llvm::Function>(
                            decl_vor("vor_bin_get", VType::Int,
                                     {VType::Bin, VType::Int}));
                        llvm::Value* old = B->CreateCall(
                            getFn, {obj.val, to_i64(idx)}, "bin.old");
                        result = gen_i64_compound(a->op, old, rhs, "bin");
                    }
                    llvm::Function* setFn = llvm::cast<llvm::Function>(
                        decl_vor("vor_bin_set", VType::Void,
                                 {VType::Bin, VType::Int, VType::Int}));
                    B->CreateCall(setFn,
                                  {obj.val, to_i64(idx), result});
                    return {VType::Int, result};
                }
                if (obj.type == VType::List) {
                    LVal idx = gen_expr(sub->index.get());
                    LVal v = gen_expr(a->value.get());
                    llvm::Value* rhs = to_i64(v);
                    llvm::Value* result = rhs;
                    if (a->op != "=") {
                        llvm::Function* getFn = llvm::cast<llvm::Function>(
                            decl_vor("vor_list_get", VType::Int,
                                     {VType::List, VType::Int}));
                        llvm::Value* old = B->CreateCall(
                            getFn, {obj.val, idx.val}, "elem.old");
                        result = gen_i64_compound(a->op, old, rhs, "elem");
                    }
                    llvm::Function* setFn = llvm::cast<llvm::Function>(
                        decl_vor("vor_list_set", VType::Void,
                                 {VType::List, VType::Int, VType::Int}));
                    B->CreateCall(setFn, {obj.val, idx.val, result});
                    return {VType::Int, result};
                }
                if (obj.type == VType::Dict) {
                    LVal idx = gen_expr(sub->index.get());
                    LVal v = gen_expr(a->value.get());
                    const bool ks = (idx.type == VType::Str);
                    if (a->op != "=") {
                        llvm::Function* getFn = llvm::cast<llvm::Function>(
                            decl_vor(ks ? "vor_dict_get_str"
                                        : "vor_dict_get_int",
                                     VType::Int,
                                     ks ? std::vector<VType>{VType::Dict,
                                                             VType::Str}
                                        : std::vector<VType>{VType::Dict,
                                                             VType::Int}));
                        llvm::Value* old = B->CreateCall(
                            getFn, {obj.val, idx.val}, "elem.old");
                        llvm::Value* rhs = to_i64(v);
                        v.val = gen_i64_compound(a->op, old, rhs, "dict");
                        v.type = VType::Int;
                    }
                    if (v.type == VType::Str) {
                        llvm::Value* fn = decl_vor(
                            ks ? "vor_dict_set_str_vstr"
                               : "vor_dict_set_int_vstr",
                            VType::Void,
                            ks ? std::vector<VType>{VType::Dict, VType::Str,
                                                    VType::Str}
                               : std::vector<VType>{VType::Dict, VType::Int,
                                                    VType::Str});
                        B->CreateCall(llvm::cast<llvm::Function>(fn),
                                      {obj.val, idx.val, v.val});
                    } else {
                        llvm::Value* fn = decl_vor(
                            ks ? "vor_dict_set_str" : "vor_dict_set_int",
                            VType::Void,
                            ks ? std::vector<VType>{VType::Dict, VType::Str,
                                                    VType::Int}
                               : std::vector<VType>{VType::Dict, VType::Int,
                                                    VType::Int});
                        B->CreateCall(llvm::cast<llvm::Function>(fn),
                                      {obj.val, idx.val, to_i64(v)});
                    }
                    return {VType::Void, nullptr};
                }
                break;
            }
            llvm::Value* storePtr = nullptr;
            VType ptrType = VType::Void;
            std::string assignName;
        if (a->target->kind == ExprKind::Identifier) {
            LVal target;
            std::string nm =
                static_cast<const IdentifierExpr*>(a->target.get())->name;
            if (!lookup_var(nm, target))
                throw std::runtime_error("undefined variable '" + nm +
                                         "' in assignment");
            if (!target.slot)
                throw std::runtime_error("variable '" + nm +
                                         "' is not assignable");
            if (target.is_const)
                throw std::runtime_error("cannot modify const variable '" +
                                         nm + "'");
            storePtr = target.slot;
            ptrType = target.type;
            assignName = nm;
            if (target.deleted_slot)
                B->CreateStore(B->getFalse(), target.deleted_slot);
        } else if (a->target->kind == ExprKind::UnaryOp) {
            auto* tu = static_cast<const UnaryOpExpr*>(a->target.get());
            if (tu->op != "~") {
                LVal target = gen_expr(a->target.get());
                if (!target.val)
                    throw std::runtime_error("invalid assignment target");
                break;
            }
                LVal r = gen_expr(tu->operand.get());  // ~@x = v / ~r = v
                if (r.type != VType::Ref || r.ref_pointee == VType::Void) break;
                if (r.ref_const)
                    throw std::runtime_error(
                        "cannot modify value through const address");
                storePtr = r.val;
                ptrType = r.ref_pointee;
                if (r.ref_deleted_slot)
                    B->CreateStore(B->getFalse(), r.ref_deleted_slot);
            } else
                break;

            LVal rvrhs = gen_expr(a->value.get());
            llvm::Value* rhs = nullptr;
            if (rvrhs.type == VType::None && a->op == "=") {
                // Assigning None clears scalar storage to zero; pointer slots
                // become null and are falsy.
                if (ptrType == VType::Bool)
                    rhs = B->getFalse();
                else if (ptrType == VType::Float)
                    rhs = llvm::ConstantFP::get(B->getDoubleTy(), 0.0);
                else
                    rhs = llvm::Constant::getNullValue(llvm_type(ptrType));
            } else {
                rhs = rvrhs.val;
            }
            bool isFloat = (ptrType == VType::Float);
            const bool isUnsigned =
                ptrType == VType::UInt || rvrhs.type == VType::UInt;
            if (isFloat && rvrhs.type == VType::Int)
                rhs = B->CreateSIToFP(rvrhs.val, B->getDoubleTy(), "r.f");
            else if (isFloat && rvrhs.type == VType::UInt)
                rhs = B->CreateUIToFP(rvrhs.val, B->getDoubleTy(), "r.u2f");
            else if (isFloat && rvrhs.type == VType::Bool)
                rhs = B->CreateUIToFP(rvrhs.val, B->getDoubleTy(), "r.f");
            llvm::Value* toStore = rhs;

            if (a->op == "=") {
                toStore = rhs;
            } else if (a->op == "+=" && ptrType == VType::Str) {
                // Text concatenation through an alias/address lvalue.
                llvm::Value* oldStr =
                    B->CreateLoad(llvm_type(VType::Str), storePtr);
                llvm::Value* rhsStr =
                    rvrhs.type == VType::Str ? rhs : to_vstr(rvrhs);
                llvm::Function* fn = llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_concat", VType::Str, {VType::Str, VType::Str}));
                toStore = B->CreateCall(llvm::cast<llvm::Function>(fn),
                                        {oldStr, rhsStr}, "str.concat");
            } else {
                llvm::Value* old = B->CreateLoad(llvm_type(ptrType), storePtr);
                if (a->op == "+=")
                    toStore = isFloat ? B->CreateFAdd(old, rhs)
                                      : B->CreateAdd(old, rhs);
                else if (a->op == "-=")
                    toStore = isFloat ? B->CreateFSub(old, rhs)
                                      : B->CreateSub(old, rhs);
                else if (a->op == "*=")
                    toStore = isFloat ? B->CreateFMul(old, rhs)
                                      : B->CreateMul(old, rhs);
                else if (a->op == "/=") {
                    // "/" always produces a float in the interpreter. Keep
                    // float slots converted, and integer slots receive the
                    // truncated i64 representation used by their storage.
                    llvm::Value* oldF =
                        isFloat ? old : B->CreateSIToFP(old, B->getDoubleTy());
                    llvm::Value* rhsF =
                        rvrhs.type == VType::Float
                            ? rhs
                            : B->CreateSIToFP(to_i64(rvrhs), B->getDoubleTy());
                    llvm::Value* div = B->CreateFDiv(oldF, rhsF, "fdiv");
                    toStore = isFloat
                                  ? div
                                  : B->CreateFPToSI(div, B->getInt64Ty());
                } else if (a->op == "//=") {
                    if (isFloat) {
                        llvm::Value* rhsF =
                            rvrhs.type == VType::Float
                                ? rhs
                                : (rvrhs.type == VType::UInt
                                       ? B->CreateUIToFP(rvrhs.val,
                                                         B->getDoubleTy())
                                       : B->CreateSIToFP(rvrhs.val,
                                                         B->getDoubleTy()));
                        llvm::Value* div = B->CreateFDiv(old, rhsF, "fdiv");
                        llvm::Function* floorFn =
                            llvm::cast<llvm::Function>(decl_vor(
                                "vor_floor", VType::Int, {VType::Float}));
                        llvm::Value* fl = B->CreateCall(floorFn, {div});
                        toStore = B->CreateSIToFP(fl, B->getDoubleTy());
                    } else if (isUnsigned) {
                        llvm::Function* fn = llvm::cast<llvm::Function>(
                            decl_vor("vor_floordiv_u64", VType::UInt,
                                     {VType::UInt, VType::UInt}));
                        toStore = B->CreateCall(fn, {old, rhs}, "udiv");
                    } else {
                        llvm::Function* fn = llvm::cast<llvm::Function>(
                            decl_vor("vor_floordiv_i64", VType::Int,
                                     {VType::Int, VType::Int}));
                        toStore = B->CreateCall(fn, {old, rhs}, "floor.div");
                    }
                } else if (a->op == "%=") {
                    if (isFloat) {
                        llvm::Value* rhsF =
                            rvrhs.type == VType::Float
                                ? rhs
                                : (rvrhs.type == VType::UInt
                                       ? B->CreateUIToFP(rvrhs.val,
                                                         B->getDoubleTy())
                                       : B->CreateSIToFP(rvrhs.val,
                                                         B->getDoubleTy()));
                        toStore = B->CreateFRem(old, rhsF, "frem");
                    } else if (isUnsigned) {
                        llvm::Function* fn = llvm::cast<llvm::Function>(
                            decl_vor("vor_mod_u64", VType::UInt,
                                     {VType::UInt, VType::UInt}));
                        toStore = B->CreateCall(fn, {old, rhs}, "urem");
                    } else {
                        llvm::Function* fn = llvm::cast<llvm::Function>(
                            decl_vor("vor_mod_i64", VType::Int,
                                     {VType::Int, VType::Int}));
                        toStore = B->CreateCall(fn, {old, rhs}, "rem");
                    }
                } else if (a->op == "**=") {
                    llvm::Value* oldF =
                        isFloat ? old : B->CreateSIToFP(old, B->getDoubleTy());
                    llvm::Value* rhsF =
                        rvrhs.type == VType::Float
                            ? rhs
                            : B->CreateSIToFP(to_i64(rvrhs), B->getDoubleTy());
                    llvm::Function* powFn =
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_pow", VType::Float, {VType::Float, VType::Float}));
                    llvm::Value* pw = B->CreateCall(powFn, {oldF, rhsF}, "pow");
                    toStore = isFloat
                                  ? pw
                                  : B->CreateFPToSI(pw, B->getInt64Ty());
                } else if (a->op == "&=")
                    toStore = B->CreateAnd(old, rhs);
                else if (a->op == "|=")
                    toStore = B->CreateOr(old, rhs);
                else if (a->op == "^=")
                    toStore = B->CreateXor(old, rhs);
                else if (a->op == "<<=")
                    toStore = B->CreateShl(old, rhs);
                else if (a->op == ">>=")
                    toStore = B->CreateLShr(old, rhs);
                else
                    toStore = rhs;
            }
            B->CreateStore(toStore, storePtr);
            // Plain assignment replaces the dynamic signedness of the
            // binding in the interpreter (e.g. `uint x; x = -1` becomes int).
            // LLVM uses i64 for both, so only the metadata needs updating.
            if (a->op == "=" && !assignName.empty() &&
                (ptrType == VType::Int || ptrType == VType::UInt) &&
                (rvrhs.type == VType::Int || rvrhs.type == VType::UInt) &&
                rvrhs.type != ptrType) {
                for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
                    auto fit = it->find(assignName);
                    if (fit != it->end()) {
                        fit->second.type = rvrhs.type;
                        break;
                    }
                }
                top_level_types_[assignName] = rvrhs.type;
                ptrType = rvrhs.type;
            }
            return {ptrType, toStore};
        }
        case ExprKind::Call:
            return gen_call(static_cast<const CallExpr*>(e));
        case ExprKind::ListInit: {
            // [e1,e2,...] -> VList（元素按 i64 槽存储）
            llvm::Value* ln = decl_vor("vor_list_new", VType::List, {});
            llvm::Value* lst =
                B->CreateCall(llvm::cast<llvm::Function>(ln), {});
            auto* li = static_cast<const ListInitExpr*>(e);
            VType elem = VType::Void;
            std::vector<VType> arg_types;
            std::vector<VType> composite_params;
            bool same_composite = true;
            for (auto& el : li->elements) {
                LVal ev = gen_expr(el.get());
                arg_types.push_back(ev.type);
                if (elem == VType::Void)
                    elem = ev.type;
                else if (elem != ev.type)
                    elem = VType::Int;
                if (ev.type == VType::Pair || ev.type == VType::Tuple) {
                    if (composite_params.empty())
                        composite_params = ev.elem_params;
                    else if (composite_params != ev.elem_params)
                        same_composite = false;
                }
                llvm::Value* box = to_i64(ev);
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_list_push", VType::Void,
                                           {VType::List, VType::Int})),
                              {lst, box});
            }
            LVal out{VType::List, lst};
            out.elem_type = elem;
            out.elem_arg_types = std::move(arg_types);
            if ((elem == VType::Pair || elem == VType::Tuple) &&
                same_composite)
                out.elem_params = composite_params;
            return out;
        }
        case ExprKind::DictInit: {
            // {k:v,...} -> VDict（key/value 各支持 int 或 str）
            llvm::Value* dn = decl_vor("vor_dict_new", VType::Dict, {});
            llvm::Value* d = B->CreateCall(llvm::cast<llvm::Function>(dn), {});
            auto* di = static_cast<const DictInitExpr*>(e);
            VType key_type = VType::Void;
            VType value_type = VType::Void;
            for (auto& kv : di->pairs) {
                LVal k = gen_expr(kv.key.get());
                LVal v = gen_expr(kv.value.get());
                if (key_type == VType::Void) key_type = k.type;
                if (value_type == VType::Void) value_type = v.type;
                const bool ks = (k.type == VType::Str);
                if (v.type == VType::Str) {
                    const char* f =
                        ks ? "vor_dict_set_str_vstr" : "vor_dict_set_int_vstr";
                    llvm::Value* fn =
                        decl_vor(f, VType::Void,
                                 ks ? std::vector<VType>{VType::Dict,
                                                         VType::Str, VType::Str}
                                    : std::vector<VType>{
                                          VType::Dict, VType::Int, VType::Str});
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {d, k.val, v.val});
                } else {
                    const char* f =
                        ks ? "vor_dict_set_str" : "vor_dict_set_int";
                    llvm::Value* fn =
                        decl_vor(f, VType::Void,
                                 ks ? std::vector<VType>{VType::Dict,
                                                         VType::Str, VType::Int}
                                    : std::vector<VType>{
                                          VType::Dict, VType::Int, VType::Int});
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {d, k.val, to_i64(v)});
                }
            }
            LVal dict{VType::Dict, d};
            dict.elem_params = {key_type, value_type};
            return dict;
        }
        case ExprKind::ListComp: {
            auto* lc = static_cast<const ListCompExpr*>(e);
            // 仅支持 int 元素容器（list/dict-int-key），与编译器 for-in
            // 能力一致
            LVal cont = gen_expr(lc->container.get());
            const bool isDict = (cont.type == VType::Dict);
            const bool isStr = (cont.type == VType::StrList);
            if (cont.type != VType::List && !isDict &&
                cont.type != VType::Set && cont.type != VType::UndSet &&
                cont.type != VType::Tuple && !isStr)
                throw std::runtime_error(
                    "comprehension: unsupported container type (VType=" +
                    std::to_string((int)cont.type) + ")");
            llvm::Function* F = cur_bb()->getParent();
            llvm::Value* res =
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_list_new", VType::List, {})),
                              {});
            llvm::BasicBlock* condBB =
                llvm::BasicBlock::Create(B->getContext(), "lc.cond", F);
            llvm::BasicBlock* bodyBB =
                llvm::BasicBlock::Create(B->getContext(), "lc.body", F);
            llvm::BasicBlock* updBB =
                llvm::BasicBlock::Create(B->getContext(), "lc.upd", F);
            llvm::BasicBlock* endBB =
                llvm::BasicBlock::Create(B->getContext(), "lc.end", F);
            llvm::AllocaInst* idxSlot = make_alloca(VType::Int, F, "lc.idx");
            B->CreateStore(B->getInt64(0), idxSlot);
            B->CreateBr(condBB);
            // upd
            B->SetInsertPoint(updBB);
            llvm::Value* i1 = B->CreateLoad(B->getInt64Ty(), idxSlot);
            B->CreateStore(B->CreateAdd(i1, B->getInt64(1)), idxSlot);
            B->CreateBr(condBB);
            // cond
            B->SetInsertPoint(condBB);
            llvm::Value* len =
                isDict
                    ? B->CreateCall(llvm::cast<llvm::Function>(
                                        decl_vor("vor_dict_int_key_count",
                                                 VType::Int, {VType::Dict})),
                                    {cont.val})
                    : (isStr
                           ? B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                               "vor_list_len", VType::Int,
                                               {VType::List})),
                                           {cont.val})
                           : B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                               "vor_list_len", VType::Int,
                                               {VType::List})),
                                           {cont.val}));
            llvm::Value* ic = B->CreateLoad(B->getInt64Ty(), idxSlot);
            B->CreateCondBr(B->CreateICmpSLT(ic, len), bodyBB, endBB);
            // body: bind var
            B->SetInsertPoint(bodyBB);
            const VType elType = isStr ? VType::Str : VType::Int;
            llvm::AllocaInst* varSlot = make_alloca(elType, F, "lc.var");
            llvm::Value* idxv = B->CreateLoad(B->getInt64Ty(), idxSlot);
            llvm::Value* elem;
            if (isDict)
                elem = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                         "vor_dict_int_key_at", VType::Int,
                                         {VType::Dict, VType::Int})),
                                     {cont.val, idxv});
            else if (isStr)
                elem = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                         "vor_list_get_str", VType::Str,
                                         {VType::StrList, VType::Int})),
                                     {cont.val, idxv});
            else
                elem = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_get", VType::Int, {VType::List, VType::Int})),
                    {cont.val, idxv});
            B->CreateStore(elem, varSlot);
            scopes_.emplace_back();
            scopes_.back()[lc->var] = LVal{
                elType, B->CreateLoad(llvm_type(elType), varSlot), varSlot};
            // cond 过滤
            if (lc->cond) {
                llvm::BasicBlock* filtBB =
                    llvm::BasicBlock::Create(B->getContext(), "lc.filt", F);
                llvm::BasicBlock* pushBB =
                    llvm::BasicBlock::Create(B->getContext(), "lc.push", F);
                LVal cf = gen_expr(lc->cond.get());
                B->CreateCondBr(cf.val, pushBB, updBB);
                B->SetInsertPoint(pushBB);
                LVal ev = gen_expr(lc->element.get());
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_list_push", VType::Void,
                                           {VType::List, VType::Int})),
                              {res, to_i64(ev)});
                scopes_.pop_back();
                B->CreateBr(updBB);
                B->SetInsertPoint(filtBB);
                B->CreateBr(updBB);
            } else {
                LVal ev = gen_expr(lc->element.get());
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_list_push", VType::Void,
                                           {VType::List, VType::Int})),
                              {res, to_i64(ev)});
                scopes_.pop_back();
                B->CreateBr(updBB);
            }
            B->SetInsertPoint(endBB);
            return {VType::List, res};
        }
        case ExprKind::DictComp: {
            auto* dc = static_cast<const DictCompExpr*>(e);
            LVal cont = gen_expr(dc->container.get());
            const bool isDict = (cont.type == VType::Dict);
            if (cont.type != VType::List && !isDict &&
                cont.type != VType::Set && cont.type != VType::UndSet &&
                cont.type != VType::Tuple)
                throw std::runtime_error(
                    "dict comprehension: unsupported container type");
            llvm::Function* F = cur_bb()->getParent();
            llvm::Value* res =
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_dict_new", VType::Dict, {})),
                              {});
            llvm::BasicBlock* condBB =
                llvm::BasicBlock::Create(B->getContext(), "dcc.cond", F);
            llvm::BasicBlock* bodyBB =
                llvm::BasicBlock::Create(B->getContext(), "dcc.body", F);
            llvm::BasicBlock* updBB =
                llvm::BasicBlock::Create(B->getContext(), "dcc.upd", F);
            llvm::BasicBlock* endBB =
                llvm::BasicBlock::Create(B->getContext(), "dcc.end", F);
            llvm::AllocaInst* idxSlot = make_alloca(VType::Int, F, "dcc.idx");
            B->CreateStore(B->getInt64(0), idxSlot);
            B->CreateBr(condBB);
            B->SetInsertPoint(updBB);
            llvm::Value* i1 = B->CreateLoad(B->getInt64Ty(), idxSlot);
            B->CreateStore(B->CreateAdd(i1, B->getInt64(1)), idxSlot);
            B->CreateBr(condBB);
            B->SetInsertPoint(condBB);
            llvm::Value* len =
                isDict ? B->CreateCall(llvm::cast<llvm::Function>(
                                           decl_vor("vor_dict_int_key_count",
                                                    VType::Int, {VType::Dict})),
                                       {cont.val})
                       : B->CreateCall(
                             llvm::cast<llvm::Function>(decl_vor(
                                 "vor_list_len", VType::Int, {VType::List})),
                             {cont.val});
            llvm::Value* ic = B->CreateLoad(B->getInt64Ty(), idxSlot);
            B->CreateCondBr(B->CreateICmpSLT(ic, len), bodyBB, endBB);
            B->SetInsertPoint(bodyBB);
            llvm::AllocaInst* varSlot = make_alloca(VType::Int, F, "dcc.var");
            llvm::Value* idxv = B->CreateLoad(B->getInt64Ty(), idxSlot);
            llvm::Value* elem =
                isDict ? B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                           "vor_dict_int_key_at", VType::Int,
                                           {VType::Dict, VType::Int})),
                                       {cont.val, idxv})
                       : B->CreateCall(llvm::cast<llvm::Function>(
                                           decl_vor("vor_list_get", VType::Int,
                                                    {VType::List, VType::Int})),
                                       {cont.val, idxv});
            B->CreateStore(elem, varSlot);
            scopes_.emplace_back();
            scopes_.back()[dc->var] = LVal{
                VType::Int, B->CreateLoad(B->getInt64Ty(), varSlot), varSlot};
            if (dc->cond) {
                llvm::BasicBlock* filtBB =
                    llvm::BasicBlock::Create(B->getContext(), "dcc.filt", F);
                llvm::BasicBlock* pushBB =
                    llvm::BasicBlock::Create(B->getContext(), "dcc.push", F);
                LVal cf = gen_expr(dc->cond.get());
                B->CreateCondBr(cf.val, pushBB, updBB);
                B->SetInsertPoint(pushBB);
                LVal k = gen_expr(dc->key.get());
                LVal v = gen_expr(dc->value.get());
                const bool ks = (k.type == VType::Str);
                if (v.type == VType::Str)
                    B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            ks ? "vor_dict_set_str_vstr"
                               : "vor_dict_set_int_vstr",
                            VType::Void,
                            ks ? std::vector<VType>{VType::Dict, VType::Str,
                                                    VType::Str}
                               : std::vector<VType>{VType::Dict, VType::Int,
                                                    VType::Str})),
                        {res, k.val, v.val});
                else
                    B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            ks ? "vor_dict_set_str" : "vor_dict_set_int",
                            VType::Void,
                            ks ? std::vector<VType>{VType::Dict, VType::Str,
                                                    VType::Int}
                               : std::vector<VType>{VType::Dict, VType::Int,
                                                    VType::Int})),
                        {res, k.val, to_i64(v)});
                scopes_.pop_back();
                B->CreateBr(updBB);
                B->SetInsertPoint(filtBB);
                B->CreateBr(updBB);
            } else {
                LVal k = gen_expr(dc->key.get());
                LVal v = gen_expr(dc->value.get());
                const bool ks = (k.type == VType::Str);
                if (v.type == VType::Str)
                    B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            ks ? "vor_dict_set_str_vstr"
                               : "vor_dict_set_int_vstr",
                            VType::Void,
                            ks ? std::vector<VType>{VType::Dict, VType::Str,
                                                    VType::Str}
                               : std::vector<VType>{VType::Dict, VType::Int,
                                                    VType::Str})),
                        {res, k.val, v.val});
                else
                    B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            ks ? "vor_dict_set_str" : "vor_dict_set_int",
                            VType::Void,
                            ks ? std::vector<VType>{VType::Dict, VType::Str,
                                                    VType::Int}
                               : std::vector<VType>{VType::Dict, VType::Int,
                                                    VType::Int})),
                        {res, k.val, to_i64(v)});
                scopes_.pop_back();
                B->CreateBr(updBB);
            }
            B->SetInsertPoint(endBB);
            return {VType::Dict, res};
        }
        case ExprKind::Subscript: {
            auto* sub = static_cast<const SubscriptExpr*>(e);
            LVal obj = gen_expr(sub->object.get());
            LVal idx = gen_expr(sub->index.get());
            // User-defined bracket operators take precedence over built-in
            // container indexing, matching the interpreter.
            if (const OperatorDeclStmt* od = find_operator_decl(
                    "[]", lval_type_name(obj), lval_type_name(idx), 'x'))
                return call_operator_fn(od, obj, idx);
            if (obj.type == VType::Bin) {
                llvm::Value* g = decl_vor("vor_bin_get", VType::Int,
                                          {VType::Bin, VType::Int});
                return {VType::Int,
                        B->CreateCall(llvm::cast<llvm::Function>(g),
                                      {obj.val, to_i64(idx)})};
            }
            if (obj.type == VType::Str) {
                llvm::Value* g = decl_vor("vor_str_char_at", VType::Char,
                                          {VType::Str, VType::Int});
                return {VType::Char,
                        B->CreateCall(llvm::cast<llvm::Function>(g),
                                      {obj.val, to_i64(idx)})};
            }
            if (obj.type == VType::List) {
                const bool is_str = obj.elem_type == VType::Str;
                llvm::Value* g = decl_vor(
                    is_str ? "vor_list_get_str_checked"
                           : "vor_list_get_checked",
                    is_str ? VType::Str : VType::Int,
                    {VType::List, VType::Int});
                llvm::Value* raw = B->CreateCall(
                    llvm::cast<llvm::Function>(g),
                    {obj.val, to_i64(idx)});
                if (obj.elem_type == VType::Str) {
                    return {VType::Str, raw};
                }
                if (obj.elem_type == VType::Float) {
                    return {VType::Float, B->CreateBitCast(
                                               raw, B->getDoubleTy(), "elem.f")};
                }
                if (obj.elem_type == VType::Char ||
                    obj.elem_type == VType::Unichar) {
                    return {obj.elem_type, raw};
                }
                if (obj.elem_type == VType::Pair) {
                    LVal out{VType::Pair, B->CreateIntToPtr(
                                              raw, B->getPtrTy(), "elem.pair")};
                    out.elem_params = obj.elem_params;
                    return out;
                }
                if (obj.elem_type == VType::Tuple) {
                    LVal out{VType::Tuple, B->CreateIntToPtr(
                                               raw, B->getPtrTy(), "elem.tuple")};
                    out.elem_params = obj.elem_params;
                    return out;
                }
                return {VType::Int, raw};
            }
            if (obj.type == VType::StrList) {
                llvm::Value* g = decl_vor("vor_list_get_str_checked",
                                           VType::Str,
                                           {VType::StrList, VType::Int});
                return {
                    VType::Str,
                    B->CreateCall(
                        llvm::cast<llvm::Function>(g),
                        {obj.val, B->CreateSExt(idx.val, B->getInt64Ty())})};
            }
            if (obj.type == VType::StrListList) {
                // 嵌套字符串列表：取第 idx 行（内层字符串列表）
                llvm::Value* g =
                    decl_vor("vor_list_get_strlist", VType::StrList,
                             {VType::StrListList, VType::Int});
                return {
                    VType::StrList,
                    B->CreateCall(
                        llvm::cast<llvm::Function>(g),
                        {obj.val, B->CreateSExt(idx.val, B->getInt64Ty())})};
            }
            if (obj.type == VType::Tuple) {
                llvm::Value* g = decl_vor("vor_tuple_at_checked", VType::Int,
                                          {VType::Tuple, VType::Int});
                llvm::Value* raw = B->CreateCall(
                    llvm::cast<llvm::Function>(g), {obj.val, idx.val});
                if (sub->index->kind == ExprKind::Literal &&
                    static_cast<const LiteralExpr*>(sub->index.get())->lit_kind ==
                        LiteralExpr::LitKind::Int) {
                    long long at =
                        static_cast<const LiteralExpr*>(sub->index.get())
                            ->int_val;
                    if (at >= 0 && (size_t)at < obj.elem_params.size()) {
                        VType ft = obj.elem_params[(size_t)at];
                        if (ft == VType::Str)
                            return {VType::Str,
                                    B->CreateIntToPtr(raw, B->getPtrTy(),
                                                      "tuple.str")};
                        if (ft == VType::Float)
                            return {VType::Float,
                                    B->CreateBitCast(raw, B->getDoubleTy(),
                                                     "tuple.f")};
                        return {ft, raw};
                    }
                }
                return {VType::Int, raw};
            }
            if (obj.type == VType::Dict) {
                // Select the accessor from the declared value type. Dict
                // literals record {key_type, value_type} in elem_params.
                const VType vt = obj.elem_params.size() > 1
                                      ? obj.elem_params[1]
                                      : VType::Int;
                const bool vs = (vt == VType::Str);
                const bool ks = (idx.type == VType::Str);
                const char* fn_name =
                    vs ? (ks ? "vor_dict_get_str_vstr_checked"
                             : "vor_dict_get_int_vstr_checked")
                       : (ks ? "vor_dict_get_str_checked"
                             : "vor_dict_get_int_checked");
                llvm::Value* g = decl_vor(
                    fn_name, vs ? VType::Str : VType::Int,
                    ks ? std::vector<VType>{VType::Dict, VType::Str}
                       : std::vector<VType>{VType::Dict, VType::Int});
                return {vs ? VType::Str : VType::Int,
                        B->CreateCall(llvm::cast<llvm::Function>(g),
                                      {obj.val, idx.val})};
            }
            break;
        }
        case ExprKind::MemberAccess: {
            // math 模块常量（pi/e/tau/phi/sqrt2/ln2/inf/nan）
            auto* mc = static_cast<const MemberAccessExpr*>(e);
            if (mc->object->kind == ExprKind::Identifier) {
                const std::string objName =
                    static_cast<const IdentifierExpr*>(mc->object.get())->name;
                if (objName == "math") {
                    const std::string& cn = mc->member;
                    double cv = 0;
                    bool found = true;
                    if (cn == "pi")
                        cv =
                            3.141592653589793238462643383279502884197169399375105820974944;
                    else if (cn == "e")
                        cv =
                            2.718281828459045235360287471352662497757247093699959574966967;
                    else if (cn == "tau")
                        cv =
                            6.283185307179586476925286766559005768394338798750211641949888;
                    else if (cn == "phi")
                        cv =
                            1.618033988749894848204586834365638117720309179805762862135448;
                    else if (cn == "sqrt2")
                        cv =
                            1.414213562373095048801688724209698078569671875376948073176680;
                    else if (cn == "ln2")
                        cv =
                            0.693147180559945309417232121458176568075500134360255254120680;
                    else if (cn == "inf")
                        cv = std::numeric_limits<double>::infinity();
                    else if (cn == "nan")
                        cv = std::numeric_limits<double>::quiet_NaN();
                    else
                        found = false;
                    if (found)
                        return {VType::Float,
                                llvm::ConstantFP::get(B->getDoubleTy(), cv)};
                }
                // os 模块字符串常量（SEP / LINE_END）
                if (objName == "os") {
                    const std::string& cn = mc->member;
                    const char* cstr = nullptr;
                    if (cn == "SEP")
                        cstr = "/";
                    else if (cn == "LINE_END")
                        cstr = "\n";
                    if (cstr) {
                        llvm::Value* fn = decl_vor("vor_str_from_cstr",
                                                   VType::Str, {VType::Str});
                        llvm::Value* g = B->CreateGlobalString(cstr, "osc");
                        return {
                            VType::Str,
                            B->CreateCall(llvm::cast<llvm::Function>(fn), {g})};
                    }
                }
            }
            // 用户模块全局/常量：读模块顶层全局 "g_<obj>.<member>"
            if (mc->object->kind == ExprKind::Identifier) {
                const std::string objN =
                    static_cast<const IdentifierExpr*>(mc->object.get())->name;
                if (llvm::GlobalVariable* gv =
                        mod_->getNamedGlobal("g_" + objN + "." + mc->member)) {
                    llvm::Type* gt = gv->getValueType();
                    if (gt->isDoubleTy())
                        return {VType::Float, B->CreateLoad(gt, gv)};
                    if (gt->isPointerTy())
                        return {VType::Str, B->CreateLoad(gt, gv)};
                    return {VType::Int, B->CreateLoad(B->getInt64Ty(), gv)};
                }
            }
            // pair.first / pair.second（作为值表达式，非调用）
            auto* m = static_cast<const MemberAccessExpr*>(e);
            LVal obj = gen_expr(m->object.get());
            // class 实例：字段按名读取
            if (obj.type == VType::Object)
                return gen_obj_field_read(obj, m->member);
            if (obj.type == VType::Pair && m->member == "first") {
                llvm::Value* fn =
                    decl_vor("vor_pair_first", VType::Int, {VType::Pair});
                VType ft = obj.elem_params.size() > 0 ? obj.elem_params[0]
                                                      : VType::Int;
                llvm::Value* raw = B->CreateCall(
                    llvm::cast<llvm::Function>(fn), {obj.val});
                if (ft == VType::Str)
                    return {VType::Str,
                            B->CreateIntToPtr(raw, B->getPtrTy(), "pair.k")};
                return {ft, raw};
            }
            if (obj.type == VType::Pair && m->member == "second") {
                llvm::Value* fn =
                    decl_vor("vor_pair_second", VType::Int, {VType::Pair});
                VType st = obj.elem_params.size() > 1 ? obj.elem_params[1]
                                                      : VType::Int;
                llvm::Value* raw = B->CreateCall(
                    llvm::cast<llvm::Function>(fn), {obj.val});
                if (st == VType::Str)
                    return {VType::Str,
                            B->CreateIntToPtr(raw, B->getPtrTy(), "pair.v")};
                return {st, raw};
            }
            // xxx.length / xxx.len（list / 字符串列表 / 嵌套列表 / 字符串）
            if ((obj.type == VType::List || obj.type == VType::StrList ||
                 obj.type == VType::StrListList) &&
                (m->member == "len" || m->member == "length")) {
                llvm::Value* fn =
                    decl_vor("vor_list_len", VType::Int, {VType::List});
                return {
                    VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {obj.val})};
            }
            if (obj.type == VType::Str &&
                (m->member == "len" || m->member == "length")) {
                llvm::Value* fn =
                    decl_vor("vor_str_len", VType::Int, {VType::Str});
                return {
                    VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {obj.val})};
            }
            break;
        }
        case ExprKind::TernaryOp: {
            auto* te = static_cast<const TernaryOpExpr*>(e);
            LVal cond = gen_expr(te->cond.get());
            llvm::Value* condBool = gen_truthiness(cond);

            llvm::Function* fn = cur_bb()->getParent();
            llvm::BasicBlock* thenBB =
                llvm::BasicBlock::Create(B->getContext(), "ternary.then", fn);
            llvm::BasicBlock* elseBB =
                llvm::BasicBlock::Create(B->getContext(), "ternary.else", fn);
            llvm::BasicBlock* mergeBB =
                llvm::BasicBlock::Create(B->getContext(), "ternary.end", fn);
            B->CreateCondBr(condBool, thenBB, elseBB);

            B->SetInsertPoint(thenBB);
            LVal tv = gen_expr(te->then_e.get());
            llvm::BasicBlock* thenEnd = B->GetInsertBlock();
            B->CreateBr(mergeBB);

            B->SetInsertPoint(elseBB);
            LVal ev = gen_expr(te->else_e.get());
            llvm::BasicBlock* elseEnd = B->GetInsertBlock();
            B->CreateBr(mergeBB);

            VType rt = tv.type;
            if (tv.type != ev.type) {
                if (tv.type == VType::Float || ev.type == VType::Float)
                    rt = VType::Float;
                else if (tv.type == VType::Str || ev.type == VType::Str)
                    rt = VType::Str;
                else if (tv.type == VType::Object || ev.type == VType::Object)
                    rt = VType::Object;
            }
            auto coerce = [&](LVal v) -> llvm::Value* {
                if (v.type == rt) return v.val;
                if (rt == VType::Float) {
                    if (v.type == VType::Bool)
                        return B->CreateUIToFP(v.val, B->getDoubleTy());
                    return B->CreateSIToFP(to_i64(v), B->getDoubleTy());
                }
                if (rt == VType::Str) return to_str_value(v);
                if (rt == VType::Int) return to_i64(v);
                if (rt == VType::Bool)
                    return B->CreateICmpNE(to_i64(v), B->getInt64(0));
                return B->CreateBitCast(v.val, llvm_type(rt));
            };
            // Conversion IR must be emitted in the block that supplies the
            // PHI incoming value.
            B->SetInsertPoint(thenEnd->getTerminator());
            llvm::Value* thenVal = coerce(tv);
            B->SetInsertPoint(elseEnd->getTerminator());
            llvm::Value* elseVal = coerce(ev);

            B->SetInsertPoint(mergeBB);
            llvm::PHINode* phi = B->CreatePHI(llvm_type(rt), 2, "ternary");
            phi->addIncoming(thenVal, thenEnd);
            phi->addIncoming(elseVal, elseEnd);
            LVal out{rt, phi};
            if (rt == VType::Object)
                out.obj_class = !tv.obj_class.empty() ? tv.obj_class
                                                       : ev.obj_class;
            return out;
        }
        case ExprKind::Lambda:
            return gen_lambda(static_cast<const LambdaExpr*>(e));
        default:
            break;
    }
    return {VType::Int, B->getInt64(0)};
}

// ---------- 二进制运算 ----------
LVal Gen::gen_binop(const BinaryOpExpr* b) {
    LVal l = gen_expr(b->left.get());
    LVal r = gen_expr(b->right.get());
    const std::string& op = b->op;

    // 精确十进制：任一操作数为 extfloat（+
    // 的文本拼接场景除外）时走精确十进制运算 必须在浮点提升之前，避免把
    // extfloat 指针当作整数转成 double
    if ((l.type == VType::ExtFloat || r.type == VType::ExtFloat) &&
        !(op == "+" && (l.type == VType::Str || r.type == VType::Str)))
        return gen_ext_binop(op, l, r);

    // Optional channel values behave like their integer payload once present.
    // Null is the native representation of None.
    if (l.type == VType::Optional) {
        if (op == "==" || op == "!=") {
            if (r.type == VType::None) {
                llvm::Value* null = B->CreateIsNull(l.val, "opt.none");
                return {VType::Bool, op == "==" ? null : B->CreateNot(null)};
            }
            l = {VType::Int, to_i64(l)};
        } else {
            l = {VType::Int, to_i64(l)};
        }
    }
    if (r.type == VType::Optional) {
        if (op == "==" || op == "!=") {
            if (l.type == VType::None) {
                llvm::Value* null = B->CreateIsNull(r.val, "opt.none");
                return {VType::Bool, op == "==" ? null : B->CreateNot(null)};
            }
            r = {VType::Int, to_i64(r)};
        } else {
            r = {VType::Int, to_i64(r)};
        }
    }

    if ((l.type == VType::None || r.type == VType::None) &&
        (op == "==" || op == "!=")) {
        // JSON null is represented by a Json handle, so it must not take the
        // constant None/None fast path below.
        if (l.type != VType::Json && r.type != VType::Json) {
            bool bothNone = l.type == VType::None && r.type == VType::None;
            llvm::Value* eq = B->getInt1(bothNone);
            return {VType::Bool, op == "==" ? eq : B->CreateNot(eq)};
        }
    }

    bool isFloat = (l.type == VType::Float || r.type == VType::Float);
    // 浮点提升：任一为 double，则整型操作数转 double，避免 fadd
    // 操作数类型不一致
    llvm::Value* lf = l.val;
    llvm::Value* rf = r.val;
    if (isFloat) {
        if (l.type != VType::Float)
            lf = (l.type == VType::UInt)
                     ? B->CreateUIToFP(l.val, B->getDoubleTy(), "l.u2f")
                     : B->CreateSIToFP(l.val, B->getDoubleTy(), "l.f");
        if (r.type != VType::Float)
            rf = (r.type == VType::UInt)
                     ? B->CreateUIToFP(r.val, B->getDoubleTy(), "r.u2f")
                     : B->CreateSIToFP(r.val, B->getDoubleTy(), "r.f");
    }
    // Unsigned promotion: the interpreter uses unsigned arithmetic whenever
    // either operand is UInt. Both LLVM values are i64 already; only the
    // signedness of operators and the result type changes.
    const bool isUnsigned =
        !isFloat && (l.type == VType::UInt || r.type == VType::UInt);
    if (isUnsigned) {
        l = {VType::UInt, l.val};
        r = {VType::UInt, r.val};
    }

    // 逻辑短路：&& || 用基本块
    if (op == "&&") {
        llvm::Function* F = cur_bb()->getParent();
        llvm::BasicBlock* rhs =
            llvm::BasicBlock::Create(B->getContext(), "and.rhs", F);
        llvm::BasicBlock* merge =
            llvm::BasicBlock::Create(B->getContext(), "and.merge", F);
        llvm::BasicBlock* from = B->GetInsertBlock();  // 分支前的块
        llvm::Value* lv = gen_truthiness(l);
        B->CreateCondBr(lv, rhs, merge);  // lhs 为假直接 phi=false(from)
        B->SetInsertPoint(rhs);
        llvm::Value* rv = gen_truthiness(r);
        B->CreateBr(merge);
        B->SetInsertPoint(merge);
        llvm::PHINode* phi = B->CreatePHI(B->getInt1Ty(), 2, "and");
        phi->addIncoming(B->getFalse(), from);
        phi->addIncoming(rv, rhs);
        return {VType::Bool, phi};
    }
    if (op == "||") {
        llvm::Function* F = cur_bb()->getParent();
        llvm::BasicBlock* rhs =
            llvm::BasicBlock::Create(B->getContext(), "or.rhs", F);
        llvm::BasicBlock* merge =
            llvm::BasicBlock::Create(B->getContext(), "or.merge", F);
        llvm::BasicBlock* from = B->GetInsertBlock();
        llvm::Value* lv = gen_truthiness(l);
        B->CreateCondBr(lv, merge, rhs);  // lhs 为真直接 phi=true(from)
        B->SetInsertPoint(rhs);
        llvm::Value* rv = gen_truthiness(r);
        B->CreateBr(merge);
        B->SetInsertPoint(merge);
        llvm::PHINode* phi = B->CreatePHI(B->getInt1Ty(), 2, "or");
        phi->addIncoming(B->getTrue(), from);
        phi->addIncoming(rv, rhs);
        return {VType::Bool, phi};
    }

    // 用户自定义二元运算符优先（精确匹配，再父链回退；无匹配则走内建语义）
    if (const OperatorDeclStmt* od = find_operator_decl(
            b->op, lval_type_name(l), lval_type_name(r), 'b'))
        return call_operator_fn(od, l, r);

    // 算术
    llvm::Value* res = nullptr;
    if (op == "+") {
        if (l.type == VType::Bin && r.type == VType::Bin) {
            llvm::Value* fn = decl_vor("vor_bin_concat", VType::Bin,
                                       {VType::Bin, VType::Bin});
            return {VType::Bin,
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {l.val, r.val})};
        }
        // Text concatenation: if either side is str/extfloat, stringify the
        // other side too (e.g. "x" + 5 -> "x5"), matching the interpreter.
        const bool ls = (l.type == VType::Str || l.type == VType::ExtFloat);
        const bool rs = (r.type == VType::Str || r.type == VType::ExtFloat);
        if (ls || rs) {
            llvm::Value* lv = ls ? l.val : to_vstr(l);
            llvm::Value* rv = rs ? r.val : to_vstr(r);
            llvm::Value* fn = decl_vor("vor_str_concat", VType::Str,
                                       {VType::Str, VType::Str});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {lv, rv})};
        }
        res = isFloat ? B->CreateFAdd(lf, rf, "add")
                      : B->CreateAdd(l.val, r.val, "add");
        return {isFloat ? VType::Float
                         : (isUnsigned ? VType::UInt : VType::Int),
                res};
    }
    if (op == "-")
        res = isFloat ? B->CreateFSub(lf, rf, "sub")
                      : B->CreateSub(l.val, r.val, "sub");
    if (op == "*")
        res = isFloat ? B->CreateFMul(lf, rf, "mul")
                      : B->CreateMul(l.val, r.val, "mul");
    if (op == "/") {  // vortex 的 "/" 一律浮点除法
        res = B->CreateFDiv(
            isFloat ? lf
                    : (isUnsigned ? B->CreateUIToFP(l.val, B->getDoubleTy())
                                  : B->CreateSIToFP(l.val, B->getDoubleTy())),
            isFloat ? rf
                    : (isUnsigned ? B->CreateUIToFP(r.val, B->getDoubleTy())
                                  : B->CreateSIToFP(r.val, B->getDoubleTy())),
            "fdiv");
        return {VType::Float, res};
    }
    if (op == "//") {  // 整数则整除；浮点则 floor(l/r)
        if (isFloat) {
            llvm::Value* div = B->CreateFDiv(lf, rf, "fdiv");
            llvm::Value* fn = decl_vor("vor_floor", VType::Int, {VType::Float});
            llvm::Value* fl =
                B->CreateCall(llvm::cast<llvm::Function>(fn), {div});
            res = B->CreateSIToFP(fl, B->getDoubleTy());
            return {VType::Float, res};
        }
        if (isUnsigned) {
            llvm::Value* fn = decl_vor("vor_floordiv_u64", VType::UInt,
                                       {VType::UInt, VType::UInt});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {l.val, r.val}, "udiv")};
        }
        // Integer floor division (Python semantics), matching the interpreter.
        llvm::Value* fn =
            decl_vor("vor_floordiv_i64", VType::Int, {VType::Int, VType::Int});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {l.val, r.val}, "idiv")};
    }
    if (op == "%") {
        if (isFloat) {
            res = B->CreateFRem(lf, rf, "frem");
        } else if (isUnsigned) {
            llvm::Value* fn = decl_vor("vor_mod_u64", VType::UInt,
                                       {VType::UInt, VType::UInt});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {l.val, r.val}, "urem")};
        } else {
            // Integer modulo with the sign of the divisor (Python semantics).
            llvm::Value* fn =
                decl_vor("vor_mod_i64", VType::Int, {VType::Int, VType::Int});
            return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {l.val, r.val}, "rem")};
        }
    }
    if (op == "**") {
        llvm::Value* fn =
            decl_vor("vor_pow", VType::Float, {VType::Float, VType::Float});
        llvm::Value* f1 =
            isFloat ? lf
                    : (isUnsigned ? B->CreateUIToFP(l.val, B->getDoubleTy())
                                  : B->CreateSIToFP(l.val, B->getDoubleTy()));
        llvm::Value* f2 =
            isFloat ? rf
                    : (isUnsigned ? B->CreateUIToFP(r.val, B->getDoubleTy())
                                  : B->CreateSIToFP(r.val, B->getDoubleTy()));
        res = B->CreateCall(llvm::cast<llvm::Function>(fn), {f1, f2});
        return {VType::Float, res};
    }
    if (res) {
        if (res->getType()->isDoubleTy()) return {VType::Float, res};
        return {isFloat ? VType::Float
                        : (isUnsigned ? VType::UInt : VType::Int),
                res};
    }

    // 位运算
    if (op == "&") {
        res = B->CreateAnd(l.val, r.val, "and");
    }
    if (op == "|") {
        res = B->CreateOr(l.val, r.val, "or");
    }
    if (op == "^") {
        res = B->CreateXor(l.val, r.val, "xor");
    }
    if (op == "<<" || op == ">>") {
        // The interpreter shifts through unsigned 64-bit values for both
        // signed and unsigned left operands.
        res = op == "<<" ? B->CreateShl(l.val, r.val, "shl")
                         : B->CreateLShr(l.val, r.val, "lshr");
    }
    if (res) {
        if (op == "<<" || op == ">>")
            return {l.type == VType::UInt ? VType::UInt : VType::Int, res};
        return {isUnsigned ? VType::UInt : VType::Int, res};
    }

    // 比较 -> bool
    if (l.type == VType::Json &&
        (r.type == VType::None || r.type == VType::Void) &&
        (op == "==" || op == "!=")) {
        llvm::Value* fn = decl_vor("vor_json_is_null", VType::Int,
                                   {VType::Json});
        llvm::Value* z = B->CreateCall(
            llvm::cast<llvm::Function>(fn), {l.val});
        llvm::Value* eq = B->CreateICmpNE(z, B->getInt64(0));
        return {VType::Bool, op == "==" ? eq : B->CreateNot(eq)};
    }
    if (l.type == VType::Json && r.type == VType::Json &&
        (op == "==" || op == "!=")) {
        llvm::Value* fn =
            decl_vor("vor_json_eq", VType::Int, {VType::Json, VType::Json});
        llvm::Value* z = B->CreateCall(
            llvm::cast<llvm::Function>(fn), {l.val, r.val});
        llvm::Value* eq = B->CreateICmpNE(z, B->getInt64(0));
        return {VType::Bool, op == "==" ? eq : B->CreateNot(eq)};
    }
    if ((l.type == VType::Bin || r.type == VType::Bin) &&
        (op == "==" || op == "!=")) {
        llvm::Value* fn = decl_vor("vor_bin_eq", VType::Int,
                                   {VType::Bin, VType::Bin});
        llvm::Value* eq = B->CreateCall(llvm::cast<llvm::Function>(fn),
                                        {l.val, r.val});
        llvm::Value* test = B->CreateICmpNE(eq, B->getInt64(0));
        return {VType::Bool,
                op == "==" ? test : B->CreateNot(test)};
    }
    const bool strOp = (l.type == VType::Str || r.type == VType::Str);
    if (strOp && (op == "==" || op == "!=" || op == "<" || op == ">" ||
                  op == "<=" || op == ">=")) {
        // 字符串比较：对内容做 strcmp（避免指针地址比较恒 false）
        // 非 str 一侧按解释器语义转为字符串。
        auto to_strv = [&](LVal v, llvm::Value* val) -> llvm::Value* {
            if (v.type == VType::Str) return val;
            if (v.type == VType::Int) {
                llvm::Value* f =
                    decl_vor("vor_i64_to_str", VType::Str, {VType::Int});
                return B->CreateCall(llvm::cast<llvm::Function>(f), {val});
            }
            if (v.type == VType::UInt) {
                llvm::Value* f =
                    decl_vor("vor_u64_to_str", VType::Str, {VType::UInt});
                return B->CreateCall(llvm::cast<llvm::Function>(f), {val});
            }
            if (v.type == VType::Float) {
                llvm::Value* f =
                    decl_vor("vor_double_to_str", VType::Str, {VType::Float});
                return B->CreateCall(llvm::cast<llvm::Function>(f), {val});
            }
            if (v.type == VType::Bool) {
                llvm::Value* t = B->CreateGlobalString("true", "bstr");
                llvm::Value* f = B->CreateGlobalString("false", "bstr");
                llvm::Value* sel = B->CreateSelect(val, t, f);
                llvm::Value* fn =
                    decl_vor("vor_str_from_cstr", VType::Str, {VType::Str});
                return B->CreateCall(llvm::cast<llvm::Function>(fn), {sel});
            }
            llvm::Value* fn =
                decl_vor("vor_str_from_cstr", VType::Str, {VType::Str});
            return B->CreateCall(llvm::cast<llvm::Function>(fn),
                                 {B->CreateGlobalString("", "estr")});
        };
        llvm::Value* ls = to_strv(l, l.val);
        llvm::Value* rs = to_strv(r, r.val);
        // vor_str_cmp returns C int (i32); declare it consistently with all
        // other call sites because declare_runtime reuses by symbol name.
        llvm::Value* fn = llvm::cast<llvm::Function>(declare_runtime(
            "vor_str_cmp", B->getInt32Ty(),
            {B->getPtrTy(), B->getPtrTy()}));
        llvm::Value* c =
            B->CreateCall(llvm::cast<llvm::Function>(fn), {ls, rs});
        llvm::Value* zero = B->getInt32(0);
        llvm::Value* cmp = nullptr;
        if (op == "==")
            cmp = B->CreateICmpEQ(c, zero, "cmpeq");
        else if (op == "!=")
            cmp = B->CreateICmpNE(c, zero, "cmpne");
        else if (op == "<")
            cmp = B->CreateICmpSLT(c, zero, "cmplt");
        else if (op == ">")
            cmp = B->CreateICmpSGT(c, zero, "cmpgt");
        else if (op == "<=")
            cmp = B->CreateICmpSLE(c, zero, "cmple");
        else if (op == ">=")
            cmp = B->CreateICmpSGE(c, zero, "cmpge");
        return {VType::Bool, cmp};
    }

    llvm::CmpInst::Predicate pred;
    if (op == "==")
        pred = isFloat ? llvm::CmpInst::FCMP_OEQ : llvm::CmpInst::ICMP_EQ;
    else if (op == "!=")
        pred = isFloat ? llvm::CmpInst::FCMP_ONE : llvm::CmpInst::ICMP_NE;
    else if (op == "<")
        pred = isFloat ? llvm::CmpInst::FCMP_OLT : llvm::CmpInst::ICMP_SLT;
    else if (op == ">")
        pred = isFloat ? llvm::CmpInst::FCMP_OGT : llvm::CmpInst::ICMP_SGT;
    else if (op == "<=")
        pred = isFloat ? llvm::CmpInst::FCMP_OLE : llvm::CmpInst::ICMP_SLE;
    else if (op == ">=")
        pred = isFloat ? llvm::CmpInst::FCMP_OGE : llvm::CmpInst::ICMP_SGE;
    else
        return {VType::Int, l.val};

    res = isFloat ? B->CreateFCmp(pred, lf, rf, "cmp")
                  : (isUnsigned
                         ? (op == "==" || op == "!="
                                ? B->CreateICmp(pred, l.val, r.val, "ucmp")
                                : B->CreateFCmp(
                                      op == "<"    ? llvm::CmpInst::FCMP_OLT
                                      : op == ">"  ? llvm::CmpInst::FCMP_OGT
                                      : op == "<=" ? llvm::CmpInst::FCMP_OLE
                                                   : llvm::CmpInst::FCMP_OGE,
                                      l.type == VType::UInt
                                          ? B->CreateUIToFP(
                                                l.val, B->getDoubleTy())
                                          : B->CreateSIToFP(
                                                l.val, B->getDoubleTy()),
                                      r.type == VType::UInt
                                          ? B->CreateUIToFP(
                                                r.val, B->getDoubleTy())
                                          : B->CreateSIToFP(
                                                r.val, B->getDoubleTy()),
                                      "ucmp.f"))
                         : B->CreateICmp(pred, l.val, r.val, "cmp"));
    return {VType::Bool, res};
}

// ---------- 精确十进制运算（extfloat） ----------
// 任一操作数为 extfloat 时：另一侧按 float/int
// 提升，运算全部交给运行时十进制例程
LVal Gen::gen_ext_binop(const std::string& op, LVal l, LVal r) {
    auto toext = [&](const LVal& v) -> llvm::Value* {
        if (v.type == VType::ExtFloat) return v.val;
        if (v.type == VType::Float)
            return B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_ext_from_f64", VType::ExtFloat, {VType::Float})),
                {v.val}, "e.f");
        llvm::Value* iv = (v.type == VType::Bool)
                              ? B->CreateZExt(v.val, B->getInt64Ty(), "e.b2i")
                              : v.val;
        return B->CreateCall(
            llvm::cast<llvm::Function>(
                decl_vor("vor_ext_from_i64", VType::ExtFloat, {VType::Int})),
            {iv}, "e.i");
    };
    // 比较 -> bool
    if (op == "==" || op == "!=" || op == "<" || op == ">" || op == "<=" ||
        op == ">=") {
        llvm::Value* c = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_ext_cmp", VType::Int, {VType::ExtFloat, VType::ExtFloat})),
            {toext(l), toext(r)}, "extcmp");
        llvm::Value* zero = B->getInt64(0);
        llvm::Value* pred = nullptr;
        if (op == "==")
            pred = B->CreateICmpEQ(c, zero, "ext.eq");
        else if (op == "!=")
            pred = B->CreateICmpNE(c, zero, "ext.ne");
        else if (op == "<")
            pred = B->CreateICmpSLT(c, zero, "ext.lt");
        else if (op == ">")
            pred = B->CreateICmpSGT(c, zero, "ext.gt");
        else if (op == "<=")
            pred = B->CreateICmpSLE(c, zero, "ext.le");
        else
            pred = B->CreateICmpSGE(c, zero, "ext.ge");
        return {VType::Bool, pred};
    }
    const char* fn = nullptr;
    if (op == "+")
        fn = "vor_ext_add";
    else if (op == "-")
        fn = "vor_ext_sub";
    else if (op == "*")
        fn = "vor_ext_mul";
    else if (op == "/")
        fn = "vor_ext_div";
    else if (op == "//")
        fn = "vor_ext_floordiv";
    else if (op == "%")
        fn = "vor_ext_mod";
    else if (op == "**")
        fn = "vor_ext_pow";
    if (!fn)
        throw std::runtime_error("operator '" + op +
                                 "' is not supported for extfloat");
    llvm::Value* res = B->CreateCall(
        llvm::cast<llvm::Function>(
            decl_vor(fn, VType::ExtFloat, {VType::ExtFloat, VType::ExtFloat})),
        {toext(l), toext(r)}, "extop");
    return {VType::ExtFloat, res};
}

// ---------- 函数调用 ----------
// ==================== 阶段 3 标准库声明表通用发射器 ====================
namespace {

VType stdlib_ty_to_vtype(stdlib::Ty t) {
    switch (t) {
        case stdlib::Ty::Void: return VType::Void;
        case stdlib::Ty::Int: return VType::Int;
        case stdlib::Ty::UInt: return VType::UInt;
        case stdlib::Ty::Float: return VType::Float;
        case stdlib::Ty::Bool: return VType::Bool;
        case stdlib::Ty::Str: return VType::Str;
        case stdlib::Ty::StrList: return VType::StrList;
        case stdlib::Ty::StrListList: return VType::StrListList;
        case stdlib::Ty::List: return VType::List;
        case stdlib::Ty::Dict: return VType::Dict;
        case stdlib::Ty::Tuple: return VType::Tuple;
        case stdlib::Ty::Pair: return VType::Pair;
        case stdlib::Ty::Json: return VType::Json;
        case stdlib::Ty::Bin: return VType::Bin;
        case stdlib::Ty::Handle: return VType::Str;  // 句柄占用 Str 指针槽
        case stdlib::Ty::Optional: return VType::Optional;
        case stdlib::Ty::Any: return VType::Int;
    }
    return VType::Int;
}

// decl_vor ABI 类型映射：runtime C 的 bool 参数/返回在现有分支中以 Int(i64) 声明
VType stdlib_abi_vtype(stdlib::Ty t) {
    if (t == stdlib::Ty::Bool) return VType::Int;
    return stdlib_ty_to_vtype(t);
}

stdlib::Ty stdlib_vtype_to_ty(VType t) {
    switch (t) {
        case VType::Int:
        case VType::Char:
        case VType::Unichar: return stdlib::Ty::Int;
        case VType::UInt: return stdlib::Ty::UInt;
        case VType::Float: return stdlib::Ty::Float;
        case VType::Bool: return stdlib::Ty::Bool;
        case VType::Str: return stdlib::Ty::Str;
        case VType::StrList: return stdlib::Ty::StrList;
        case VType::StrListList: return stdlib::Ty::StrListList;
        case VType::List: return stdlib::Ty::List;
        case VType::Dict: return stdlib::Ty::Dict;
        case VType::Tuple: return stdlib::Ty::Tuple;
        case VType::Pair: return stdlib::Ty::Pair;
        case VType::Json: return stdlib::Ty::Json;
        case VType::Bin: return stdlib::Ty::Bin;
        case VType::Optional: return stdlib::Ty::Optional;
        case VType::Void: return stdlib::Ty::Void;
        default: return stdlib::Ty::Any;
    }
}

}  // namespace

llvm::Value* Gen::to_fp_val(const LVal& v) {
    if (v.type == VType::Float) return v.val;
    return B->CreateSIToFP(v.val, B->getDoubleTy(), "a.f");
}

llvm::Value* Gen::val_to_str_val(const LVal& v) {
    if (v.type == VType::Str || v.type == VType::Json) return v.val;
    if (v.type == VType::Int) {
        llvm::Value* fn = decl_vor("vor_i64_to_str", VType::Str, {VType::Int});
        return B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val});
    }
    if (v.type == VType::Float) {
        llvm::Value* fn =
            decl_vor("vor_double_to_str", VType::Str, {VType::Float});
        return B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val});
    }
    if (v.type == VType::Bool) {
        llvm::Value* tstr = B->CreateGlobalString("true", "bstr");
        llvm::Value* fstr = B->CreateGlobalString("false", "bstr");
        llvm::Value* sel = B->CreateSelect(v.val, tstr, fstr);
        llvm::Value* fn = decl_vor("vor_str_from_cstr", VType::Str, {VType::Str});
        return B->CreateCall(llvm::cast<llvm::Function>(fn), {sel});
    }
    return B->CreateCall(
        llvm::cast<llvm::Function>(
            decl_vor("vor_str_from_cstr", VType::Str, {VType::Str})),
        {B->CreateGlobalString("", "estr")});
}

LVal Gen::nothing_val() {
    return LVal{VType::Void, nullptr};
}

const stdlib::FnDecl* Gen::find_stdlib_generic(const std::string& fname,
                                               const CallExpr* c) {
    const size_t dot = fname.find('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= fname.size())
        return nullptr;
    const std::string module = fname.substr(0, dot);
    const std::string name = fname.substr(dot + 1);
    stdlib::ModuleDecls md = stdlib::module_decls(module.c_str());
    if (md.count == 0) return nullptr;

    // 先做纯表 arity/CgMode 预检：无 Generic 候选时零副作用、不产码直接回落旧链
    bool any_arity = false;
    for (size_t i = 0; i < md.count; ++i) {
        const stdlib::FnDecl& d = md.rows[i];
        if (d.cg_mode == stdlib::CgMode::Generic && !(d.flags & stdlib::EditorOnly) &&
            d.name && name == d.name &&
            stdlib::decl_arity_matches(d, c->args.size(), false)) {
            any_arity = true;
            break;
        }
    }
    if (!any_arity) return nullptr;

    std::vector<stdlib::Ty> arg_tys;
    arg_tys.reserve(c->args.size());
    for (const auto& a : c->args)
        arg_tys.push_back(stdlib_vtype_to_ty(infer_expr_type(a.get())));

    const stdlib::FnDecl* out = nullptr;
    if (!stdlib::find_generic(module.c_str(), name.c_str(), c->args.size(),
                              arg_tys, out))
        return nullptr;
    return out;
}

LVal Gen::gen_stdlib_generic(const stdlib::FnDecl* d, const CallExpr* c) {
    if (!d) return nothing_val();
    const std::string mname = d->module ? d->module : "";
    const std::string dname = d->name ? d->name : "";
    const std::string full = mname + "." + dname;
    const size_t argc = c->args.size();
    if (!stdlib::decl_arity_matches(*d, argc, false)) {
        const size_t hi = (d->cg_max == stdlib::kVariadicArity)
                              ? static_cast<size_t>(-1)
                              : static_cast<size_t>(d->cg_max);
        throw std::runtime_error(full + " expects " +
                                 std::to_string(static_cast<size_t>(d->cg_min)) +
                                 "~" + std::to_string(hi) + " args, got " +
                                 std::to_string(argc));
    }
    if (!d->rt_symbol || !*d->rt_symbol)
        throw std::runtime_error("[stdlib] Generic row missing rt_symbol: " +
                                 full);

    // 1. 按位置从左到右单次求值所有实参
    std::vector<LVal> argv;
    argv.reserve(argc);
    for (const auto& a : c->args) argv.push_back(gen_expr(a.get()));

    // 2. 逐参转换为 C ABI 值（缺省尾部用常量默认值补齐）
    const size_t nparam =
        d->nparams <= stdlib::kMaxParams ? d->nparams : stdlib::kMaxParams;
    std::vector<VType> abi_params;
    abi_params.reserve(nparam);
    std::vector<llvm::Value*> call_args;
    call_args.reserve(nparam);
    for (size_t i = 0; i < nparam; ++i) {
        const stdlib::ParamSpec& ps = d->params[i];
        const VType avt = stdlib_abi_vtype(ps.abi);
        abi_params.push_back(avt);
        llvm::Value* arg = nullptr;
        if (i < argc) {
            const LVal& v = argv[i];
            switch (ps.conv) {
                case stdlib::Conv::Direct: arg = v.val; break;
                case stdlib::Conv::ToInt: arg = to_i64(v); break;
                case stdlib::Conv::ToFloat: arg = to_fp_val(v); break;
                case stdlib::Conv::ToStr: arg = val_to_str_val(v); break;
                case stdlib::Conv::ToCStr:
                    arg = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_str_cstr", VType::Str, {VType::Str})),
                        {v.val});
                    break;
            }
        } else {
            switch (ps.def_kind) {
                case stdlib::DefKind::Int:
                    arg = B->getInt64(ps.def_i);
                    break;
                case stdlib::DefKind::Float:
                    arg = llvm::ConstantFP::get(B->getDoubleTy(), ps.def_f);
                    break;
                case stdlib::DefKind::Str:
                    arg = vstr_const(ps.def_s ? ps.def_s : "");
                    break;
                case stdlib::DefKind::NullPtr:
                    arg = llvm::ConstantPointerNull::get(B->getPtrTy());
                    break;
                case stdlib::DefKind::None:
                case stdlib::DefKind::Custom:
                    throw std::runtime_error(
                        "[stdlib] unsupported default kind for omitted arg: " +
                        full);
            }
        }
        if (!arg)
            throw std::runtime_error("[stdlib] null argument value for " + full);
        llvm::Type* wantTy = llvm_type(avt);
        if (arg->getType() != wantTy) {
            if (arg->getType()->isIntegerTy() && wantTy->isIntegerTy()) {
                arg = arg->getType()->isIntegerTy(1)
                          ? B->CreateZExt(arg, wantTy)
                          : B->CreateIntCast(arg, wantTy, false);
            } else if (arg->getType()->isPointerTy() && wantTy->isPointerTy()) {
                arg = B->CreatePointerCast(arg, wantTy);
            }
        }
        call_args.push_back(arg);
    }

    // 3. 声明/复用 runtime C 函数并调用（声明经 declare_runtime 按名缓存）
    llvm::Function* fn = llvm::cast<llvm::Function>(
        decl_vor(d->rt_symbol, stdlib_abi_vtype(d->abi_ret), abi_params));
    const bool void_abi = fn->getReturnType()->isVoidTy();
    llvm::CallInst* call =
        B->CreateCall(fn, call_args, void_abi ? "" : "sc.call");

    // 4. 按 RetConv 构造 LVal 返回
    switch (d->ret_conv) {
        case stdlib::RetConv::VoidNothing:
            return nothing_val();
        case stdlib::RetConv::BoolCmpNeZero:
            if (void_abi) return {VType::Bool, B->getFalse()};
            return {VType::Bool,
                    B->CreateICmpNE(
                        call, llvm::ConstantInt::get(call->getType(), 0))};
        case stdlib::RetConv::Direct:
        default:
            return {stdlib_ty_to_vtype(d->ret_ty), call};
    }
}

LVal Gen::gen_call(const CallExpr* c) {
    // class 构造：Point(...) / Point3(...)
    if (c->callee->kind == ExprKind::Identifier) {
        const std::string& cn =
            static_cast<const IdentifierExpr*>(c->callee.get())->name;
        if (classes_.count(cn)) return gen_construct(cn, c);
        // 外部 C 函数调用（Lib-O3）
        auto eit = extdefs_.find(cn);
        if (eit != extdefs_.end()) return gen_ext_call(eit->second, c);
    }
    // 实例方法调用：obj.method(...)（标识符实例变量或任意表达式接收者；
    // 非标识符 receiver 先求值一次再按其类分派，避免误伤模块调用）
    bool recv_evaluated = false;
    LVal evaluated_recv;
    if (c->callee->kind == ExprKind::MemberAccess) {
        auto* mm = static_cast<const MemberAccessExpr*>(c->callee.get());
        if (mm->object->kind == ExprKind::Identifier) {
            const std::string& rn =
                static_cast<const IdentifierExpr*>(mm->object.get())->name;
            LVal probe;
            if (lookup_var(rn, probe) && probe.type == VType::Object) {
                LVal recv = gen_expr(mm->object.get());
                if (recv.type == VType::Object)
                    return gen_method_call(recv, mm->member, c);
            }
        } else {
            evaluated_recv = gen_expr(mm->object.get());
            recv_evaluated = true;
            if (evaluated_recv.type == VType::Object)
                return gen_method_call(evaluated_recv, mm->member, c);
        }
    }
    // 成员访问：math.pow 等
    std::string fname;
    if (c->callee->kind == ExprKind::Identifier) {
        fname = static_cast<const IdentifierExpr*>(c->callee.get())->name;
    } else if (c->callee->kind == ExprKind::MemberAccess) {
        auto* m = static_cast<const MemberAccessExpr*>(c->callee.get());
        if (m->object->kind == ExprKind::Identifier) {
            fname = static_cast<const IdentifierExpr*>(m->object.get())->name +
                    "." + m->member;
        }
    }

    // 阶段 3 模块声明表查表入口：只匹配 CgMode::Generic 行。
    // 3.0 各模块 .inc 均为空占位（后续未迁移行均为 Custom），此处恒不命中、零产码。
    if (c->callee->kind == ExprKind::MemberAccess &&
        fname.find('.') != std::string::npos) {
        if (const stdlib::FnDecl* d = find_stdlib_generic(fname, c))
            return gen_stdlib_generic(d, c);
    }

    // ---- dict.fromkeys(keys [, default]) static factory ----
    if (fname == "dict.fromkeys") {
        if (c->args.empty())
            throw std::runtime_error(
                "fromkeys expects at least one argument");
        LVal keys = gen_expr(c->args[0].get());
        const bool ks =
            keys.type == VType::StrList || keys.elem_type == VType::Str;
        llvm::Value* def = B->getInt64(0);
        bool vs = false;
        if (c->args.size() >= 2) {
            LVal dv = gen_expr(c->args[1].get());
            vs = dv.type == VType::Str;
            def = vs ? dv.val : to_i64(dv);
        }
        const char* rf =
            ks ? "vor_dict_fromkeys_str" : "vor_dict_fromkeys_int";
        llvm::Value* r = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                rf, VType::Dict,
                {VType::List, vs ? VType::Str : VType::Int})),
            {keys.val, def});
        LVal out{VType::Dict, r};
        out.elem_params = {ks ? VType::Str : VType::Int,
                           vs ? VType::Str : VType::Int};
        return out;
    }

    // ---- bin.encode(text [, encoding]) static factory ----
    if (fname == "bin.encode") {
        if (c->args.empty())
            throw std::runtime_error("encode expects a string");
        LVal text_v = gen_expr(c->args[0].get());
        llvm::Value* text = to_vstr(text_v);
        llvm::Value* r = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_bin_from_str", VType::Bin, {VType::Str})),
            {text});
        return {VType::Bin, r};
    }

    // ---- map / filter / reduce（一等函数传参，编译器端支持）----
    // 需在 args 求值前拦截，因为回调（def 名）不是普通表达式
    if (fname == "map" || fname == "filter" || fname == "reduce") {
        if (c->args.size() < 2)
            throw std::runtime_error("'" + fname +
                                     "' expects a function and an iterable");
        // 生成回调闭包：lambda 已是 Closure；def 名则用 vor_closure_new
        // 包装函数指针
        auto gen_cb = [&](const ExprPtr& fnexpr) -> llvm::Value* {
            if (fnexpr->kind == ExprKind::Identifier) {
                const std::string& nm =
                    static_cast<const IdentifierExpr*>(fnexpr.get())->name;
                llvm::Function* fn = mod_->getFunction(nm);
                if (fn) {
                    llvm::Value* alloc = B->CreateCall(
                        llvm::cast<llvm::Function>(
                            declare_runtime("vor_closure_new", B->getPtrTy(),
                                            {B->getInt64Ty()})),
                        {B->getInt64(0)});
                    llvm::Value* cl = B->CreateBitCast(
                        alloc, B->getInt64Ty()->getPointerTo(), "cb.cl");
                    B->CreateStore(
                        B->CreatePtrToInt(fn, B->getInt64Ty()),
                        B->CreateGEP(B->getInt64Ty(), cl, B->getInt64(0)));
                    return alloc;
                }
            }
            return gen_expr(fnexpr.get()).val;  // lambda → Closure 指针
        };
        // 闭包间接调用：i64 fn(ptr closure, i64...)
        auto call_cb = [&](llvm::Value* closure,
                           std::vector<llvm::Value*> a) -> llvm::Value* {
            llvm::Value* clI64 =
                B->CreateBitCast(closure, B->getInt64Ty()->getPointerTo());
            llvm::Value* fnraw = B->CreateLoad(
                B->getInt64Ty(),
                B->CreateGEP(B->getInt64Ty(), clI64, B->getInt64(0)));
            std::vector<llvm::Type*> ft;
            ft.push_back(B->getPtrTy());
            for (auto& aa : a) ft.push_back(B->getInt64Ty());
            llvm::FunctionType* Ftype =
                llvm::FunctionType::get(B->getInt64Ty(), ft, false);
            llvm::Value* fn = B->CreateIntToPtr(fnraw, Ftype->getPointerTo());
            std::vector<llvm::Value*> ca;
            ca.push_back(closure);
            for (auto& aa : a) ca.push_back(aa);
            return B->CreateCall(Ftype, fn, ca, "cb.call");
        };
        llvm::Value* cb = gen_cb(c->args[0]);
        LVal cont = gen_expr(c->args[1].get());
        if (cont.type != VType::List)
            throw std::runtime_error("'" + fname + "': expected a list");
        llvm::Function* F = cur_bb()->getParent();
        llvm::Value* len =
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_list_len", VType::Int, {VType::List})),
                          {cont.val});

        if (fname == "map") {
            llvm::Value* out =
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_list_new", VType::List, {})),
                              {});
            llvm::BasicBlock* cBB =
                llvm::BasicBlock::Create(B->getContext(), "map.cond", F);
            llvm::BasicBlock* bBB =
                llvm::BasicBlock::Create(B->getContext(), "map.body", F);
            llvm::BasicBlock* uBB =
                llvm::BasicBlock::Create(B->getContext(), "map.upd", F);
            llvm::BasicBlock* eBB =
                llvm::BasicBlock::Create(B->getContext(), "map.end", F);
            llvm::AllocaInst* idx = make_alloca(VType::Int, F, "map.i");
            B->CreateStore(B->getInt64(0), idx);
            B->CreateBr(cBB);
            B->SetInsertPoint(uBB);
            B->CreateStore(B->CreateAdd(B->CreateLoad(B->getInt64Ty(), idx),
                                        B->getInt64(1)),
                           idx);
            B->CreateBr(cBB);
            B->SetInsertPoint(cBB);
            B->CreateCondBr(
                B->CreateICmpSLT(B->CreateLoad(B->getInt64Ty(), idx), len), bBB,
                eBB);
            B->SetInsertPoint(bBB);
            llvm::Value* el = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor("vor_list_get", VType::Int,
                                                    {VType::List, VType::Int})),
                {cont.val, B->CreateLoad(B->getInt64Ty(), idx)});
            llvm::Value* r = call_cb(cb, {el});
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_push", VType::Void, {VType::List, VType::Int})),
                {out, r});
            B->CreateBr(uBB);
            B->SetInsertPoint(eBB);
            return {VType::List, out};
        }
        if (fname == "filter") {
            llvm::Value* out =
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_list_new", VType::List, {})),
                              {});
            llvm::BasicBlock* cBB =
                llvm::BasicBlock::Create(B->getContext(), "fil.cond", F);
            llvm::BasicBlock* bBB =
                llvm::BasicBlock::Create(B->getContext(), "fil.body", F);
            llvm::BasicBlock* uBB =
                llvm::BasicBlock::Create(B->getContext(), "fil.upd", F);
            llvm::BasicBlock* eBB =
                llvm::BasicBlock::Create(B->getContext(), "fil.end", F);
            llvm::AllocaInst* idx = make_alloca(VType::Int, F, "fil.i");
            B->CreateStore(B->getInt64(0), idx);
            B->CreateBr(cBB);
            B->SetInsertPoint(uBB);
            B->CreateStore(B->CreateAdd(B->CreateLoad(B->getInt64Ty(), idx),
                                        B->getInt64(1)),
                           idx);
            B->CreateBr(cBB);
            B->SetInsertPoint(cBB);
            B->CreateCondBr(
                B->CreateICmpSLT(B->CreateLoad(B->getInt64Ty(), idx), len), bBB,
                eBB);
            B->SetInsertPoint(bBB);
            llvm::Value* el = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor("vor_list_get", VType::Int,
                                                    {VType::List, VType::Int})),
                {cont.val, B->CreateLoad(B->getInt64Ty(), idx)});
            llvm::Value* ok = call_cb(cb, {el});
            llvm::BasicBlock* pushBB =
                llvm::BasicBlock::Create(B->getContext(), "fil.push", F);
            llvm::BasicBlock* skipBB =
                llvm::BasicBlock::Create(B->getContext(), "fil.skip", F);
            B->CreateCondBr(B->CreateICmpNE(ok, B->getInt64(0)), pushBB,
                            skipBB);
            B->SetInsertPoint(pushBB);
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_push", VType::Void, {VType::List, VType::Int})),
                {out, el});
            B->CreateBr(uBB);
            B->SetInsertPoint(skipBB);
            B->CreateBr(uBB);
            B->SetInsertPoint(eBB);
            return {VType::List, out};
        }
        // reduce
        llvm::AllocaInst* acc = make_alloca(VType::Int, F, "acc");
        llvm::Value* startIdx = B->getInt64(1);
        if (c->args.size() >= 3) {
            LVal init = gen_expr(c->args[2].get());
            B->CreateStore(to_i64(init), acc);
            startIdx = B->getInt64(0);
        } else {
            llvm::Value* first = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor("vor_list_get", VType::Int,
                                                    {VType::List, VType::Int})),
                {cont.val, B->getInt64(0)});
            B->CreateStore(first, acc);
        }
        llvm::BasicBlock* cBB =
            llvm::BasicBlock::Create(B->getContext(), "red.cond", F);
        llvm::BasicBlock* bBB =
            llvm::BasicBlock::Create(B->getContext(), "red.body", F);
        llvm::BasicBlock* uBB =
            llvm::BasicBlock::Create(B->getContext(), "red.upd", F);
        llvm::BasicBlock* eBB =
            llvm::BasicBlock::Create(B->getContext(), "red.end", F);
        llvm::AllocaInst* idx = make_alloca(VType::Int, F, "red.i");
        B->CreateStore(startIdx, idx);
        B->CreateBr(cBB);
        B->SetInsertPoint(uBB);
        B->CreateStore(
            B->CreateAdd(B->CreateLoad(B->getInt64Ty(), idx), B->getInt64(1)),
            idx);
        B->CreateBr(cBB);
        B->SetInsertPoint(cBB);
        B->CreateCondBr(
            B->CreateICmpSLT(B->CreateLoad(B->getInt64Ty(), idx), len), bBB,
            eBB);
        B->SetInsertPoint(bBB);
        llvm::Value* el = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor("vor_list_get", VType::Int,
                                                {VType::List, VType::Int})),
            {cont.val, B->CreateLoad(B->getInt64Ty(), idx)});
        llvm::Value* nr =
            call_cb(cb, {B->CreateLoad(B->getInt64Ty(), acc), el});
        B->CreateStore(nr, acc);
        B->CreateBr(uBB);
        B->SetInsertPoint(eBB);
        return {VType::Int, B->CreateLoad(B->getInt64Ty(), acc)};
    }

    // ---- all / any / sorted（无回调，纯遍历/排序）----
    if (fname == "all" || fname == "any" || fname == "sorted") {
        if (c->args.empty())
            throw std::runtime_error("'" + fname + "' expects an iterable");
        LVal cont = gen_expr(c->args[0].get());
        if (cont.type != VType::List)
            throw std::runtime_error("'" + fname + "': expected a list");
        llvm::Function* F = cur_bb()->getParent();
        llvm::Value* len =
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_list_len", VType::Int, {VType::List})),
                          {cont.val});
        if (fname == "sorted") {
            llvm::Value* out =
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_list_new", VType::List, {})),
                              {});
            llvm::BasicBlock* cBB =
                llvm::BasicBlock::Create(B->getContext(), "srt.cond", F);
            llvm::BasicBlock* bBB =
                llvm::BasicBlock::Create(B->getContext(), "srt.body", F);
            llvm::BasicBlock* uBB =
                llvm::BasicBlock::Create(B->getContext(), "srt.upd", F);
            llvm::BasicBlock* eBB =
                llvm::BasicBlock::Create(B->getContext(), "srt.end", F);
            llvm::AllocaInst* idx = make_alloca(VType::Int, F, "srt.i");
            B->CreateStore(B->getInt64(0), idx);
            B->CreateBr(cBB);
            B->SetInsertPoint(uBB);
            B->CreateStore(B->CreateAdd(B->CreateLoad(B->getInt64Ty(), idx),
                                        B->getInt64(1)),
                           idx);
            B->CreateBr(cBB);
            B->SetInsertPoint(cBB);
            B->CreateCondBr(
                B->CreateICmpSLT(B->CreateLoad(B->getInt64Ty(), idx), len), bBB,
                eBB);
            B->SetInsertPoint(bBB);
            llvm::Value* el = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor("vor_list_get", VType::Int,
                                                    {VType::List, VType::Int})),
                {cont.val, B->CreateLoad(B->getInt64Ty(), idx)});
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_push", VType::Void, {VType::List, VType::Int})),
                {out, el});
            B->CreateBr(uBB);
            B->SetInsertPoint(eBB);
            llvm::Value* rev = c->args.size() >= 2
                                   ? to_i64(gen_expr(c->args[1].get()))
                                   : B->getInt64(0);
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_sort", VType::Void, {VType::List, VType::Int})),
                {out, rev});
            return {VType::List, out};
        }
        // all / any
        llvm::AllocaInst* flag =
            make_alloca(VType::Bool, F, fname == "all" ? "all.f" : "any.f");
        B->CreateStore(fname == "all" ? B->getInt1(1) : B->getInt1(0), flag);
        llvm::BasicBlock* cBB =
            llvm::BasicBlock::Create(B->getContext(), (fname + "c").c_str(), F);
        llvm::BasicBlock* bBB =
            llvm::BasicBlock::Create(B->getContext(), (fname + "b").c_str(), F);
        llvm::BasicBlock* uBB =
            llvm::BasicBlock::Create(B->getContext(), (fname + "u").c_str(), F);
        llvm::BasicBlock* eBB =
            llvm::BasicBlock::Create(B->getContext(), (fname + "e").c_str(), F);
        llvm::AllocaInst* idx =
            make_alloca(VType::Int, F, (fname + "i").c_str());
        B->CreateStore(B->getInt64(0), idx);
        B->CreateBr(cBB);
        B->SetInsertPoint(uBB);
        B->CreateStore(
            B->CreateAdd(B->CreateLoad(B->getInt64Ty(), idx), B->getInt64(1)),
            idx);
        B->CreateBr(cBB);
        B->SetInsertPoint(cBB);
        B->CreateCondBr(
            B->CreateICmpSLT(B->CreateLoad(B->getInt64Ty(), idx), len), bBB,
            eBB);
        B->SetInsertPoint(bBB);
        llvm::Value* el = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor("vor_list_get", VType::Int,
                                                {VType::List, VType::Int})),
            {cont.val, B->CreateLoad(B->getInt64Ty(), idx)});
        if (fname == "all") {
            llvm::BasicBlock* failBB =
                llvm::BasicBlock::Create(B->getContext(), "all.fail", F);
            B->CreateCondBr(B->CreateICmpEQ(el, B->getInt64(0)), failBB, uBB);
            B->SetInsertPoint(failBB);
            B->CreateStore(B->getInt1(0), flag);
            B->CreateBr(eBB);  // 遇 0 即短路 false
        } else {
            llvm::BasicBlock* hitBB =
                llvm::BasicBlock::Create(B->getContext(), "any.hit", F);
            B->CreateCondBr(B->CreateICmpNE(el, B->getInt64(0)), hitBB, uBB);
            B->SetInsertPoint(hitBB);
            B->CreateStore(B->getInt1(1), flag);
            B->CreateBr(eBB);  // 提前退出
        }
        B->SetInsertPoint(eBB);
        return {VType::Bool, B->CreateLoad(B->getInt1Ty(), flag)};
    }

    auto it = fns_.find(fname);
    if (it != fns_.end()) {
        // print / math 内置
        if (it->second.second == Builtin::Print) {
            // 多参 print 以单个空格分隔，与解释器对齐
            llvm::Value* comma = nullptr;
            bool first = true;
            for (auto& a : c->args) {
                if (!first) {
                    if (!comma)
                        comma = B->CreateCall(
                            llvm::cast<llvm::Function>(decl_vor(
                                "vor_str_from_cstr", VType::Str, {VType::Str})),
                            {B->CreateGlobalString(" ", "sep")});
                    B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_print_str", VType::Void, {VType::Str})),
                        {comma});
                }
                first = false;
                LVal v = gen_expr(a.get());
                emit_any(v);
            }
            B->CreateCall(llvm::cast<llvm::Function>(
                              decl_vor("vor_print_newline", VType::Void, {})),
                          {});
            return {VType::Void, nullptr};
        }
        if (it->second.second == Builtin::Pow) {
            LVal a0 = gen_expr(c->args[0].get());
            LVal a1 = gen_expr(c->args[1].get());
            llvm::Value* fn =
                decl_vor("vor_pow", VType::Float, {VType::Float, VType::Float});
            llvm::Value* f = B->CreateSIToFP(a0.val, B->getDoubleTy());
            llvm::Value* g = B->CreateSIToFP(a1.val, B->getDoubleTy());
            return {VType::Float,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {f, g})};
        }
        // sqrt/fabs 单位参数
        if (it->second.second == Builtin::Sqrt ||
            it->second.second == Builtin::Fabs) {
            const char* nm =
                it->second.second == Builtin::Sqrt ? "vor_sqrt" : "vor_fabs";
            LVal a0 = gen_expr(c->args[0].get());
            llvm::Value* fn = decl_vor(nm, VType::Float, {VType::Float});
            llvm::Value* f = B->CreateSIToFP(a0.val, B->getDoubleTy());
            return {VType::Float,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {f})};
        }
    }

    // ---- 扩展模块转发：time./random./log.（P4 批A） ----
    // 标量/str 参数与返回 float/int/str；参数 int->float 自动提升。
    auto to_fp = [&](LVal v) -> llvm::Value* {
        if (v.type == VType::Float) return v.val;
        return B->CreateSIToFP(v.val, B->getDoubleTy(), "a.f");
    };
    auto nothing = [&]() { return LVal{VType::Void, nullptr}; };

    // ---- 扩展模块转发：math.*（与解释器 math 模块对齐） ----
    // 一元 float->float
    auto mf1 = [&](const char* rf) -> LVal {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor(rf, VType::Float, {VType::Float});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_fp(a0)})};
    };
    // 二元 float->float
    auto mf2 = [&](const char* rf) -> LVal {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* fn =
            decl_vor(rf, VType::Float, {VType::Float, VType::Float});
        return {VType::Float, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                            {to_fp(a0), to_fp(a1)})};
    };
    // 一元 double->int（floor/ceil/trunc）
    auto mi1 = [&](const char* rf) -> LVal {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor(rf, VType::Int, {VType::Float});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_fp(a0)})};
    };
    if (fname == "math.cbrt") return mf1("vor_cbrt");
    if (fname == "math.exp") return mf1("vor_exp");
    if (fname == "math.log") {
        if (c->args.size() >= 2) return mf2("vor_logbase");  // 指定底
        return mf1("vor_log");
    }
    if (fname == "math.log2") return mf1("vor_log2");
    if (fname == "math.log10") return mf1("vor_log10");
    if (fname == "math.log1p") return mf1("vor_log1p");
    if (fname == "math.expm1") return mf1("vor_expm1");
    if (fname == "math.erf") return mf1("vor_erf");
    if (fname == "math.gamma") return mf1("vor_tgamma");
    if (fname == "math.lgamma") return mf1("vor_lgamma");
    if (fname == "math.sin") return mf1("vor_sin");
    if (fname == "math.cos") return mf1("vor_cos");
    if (fname == "math.tan") return mf1("vor_tan");
    if (fname == "math.asin") return mf1("vor_asin");
    if (fname == "math.acos") return mf1("vor_acos");
    if (fname == "math.atan") return mf1("vor_atan");
    if (fname == "math.atan2") return mf2("vor_atan2");
    if (fname == "math.sinh") return mf1("vor_sinh");
    if (fname == "math.cosh") return mf1("vor_cosh");
    if (fname == "math.tanh") return mf1("vor_tanh");
    if (fname == "math.asinh") return mf1("vor_asinh");
    if (fname == "math.acosh") return mf1("vor_acosh");
    if (fname == "math.atanh") return mf1("vor_atanh");
    if (fname == "math.hypot") return mf2("vor_hypot");
    if (fname == "math.radians") return mf1("vor_radians");
    if (fname == "math.degrees") return mf1("vor_degrees");
    if (fname == "math.copysign") return mf2("vor_copysign");
    if (fname == "math.remainder") return mf2("vor_remainder");
    if (fname == "math.floor") return mi1("vor_floor");
    if (fname == "math.ceil") return mi1("vor_ceil");
    if (fname == "math.trunc") return mi1("vor_trunc");
    if (fname == "math.fmod") return mf2("vor_fmod");
    if (fname == "math.fmin") return mf2("vor_fmin");
    if (fname == "math.fmax") return mf2("vor_fmax");
    if (fname == "math.round") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_roundn", VType::Float, {VType::Float, VType::Int});
        llvm::Value* nd = c->args.size() >= 2
                              ? to_i64(gen_expr(c->args[1].get()))
                              : B->getInt64(0);
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_fp(a0), nd})};
    }
    if (fname == "math.gcd") {
        llvm::Value* fn =
            decl_vor("vor_gcd", VType::Int, {VType::Int, VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn),
                              {to_i64(gen_expr(c->args[0].get())),
                               to_i64(gen_expr(c->args[1].get()))})};
    }
    if (fname == "math.ipow") {
        llvm::Value* fn =
            decl_vor("vor_ipow", VType::Int, {VType::Int, VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn),
                              {to_i64(gen_expr(c->args[0].get())),
                               to_i64(gen_expr(c->args[1].get()))})};
    }
    if (fname == "math.comb" || fname == "math.perm") {
        const char* rf = fname == "math.comb" ? "vor_comb" : "vor_perm";
        llvm::Value* fn = decl_vor(rf, VType::Int, {VType::Int, VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn),
                              {to_i64(gen_expr(c->args[0].get())),
                               to_i64(gen_expr(c->args[1].get()))})};
    }
    if (fname == "math.factorial") {
        llvm::Value* fn = decl_vor("vor_factorial", VType::Int, {VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn),
                              {to_i64(gen_expr(c->args[0].get()))})};
    }
    if (fname == "math.isqrt") {
        llvm::Value* fn = decl_vor("vor_isqrt", VType::Int, {VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn),
                              {to_i64(gen_expr(c->args[0].get()))})};
    }
    if (fname == "math.lcm") {
        llvm::Value* fn =
            decl_vor("vor_lcm", VType::Int, {VType::Int, VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn),
                              {to_i64(gen_expr(c->args[0].get())),
                               to_i64(gen_expr(c->args[1].get()))})};
    }
    if (fname == "math.isinf" || fname == "math.isnan" ||
        fname == "math.isfinite") {
        const char* rf = fname == "math.isinf"   ? "vor_isinf"
                         : fname == "math.isnan" ? "vor_isnan"
                                                 : "vor_isfinite";
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor(rf, VType::Int, {VType::Float});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_fp(a0)})};
    }
    if (fname == "math.isclose") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* rt = c->args.size() >= 3
                              ? to_fp(gen_expr(c->args[2].get()))
                              : llvm::ConstantFP::get(B->getDoubleTy(), 1e-9);
        llvm::Value* at = c->args.size() >= 4
                              ? to_fp(gen_expr(c->args[3].get()))
                              : llvm::ConstantFP::get(B->getDoubleTy(), 0.0);
        llvm::Value* fn =
            decl_vor("vor_isclose", VType::Int,
                     {VType::Float, VType::Float, VType::Float, VType::Float});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {to_fp(a0), to_fp(a1), rt, at})};
    }
    // abs：按实参类型选择 int/float 路径
    if (fname == "math.abs") {
        LVal a0 = gen_expr(c->args[0].get());
        if (a0.type == VType::Float) {
            llvm::Value* fn =
                decl_vor("vor_fabs", VType::Float, {VType::Float});
            return {VType::Float,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
        }
        llvm::Value* fn = decl_vor("vor_iabs", VType::Int, {VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_i64(a0)})};
    }
    // min/max：任一是 float 则取浮点，否则整数
    if (fname == "math.min" || fname == "math.max") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        const bool f = (a0.type == VType::Float || a1.type == VType::Float);
        if (f) {
            const char* rf = fname == "math.min" ? "vor_fmin" : "vor_fmax";
            llvm::Value* fn =
                decl_vor(rf, VType::Float, {VType::Float, VType::Float});
            return {VType::Float, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                                {to_fp(a0), to_fp(a1)})};
        }
        const char* rf = fname == "math.min" ? "vor_imin" : "vor_imax";
        llvm::Value* fn = decl_vor(rf, VType::Int, {VType::Int, VType::Int});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {to_i64(a0), to_i64(a1)})};
    }
    if (fname == "math.fabs") {  // 与内置一致
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_fabs", VType::Float, {VType::Float});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_fp(a0)})};
    }

    // type(x)：返回类型名字符串（编译期常量；元组为 auto_generated_class(...)）
    if (fname == "type") {
        if (c->args.empty())
            throw std::runtime_error("type() expects one argument");
        std::string desc = type_desc_of_expr(c->args[0].get());
        gen_expr(c->args[0].get());  // 仍然求值实参，保留副作用/报错行为
        llvm::Value* fn =
            decl_vor("vor_str_from_cstr", VType::Str, {VType::Str});
        llvm::Value* g = B->CreateGlobalString(desc, "tyname");
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {g})};
    }

    // len(String) / len(List) / len(Dict)：转发运行时长度
    if (fname == "isinstance") {
        if (c->args.size() != 2)
            throw std::runtime_error("isinstance expects two arguments");
        LVal v = gen_expr(c->args[0].get());
        if (c->args[1]->kind != ExprKind::Literal ||
            static_cast<const LiteralExpr*>(c->args[1].get())->lit_kind !=
                LiteralExpr::LitKind::String)
            throw std::runtime_error(
                "isinstance: second argument must be a type name string");
        const std::string& wanted =
            static_cast<const LiteralExpr*>(c->args[1].get())->str_val;
        bool answer = false;
        if (v.type == VType::Object) {
            std::string cls = v.obj_class;
            while (!cls.empty()) {
                if (cls == wanted) {
                    answer = true;
                    break;
                }
                const ClassInfo* ci = find_class(cls);
                cls = ci ? ci->parent : std::string();
            }
        } else {
            answer = vtype_desc(v.type) == wanted;
        }
        return {VType::Bool, B->getInt1(answer)};
    }
    if (fname == "format") {
        if (c->args.empty() || c->args.size() > 2)
            throw std::runtime_error("format expects 1 or 2 arguments");
        LVal v = gen_expr(c->args[0].get());
        llvm::Value* spec =
            c->args.size() >= 2
                ? to_vstr(gen_expr(c->args[1].get()))
                : llvm::ConstantPointerNull::get(B->getPtrTy());
        const char* rf = "vor_format_str";
        VType rt = VType::Str;
        llvm::Value* arg = v.val;
        VType arg_type = VType::Str;
        if (v.type == VType::Float) {
            rf = "vor_format_f64";
            arg = to_fp(v);
            arg_type = VType::Float;
        } else if (v.type == VType::UInt) {
            rf = "vor_format_u64";
            arg = v.val;
            arg_type = VType::UInt;
        } else if (v.type == VType::Int || v.type == VType::Bool ||
                   v.type == VType::Char || v.type == VType::Unichar) {
            rf = "vor_format_i64";
            arg = to_i64(v);
            arg_type = VType::Int;
        } else if (v.type == VType::None || v.type == VType::Void) {
            arg = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_from_cstr", VType::Str, {VType::Str})),
                {B->CreateGlobalString("None", "format_none")});
        } else if (v.type != VType::Str) {
            // Containers and composites have no numeric format support;
            // format(x) with an empty spec is defined as str(x).
            if (c->args.size() >= 2)
                throw std::runtime_error(
                    "format of this value type with a format spec is not "
                    "supported by vtcc yet");
            return {VType::Str, to_vstr(v)};
        }
        llvm::Value* fn =
            decl_vor(rf, rt, {arg_type, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {arg, spec})};
    }
    if (fname == "zip") {
        if (c->args.empty())
            throw std::runtime_error("zip expects at least one iterable");
        size_t n = c->args.size();
        llvm::ArrayType* arrTy = llvm::ArrayType::get(B->getPtrTy(), n);
        llvm::AllocaInst* cols = B->CreateAlloca(arrTy, nullptr, "zip.cols");
        std::vector<VType> field_types;
        for (size_t i = 0; i < n; ++i) {
            LVal col = gen_expr(c->args[i].get());
            if (col.type != VType::List && col.type != VType::StrList)
                throw std::runtime_error("zip arguments must be lists");
            VType et = col.type == VType::StrList ? VType::Str : col.elem_type;
            field_types.push_back(et == VType::Void ? VType::Int : et);
            llvm::Value* slot = B->CreateInBoundsGEP(
                arrTy, cols,
                {B->getInt64(0), B->getInt64((unsigned long long)i)});
            B->CreateStore(col.val, slot);
        }
        llvm::Value* r = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_zip_lists", VType::List,
                {VType::Str, VType::Int})),
            {cols, B->getInt64((unsigned long long)n)});
        LVal out{VType::List, r};
        out.elem_type = VType::Tuple;
        out.elem_params = field_types;
        return out;
    }
    if (fname == "enumerate") {
        if (c->args.empty() || c->args.size() > 2)
            throw std::runtime_error("enumerate expects 1 or 2 arguments");
        LVal cont = gen_expr(c->args[0].get());
        llvm::Value* start =
            c->args.size() >= 2 ? to_i64(gen_expr(c->args[1].get()))
                                : B->getInt64(0);
        if (cont.type != VType::List && cont.type != VType::StrList)
            throw std::runtime_error("enumerate expects a list");
        llvm::Value* len = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_list_len", VType::Int, {VType::List})),
            {cont.val});
        llvm::Function* F = cur_bb()->getParent();
        llvm::AllocaInst* i = make_alloca(VType::Int, F, "enum.i");
        llvm::AllocaInst* out_slot = make_alloca(VType::List, F, "enum.out");
        llvm::Value* new_list = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_list_new", VType::List, {})), {});
        B->CreateStore(new_list, out_slot);
        B->CreateStore(B->getInt64(0), i);
        llvm::BasicBlock* cond =
            llvm::BasicBlock::Create(B->getContext(), "enum.cond", F);
        llvm::BasicBlock* body =
            llvm::BasicBlock::Create(B->getContext(), "enum.body", F);
        llvm::BasicBlock* end =
            llvm::BasicBlock::Create(B->getContext(), "enum.end", F);
        B->CreateBr(cond);
        B->SetInsertPoint(cond);
        llvm::Value* iv = B->CreateLoad(B->getInt64Ty(), i);
        B->CreateCondBr(B->CreateICmpSLT(iv, len), body, end);
        B->SetInsertPoint(body);
        llvm::Value* list = B->CreateLoad(B->getPtrTy(), out_slot);
        llvm::Value* elem = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_list_get", VType::Int, {VType::List, VType::Int})),
            {cont.val, iv});
        llvm::Value* idx = B->CreateAdd(start, iv);
        llvm::Value* pair = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_pair_new", VType::Pair, {VType::Int, VType::Int})),
            {idx, elem});
        llvm::Value* boxed =
            B->CreatePtrToInt(pair, B->getInt64Ty(), "enum.pair");
        B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_list_push", VType::Void, {VType::List, VType::Int})),
            {list, boxed});
        B->CreateStore(B->CreateAdd(iv, B->getInt64(1)), i);
        B->CreateBr(cond);
        B->SetInsertPoint(end);
        LVal out{VType::List, B->CreateLoad(B->getPtrTy(), out_slot)};
        out.elem_type = VType::Pair;
        VType value_type = cont.type == VType::StrList ? VType::Str
                                                        : cont.elem_type;
        if (value_type == VType::Void) value_type = VType::Int;
        out.elem_params = {VType::Int, value_type};
        return out;
    }
    if (fname == "input") {
        if (c->args.size() > 1)
            throw std::runtime_error("input expects at most one argument");
        llvm::Value* prompt =
            c->args.empty()
                ? llvm::ConstantPointerNull::get(B->getPtrTy())
                : to_vstr(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_input", VType::Str, {VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {prompt})};
    }
    if (fname == "range") {
        if (c->args.size() < 2 || c->args.size() > 3)
            throw std::runtime_error("range expects 2 or 3 arguments");
        llvm::Value* start = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* end = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* step = c->args.size() >= 3
                                ? to_i64(gen_expr(c->args[2].get()))
                                : B->getInt64(1);
        llvm::Value* fn = decl_vor(
            "vor_range_i64", VType::List,
            {VType::Int, VType::Int, VType::Int});
        llvm::Value* r = B->CreateCall(
            llvm::cast<llvm::Function>(fn), {start, end, step}, "range");
        LVal out{VType::List, r};
        out.elem_type = VType::Int;
        return out;
    }
    if (fname == "len") {
        LVal v = gen_expr(c->args[0].get());
        if (v.type == VType::Bin) {
            llvm::Value* fn =
                decl_vor("vor_bin_len", VType::Int, {VType::Bin});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
        if (v.type == VType::Str) {
            llvm::Value* fn = decl_vor("vor_str_len", VType::Int, {VType::Str});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
        if (v.type == VType::List || v.type == VType::StrList ||
            v.type == VType::Stack || v.type == VType::Queue) {
            llvm::Value* fn =
                decl_vor("vor_list_len", VType::Int, {VType::List});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
        if (v.type == VType::Set || v.type == VType::UndSet) {
            llvm::Value* fn =
                decl_vor("vor_set_len", VType::Int, {VType::List});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
        if (v.type == VType::Dict) {
            llvm::Value* fn =
                decl_vor("vor_dict_len", VType::Int, {VType::Dict});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
        if (v.type == VType::Tuple) {
            llvm::Value* fn =
                decl_vor("vor_tuple_len", VType::Int, {VType::Tuple});
            return {VType::UInt,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
    }
    // sum(List)/prod(List)：数值列表求和/求积
    if (fname == "sum" || fname == "prod") {
        LVal v = gen_expr(c->args[0].get());
        if (v.type == VType::List) {
            const char* rf = fname == "sum" ? "vor_list_sum" : "vor_list_prod";
            llvm::Value* fn = decl_vor(rf, VType::Int, {VType::List});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
    }

    if (fname == "time.time") {
        llvm::Value* fn = decl_vor("vor_time_now", VType::Float, {});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "time.sleep") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_sleep", VType::Void, {VType::Float});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {to_fp(a0)});
        return nothing();
    }
    if (fname == "time.counter") {
        llvm::Value* fn = decl_vor("vor_counter", VType::Float, {});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "time.reset_counter") {
        llvm::Value* fn = decl_vor("vor_counter_reset", VType::Void, {});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {});
        return nothing();
    }
    if (fname == "time.process_time") {
        llvm::Value* fn = decl_vor("vor_process_time", VType::Float, {});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }

    if (fname == "random.seed") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_rng_seed", VType::Void, {VType::Int});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {to_i64(a0)});
        return nothing();
    }
    if (fname == "random.random") {
        llvm::Value* fn = decl_vor("vor_rng_random", VType::Float, {});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "random.uniform") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* fn = decl_vor("vor_rng_uniform", VType::Float,
                                   {VType::Float, VType::Float});
        return {VType::Float, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                            {to_fp(a0), to_fp(a1)})};
    }
    if (fname == "random.randint") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* fn =
            decl_vor("vor_rng_randint", VType::Int, {VType::Int, VType::Int});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {to_i64(a0), to_i64(a1)})};
    }
    if (fname == "random.getrandbits") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_rng_getrandbits", VType::Int, {VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_i64(a0)})};
    }
    if (fname == "random.randrange") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* step = c->args.size() >= 3
                                ? to_i64(gen_expr(c->args[2].get()))
                                : B->getInt64(1);
        llvm::Value* fn = decl_vor("vor_rng_randrange", VType::Int,
                                   {VType::Int, VType::Int, VType::Int});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {to_i64(a0), to_i64(a1), step})};
    }
    if (fname == "random.gauss" || fname == "random.normalvariate") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* fn = decl_vor("vor_rng_gauss", VType::Float,
                                   {VType::Float, VType::Float});
        return {VType::Float, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                            {to_fp(a0), to_fp(a1)})};
    }
    if (fname == "random.expovariate") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_rng_expovariate", VType::Float, {VType::Float});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_fp(a0)})};
    }
    if (fname == "random.triangular") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* mode =
            c->args.size() >= 3
                ? to_fp(gen_expr(c->args[2].get()))
                : B->CreateFMul(B->CreateFAdd(to_fp(a0), to_fp(a1)),
                                llvm::ConstantFP::get(B->getDoubleTy(), 0.5),
                                "mid");
        llvm::Value* fn = decl_vor("vor_rng_triangular", VType::Float,
                                   {VType::Float, VType::Float, VType::Float});
        return {VType::Float, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                            {to_fp(a0), to_fp(a1), mode})};
    }
    if (fname == "random.getstate") {
        llvm::Value* fn = decl_vor("vor_rng_getstate", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "random.setstate") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_rng_setstate", VType::Void, {VType::Str});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val});
        return nothing();
    }

    // log 发射：可标量/str 参数，空格拼接
    auto val_to_str = [&](LVal v) -> llvm::Value* {
        if (v.type == VType::Str || v.type == VType::Json) return v.val;
        if (v.type == VType::Int) {
            llvm::Value* fn =
                decl_vor("vor_i64_to_str", VType::Str, {VType::Int});
            return B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val});
        }
        if (v.type == VType::Float) {
            llvm::Value* fn =
                decl_vor("vor_double_to_str", VType::Str, {VType::Float});
            return B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val});
        }
        if (v.type == VType::Bool) {
            llvm::Value* tstr = B->CreateGlobalString("true", "bstr");
            llvm::Value* fstr = B->CreateGlobalString("false", "bstr");
            llvm::Value* sel = B->CreateSelect(v.val, tstr, fstr);
            llvm::Value* fn =
                decl_vor("vor_str_from_cstr", VType::Str, {VType::Str});
            return B->CreateCall(llvm::cast<llvm::Function>(fn), {sel});
        }
        return B->CreateCall(
            llvm::cast<llvm::Function>(
                decl_vor("vor_str_from_cstr", VType::Str, {VType::Str})),
            {B->CreateGlobalString("", "estr")});
    };
    auto join_log = [&](std::vector<llvm::Value*>& parts) -> llvm::Value* {
        llvm::Value* acc = parts[0];
        for (size_t i = 1; i < parts.size(); ++i) {
            llvm::Value* sp = B->CreateCall(
                llvm::cast<llvm::Function>(
                    decl_vor("vor_str_from_cstr", VType::Str, {VType::Str})),
                {B->CreateGlobalString(" ", "sp")});
            llvm::Value* t1 = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_concat", VType::Str, {VType::Str, VType::Str})),
                {acc, sp});
            llvm::Value* t2 = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_concat", VType::Str, {VType::Str, VType::Str})),
                {t1, parts[i]});
            acc = t2;
        }
        return acc;
    };
    static const int LOG_LEVELS[5] = {10, 20, 30, 40, 50};
    const char* log_emit_names[5] = {"log.debug", "log.info", "log.warn",
                                     "log.error", "log.fatal"};
    for (int li = 0; li < 5; ++li) {
        if (fname == log_emit_names[li]) {
            std::vector<llvm::Value*> parts;
            for (auto& a : c->args)
                parts.push_back(val_to_str(gen_expr(a.get())));
            llvm::Value* msg = join_log(parts);
            llvm::Value* fn =
                decl_vor("vor_log_emit", VType::Void, {VType::Int, VType::Str});
            B->CreateCall(llvm::cast<llvm::Function>(fn),
                          {B->getInt64(LOG_LEVELS[li]), msg});
            return nothing();
        }
    }
    if (fname == "log.level") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_log_level", VType::Void, {VType::Str});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {val_to_str(a0)});
        return nothing();
    }
    if (fname == "log.get_level") {
        llvm::Value* fn = decl_vor("vor_log_get_level", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "log.format") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_log_format", VType::Void, {VType::Str});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {val_to_str(a0)});
        return nothing();
    }
    if (fname == "log.file") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_log_file", VType::Void, {VType::Str});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {val_to_str(a0)});
        return nothing();
    }
    if (fname == "log.console") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_log_console", VType::Void, {VType::Int});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {to_i64(a0)});
        return nothing();
    }

    // ----
    // 扩展模块转发：file.（读/写/追加/存在/删除/改名/大小/目录判断/建目录）
    // ---- 字符串参数统一取 cstr/as_cstr；返回 str / bool / int / strlist。
    if (fname == "file.readlines") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_file_readlines", VType::StrList, {VType::Str});
        return {VType::StrList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.listdir") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_file_listdir", VType::StrList, {VType::Str});
        return {VType::StrList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.read") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_read", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.write" || fname == "file.append") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        LVal v = gen_expr(c->args[1].get());
        llvm::Value* fn = decl_vor(
            fname == "file.write" ? "vor_file_write" : "vor_file_append",
            VType::Void, {VType::Str, VType::Str});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {p, val_to_str(v)});
        return nothing();
    }
    if (fname == "file.exists") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_exists", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.remove") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_remove", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.rename") {
        llvm::Value* p0 = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* p1 = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_file_rename", VType::Int, {VType::Str, VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p0, p1})};
    }
    if (fname == "file.size") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_size", VType::Int, {VType::Str});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.isdir") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_isdir", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.isfile") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_isfile", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.mkdir") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_mkdir", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "file.rmdir") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_file_rmdir", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }

    // ---- 扩展模块转发：zip.（add / extract / count / has） ----
    if (fname == "zip.add") {
        llvm::Value* zp = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* nm = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* dt = val_to_str(gen_expr(c->args[2].get()));
        llvm::Value* fn = decl_vor("vor_zip_add", VType::Void,
                                   {VType::Str, VType::Str, VType::Str});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {zp, nm, dt});
        return nothing();
    }
    if (fname == "zip.extract") {
        llvm::Value* zp = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* nm = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_zip_extract", VType::Str, {VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {zp, nm})};
    }
    if (fname == "zip.count") {
        llvm::Value* zp = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_zip_count", VType::Int, {VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {zp})};
    }
    if (fname == "zip.names") {
        llvm::Value* zp = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_zip_names", VType::StrList, {VType::Str});
        return {VType::StrList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {zp})};
    }
    if (fname == "zip.has") {
        llvm::Value* zp = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* nm = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_zip_has", VType::Int, {VType::Str, VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {zp, nm})};
    }

    // ---- 扩展模块转发：xml.（escape / unescape / parse_text） ----
    if (fname == "xml.escape") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_xml_escape", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "xml.unescape") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_xml_unescape", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "xml.parse_text") {
        llvm::Value* x = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* t = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor("vor_xml_parse_text", VType::Str,
                                   {VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {x, t})};
    }

    // ---- 扩展模块转发：html.（escape / unescape / strip_tags） ----
    if (fname == "html.escape") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_html_escape", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "html.unescape") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_html_unescape", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "html.strip_tags") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_html_strip_tags", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }

    // ---- 扩展模块转发：sql.（open / close / execute / table_exists） ----
    // db 句柄为不透明 void*（VType::Str=ptr 槽）传递。
    if (fname == "sql.open") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_sql_open", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "sql.close") {
        llvm::Value* h = gen_expr(c->args[0].get()).val;
        llvm::Value* fn = decl_vor("vor_sql_close", VType::Void, {VType::Str});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {h});
        return nothing();
    }
    if (fname == "sql.execute") {
        llvm::Value* h = gen_expr(c->args[0].get()).val;
        llvm::Value* s = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_sql_execute", VType::Int, {VType::Str, VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {h, s})};
    }
    if (fname == "sql.table_exists") {
        llvm::Value* h = gen_expr(c->args[0].get()).val;
        llvm::Value* n = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor("vor_sql_table_exists", VType::Int,
                                   {VType::Str, VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {h, n})};
    }
    if (fname == "sql.query_one") {
        llvm::Value* h = gen_expr(c->args[0].get()).val;
        llvm::Value* s = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_sql_query_one", VType::Str, {VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {h, s})};
    }
    if (fname == "sql.query") {
        llvm::Value* h = gen_expr(c->args[0].get()).val;
        llvm::Value* s = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor("vor_sql_query", VType::StrListList,
                                   {VType::Str, VType::Str});
        return {VType::StrListList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {h, s})};
    }

    // ----
    // 扩展模块转发：os.（getenv/setenv/cwd/pid/platform/home/tempdir/path_join）
    // ----
    if (fname == "os.getenv") {
        llvm::Value* n = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_os_getenv", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {n})};
    }
    if (fname == "os.hasenv") {
        llvm::Value* n = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_os_hasenv", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {n})};
    }
    if (fname == "os.setenv") {
        llvm::Value* n = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* v = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_os_setenv", VType::Int, {VType::Str, VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {n, v})};
    }
    if (fname == "os.unsetenv") {
        llvm::Value* n = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_os_unsetenv", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {n})};
    }
    if (fname == "os.cwd") {
        llvm::Value* fn = decl_vor("vor_os_cwd", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "os.chdir") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_os_chdir", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }
    if (fname == "os.pid") {
        llvm::Value* fn = decl_vor("vor_os_pid", VType::Int, {});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "os.platform") {
        llvm::Value* fn = decl_vor("vor_os_platform", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "os.home") {
        llvm::Value* fn = decl_vor("vor_os_home", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "os.tempdir") {
        llvm::Value* fn = decl_vor("vor_os_tempdir", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "os.path_join") {
        llvm::Value* a = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* b = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_os_path_join", VType::Str, {VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a, b})};
    }
    if (fname == "os.basename" || fname == "os.dirname" ||
        fname == "os.extname") {
        const char* rf = fname == "os.basename"  ? "vor_os_basename"
                         : fname == "os.dirname" ? "vor_os_dirname"
                                                 : "vor_os_extname";
        llvm::Value* a = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor(rf, VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {a})};
    }
    if (fname == "os.argc") {
        llvm::Value* fn = decl_vor("vor_os_argc", VType::Int, {});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "os.arg") {
        llvm::Value* i = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_os_arg", VType::Str, {VType::Int});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {i})};
    }
    if (fname == "os.listdir") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_os_listdir", VType::StrList, {VType::Str});
        return {VType::StrList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p})};
    }

    // ----
    // 扩展模块转发：regex.（valid/match/search/find/find_all/replace/count/escape）
    // ----
    if (fname == "regex.escape") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_regex_escape", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "regex.split") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* s = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor("vor_regex_split", VType::StrList,
                                   {VType::Str, VType::Str});
        return {VType::StrList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p, s})};
    }
    if (fname == "regex.valid" || fname == "regex.match" ||
        fname == "regex.search") {
        const char* rf = fname == "regex.valid"   ? "vor_regex_valid"
                         : fname == "regex.match" ? "vor_regex_match"
                                                  : "vor_regex_search";
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* s = fname == "regex.valid"
                             ? nullptr
                             : val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor(rf, VType::Int,
                     fname == "regex.valid"
                         ? std::vector<VType>{VType::Str}
                         : std::vector<VType>{VType::Str, VType::Str});
        llvm::Value* r =
            fname == "regex.valid"
                ? B->CreateCall(llvm::cast<llvm::Function>(fn), {p})
                : B->CreateCall(llvm::cast<llvm::Function>(fn), {p, s});
        return {VType::Bool, r};
    }
    if (fname == "regex.find" || fname == "regex.find_all") {
        const char* rf =
            fname == "regex.find" ? "vor_regex_find" : "vor_regex_find_all";
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* s = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor(rf, VType::Str, {VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p, s})};
    }
    if (fname == "regex.replace") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* s = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* r = val_to_str(gen_expr(c->args[2].get()));
        llvm::Value* fn = decl_vor("vor_regex_replace", VType::Str,
                                   {VType::Str, VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p, s, r})};
    }
    if (fname == "regex.count") {
        llvm::Value* p = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* s = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_regex_count", VType::Int, {VType::Str, VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {p, s})};
    }

    // ----
    // 扩展模块转发：json.（valid/parse_str/parse_int/parse_float/parse_bool/stringify_*）
    // ----
    if (fname == "json.valid") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_json_valid", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "json.parse") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_parse", VType::Json, {VType::Str});
        return {VType::Json,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "json.parse_array") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_parse_array", VType::StrList, {VType::Str});
        return {VType::StrList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "json.get") {
        LVal srcv = gen_expr(c->args[0].get());
        llvm::Value* s = srcv.type == VType::Json
                             ? srcv.val
                             : val_to_str(srcv);
        llvm::Value* k = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor(srcv.type == VType::Json
                                       ? "vor_json_get_path"
                                       : "vor_json_get",
                                   VType::Str, {VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s, k})};
    }
    if (fname == "json.parse_str") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_parse_str", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "json.parse_int") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_parse_int", VType::Int, {VType::Str});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "json.parse_float") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_parse_float", VType::Float, {VType::Str});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "json.parse_bool") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_parse_bool", VType::Int, {VType::Str});
        return {VType::Bool,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "json.stringify_str") {
        llvm::Value* v = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_stringify_str", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {v})};
    }
    if (fname == "json.stringify_int") {
        llvm::Value* v = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_stringify_int", VType::Str, {VType::Int});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {v})};
    }
    if (fname == "json.stringify_float") {
        llvm::Value* v = to_fp(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_stringify_float", VType::Str, {VType::Float});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {v})};
    }
    if (fname == "json.stringify_bool") {
        llvm::Value* v = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_json_stringify_bool", VType::Str, {VType::Int});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {v})};
    }
    if (fname == "json.stringify") {
        // Static dispatch mirrors the interpreter's runtime type detection.
        LVal v = gen_expr(c->args[0].get());
        if (v.type == VType::Json) {
            // A parsed JSON value already is its own JSON representation.
            return {VType::Str, v.val};
        }
        if (v.type == VType::List || v.type == VType::StrList) {
            if (!v.elem_arg_types.empty()) {
                // Emit a constant kind table: 0=int, 1=str, 2=float,
                // 3=null, 4=bool.
                std::vector<llvm::Constant*> kinds;
                for (VType et : v.elem_arg_types) {
                    unsigned code = 0;
                    if (et == VType::Str)
                        code = 1;
                    else if (et == VType::Float)
                        code = 2;
                    else if (et == VType::None || et == VType::Void)
                        code = 3;
                    else if (et == VType::Bool)
                        code = 4;
                    kinds.push_back(B->getInt8(code));
                }
                llvm::ArrayType* at =
                    llvm::ArrayType::get(B->getInt8Ty(), kinds.size());
                auto* gv = new llvm::GlobalVariable(
                    *mod_, at, true, llvm::GlobalValue::PrivateLinkage,
                    llvm::ConstantArray::get(at, kinds), "json.kinds");
                llvm::Value* ptr = B->CreatePointerCast(gv, B->getPtrTy());
                llvm::Value* fn = decl_vor(
                    "vor_json_stringify_list_typed", VType::Str,
                    {VType::List, VType::Str, VType::Int});
                return {VType::Str,
                        B->CreateCall(llvm::cast<llvm::Function>(fn),
                                      {v.val, ptr,
                                       B->getInt64((long long)kinds.size())})};
            }
            llvm::Value* fn = decl_vor("vor_json_stringify_list", VType::Str,
                                       {VType::List});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
        if (v.type == VType::Dict) {
            llvm::Value* fn = decl_vor("vor_json_stringify_dict", VType::Str,
                                       {VType::Dict});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val})};
        }
        if (c->args[0]->kind == ExprKind::Literal &&
            static_cast<const LiteralExpr*>(c->args[0].get())->lit_kind ==
                LiteralExpr::LitKind::None) {
            return {VType::Str, B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_from_cstr", VType::Str, {VType::Str})),
                {B->CreateGlobalString("null", "json_null")})};
        }
        const char* runtimeFn = "vor_json_stringify_str";
        std::vector<VType> paramTypes{VType::Str};
        llvm::Value* arg = to_vstr(v);
        if (v.type == VType::Int) {
            runtimeFn = "vor_json_stringify_int";
            paramTypes = {VType::Int};
            arg = v.val;
        } else if (v.type == VType::Float) {
            runtimeFn = "vor_json_stringify_float";
            paramTypes = {VType::Float};
            arg = to_fp(v);
        } else if (v.type == VType::Bool) {
            runtimeFn = "vor_json_stringify_bool";
            paramTypes = {VType::Int};
            arg = to_i64(v);
        }
        llvm::Value* fn = decl_vor(runtimeFn, VType::Str, paramTypes);
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {arg})};
    }

    // ---- 扩展模块转发：base64.（encode / decode） ----
    if (fname == "base64.encode") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_base64_encode", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "base64.decode") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_base64_decode", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }

    // ----
    // 扩展模块转发：datetime.（ymd/to_iso/from_iso/today/add_days/days_between）
    // ----
    if (fname == "datetime.ymd") {
        llvm::Value* y = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* mo = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* d = to_i64(gen_expr(c->args[2].get()));
        llvm::Value* fn = decl_vor("vor_datetime_ymd", VType::Str,
                                   {VType::Int, VType::Int, VType::Int});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {y, mo, d})};
    }
    if (fname == "datetime.to_iso") {
        llvm::Value* e = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_datetime_to_iso", VType::Str, {VType::Int});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {e})};
    }
    if (fname == "datetime.from_iso") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_datetime_from_iso", VType::Int, {VType::Str});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "datetime.today") {
        llvm::Value* fn = decl_vor("vor_datetime_today", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "datetime.add_days") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* n = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor("vor_datetime_add_days", VType::Str,
                                   {VType::Str, VType::Int});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s, n})};
    }
    if (fname == "datetime.days_between") {
        llvm::Value* a = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* b = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor("vor_datetime_days_between", VType::Int,
                                   {VType::Str, VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a, b})};
    }

    // 把任意 LVal 字符串化为 VStr*
    auto toStre = [&](LVal v) -> llvm::Value* {
        if (v.type == VType::Str) return v.val;
        if (v.type == VType::Float) {
            llvm::Value* f =
                decl_vor("vor_double_to_str", VType::Str, {VType::Float});
            return B->CreateCall(llvm::cast<llvm::Function>(f), {v.val});
        }
        if (v.type == VType::Bool) {
            llvm::Value* f =
                decl_vor("vor_bool_to_str", VType::Str, {VType::Int});
            return B->CreateCall(llvm::cast<llvm::Function>(f), {to_i64(v)});
        }
        llvm::Value* f = decl_vor("vor_i64_to_str", VType::Str, {VType::Int});
        return B->CreateCall(llvm::cast<llvm::Function>(f), {to_i64(v)});
    };

    // ---- 扩展模块转发：csv.（quote/count_fields/field_at/to_line） ----
    // sep：VStr*（可为空）→ 运行时取首字节，空则默认逗号
    llvm::PointerType* csSepPtr =
        llvm::cast<llvm::PointerType>(llvm_type(VType::Str));
    auto csSepOrNull = [&](size_t pos) -> llvm::Value* {
        if (c->args.size() > pos)
            return val_to_str(gen_expr(c->args[pos].get()));
        return llvm::ConstantPointerNull::get(csSepPtr);
    };
    if (fname == "csv.quote") {
        llvm::Value* fv = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_csv_quote", VType::Str, {VType::Str, VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {fv, csSepOrNull(1)})};
    }
    if (fname == "csv.count_fields") {
        llvm::Value* ln = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_csv_count_fields", VType::Int,
                                   {VType::Str, VType::Str});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {ln, csSepOrNull(1)})};
    }
    if (fname == "csv.field_at") {
        llvm::Value* ln = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* idx = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* fn = decl_vor("vor_csv_field_at", VType::Str,
                                   {VType::Str, VType::Int, VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {ln, idx, csSepOrNull(2)})};
    }
    if (fname == "csv.parse_line") {
        llvm::Value* ln = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_csv_parse_line", VType::Str,
                                   {VType::Str, VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {ln, csSepOrNull(1)})};
    }
    if (fname == "csv.row") {
        llvm::Value* ln = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_csv_parse_row", VType::StrList,
                                   {VType::Str, VType::Str});
        return {VType::StrList, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {ln, csSepOrNull(1)})};
    }
    if (fname == "csv.to_line") {
        // vararg：对每个参数 quote 后以逗号连接，结果字符串
        llvm::Function* qf = llvm::cast<llvm::Function>(
            decl_vor("vor_csv_quote", VType::Str, {VType::Str, VType::Str}));
        llvm::Function* cc = llvm::cast<llvm::Function>(
            decl_vor("vor_str_concat", VType::Str, {VType::Str, VType::Str}));
        llvm::Function* cstr = llvm::cast<llvm::Function>(
            decl_vor("vor_str_from_cstr", VType::Str, {VType::Str}));
        llvm::Value* comma =
            B->CreateCall(cstr, {B->CreateGlobalString(",", "csvsep")});
        llvm::Value* res = nullptr;
        bool first = true;
        for (auto& a : c->args) {
            llvm::Value* part =
                B->CreateCall(qf, {toStre(gen_expr(a.get())),
                                   llvm::ConstantPointerNull::get(csSepPtr)});
            if (!first) res = B->CreateCall(cc, {res, comma});
            res = res ? B->CreateCall(cc, {res, part}) : part;
            first = false;
        }
        return {VType::Str, res};
    }
    // ---- 扩展模块转发：hash.（md5/sha1/sha256），输出小写十六进制 str ----
    if (fname == "hash.md5" || fname == "hash.sha1" || fname == "hash.sha256") {
        const char* rf = fname == "hash.md5"    ? "vor_hash_md5"
                         : fname == "hash.sha1" ? "vor_hash_sha1"
                                                : "vor_hash_sha256";
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor(rf, VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }

    // ---- 扩展模块转发：sys.（系统/运行时，纯标量返回） ----
    if (fname == "sys.version") {
        llvm::Value* fn = decl_vor("vor_sys_version", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "sys.platform") {
        llvm::Value* p = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                           "vor_os_platform", VType::Str, {})),
                                       {});
        return {VType::Str, p};
    }
    if (fname == "sys.time_ms") {
        llvm::Value* fn = decl_vor("vor_sys_time_ms", VType::Int, {});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "sys.clock") {
        llvm::Value* fn = decl_vor("vor_sys_clock", VType::Float, {});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "sys.sleep") {
        llvm::Value* fn = decl_vor("vor_sys_sleep", VType::Int, {VType::Int});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn),
                              {to_i64(gen_expr(c->args[0].get()))})};
    }
    if (fname == "sys.exit") {
        llvm::Value* code = c->args.empty()
                                ? B->getInt64(0)
                                : to_i64(gen_expr(c->args[0].get()));
        llvm::Value* fn = decl_vor("vor_sys_exit", VType::Void, {VType::Int});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {code});
        return nothing();
    }

    // ---- 扩展模块转发：str.（字符串工具，纯标量/字符串返回） ----
    {
        auto S1 = [&]() { return val_to_str(gen_expr(c->args[0].get())); };
        auto S2 = [&]() { return val_to_str(gen_expr(c->args[1].get())); };
        auto I1 = [&]() { return to_i64(gen_expr(c->args[1].get())); };
        if (fname == "text.upper") {
            llvm::Value* fn =
                decl_vor("vor_str_upper", VType::Str, {VType::Str});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        }
        if (fname == "text.lower") {
            llvm::Value* fn =
                decl_vor("vor_str_lower", VType::Str, {VType::Str});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        }
        if (fname == "text.title") {
            llvm::Value* fn =
                decl_vor("vor_str_title", VType::Str, {VType::Str});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        }
        if (fname == "text.swapcase") {
            llvm::Value* fn =
                decl_vor("vor_str_swapcase", VType::Str, {VType::Str});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        }
        if (fname == "text.capitalize") {
            llvm::Value* fn =
                decl_vor("vor_str_capitalize", VType::Str, {VType::Str});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        }
        auto TRIM = [&](const char* rf) -> LVal {
            llvm::Value* fn = decl_vor(rf, VType::Str, {VType::Str});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        };
        if (fname == "text.trim") return TRIM("vor_str_trim");
        if (fname == "text.ltrim") return TRIM("vor_str_ltrim");
        if (fname == "text.rtrim") return TRIM("vor_str_rtrim");
        if (fname == "text.strip") return TRIM("vor_str_trim");
        if (fname == "text.lstrip") return TRIM("vor_str_ltrim");
        if (fname == "text.rstrip") return TRIM("vor_str_rtrim");
        if (fname == "text.len") {
            llvm::Value* fn = decl_vor("vor_str_len", VType::Int, {VType::Str});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        }
        auto INT2 = [&](const char* rf) -> LVal {
            llvm::Value* fn =
                decl_vor(rf, VType::Int, {VType::Str, VType::Str});
            return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), S2()})};
        };
        if (fname == "text.contains") return INT2("vor_str_contains");
        if (fname == "text.starts_with") return INT2("vor_str_starts_with");
        if (fname == "text.ends_with") return INT2("vor_str_ends_with");
        if (fname == "text.startswith") return INT2("vor_str_starts_with");
        if (fname == "text.endswith") return INT2("vor_str_ends_with");
        if (fname == "text.removeprefix") {
            llvm::Value* fn = decl_vor("vor_str_removeprefix", VType::Str,
                                       {VType::Str, VType::Str});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), S2()})};
        }
        if (fname == "text.removesuffix") {
            llvm::Value* fn = decl_vor("vor_str_removesuffix", VType::Str,
                                       {VType::Str, VType::Str});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), S2()})};
        }
        if (fname == "text.find") return INT2("vor_str_find");
        if (fname == "text.rfind") return INT2("vor_str_rfind");
        if (fname == "text.count") return INT2("vor_str_count");
        auto PRED = [&](const char* rf) -> LVal {
            llvm::Value* fn = decl_vor(rf, VType::Int, {VType::Str});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        };
        if (fname == "text.isalpha") return PRED("vor_str_isalpha");
        if (fname == "text.isdigit") return PRED("vor_str_isdigit");
        if (fname == "text.isalnum") return PRED("vor_str_isalnum");
        if (fname == "text.isspace") return PRED("vor_str_isspace");
        if (fname == "text.isupper") return PRED("vor_str_isupper");
        if (fname == "text.islower") return PRED("vor_str_islower");
        if (fname == "text.replace") {
            llvm::Value* b = val_to_str(gen_expr(c->args[2].get()));
            llvm::Value* fn = decl_vor("vor_str_replace", VType::Str,
                                       {VType::Str, VType::Str, VType::Str});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), S2(), b})};
        }
        if (fname == "text.slice") {
            llvm::Value* en = c->args.size() >= 3
                                  ? to_i64(gen_expr(c->args[2].get()))
                                  : B->getInt64(-1);
            llvm::Value* fn = decl_vor("vor_str_slice", VType::Str,
                                       {VType::Str, VType::Int, VType::Int});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), I1(), en})};
        }
        if (fname == "text.char_at") {
            llvm::Value* fn = decl_vor("vor_str_char_at", VType::Int,
                                       {VType::Str, VType::Int});
            return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), I1()})};
        }
        if (fname == "text.ord") {
            llvm::Value* fn = decl_vor("vor_str_ord", VType::Int, {VType::Str});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {S1()})};
        }
        if (fname == "text.chr") {
            llvm::Value* fn = decl_vor("vor_str_chr", VType::Str, {VType::Int});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {to_i64(gen_expr(c->args[0].get()))})};
        }
        if (fname == "text.zfill") {
            llvm::Value* fn =
                decl_vor("vor_str_zfill", VType::Str, {VType::Str, VType::Int});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), I1()})};
        }
        if (fname == "text.ljust" || fname == "text.rjust") {
            const char* rf = fname == "text.ljust" ? "vor_str_pad_right"
                                                   : "vor_str_pad_left";
            llvm::Function* fb = llvm::cast<llvm::Function>(decl_vor(
                "vor_str_first_byte", VType::Int, {VType::Str, VType::Int}));
            llvm::Value* pad;
            if (c->args.size() >= 3)
                pad = B->CreateCall(fb, {val_to_str(gen_expr(c->args[2].get())),
                                         B->getInt64(' ')});
            else
                pad = B->getInt64(' ');
            llvm::Value* fn =
                decl_vor(rf, VType::Str, {VType::Str, VType::Int, VType::Int});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), I1(), pad})};
        }
        if (fname == "text.center") {
            llvm::Function* fb = llvm::cast<llvm::Function>(decl_vor(
                "vor_str_first_byte", VType::Int, {VType::Str, VType::Int}));
            llvm::Value* pad;
            if (c->args.size() >= 3)
                pad = B->CreateCall(fb, {val_to_str(gen_expr(c->args[2].get())),
                                         B->getInt64(' ')});
            else
                pad = B->getInt64(' ');
            llvm::Value* fn = decl_vor("vor_str_center", VType::Str,
                                       {VType::Str, VType::Int, VType::Int});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), I1(), pad})};
        }
        if (fname == "text.repeat") {
            llvm::Value* fn = decl_vor("vor_str_repeat", VType::Str,
                                       {VType::Str, VType::Int});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), I1()})};
        }
        if (fname == "text.pad_left" || fname == "text.pad_right") {
            const char* rf = fname == "text.pad_left" ? "vor_str_pad_left"
                                                      : "vor_str_pad_right";
            llvm::Function* fb = llvm::cast<llvm::Function>(decl_vor(
                "vor_str_first_byte", VType::Int, {VType::Str, VType::Int}));
            llvm::Value* pad;
            if (c->args.size() >= 3)
                pad = B->CreateCall(fb, {val_to_str(gen_expr(c->args[2].get())),
                                         B->getInt64(' ')});
            else
                pad = B->getInt64(' ');
            llvm::Value* fn =
                decl_vor(rf, VType::Str, {VType::Str, VType::Int, VType::Int});
            return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                              {S1(), I1(), pad})};
        }
        if (fname == "text.format") {
            // vararg：把参数指针收集进栈数组，交给 vor_str_format 依次替换 "{}"
            llvm::Value* fmt = S1();
            const size_t n = c->args.size() - 1;
            const size_t arrSize = n > 0 ? n : 1;
            llvm::Type* strPtr = llvm_type(VType::Str);
            llvm::ArrayType* arrTy = llvm::ArrayType::get(strPtr, arrSize);
            llvm::AllocaInst* arr = B->CreateAlloca(arrTy, nullptr, "fmta");
            for (size_t i = 0; i < n; ++i) {
                llvm::Value* arg = val_to_str(gen_expr(c->args[i + 1].get()));
                llvm::Value* idx[2] = {B->getInt64(0),
                                       B->getInt64((unsigned long long)i)};
                llvm::Value* slot =
                    B->CreateInBoundsGEP(arrTy, arr, idx, "fmtslot");
                B->CreateStore(arg, slot);
            }
            llvm::Function* fn = declare_runtime(
                "vor_str_format", strPtr,
                {strPtr, strPtr->getPointerTo(), B->getInt64Ty()});
            llvm::Value* r = B->CreateCall(
                fn, {fmt, arr, B->getInt64((unsigned long long)n)});
            return {VType::Str, r};
        }
        if (fname == "text.split") {
            llvm::Value* fn = decl_vor("vor_str_split", VType::StrList,
                                       {VType::Str, VType::Str});
            return {
                VType::StrList,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {S1(), S2()})};
        }
        if (fname == "text.join") {
            // vararg：arg0 为分隔符，其余作为待拼接部分
            llvm::Value* sep = S1();
            const size_t n = c->args.size() - 1;
            const size_t arrSize = n > 0 ? n : 1;
            llvm::Type* strPtr = llvm_type(VType::Str);
            llvm::ArrayType* arrTy = llvm::ArrayType::get(strPtr, arrSize);
            llvm::AllocaInst* arr = B->CreateAlloca(arrTy, nullptr, "jparts");
            for (size_t i = 0; i < n; ++i) {
                llvm::Value* arg = val_to_str(gen_expr(c->args[i + 1].get()));
                llvm::Value* idx[2] = {B->getInt64(0),
                                       B->getInt64((unsigned long long)i)};
                llvm::Value* slot =
                    B->CreateInBoundsGEP(arrTy, arr, idx, "jslot");
                B->CreateStore(arg, slot);
            }
            llvm::Function* fn = declare_runtime(
                "vor_str_join", strPtr,
                {strPtr, strPtr->getPointerTo(), B->getInt64Ty()});
            llvm::Value* r = B->CreateCall(
                fn, {sep, arr, B->getInt64((unsigned long long)n)});
            return {VType::Str, r};
        }
    }
    // ---- 扩展模块转发：net.（url_encode/decode + http_get/post） ----
    if (fname == "net.url_encode") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_net_url_encode", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "net.url_decode") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_net_url_decode", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "net.http_get") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* fn =
            decl_vor("vor_net_http_get", VType::Str, {VType::Str});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {s})};
    }
    if (fname == "net.http_post") {
        llvm::Value* s = val_to_str(gen_expr(c->args[0].get()));
        llvm::Value* b = val_to_str(gen_expr(c->args[1].get()));
        llvm::Value* fn =
            decl_vor("vor_net_http_post", VType::Str, {VType::Str, VType::Str});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {s, b})};
    }
    // log 输出函数（debug/info/warn/error/fatal）：vararg 空格拼接后记录
    auto log_emit = [&](int lv) {
        llvm::Value* msg = nullptr;
        llvm::Value* space = nullptr;
        bool first = true;
        bool any = false;
        for (auto& a : c->args) {
            if (first)
                first = false;
            else {
                if (!space)
                    space = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_str_from_cstr", VType::Str, {VType::Str})),
                        {B->CreateGlobalString(" ", "lsep")});
                llvm::Value* c1 = decl_vor("vor_str_concat", VType::Str,
                                           {VType::Str, VType::Str});
                msg =
                    B->CreateCall(llvm::cast<llvm::Function>(c1), {msg, space});
            }
            any = true;
            llvm::Value* part = toStre(gen_expr(a.get()));
            if (msg)
                msg = B->CreateCall(llvm::cast<llvm::Function>(
                                        decl_vor("vor_str_concat", VType::Str,
                                                 {VType::Str, VType::Str})),
                                    {msg, part});
            else
                msg = part;
        }
        if (!any)
            msg = B->CreateCall(
                llvm::cast<llvm::Function>(
                    decl_vor("vor_str_from_cstr", VType::Str, {VType::Str})),
                {B->CreateGlobalString("", "lempty")});
        B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor("vor_log_emit", VType::Void,
                                                {VType::Int, VType::Str})),
            {B->getInt64(lv), msg});
        return nothing();
    };
    if (fname == "log.debug") return log_emit(10);
    if (fname == "log.info") return log_emit(20);
    if (fname == "log.warn") return log_emit(30);
    if (fname == "log.error") return log_emit(40);
    if (fname == "log.fatal") return log_emit(50);

    // ---- 扩展模块转发批B：time tuple / random list 交互 ----
    if (fname == "time.gmtime" || fname == "time.localtime") {
        LVal ts = c->args.empty() ? LVal{} : gen_expr(c->args[0].get());
        llvm::Value* tnow =
            ts.val ? to_fp(ts)
                   : B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                       "vor_time_now", VType::Float, {})),
                                   {});
        const char* nm =
            fname == "time.gmtime" ? "vor_time_gmtime" : "vor_time_localtime";
        llvm::Value* fn = decl_vor(nm, VType::Tuple, {VType::Float});
        return {VType::Tuple,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {tnow})};
    }
    if (fname == "time.mktime") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_time_mktime", VType::Float, {VType::Tuple});
        return {VType::Float,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
    }
    if (fname == "time.strftime") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* fn = decl_vor("vor_time_strftime", VType::Str,
                                   {VType::Str, VType::Tuple});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {a0.val, a1.val})};
    }
    if (fname == "random.choice") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_rng_choice", VType::Int, {VType::List});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
    }
    if (fname == "random.choices") {
        LVal pop = gen_expr(c->args[0].get());
        llvm::Value* w = (c->args.size() >= 2)
                             ? gen_expr(c->args[1].get()).val
                             : llvm::Constant::getNullValue(B->getPtrTy());
        llvm::Value* k = c->args.size() >= 3
                             ? to_i64(gen_expr(c->args[2].get()))
                             : B->getInt64(1);
        llvm::Value* fn = decl_vor("vor_rng_choices", VType::List,
                                   {VType::List, VType::List, VType::Int});
        return {VType::List,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {pop.val, w, k})};
    }
    if (fname == "random.shuffle") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_rng_shuffle", VType::Void, {VType::List});
        B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val});
        return nothing();
    }
    if (fname == "random.sample") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* fn =
            decl_vor("vor_rng_sample", VType::List, {VType::List, VType::Int});
        return {VType::List, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                           {a0.val, to_i64(a1)})};
    }

    // ---- 扩展模块转发：thread.（P4） ----
    // 不透明句柄统一复用 Str(指针) 槽传递。
    if (fname == "thread.run") {
        // arg0 必须是已知用户函数名（静态分派，函数编译为原生 i64(void)）
        auto* id = dynamic_cast<const IdentifierExpr*>(c->args[0].get());
        llvm::Function* ufn = id ? mod_->getFunction(id->name) : nullptr;
        if (!ufn) return {VType::Void, nullptr};
        llvm::FunctionType* vft =
            llvm::FunctionType::get(B->getVoidTy(), {}, false);
        llvm::Value* fn = declare_runtime("vor_thread_run", B->getPtrTy(),
                                          {vft->getPointerTo()});
        llvm::Value* fp = B->CreateBitCast(ufn, vft->getPointerTo());
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {fp})};
    }
    if (fname == "thread.join") {
        LVal a0 = gen_expr(c->args[0].get());
        B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                          "vor_thread_join", VType::Void, {VType::Str})),
                      {a0.val});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.detach") {
        LVal a0 = gen_expr(c->args[0].get());
        B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                          "vor_thread_detach", VType::Void, {VType::Str})),
                      {a0.val});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.id") {
        llvm::Value* fn = decl_vor("vor_thread_id", VType::Str, {});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "thread.yield") {
        B->CreateCall(llvm::cast<llvm::Function>(
                          decl_vor("vor_thread_yield", VType::Void, {})),
                      {});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.sleep") {
        LVal a0 = gen_expr(c->args[0].get());
        B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                          "vor_thread_sleep", VType::Void, {VType::Int})),
                      {to_i64(a0)});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.hardware") {
        llvm::Value* fn = decl_vor("vor_thread_hardware", VType::Int, {});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "thread.mutex") {
        llvm::Value* fn = decl_vor("vor_thread_mutex", VType::Str, {});
        return {VType::Str, B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
    }
    if (fname == "thread.lock") {
        LVal a0 = gen_expr(c->args[0].get());
        B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                          "vor_thread_lock", VType::Void, {VType::Str})),
                      {a0.val});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.unlock") {
        LVal a0 = gen_expr(c->args[0].get());
        B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                          "vor_thread_unlock", VType::Void, {VType::Str})),
                      {a0.val});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.trylock") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_thread_trylock", VType::Int, {VType::Str});
        llvm::Value* r =
            B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val});
        return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
    }
    if (fname == "thread.atomic") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_thread_atomic", VType::Str, {VType::Int});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_i64(a0)})};
    }
    if (fname == "thread.atomic_get") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_thread_atomic_get", VType::Int, {VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
    }
    if (fname == "thread.atomic_set") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        B->CreateCall(llvm::cast<llvm::Function>(
                          decl_vor("vor_thread_atomic_set", VType::Void,
                                   {VType::Str, VType::Int})),
                      {a0.val, to_i64(a1)});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.atomic_add") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        llvm::Value* fn = decl_vor("vor_thread_atomic_add", VType::Int,
                                   {VType::Str, VType::Int});
        return {VType::Int, B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {a0.val, to_i64(a1)})};
    }
    if (fname == "thread.atomic_cas") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        LVal a2 = gen_expr(c->args[2].get());
        llvm::Value* fn = decl_vor("vor_thread_atomic_cas", VType::Int,
                                   {VType::Str, VType::Int, VType::Int});
        llvm::Value* ok = B->CreateCall(
            llvm::cast<llvm::Function>(fn),
            {a0.val, to_i64(a1), to_i64(a2)});
        return {VType::Bool, B->CreateICmpNE(ok, B->getInt64(0))};
    }
    // 通道（int 负载子集，P4）：句柄复用 Str(指针) 槽
    if (fname == "thread.channel") {
        LVal a0 = c->args.empty() ? LVal{} : gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_thread_channel", VType::Str, {VType::Int});
        llvm::Value* cap = c->args.empty() ? B->getInt64(0) : to_i64(a0);
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {cap})};
    }
    if (fname == "thread.send") {
        LVal a0 = gen_expr(c->args[0].get());
        LVal a1 = gen_expr(c->args[1].get());
        B->CreateCall(llvm::cast<llvm::Function>(
                          decl_vor("vor_thread_channel_send", VType::Void,
                                   {VType::Str, VType::Int})),
                      {a0.val, to_i64(a1)});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.recv") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_thread_channel_recv", VType::Int, {VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
    }
    if (fname == "thread.try_recv") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_thread_channel_try_recv",
                                   VType::Optional, {VType::Str});
        return {VType::Optional,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
    }
    if (fname == "thread.close") {
        LVal a0 = gen_expr(c->args[0].get());
        B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor("vor_thread_channel_close",
                                                VType::Void, {VType::Str})),
            {a0.val});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.channel_len" || fname == "thread.len") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_thread_channel_len", VType::Int, {VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
    }
    // 线程池（P4）：submit 使用静态函数指针（同 thread.run）
    if (fname == "thread.pool") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn = decl_vor("vor_thread_pool", VType::Str, {VType::Int});
        return {VType::Str,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {to_i64(a0)})};
    }
    if (fname == "thread.pool_submit") {
        LVal a0 = gen_expr(c->args[0].get());
        auto* id = dynamic_cast<const IdentifierExpr*>(c->args[1].get());
        llvm::Function* ufn = id ? mod_->getFunction(id->name) : nullptr;
        if (!ufn) return {VType::Void, nullptr};
        llvm::FunctionType* vft =
            llvm::FunctionType::get(B->getVoidTy(), {}, false);
        llvm::Value* fn =
            declare_runtime("vor_thread_pool_submit", B->getVoidTy(),
                            {B->getPtrTy(), vft->getPointerTo()});
        llvm::Value* fp = B->CreateBitCast(ufn, vft->getPointerTo());
        B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val, fp});
        return {VType::Void, nullptr};
    }
    if (fname == "thread.pool_size") {
        LVal a0 = gen_expr(c->args[0].get());
        llvm::Value* fn =
            decl_vor("vor_thread_pool_size", VType::Int, {VType::Str});
        return {VType::Int,
                B->CreateCall(llvm::cast<llvm::Function>(fn), {a0.val})};
    }
    if (fname == "thread.pool_shutdown") {
        LVal a0 = gen_expr(c->args[0].get());
        B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor("vor_thread_pool_shutdown",
                                                VType::Void, {VType::Str})),
            {a0.val});
        return {VType::Void, nullptr};
    }

    // ============================================================
    // 扩展模块转发：game2d. / render3d.（P4 含绘制层）
    // 对象以不透明 void* 句柄（VType::Str=ptr 槽）传递；标量走原生；
    // 字符串参数先取 cstr；color 列表分量按 to_i64 的 bitcast 约定还原。
    // ============================================================
    auto F = [&](const char* n, VType r, std::vector<VType> p) {
        return llvm::cast<llvm::Function>(decl_vor(n, r, std::move(p)));
    };
    auto as_cstr = [&](LVal v) -> llvm::Value* {
        return B->CreateCall(F("vor_str_cstr", VType::Str, {VType::Str}),
                             {v.val});
    };
    auto vec3opt = [&](size_t idx, double dr, double dg,
                       double db) -> std::array<llvm::Value*, 4> {
        if (idx < c->args.size()) {
            LVal lst = gen_expr(c->args[idx].get());
            llvm::Function* gi =
                F("vor_list_get", VType::Int, {VType::List, VType::Int});
            llvm::Value* e0 = B->CreateCall(gi, {lst.val, B->getInt64(0)});
            llvm::Value* e1 = B->CreateCall(gi, {lst.val, B->getInt64(1)});
            llvm::Value* e2 = B->CreateCall(gi, {lst.val, B->getInt64(2)});
            auto bf = [&](llvm::Value* e) {
                return B->CreateBitCast(e, B->getDoubleTy());
            };
            return {B->getInt64(1), bf(e0), bf(e1), bf(e2)};
        }
        return {B->getInt64(0), llvm::ConstantFP::get(B->getDoubleTy(), dr),
                llvm::ConstantFP::get(B->getDoubleTy(), dg),
                llvm::ConstantFP::get(B->getDoubleTy(), db)};
    };

    // ---- game2d：图像 ----
    if (fname == "game2d.new_image") {
        llvm::Value* r = B->CreateCall(
            F("vor_g2d_new_image", VType::Str, {VType::Int, VType::Int}),
            {to_i64(gen_expr(c->args[0].get())),
             to_i64(gen_expr(c->args[1].get()))});
        return {VType::Str, r};
    }
    if (fname == "game2d.checker_image") {
        llvm::Value* w = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* h = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* t = c->args.size() >= 3
                             ? to_i64(gen_expr(c->args[2].get()))
                             : B->getInt64(32);
        return {VType::Str,
                B->CreateCall(F("vor_g2d_checker_image", VType::Str,
                                {VType::Int, VType::Int, VType::Int}),
                              {w, h, t})};
    }
    if (fname == "game2d.solid_image") {
        llvm::Value* w = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* h = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* r = to_i64(gen_expr(c->args[2].get()));
        llvm::Value* g = to_i64(gen_expr(c->args[3].get()));
        llvm::Value* b = to_i64(gen_expr(c->args[4].get()));
        return {VType::Str, B->CreateCall(F("vor_g2d_solid_image", VType::Str,
                                            {VType::Int, VType::Int, VType::Int,
                                             VType::Int, VType::Int}),
                                          {w, h, r, g, b})};
    }
    if (fname == "game2d.image_size") {
        LVal im = gen_expr(c->args[0].get());
        return {VType::Pair, B->CreateCall(F("vor_g2d_image_size_pair",
                                             VType::Pair, {VType::Str}),
                                           {im.val})};
    }
    if (fname == "game2d.image_w") {
        LVal im = gen_expr(c->args[0].get());
        return {VType::Int,
                B->CreateCall(F("vor_g2d_image_w", VType::Int, {VType::Str}),
                              {im.val})};
    }
    if (fname == "game2d.image_h") {
        LVal im = gen_expr(c->args[0].get());
        return {VType::Int,
                B->CreateCall(F("vor_g2d_image_h", VType::Int, {VType::Str}),
                              {im.val})};
    }

    // ---- game2d：精灵 ----
    if (fname == "game2d.new_sprite") {
        LVal im = gen_expr(c->args[0].get());
        llvm::Value* x = c->args.size() >= 2
                             ? to_fp(gen_expr(c->args[1].get()))
                             : llvm::ConstantFP::get(B->getDoubleTy(), 0.0);
        llvm::Value* y = c->args.size() >= 3
                             ? to_fp(gen_expr(c->args[2].get()))
                             : llvm::ConstantFP::get(B->getDoubleTy(), 0.0);
        return {VType::Str,
                B->CreateCall(F("vor_g2d_new_sprite", VType::Str,
                                {VType::Str, VType::Float, VType::Float}),
                              {im.val, x, y})};
    }
    if (fname == "game2d.sprite_move") {
        LVal sp = gen_expr(c->args[0].get());
        llvm::Value* dx = to_fp(gen_expr(c->args[1].get()));
        llvm::Value* dy = to_fp(gen_expr(c->args[2].get()));
        B->CreateCall(F("vor_g2d_sprite_move", VType::Void,
                        {VType::Str, VType::Float, VType::Float}),
                      {sp.val, dx, dy});
        return nothing();
    }
    if (fname == "game2d.sprite_pos") {
        LVal sp = gen_expr(c->args[0].get());
        if (c->args.size() >= 3) {
            llvm::Value* x = to_fp(gen_expr(c->args[1].get()));
            llvm::Value* y = to_fp(gen_expr(c->args[2].get()));
            B->CreateCall(F("vor_g2d_sprite_setpos", VType::Void,
                            {VType::Str, VType::Float, VType::Float}),
                          {sp.val, x, y});
            return nothing();
        }
        llvm::Value* px = B->CreateCall(
            F("vor_g2d_sprite_posx", VType::Float, {VType::Str}), {sp.val});
        llvm::Value* py = B->CreateCall(
            F("vor_g2d_sprite_posy", VType::Float, {VType::Str}), {sp.val});
        llvm::Function* pn =
            F("vor_pair_new", VType::Pair, {VType::Int, VType::Int});
        return {VType::Pair,
                B->CreateCall(pn, {B->CreateBitCast(px, B->getInt64Ty()),
                                   B->CreateBitCast(py, B->getInt64Ty())})};
    }
    if (fname == "game2d.sprite_angle" || fname == "game2d.sprite_scale") {
        LVal sp = gen_expr(c->args[0].get());
        if (c->args.size() >= 2) {
            llvm::Value* a = to_fp(gen_expr(c->args[1].get()));
            const char* setf = fname == "game2d.sprite_angle"
                                   ? "vor_g2d_sprite_setangle"
                                   : "vor_g2d_sprite_setscale";
            B->CreateCall(F(setf, VType::Void, {VType::Str, VType::Float}),
                          {sp.val, a});
            return nothing();
        }
        const char* getf = fname == "game2d.sprite_angle"
                               ? "vor_g2d_sprite_angle"
                               : "vor_g2d_sprite_scale";
        return {VType::Float,
                B->CreateCall(F(getf, VType::Float, {VType::Str}), {sp.val})};
    }
    if (fname == "game2d.sprite_visible") {
        LVal sp = gen_expr(c->args[0].get());
        if (c->args.size() >= 2) {
            llvm::Value* v = to_i64(gen_expr(c->args[1].get()));
            B->CreateCall(F("vor_g2d_sprite_setvisible", VType::Void,
                            {VType::Str, VType::Int}),
                          {sp.val, v});
            return nothing();
        }
        llvm::Value* b = B->CreateCall(
            F("vor_g2d_sprite_visible", VType::Int, {VType::Str}), {sp.val});
        return {VType::Bool, B->CreateICmpNE(b, B->getInt64(0))};
    }
    if (fname == "game2d.collides") {
        LVal a = gen_expr(c->args[0].get());
        LVal b = gen_expr(c->args[1].get());
        llvm::Value* r = B->CreateCall(
            F("vor_g2d_sprite_collides", VType::Int, {VType::Str, VType::Str}),
            {a.val, b.val});
        return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
    }
    if (fname == "game2d.sprite_contains_point") {
        LVal sp = gen_expr(c->args[0].get());
        llvm::Value* px = to_fp(gen_expr(c->args[1].get()));
        llvm::Value* py = to_fp(gen_expr(c->args[2].get()));
        llvm::Value* r =
            B->CreateCall(F("vor_g2d_sprite_contains", VType::Int,
                            {VType::Str, VType::Float, VType::Float}),
                          {sp.val, px, py});
        return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
    }

    // ---- game2d：窗口 / 状态 ----
    if (fname == "game2d.set_window") {
        llvm::Value* w = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* h = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* t = c->args.size() >= 3
                             ? as_cstr(gen_expr(c->args[2].get()))
                             : B->CreateGlobalString("Vortex Game2D", "t");
        B->CreateCall(F("vor_g2d_set_window", VType::Void,
                        {VType::Int, VType::Int, VType::Str}),
                      {w, h, t});
        return nothing();
    }
    if (fname == "game2d.set_title") {
        B->CreateCall(F("vor_g2d_set_title", VType::Void, {VType::Str}),
                      {as_cstr(gen_expr(c->args[0].get()))});
        return nothing();
    }
    if (fname == "game2d.width")
        return {VType::Int,
                B->CreateCall(F("vor_g2d_width", VType::Int, {}), {})};
    if (fname == "game2d.height")
        return {VType::Int,
                B->CreateCall(F("vor_g2d_height", VType::Int, {}), {})};
    if (fname == "game2d.time")
        return {VType::Float,
                B->CreateCall(F("vor_g2d_time", VType::Float, {}), {})};
    if (fname == "game2d.dt")
        return {VType::Float,
                B->CreateCall(F("vor_g2d_dt", VType::Float, {}), {})};
    if (fname == "game2d.running") {
        llvm::Value* r =
            B->CreateCall(F("vor_g2d_running", VType::Int, {}), {});
        return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
    }
    if (fname == "game2d.set_fps") {
        B->CreateCall(F("vor_g2d_set_fps", VType::Void, {VType::Int}),
                      {to_i64(gen_expr(c->args[0].get()))});
        return nothing();
    }
    if (fname == "game2d.quit") {
        B->CreateCall(F("vor_g2d_quit", VType::Void, {}), {});
        return nothing();
    }

    // ---- game2d：绘制 ----
    if (fname == "game2d.clear") {
        auto rc = [&](size_t i, long long d) {
            return c->args.size() >= i + 1 ? to_i64(gen_expr(c->args[i].get()))
                                           : B->getInt64(d);
        };
        B->CreateCall(F("vor_g2d_clear", VType::Void,
                        {VType::Int, VType::Int, VType::Int}),
                      {rc(0, 0), rc(1, 0), rc(2, 0)});
        return nothing();
    }
    if (fname == "game2d.draw_rect") {
        std::vector<llvm::Value*> av(9);
        for (int i = 0; i < 4; ++i) av[i] = to_i64(gen_expr(c->args[i].get()));
        auto dcol = [&](size_t i, long long d) {
            return c->args.size() >= i + 1 ? to_i64(gen_expr(c->args[i].get()))
                                           : B->getInt64(d);
        };
        av[4] = dcol(4, 255);
        av[5] = dcol(5, 255);
        av[6] = dcol(6, 255);
        av[7] = B->getInt64(255);
        av[8] = c->args.size() >= 8 ? to_i64(gen_expr(c->args[7].get()))
                                    : B->getInt64(1);
        B->CreateCall(
            F("vor_g2d_draw_rect", VType::Void,
              {VType::Int, VType::Int, VType::Int, VType::Int, VType::Int,
               VType::Int, VType::Int, VType::Int, VType::Int}),
            {av[0], av[1], av[2], av[3], av[4], av[5], av[6], av[7], av[8]});
        return nothing();
    }
    if (fname == "game2d.draw_circle" || fname == "game2d.draw_line") {
        int n = fname == "game2d.draw_circle" ? 3 : 4;
        std::vector<llvm::Value*> av(n);
        for (int i = 0; i < n; ++i) av[i] = to_i64(gen_expr(c->args[i].get()));
        auto dcol = [&](size_t i, long long d) {
            return c->args.size() >= i + 1 ? to_i64(gen_expr(c->args[i].get()))
                                           : B->getInt64(d);
        };
        std::vector<llvm::Value*> args9(9);
        for (int i = 0; i < n; ++i) args9[i] = av[i];
        args9[4] = dcol(4, 255);
        args9[5] = dcol(5, 255);
        args9[6] = dcol(6, 255);
        args9[7] = B->getInt64(255);
        if (fname == "game2d.draw_circle") {
            args9[8] = c->args.size() >= 7 ? to_i64(gen_expr(c->args[6].get()))
                                           : B->getInt64(1);
            B->CreateCall(
                F("vor_g2d_draw_circle", VType::Void,
                  {VType::Int, VType::Int, VType::Int, VType::Int, VType::Int,
                   VType::Int, VType::Int, VType::Int, VType::Int}),
                {args9[0], args9[1], args9[2], args9[3], args9[4], args9[5],
                 args9[6], args9[7], args9[8]});
        } else {
            llvm::Value* th = c->args.size() >= 8
                                  ? to_i64(gen_expr(c->args[7].get()))
                                  : B->getInt64(1);
            B->CreateCall(
                F("vor_g2d_draw_line", VType::Void,
                  {VType::Int, VType::Int, VType::Int, VType::Int, VType::Int,
                   VType::Int, VType::Int, VType::Int, VType::Int}),
                {args9[0], args9[1], args9[2], args9[3], args9[4], args9[5],
                 args9[6], args9[7], th});
        }
        return nothing();
    }
    if (fname == "game2d.draw_text") {
        llvm::Value* txt = as_cstr(gen_expr(c->args[0].get()));
        llvm::Value* x = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* y = to_i64(gen_expr(c->args[2].get()));
        auto dcol = [&](size_t i, long long d) {
            return c->args.size() >= i + 1 ? to_i64(gen_expr(c->args[i].get()))
                                           : B->getInt64(d);
        };
        llvm::Value* sz = c->args.size() >= 7
                              ? to_i64(gen_expr(c->args[6].get()))
                              : B->getInt64(16);
        B->CreateCall(F("vor_g2d_draw_text", VType::Void,
                        {VType::Str, VType::Int, VType::Int, VType::Int,
                         VType::Int, VType::Int, VType::Int, VType::Int}),
                      {txt, x, y, dcol(3, 255), dcol(4, 255), dcol(5, 255),
                       B->getInt64(255), sz});
        return nothing();
    }
    if (fname == "game2d.draw_image") {
        LVal im = gen_expr(c->args[0].get());
        llvm::Value* x = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* y = to_i64(gen_expr(c->args[2].get()));
        auto df = [&](size_t i, double d) {
            return c->args.size() >= i + 1
                       ? to_fp(gen_expr(c->args[i].get()))
                       : llvm::ConstantFP::get(B->getDoubleTy(), d);
        };
        B->CreateCall(F("vor_g2d_draw_image", VType::Void,
                        {VType::Str, VType::Int, VType::Int, VType::Float,
                         VType::Float, VType::Float}),
                      {im.val, x, y, df(3, 0.0), df(4, 1.0), df(5, 1.0)});
        return nothing();
    }
    if (fname == "game2d.draw_sprite") {
        B->CreateCall(F("vor_g2d_draw_sprite", VType::Void, {VType::Str}),
                      {gen_expr(c->args[0].get()).val});
        return nothing();
    }
    if (fname == "game2d.draw_all_sprites") {
        B->CreateCall(F("vor_g2d_draw_all_sprites", VType::Void, {}), {});
        return nothing();
    }
    if (fname == "game2d.key_down") {
        llvm::Value* r =
            B->CreateCall(F("vor_g2d_key_down", VType::Int, {VType::Str}),
                          {as_cstr(gen_expr(c->args[0].get()))});
        return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
    }
    if (fname == "game2d.set_key") {
        B->CreateCall(
            F("vor_g2d_set_key", VType::Void, {VType::Str, VType::Int}),
            {as_cstr(gen_expr(c->args[0].get())),
             to_i64(gen_expr(c->args[1].get()))});
        return nothing();
    }
    if (fname == "game2d.set_mouse") {
        llvm::Value* x = to_fp(gen_expr(c->args[0].get()));
        llvm::Value* y = to_fp(gen_expr(c->args[1].get()));
        auto di = [&](size_t i, long long d) {
            return c->args.size() >= i + 1 ? to_i64(gen_expr(c->args[i].get()))
                                           : B->getInt64(d);
        };
        B->CreateCall(
            F("vor_g2d_set_mouse", VType::Void,
              {VType::Float, VType::Float, VType::Int, VType::Int, VType::Int}),
            {x, y, di(2, 0), di(3, 0), di(4, 0)});
        return nothing();
    }

    // ---- render3d：场景 ----
    if (fname == "render3d.new_scene")
        return {VType::Str,
                B->CreateCall(F("vor_r3d_new_scene", VType::Str, {}), {})};
    if (fname == "render3d.scene_add_node") {
        B->CreateCall(
            F("vor_r3d_scene_add_node", VType::Void, {VType::Str, VType::Str}),
            {gen_expr(c->args[0].get()).val, gen_expr(c->args[1].get()).val});
        return nothing();
    }
    if (fname == "render3d.scene_add_light") {
        B->CreateCall(
            F("vor_r3d_scene_add_light", VType::Void, {VType::Str, VType::Str}),
            {gen_expr(c->args[0].get()).val, gen_expr(c->args[1].get()).val});
        return nothing();
    }
    if (fname == "render3d.scene_set_ambient") {
        B->CreateCall(
            F("vor_r3d_scene_set_ambient", VType::Void,
              {VType::Str, VType::Float, VType::Float, VType::Float}),
            {gen_expr(c->args[0].get()).val, to_fp(gen_expr(c->args[1].get())),
             to_fp(gen_expr(c->args[2].get())),
             to_fp(gen_expr(c->args[3].get()))});
        return nothing();
    }
    if (fname == "render3d.scene_set_fog") {
        LVal sc = gen_expr(c->args[0].get());
        llvm::Value* on = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* st = to_fp(gen_expr(c->args[2].get()));
        llvm::Value* en = to_fp(gen_expr(c->args[3].get()));
        auto cl = vec3opt(4, 0.02, 0.03, 0.08);
        B->CreateCall(F("vor_r3d_scene_set_fog", VType::Void,
                        {VType::Str, VType::Int, VType::Float, VType::Float,
                         VType::Int, VType::Float, VType::Float, VType::Float}),
                      {sc.val, on, st, en, cl[0], cl[1], cl[2], cl[3]});
        return nothing();
    }

    // ---- render3d：相机 ----
    if (fname == "render3d.new_camera_perspective")
        return {
            VType::Str,
            B->CreateCall(F("vor_r3d_new_camera_persp", VType::Str, {}), {})};
    if (fname == "render3d.new_camera_ortho")
        return {
            VType::Str,
            B->CreateCall(F("vor_r3d_new_camera_ortho", VType::Str, {}), {})};
    if (fname == "render3d.camera_lookat") {
        std::vector<llvm::Value*> av;
        av.push_back(gen_expr(c->args[0].get()).val);
        for (int i = 1; i < 7; ++i)
            av.push_back(to_fp(gen_expr(c->args[i].get())));
        B->CreateCall(F("vor_r3d_camera_lookat", VType::Void,
                        {VType::Str, VType::Float, VType::Float, VType::Float,
                         VType::Float, VType::Float, VType::Float}),
                      av);
        return nothing();
    }
    if (fname == "render3d.camera_set") {
        std::vector<llvm::Value*> av;
        av.push_back(gen_expr(c->args[0].get()).val);
        for (int i = 1; i < 7; ++i)
            av.push_back(to_fp(gen_expr(c->args[i].get())));
        B->CreateCall(F("vor_r3d_camera_set", VType::Void,
                        {VType::Str, VType::Float, VType::Float, VType::Float,
                         VType::Float, VType::Float, VType::Float}),
                      av);
        return nothing();
    }
    if (fname == "render3d.camera_fov") {
        LVal c0 = gen_expr(c->args[0].get());
        if (c->args.size() >= 2) {
            B->CreateCall(F("vor_r3d_camera_fov_set", VType::Void,
                            {VType::Str, VType::Float}),
                          {c0.val, to_fp(gen_expr(c->args[1].get()))});
            return nothing();
        }
        return {VType::Float, B->CreateCall(F("vor_r3d_camera_fov_get",
                                              VType::Float, {VType::Str}),
                                            {c0.val})};
    }

    // ---- render3d：材质 / 纹理 ----
    if (fname == "render3d.new_material") {
        int n = (int)c->args.size();
        auto df = [&](size_t i, double d) {
            return c->args.size() >= i + 1
                       ? to_fp(gen_expr(c->args[i].get()))
                       : llvm::ConstantFP::get(B->getDoubleTy(), d);
        };
        llvm::Value* r =
            B->CreateCall(F("vor_r3d_new_material", VType::Str,
                            {VType::Float, VType::Float, VType::Float,
                             VType::Float, VType::Float, VType::Int}),
                          {df(0, 0.8), df(1, 0.8), df(2, 0.8), df(3, 0.0),
                           df(4, 0.5), B->getInt64(n)});
        return {VType::Str, r};
    }
    if (fname == "render3d.material_set_texture") {
        B->CreateCall(
            F("vor_r3d_material_set_texture", VType::Void,
              {VType::Str, VType::Str}),
            {gen_expr(c->args[0].get()).val, gen_expr(c->args[1].get()).val});
        return nothing();
    }
    if (fname == "render3d.new_texture_solid") {
        llvm::Value* w = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* h = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* r = to_i64(gen_expr(c->args[2].get()));
        llvm::Value* g = to_i64(gen_expr(c->args[3].get()));
        llvm::Value* b = to_i64(gen_expr(c->args[4].get()));
        return {VType::Str,
                B->CreateCall(F("vor_r3d_new_texture_solid", VType::Str,
                                {VType::Int, VType::Int, VType::Int, VType::Int,
                                 VType::Int}),
                              {w, h, r, g, b})};
    }
    if (fname == "render3d.new_texture_checker") {
        llvm::Value* w = to_i64(gen_expr(c->args[0].get()));
        llvm::Value* h = to_i64(gen_expr(c->args[1].get()));
        llvm::Value* t = to_i64(gen_expr(c->args[2].get()));
        auto cl = vec3opt(3, 255, 255, 255);
        return {VType::Str,
                B->CreateCall(F("vor_r3d_new_texture_checker", VType::Str,
                                {VType::Int, VType::Int, VType::Int, VType::Int,
                                 VType::Float, VType::Float, VType::Float}),
                              {w, h, t, cl[0], cl[1], cl[2], cl[3]})};
    }

    // ---- render3d：网格 ----
    if (fname == "render3d.mesh_box") {
        llvm::Value* sx = to_fp(gen_expr(c->args[0].get()));
        llvm::Value* sy = to_fp(gen_expr(c->args[1].get()));
        llvm::Value* sz = to_fp(gen_expr(c->args[2].get()));
        llvm::Value* m = c->args.size() >= 4
                             ? gen_expr(c->args[3].get()).val
                             : llvm::Constant::getNullValue(B->getPtrTy());
        return {VType::Str, B->CreateCall(F("vor_r3d_mesh_box", VType::Str,
                                            {VType::Float, VType::Float,
                                             VType::Float, VType::Str}),
                                          {sx, sy, sz, m})};
    }
    if (fname == "render3d.mesh_sphere" || fname == "render3d.mesh_plane" ||
        fname == "render3d.mesh_cylinder") {
        llvm::Value* a = to_fp(gen_expr(c->args[0].get()));
        llvm::Value* b = (c->args.size() >= 2 && fname != "render3d.mesh_plane")
                             ? to_fp(gen_expr(c->args[1].get()))
                             : llvm::ConstantFP::get(B->getDoubleTy(), 1.0);
        llvm::Value* mat = llvm::Constant::getNullValue(B->getPtrTy());
        if (fname == "render3d.mesh_sphere") {
            llvm::Value* st = c->args.size() >= 2
                                  ? to_i64(gen_expr(c->args[1].get()))
                                  : B->getInt64(24);
            llvm::Value* sl = c->args.size() >= 3
                                  ? to_i64(gen_expr(c->args[2].get()))
                                  : B->getInt64(32);
            mat = c->args.size() >= 4 ? gen_expr(c->args[3].get()).val : mat;
            return {VType::Str,
                    B->CreateCall(
                        F("vor_r3d_mesh_sphere", VType::Str,
                          {VType::Float, VType::Int, VType::Int, VType::Str}),
                        {a, st, sl, mat})};
        } else if (fname == "render3d.mesh_plane") {
            llvm::Value* sub = c->args.size() >= 2
                                   ? to_i64(gen_expr(c->args[1].get()))
                                   : B->getInt64(4);
            mat = c->args.size() >= 3 ? gen_expr(c->args[2].get()).val : mat;
            return {VType::Str,
                    B->CreateCall(F("vor_r3d_mesh_plane", VType::Str,
                                    {VType::Float, VType::Int, VType::Str}),
                                  {a, sub, mat})};
        } else {
            llvm::Value* sl = c->args.size() >= 3
                                  ? to_i64(gen_expr(c->args[2].get()))
                                  : B->getInt64(24);
            mat = c->args.size() >= 4 ? gen_expr(c->args[3].get()).val : mat;
            return {VType::Str,
                    B->CreateCall(
                        F("vor_r3d_mesh_cylinder", VType::Str,
                          {VType::Float, VType::Float, VType::Int, VType::Str}),
                        {a, b, sl, mat})};
        }
    }

    // ---- render3d：节点 ----
    if (fname == "render3d.new_node") {
        llvm::Value* m = c->args.size() >= 1
                             ? gen_expr(c->args[0].get()).val
                             : llvm::Constant::getNullValue(B->getPtrTy());
        return {VType::Str,
                B->CreateCall(F("vor_r3d_new_node", VType::Str, {VType::Str}),
                              {m})};
    }
    if (fname == "render3d.node_attach_mesh") {
        B->CreateCall(
            F("vor_r3d_node_attach_mesh", VType::Void,
              {VType::Str, VType::Str}),
            {gen_expr(c->args[0].get()).val, gen_expr(c->args[1].get()).val});
        return nothing();
    }
    if (fname == "render3d.node_set_pos" || fname == "render3d.node_set_rot" ||
        fname == "render3d.node_set_scale") {
        const char* setf =
            fname == "render3d.node_set_pos"
                ? "vor_r3d_node_set_pos"
                : (fname == "render3d.node_set_rot" ? "vor_r3d_node_set_rot"
                                                    : "vor_r3d_node_set_scale");
        B->CreateCall(
            F(setf, VType::Void,
              {VType::Str, VType::Float, VType::Float, VType::Float}),
            {gen_expr(c->args[0].get()).val, to_fp(gen_expr(c->args[1].get())),
             to_fp(gen_expr(c->args[2].get())),
             to_fp(gen_expr(c->args[3].get()))});
        return nothing();
    }
    if (fname == "render3d.node_add_child") {
        B->CreateCall(
            F("vor_r3d_node_add_child", VType::Void, {VType::Str, VType::Str}),
            {gen_expr(c->args[0].get()).val, gen_expr(c->args[1].get()).val});
        return nothing();
    }

    // ---- render3d：光源 ----
    if (fname == "render3d.new_light_dir" ||
        fname == "render3d.new_light_point") {
        llvm::Value* x = to_fp(gen_expr(c->args[0].get()));
        llvm::Value* y = to_fp(gen_expr(c->args[1].get()));
        llvm::Value* z = to_fp(gen_expr(c->args[2].get()));
        auto cl = vec3opt(3, 1.0, 1.0, 1.0);
        if (fname == "render3d.new_light_dir") {
            llvm::Value* it =
                c->args.size() >= 5
                    ? to_fp(gen_expr(c->args[4].get()))
                    : llvm::ConstantFP::get(B->getDoubleTy(), 1.0);
            return {VType::Str,
                    B->CreateCall(F("vor_r3d_new_light_dir", VType::Str,
                                    {VType::Float, VType::Float, VType::Float,
                                     VType::Int, VType::Float, VType::Float,
                                     VType::Float, VType::Float}),
                                  {x, y, z, cl[0], cl[1], cl[2], cl[3], it})};
        }
        llvm::Value* it = c->args.size() >= 5
                              ? to_fp(gen_expr(c->args[4].get()))
                              : llvm::ConstantFP::get(B->getDoubleTy(), 1.0);
        llvm::Value* rg = c->args.size() >= 6
                              ? to_fp(gen_expr(c->args[5].get()))
                              : llvm::ConstantFP::get(B->getDoubleTy(), 100.0);
        return {VType::Str,
                B->CreateCall(F("vor_r3d_new_light_point", VType::Str,
                                {VType::Float, VType::Float, VType::Float,
                                 VType::Int, VType::Float, VType::Float,
                                 VType::Float, VType::Float, VType::Float}),
                              {x, y, z, cl[0], cl[1], cl[2], cl[3], it, rg})};
    }

    // ---- render3d：渲染 ----
    if (fname == "render3d.render") {
        llvm::Value* sc = gen_expr(c->args[0].get()).val;
        llvm::Value* cam = gen_expr(c->args[1].get()).val;
        llvm::Value* w = to_i64(gen_expr(c->args[2].get()));
        llvm::Value* h = to_i64(gen_expr(c->args[3].get()));
        return {
            VType::Str,
            B->CreateCall(F("vor_r3d_render", VType::Str,
                            {VType::Str, VType::Str, VType::Int, VType::Int}),
                          {sc, cam, w, h})};
    }
    if (fname == "render3d.render_to_window") {
        B->CreateCall(
            F("vor_r3d_render_to_window", VType::Void,
              {VType::Str, VType::Str, VType::Int, VType::Int}),
            {gen_expr(c->args[0].get()).val, gen_expr(c->args[1].get()).val,
             to_i64(gen_expr(c->args[2].get())),
             to_i64(gen_expr(c->args[3].get()))});
        return nothing();
    }

    // 容器构造内置（dict/set/pair/tuple/__set_literal__）
    if (c->callee->kind == ExprKind::Identifier) {
        if (fname == "dict" && c->args.size() == 1) {
            LVal a = gen_expr(c->args[0].get());
            if (a.type == VType::List) {
                VType kt = VType::Int;
                VType vt = VType::Int;
                if (a.elem_params.size() >= 2) {
                    kt = a.elem_params[0];
                    vt = a.elem_params[1];
                }
                const bool ks = kt == VType::Str;
                const bool vs = vt == VType::Str;
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_from_pairs", VType::Dict,
                        {VType::List, VType::Int, VType::Int})),
                    {a.val, B->getInt64(ks ? 1 : 0),
                     B->getInt64(vs ? 1 : 0)});
                LVal out{VType::Dict, r};
                out.elem_params = {kt, vt};
                return out;
            }
        }
        if (fname == "dict" && c->args.empty()) {
            llvm::Value* fn =
                decl_vor("vor_dict_new", VType::Dict, {});
            return {VType::Dict,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
        }
        if ((fname == "stack" || fname == "queue") && c->args.empty()) {
            llvm::Value* fn = decl_vor("vor_list_new", VType::List, {});
            return {fname == "stack" ? VType::Stack : VType::Queue,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {})};
        }
        if (fname == "__set_literal__" && !c->args.empty()) {
            LVal lst = gen_expr(c->args[0].get());
            llvm::Value* fn =
                decl_vor("vor_set_from_list", VType::Set, {VType::List});
            return {VType::Set,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {lst.val})};
        }
        if (fname == "set" || fname == "undset") {
            const VType resultType =
                fname == "undset" ? VType::UndSet : VType::Set;
            if (c->args.size() == 1) {
                LVal a = gen_expr(c->args[0].get());
                if (a.type == VType::List || a.type == VType::Set ||
                    a.type == VType::UndSet) {
                    llvm::Value* fn = decl_vor("vor_set_from_list", resultType,
                                               {VType::List});
                    return {resultType,
                            B->CreateCall(llvm::cast<llvm::Function>(fn),
                                          {a.val})};
                }
            }
            llvm::Value* ns = decl_vor("vor_list_new", VType::List, {});
            llvm::Value* s = B->CreateCall(llvm::cast<llvm::Function>(ns), {});
            for (auto& a : c->args) {
                LVal v = gen_expr(a.get());
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_set_add", VType::Void, {VType::List, VType::Int})),
                    {s, to_i64(v)});
            }
            return {resultType, s};
        }
        if ((fname == "pair" || fname == "make_pair") && c->args.size() >= 2) {
            LVal a = gen_expr(c->args[0].get());
            LVal b = gen_expr(c->args[1].get());
            llvm::Value* fn =
                decl_vor("vor_pair_new", VType::Pair, {VType::Int, VType::Int});
            LVal out{VType::Pair,
                     B->CreateCall(llvm::cast<llvm::Function>(fn),
                                   {to_i64(a), to_i64(b)})};
            out.elem_params = {a.type, b.type};
            return out;
        }
        if (fname == "tuple" && !c->args.empty()) {
            LVal a = gen_expr(c->args[0].get());
            if (a.type == VType::List) {
                llvm::Value* fn = decl_vor("vor_tuple_from_list", VType::Tuple,
                                           {VType::List});
                return {VType::Tuple,
                        B->CreateCall(llvm::cast<llvm::Function>(fn), {a.val})};
            }
            // 单元素 -> 1 元组
            llvm::Value* fn =
                decl_vor("vor_tuple_new", VType::Tuple, {VType::Int});
            llvm::Value* t =
                B->CreateCall(llvm::cast<llvm::Function>(fn), {B->getInt64(1)});
            B->CreateCall(llvm::cast<llvm::Function>(
                              decl_vor("vor_tuple_set", VType::Void,
                                       {VType::Tuple, VType::Int, VType::Int})),
                          {t, B->getInt64(0), to_i64(a)});
            return {VType::Tuple, t};
        }
        if (fname == "make_tuple") {
            int n = (int)c->args.size();
            llvm::Value* fn =
                decl_vor("vor_tuple_new", VType::Tuple, {VType::Int});
            llvm::Value* t =
                B->CreateCall(llvm::cast<llvm::Function>(fn), {B->getInt64(n)});
            std::vector<VType> field_types;
            for (int i = 0; i < n; ++i) {
                LVal v = gen_expr(c->args[i].get());
                field_types.push_back(v.type);
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_tuple_set", VType::Void,
                                  {VType::Tuple, VType::Int, VType::Int})),
                              {t, B->getInt64(i), to_i64(v)});
            }
            LVal out{VType::Tuple, t};
            out.elem_params = std::move(field_types);
            return out;
        }
    }

    // 容器成员方法（P2：list.append）
    if (c->callee->kind == ExprKind::MemberAccess) {
        auto* m = static_cast<const MemberAccessExpr*>(c->callee.get());
        // 若上方实例方法分派已求值过非标识符 receiver 且不是实例对象，
        // 直接复用避免二次求值
        LVal obj =
            recv_evaluated ? evaluated_recv : gen_expr(m->object.get());
        const bool list_like =
            obj.type == VType::List || obj.type == VType::StrList;
        if (list_like && m->member == "append" &&
            !c->args.empty()) {
            LVal a0 = gen_expr(c->args[0].get());
            llvm::Value* boxed = to_i64(a0);
            LVal a1;
            bool has_a1 = c->args.size() >= 2;
            if (has_a1) a1 = gen_expr(c->args[1].get());
            const bool numeric_second = has_a1 && a1.type == VType::Int;
            if (numeric_second) {
                // append(value, count[, pos])
                llvm::Value* count = to_i64(a1);
                llvm::Value* len = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_len", VType::Int, {VType::List})),
                    {obj.val});
                llvm::Value* pos =
                    c->args.size() >= 3
                        ? to_i64(gen_expr(c->args[2].get()))
                        : len;
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_insert_repeat", VType::Void,
                        {VType::List, VType::Int, VType::Int, VType::Int})),
                    {obj.val, pos, boxed, count});
            } else if (has_a1) {
                // append(value, pos)
                llvm::Value* pos = to_i64(a1);
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_insert", VType::Void,
                        {VType::List, VType::Int, VType::Int})),
                    {obj.val, pos, boxed});
            } else {
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_push", VType::Void, {VType::List, VType::Int})),
                    {obj.val, boxed});
            }
            return {VType::Void, nullptr};
        }
        if (list_like && m->member == "insert" &&
            c->args.size() >= 2) {
            llvm::Value* pos = to_i64(gen_expr(c->args[0].get()));
            llvm::Value* value = to_i64(gen_expr(c->args[1].get()));
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_insert", VType::Void,
                    {VType::List, VType::Int, VType::Int})),
                {obj.val, pos, value});
            return {VType::Void, nullptr};
        }
        if (list_like && m->member == "erase") {
            llvm::Value* len = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_len", VType::Int, {VType::List})),
                {obj.val});
            llvm::Value* lo = c->args.size() >= 1
                                  ? to_i64(gen_expr(c->args[0].get()))
                                  : B->getInt64(0);
            llvm::Value* hi =
                c->args.size() >= 2
                    ? to_i64(gen_expr(c->args[1].get()))
                    : B->CreateSub(len, B->getInt64(1), "erase.last");
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_erase", VType::Void,
                    {VType::List, VType::Int, VType::Int})),
                {obj.val, lo, hi});
            return {VType::Void, nullptr};
        }
        if (list_like && m->member == "begin")
            return {VType::UInt, B->getInt64(0)};
        if (list_like && m->member == "end") {
            llvm::Value* n = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_len", VType::Int, {VType::List})),
                {obj.val});
            return {VType::UInt, n};
        }
        if (list_like && m->member == "replace" &&
            c->args.size() >= 2) {
            LVal a0 = gen_expr(c->args[0].get());
            if ((a0.type == VType::Int || a0.type == VType::UInt) &&
                c->args.size() >= 3 &&
                gen_expr(c->args[2].get()).type == VType::List) {
                llvm::Value* right = to_i64(gen_expr(c->args[1].get()));
                LVal repl = gen_expr(c->args[2].get());
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_list_replace_range", VType::Void,
                                  {VType::List, VType::Int, VType::Int,
                                   VType::List})),
                              {obj.val, a0.val, right, repl.val});
            } else {
                LVal a1 = gen_expr(c->args[1].get());
                const bool is_str = obj.elem_type == VType::Str ||
                                     obj.type == VType::StrList;
                const bool is_float = obj.elem_type == VType::Float;
                if (is_str) {
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_list_replace_value_str",
                                      VType::Int,
                                      {VType::List, VType::Str, VType::Str})),
                                  {obj.val, a0.val, to_vstr(a1)});
                } else if (is_float) {
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_list_replace_value_float",
                                      VType::Int,
                                      {VType::List, VType::Float,
                                       VType::Float})),
                                  {obj.val, to_fp(a0), to_fp(a1)});
                } else {
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_list_replace_value", VType::Int,
                                      {VType::List, VType::Int, VType::Int})),
                                  {obj.val, to_i64(a0), to_i64(a1)});
                }
            }
            return {VType::Void, nullptr};
        }
        if (list_like && m->member == "shuffle") {
            llvm::Value* len = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_len", VType::Int, {VType::List})),
                {obj.val});
            llvm::Value* lo =
                c->args.size() >= 1 ? to_i64(gen_expr(c->args[0].get()))
                                    : B->getInt64(0);
            llvm::Value* hi =
                c->args.size() >= 2 ? to_i64(gen_expr(c->args[1].get()))
                                    : len;
            if (c->args.size() >= 3) {
                llvm::Value* seed =
                    to_i64(gen_expr(c->args[2].get()));
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_rng_seed", VType::Void,
                                  {VType::Int})),
                              {seed});
            }
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_list_shuffle_range", VType::Void,
                              {VType::List, VType::Int, VType::Int})),
                          {obj.val, lo, hi});
            return {VType::Void, nullptr};
        }
        if (list_like && m->member == "clear") {
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_clear", VType::Void, {VType::List})),
                {obj.val});
            return {VType::Void, nullptr};
        }
        if (list_like && m->member == "reverse") {
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_reverse", VType::Void, {VType::List})),
                {obj.val});
            return {VType::Void, nullptr};
        }
        if (list_like &&
            (m->member == "contains" || m->member == "find" ||
             m->member == "count" || m->member == "remove") &&
            !c->args.empty()) {
            LVal needle = gen_expr(c->args[0].get());
            const bool is_str = obj.elem_type == VType::Str ||
                                 obj.type == VType::StrList;
            const bool is_float = obj.elem_type == VType::Float;
            const char* fn = nullptr;
            VType ret = VType::Int;
            if (m->member == "contains") {
                fn = is_str     ? "vor_list_find_str"
                     : is_float ? "vor_list_find_float"
                                : "vor_list_find";
            } else if (m->member == "find") {
                fn = is_str     ? "vor_list_find_str"
                     : is_float ? "vor_list_find_float"
                                : "vor_list_find";
            } else if (m->member == "count") {
                fn = is_str     ? "vor_list_count_str"
                     : is_float ? "vor_list_count_float"
                                : "vor_list_count";
            } else {
                fn = is_str     ? "vor_list_remove_str"
                     : is_float ? "vor_list_remove_float"
                                : "vor_list_remove";
            }
            std::vector<VType> params{VType::List, VType::Int};
            llvm::Value* key = to_i64(needle);
            if (is_str) {
                params = {VType::List, VType::Str};
                key = needle.val;
            } else if (is_float) {
                params = {VType::List, VType::Float};
                key = to_fp(needle);
            }
            if (m->member == "remove") {
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(
                        decl_vor(fn, VType::Int, params)),
                    {obj.val, key});
                return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
            }
            llvm::Value* r = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(fn, VType::Int, params)),
                {obj.val, key});
            if (m->member == "contains")
                return {VType::Bool, B->CreateICmpNE(r, B->getInt64(-1))};
            return {VType::Int, r};
        }
        if (list_like && m->member == "slice") {
            llvm::Value* len = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_len", VType::Int, {VType::List})),
                {obj.val});
            llvm::Value* lo = c->args.size() >= 1
                                  ? to_i64(gen_expr(c->args[0].get()))
                                  : B->getInt64(0);
            llvm::Value* hi = c->args.size() >= 2
                                  ? to_i64(gen_expr(c->args[1].get()))
                                  : len;
            llvm::Value* r = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_slice", VType::List,
                    {VType::List, VType::Int, VType::Int})),
                {obj.val, lo, hi});
            LVal out{obj.type == VType::StrList ? VType::StrList : VType::List,
                     r};
            out.elem_type = obj.elem_type;
            return out;
        }
        if (list_like && m->member == "copy") {
            llvm::Value* r = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_copy", VType::List, {VType::List})),
                {obj.val});
            LVal out{obj.type == VType::StrList ? VType::StrList : VType::List,
                     r};
            out.elem_type = obj.elem_type;
            return out;
        }
        if (list_like &&
            (m->member == "sum" || m->member == "mean")) {
            llvm::Value* len = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_len", VType::Int, {VType::List})),
                {obj.val});
            llvm::Value* lo = c->args.size() >= 1
                                  ? to_i64(gen_expr(c->args[0].get()))
                                  : B->getInt64(0);
            llvm::Value* hi = c->args.size() >= 2
                                  ? to_i64(gen_expr(c->args[1].get()))
                                  : len;
            const bool is_float = obj.elem_type == VType::Float;
            const char* fn;
            VType rt;
            if (m->member == "sum") {
                fn = is_float ? "vor_list_sum_float_as_int_range"
                              : "vor_list_sum_range";
                rt = VType::Int;
            } else {
                fn = is_float ? "vor_list_mean_float_range"
                              : "vor_list_mean_int_range";
                rt = VType::Float;
            }
            llvm::Value* r = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    fn, rt, {VType::List, VType::Int, VType::Int})),
                {obj.val, lo, hi});
            return {rt, r};
        }
        if (list_like && m->member == "sort") {
            const bool str_elems = obj.type == VType::StrList ||
                                   obj.elem_type == VType::Str;
            const bool float_elems = obj.elem_type == VType::Float;
            const Expr* cmp_expr = nullptr;
            if (c->args.size() >= 3) {
                cmp_expr = c->args[2].get();
            } else {
                for (const auto& [name, expr] : c->kwargs)
                    if (name == "cmp") cmp_expr = expr.get();
            }
            // Integer lists use the optimized runtime sort. Other known
            // element types are handled below with typed comparisons.
            if (!cmp_expr && c->args.empty() && c->kwargs.empty() &&
                !str_elems && !float_elems) {
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_sort", VType::Void,
                        {VType::List, VType::Int})),
                    {obj.val, B->getInt64(0)});
                return {VType::Void, nullptr};
            }
            llvm::Value* len = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_len", VType::Int, {VType::List})),
                {obj.val});
            llvm::Value* lo = c->args.size() >= 1
                                  ? to_i64(gen_expr(c->args[0].get()))
                                  : B->getInt64(0);
            llvm::Value* hi = c->args.size() >= 2
                                  ? to_i64(gen_expr(c->args[1].get()))
                                  : len;

            // Resolve the comparator once. Lambda values are called through
            // their closure pointer; named functions use the direct ABI.
            llvm::Value* closure = nullptr;
            llvm::Function* direct_fn = nullptr;
            const LambdaExpr* lambda = nullptr;
            const FunctionDefStmt* fn_def = nullptr;
            VType cmp_ret = VType::Int;
            std::vector<VType> cmp_params;
            if (cmp_expr) {
                if (cmp_expr->kind == ExprKind::Lambda) {
                    lambda = static_cast<const LambdaExpr*>(cmp_expr);
                    // Comparator parameters take the list element type. Set
                    // this before generating the body so len(a) lowers safely.
                    VType hint_elem = obj.elem_type;
                    if (hint_elem == VType::Void && str_elems)
                        hint_elem = VType::Str;
                    if (hint_elem != VType::Void) {
                        auto& hints = lambda_param_hints_[lambda];
                        hints.assign(lambda->params.size(), VType::Void);
                        for (size_t pi = 0; pi < hints.size() && pi < 2; ++pi)
                            if (!lambda->params[pi]->type)
                                hints[pi] = hint_elem;
                    }
                    LVal cl = gen_expr(cmp_expr);
                    closure = cl.val;
                    cmp_ret = lambda_ret_types_.count(lambda)
                                  ? lambda_ret_types_[lambda]
                                  : VType::Int;
                    for (auto& p : lambda->params)
                        cmp_params.push_back(param_type(*p));
                    auto pit = lambda_param_types_.find(lambda);
                    if (pit != lambda_param_types_.end())
                        cmp_params = pit->second;
                } else if (cmp_expr->kind == ExprKind::Identifier) {
                    std::string cn =
                        static_cast<const IdentifierExpr*>(cmp_expr)->name;
                    LVal cv;
                    if (lookup_var(cn, cv) && cv.type == VType::Closure) {
                        closure = cv.slot
                                      ? B->CreateLoad(B->getPtrTy(), cv.slot)
                                      : cv.val;
                        lambda = cv.lambda;
                        if (lambda) {
                            cmp_ret = lambda_ret_types_.count(lambda)
                                          ? lambda_ret_types_[lambda]
                                          : VType::Int;
                            auto pit = lambda_param_types_.find(lambda);
                            if (pit != lambda_param_types_.end())
                                cmp_params = pit->second;
                            else
                                for (auto& p : lambda->params)
                                    cmp_params.push_back(param_type(*p));
                        }
                    } else {
                        direct_fn = mod_->getFunction(cn);
                        auto dit = fn_defs_.find(cn);
                        if (direct_fn && dit != fn_defs_.end()) {
                            fn_def = dit->second;
                            cmp_ret = fn_ret_of(cn);
                            auto pit = fn_param_types_.find(cn);
                            for (size_t i = 0; i < fn_def->params.size(); ++i) {
                                VType t = param_type(*fn_def->params[i]);
                                if (pit != fn_param_types_.end() &&
                                    i < pit->second.size() &&
                                    !fn_def->params[i]->type)
                                    t = pit->second[i];
                                cmp_params.push_back(t);
                            }
                        }
                    }
                }
                if (!closure && !direct_fn)
                    throw std::runtime_error(
                        "list.sort: cmp must be a function or lambda");
                if (cmp_params.size() < 2)
                    throw std::runtime_error(
                        "list.sort: cmp must accept two arguments");
            }

            auto raw_to_arg = [&](llvm::Value* raw, VType want) {
                if (want == VType::Str)
                    return B->CreateIntToPtr(raw, B->getPtrTy(), "cmp.str");
                if (want == VType::Float)
                    return B->CreateBitCast(raw, B->getDoubleTy(), "cmp.f");
                if (want == VType::Bool)
                    return B->CreateICmpNE(raw, B->getInt64(0), "cmp.b");
                return raw;
            };
            auto emit_less = [&](llvm::Value* a, llvm::Value* b) {
                if (!cmp_expr) {
                    if (str_elems) {
                        llvm::Value* as = B->CreateIntToPtr(
                            a, B->getPtrTy(), "sort.a.str");
                        llvm::Value* bs = B->CreateIntToPtr(
                            b, B->getPtrTy(), "sort.b.str");
                        llvm::Value* ord = B->CreateCall(
                            llvm::cast<llvm::Function>(declare_runtime(
                                "vor_str_cmp", B->getInt32Ty(),
                                {B->getPtrTy(), B->getPtrTy()})),
                            {as, bs}, "sort.cmp");
                        return B->CreateICmpSLT(ord, B->getInt32(0),
                                                "sort.strlt");
                    }
                    if (float_elems) {
                        llvm::Value* af = B->CreateBitCast(
                            a, B->getDoubleTy(), "sort.a.f");
                        llvm::Value* bf = B->CreateBitCast(
                            b, B->getDoubleTy(), "sort.b.f");
                        return B->CreateFCmpOLT(af, bf, "sort.flt");
                    }
                    return B->CreateICmpSLT(a, b, "sort.lt");
                }
                std::vector<llvm::Value*> args;
                std::vector<llvm::Type*> types;
                VType at = cmp_params.size() > 0 ? cmp_params[0] : VType::Int;
                VType bt = cmp_params.size() > 1 ? cmp_params[1] : VType::Int;
                args.push_back(raw_to_arg(a, at));
                args.push_back(raw_to_arg(b, bt));
                llvm::Value* result = nullptr;
                if (direct_fn) {
                    std::vector<llvm::Value*> call_args{
                        llvm::ConstantPointerNull::get(B->getPtrTy())};
                    call_args.insert(call_args.end(), args.begin(), args.end());
                    result = B->CreateCall(direct_fn, call_args, "cmp.res");
                } else {
                    auto* clI64 = B->CreateBitCast(
                        closure, B->getInt64Ty()->getPointerTo());
                    llvm::Value* fnraw = B->CreateLoad(
                        B->getInt64Ty(),
                        B->CreateGEP(B->getInt64Ty(), clI64,
                                     B->getInt64(0)));
                    types.push_back(B->getPtrTy());
                    types.push_back(llvm_type(at));
                    types.push_back(llvm_type(bt));
                    auto* ft = llvm::FunctionType::get(llvm_type(cmp_ret), types,
                                                       false);
                    llvm::Value* fn =
                        B->CreateIntToPtr(fnraw, ft->getPointerTo());
                    std::vector<llvm::Value*> call_args{closure};
                    call_args.insert(call_args.end(), args.begin(), args.end());
                    result = B->CreateCall(ft, fn, call_args, "cmp.res");
                }
                llvm::Value* as_i64 = to_i64(LVal{cmp_ret, result});
                // Match the interpreter: comparator true is represented by 1.
                return B->CreateICmpEQ(as_i64, B->getInt64(1), "cmp.before");
            };

            // Bubble sort over [lo, hi). It keeps the IR simple and avoids
            // exposing comparator callbacks through the C runtime.
            llvm::Function* F = cur_bb()->getParent();
            llvm::AllocaInst* i = make_alloca(VType::Int, F, "sort.i");
            llvm::AllocaInst* j = make_alloca(VType::Int, F, "sort.j");
            B->CreateStore(B->getInt64(0), i);
            llvm::Value* range = B->CreateSub(hi, lo, "sort.range");
            auto* outer_cond =
                llvm::BasicBlock::Create(B->getContext(), "sort.oc", F);
            auto* outer_body =
                llvm::BasicBlock::Create(B->getContext(), "sort.ob", F);
            auto* inner_cond =
                llvm::BasicBlock::Create(B->getContext(), "sort.ic", F);
            auto* inner_body =
                llvm::BasicBlock::Create(B->getContext(), "sort.ib", F);
            auto* do_swap =
                llvm::BasicBlock::Create(B->getContext(), "sort.sw", F);
            auto* skip_swap =
                llvm::BasicBlock::Create(B->getContext(), "sort.nosw", F);
            auto* inner_inc =
                llvm::BasicBlock::Create(B->getContext(), "sort.ii", F);
            auto* outer_inc =
                llvm::BasicBlock::Create(B->getContext(), "sort.oi", F);
            auto* end =
                llvm::BasicBlock::Create(B->getContext(), "sort.end", F);
            B->CreateBr(outer_cond);

            B->SetInsertPoint(outer_cond);
            llvm::Value* iv = B->CreateLoad(B->getInt64Ty(), i);
            B->CreateCondBr(B->CreateICmpSLT(iv, range), outer_body, end);

            B->SetInsertPoint(outer_body);
            B->CreateStore(lo, j);
            B->CreateBr(inner_cond);

            B->SetInsertPoint(inner_cond);
            llvm::Value* jv = B->CreateLoad(B->getInt64Ty(), j);
            llvm::Value* iv2 = B->CreateLoad(B->getInt64Ty(), i);
            llvm::Value* limit = B->CreateSub(
                B->CreateSub(hi, B->getInt64(1)), iv2, "sort.limit");
            B->CreateCondBr(B->CreateICmpSLT(jv, limit), inner_body, outer_inc);

            auto get_el = [&](llvm::Value* idx) {
                return B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_get", VType::Int,
                        {VType::List, VType::Int})),
                    {obj.val, idx}, "sort.el");
            };
            auto set_el = [&](llvm::Value* idx, llvm::Value* value) {
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_set", VType::Void,
                        {VType::List, VType::Int, VType::Int})),
                    {obj.val, idx, value});
            };

            B->SetInsertPoint(inner_body);
            llvm::Value* jv2 = B->CreateLoad(B->getInt64Ty(), j);
            llvm::Value* jn = B->CreateAdd(jv2, B->getInt64(1));
            llvm::Value* a = get_el(jv2);
            llvm::Value* b = get_el(jn);
            // If b belongs before a, exchange the two slots.
            B->CreateCondBr(emit_less(b, a), do_swap, skip_swap);

            B->SetInsertPoint(do_swap);
            set_el(jv2, b);
            set_el(jn, a);
            B->CreateBr(inner_inc);

            B->SetInsertPoint(skip_swap);
            B->CreateBr(inner_inc);

            B->SetInsertPoint(inner_inc);
            llvm::Value* jv3 = B->CreateLoad(B->getInt64Ty(), j);
            B->CreateStore(B->CreateAdd(jv3, B->getInt64(1)), j);
            B->CreateBr(inner_cond);

            B->SetInsertPoint(outer_inc);
            llvm::Value* iv3 = B->CreateLoad(B->getInt64Ty(), i);
            B->CreateStore(B->CreateAdd(iv3, B->getInt64(1)), i);
            B->CreateBr(outer_cond);

            B->SetInsertPoint(end);
            return {VType::Void, nullptr};
        }
        if ((list_like || obj.type == VType::StrListList) &&
            (m->member == "len" || m->member == "length")) {
            llvm::Value* fn =
                decl_vor("vor_list_len", VType::Int, {VType::List});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {obj.val})};
        }
        if (obj.type == VType::Str &&
            (m->member == "len" || m->member == "length")) {
            llvm::Value* fn =
                decl_vor("vor_str_len", VType::Int, {VType::Str});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {obj.val})};
        }
        if (obj.type == VType::Str &&
            (m->member == "find" || m->member == "count") &&
            !c->args.empty()) {
            llvm::Value* needle = to_vstr(gen_expr(c->args[0].get()));
            const char* rf =
                m->member == "find" ? "vor_str_find" : "vor_str_count";
            llvm::Value* fn = decl_vor(
                rf, VType::Int, {VType::Str, VType::Str});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {obj.val, needle})};
        }
        if (obj.type == VType::Str && m->member == "to_list") {
            // Expand bytes into a list of char-valued slots.
            llvm::Value* len = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_len", VType::Int, {VType::Str})),
                {obj.val});
            llvm::Value* out = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_new", VType::List, {})),
                {});
            llvm::Function* F = cur_bb()->getParent();
            llvm::AllocaInst* i =
                make_alloca(VType::Int, F, "str.tolist.i");
            B->CreateStore(B->getInt64(0), i);
            llvm::BasicBlock* cond = llvm::BasicBlock::Create(
                B->getContext(), "str.tolist.cond", F);
            llvm::BasicBlock* body = llvm::BasicBlock::Create(
                B->getContext(), "str.tolist.body", F);
            llvm::BasicBlock* end = llvm::BasicBlock::Create(
                B->getContext(), "str.tolist.end", F);
            B->CreateBr(cond);
            B->SetInsertPoint(cond);
            llvm::Value* iv = B->CreateLoad(B->getInt64Ty(), i);
            B->CreateCondBr(B->CreateICmpSLT(iv, len), body, end);
            B->SetInsertPoint(body);
            llvm::Value* ch = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_char_at", VType::Char,
                    {VType::Str, VType::Int})),
                {obj.val, iv});
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_push", VType::Void,
                    {VType::List, VType::Int})),
                {out, ch});
            B->CreateStore(B->CreateAdd(iv, B->getInt64(1)), i);
            B->CreateBr(cond);
            B->SetInsertPoint(end);
            LVal r{VType::List, out};
            r.elem_type = VType::Char;
            return r;
        }
        // Mutating string methods: the runtime returns a new VStr*, which is
        // stored back through the receiver identifier when possible.
        if (obj.type == VType::Str &&
            (m->member == "append" || m->member == "erase" ||
             m->member == "replace")) {
            std::string recv_name;
            llvm::Value* recv_slot = nullptr;
            if (m->object->kind == ExprKind::Identifier) {
                recv_name =
                    static_cast<const IdentifierExpr*>(m->object.get())->name;
                LVal target;
                if (lookup_var(recv_name, target) && target.slot &&
                    !target.is_const)
                    recv_slot = target.slot;
            }
            auto store_back = [&](llvm::Value* value) -> LVal {
                if (recv_slot) B->CreateStore(value, recv_slot);
                return {VType::Void, nullptr};
            };
            if (m->member == "append" && !c->args.empty()) {
                LVal a0 = gen_expr(c->args[0].get());
                llvm::Value* len = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_len", VType::Int, {VType::Str})),
                    {obj.val});
                if (c->args.size() >= 2) {
                    LVal a1 = gen_expr(c->args[1].get());
                    const bool char_count_form =
                        (a0.type == VType::Char ||
                         a0.type == VType::Unichar ||
                         a0.type == VType::Int ||
                         a0.type == VType::UInt) &&
                        (a1.type == VType::Int || a1.type == VType::UInt);
                    if (char_count_form) {
                        llvm::Value* pos =
                            c->args.size() >= 3
                                ? to_i64(gen_expr(c->args[2].get()))
                                : len;
                        llvm::Value* r = B->CreateCall(
                            llvm::cast<llvm::Function>(decl_vor(
                                "vor_str_insert_char", VType::Str,
                                {VType::Str, VType::Int, VType::Int,
                                 VType::Int})),
                            {obj.val, to_i64(a0), a1.val, pos});
                        return store_back(r);
                    }
                    llvm::Value* pos = a1.val;
                    llvm::Value* text = to_vstr(a0);
                    llvm::Value* r = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_str_insert", VType::Str,
                            {VType::Str, VType::Str, VType::Int})),
                        {obj.val, text, pos});
                    return store_back(r);
                }
                llvm::Value* text = to_vstr(a0);
                llvm::Value* pos = len;
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_insert", VType::Str,
                        {VType::Str, VType::Str, VType::Int})),
                    {obj.val, text, pos});
                return store_back(r);
            }
            if (m->member == "erase") {
                llvm::Value* len = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_len", VType::Int, {VType::Str})),
                    {obj.val});
                llvm::Value* last = B->CreateSub(len, B->getInt64(1));
                llvm::Value* left =
                    c->args.size() >= 1
                        ? to_i64(gen_expr(c->args[0].get()))
                        : B->getInt64(0);
                llvm::Value* right =
                    c->args.size() >= 2
                        ? to_i64(gen_expr(c->args[1].get()))
                        : last;
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_erase_range", VType::Str,
                        {VType::Str, VType::Int, VType::Int})),
                    {obj.val, left, right});
                return store_back(r);
            }
            if (m->member == "replace" && c->args.size() >= 2) {
                LVal a0 = gen_expr(c->args[0].get());
                if ((a0.type == VType::Int || a0.type == VType::UInt) &&
                    c->args.size() >= 3) {
                    llvm::Value* right =
                        to_i64(gen_expr(c->args[1].get()));
                    llvm::Value* repl =
                        to_vstr(gen_expr(c->args[2].get()));
                    llvm::Value* r = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_str_replace_range", VType::Str,
                            {VType::Str, VType::Int, VType::Int,
                             VType::Str})),
                        {obj.val, a0.val, right, repl});
                    return store_back(r);
                }
                llvm::Value* a = to_vstr(a0);
                llvm::Value* b = to_vstr(gen_expr(c->args[1].get()));
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_replace", VType::Str,
                        {VType::Str, VType::Str, VType::Str})),
                    {obj.val, a, b});
                return store_back(r);
            }
        }
        if (obj.type == VType::Str && m->member == "slice") {
            llvm::Value* len = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_str_len", VType::Int, {VType::Str})),
                {obj.val});
            llvm::Value* start =
                c->args.size() >= 1 ? to_i64(gen_expr(c->args[0].get()))
                                    : B->getInt64(0);
            llvm::Value* end =
                c->args.size() >= 2 ? to_i64(gen_expr(c->args[1].get())) : len;
            llvm::Value* fn = decl_vor(
                "vor_str_slice", VType::Str,
                {VType::Str, VType::Int, VType::Int});
            return {VType::Str,
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {obj.val, start, end})};
        }
        // dict 方法：len / contains / get / get_str
        if (obj.type == VType::Dict) {
            if (m->member == "len" || m->member == "length") {
                llvm::Value* fn =
                    decl_vor("vor_dict_len", VType::Int, {VType::Dict});
                return {
                    VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {obj.val})};
            }
            if (m->member == "has" || m->member == "contains") {
                LVal k = gen_expr(c->args[0].get());
                const char* f = k.type == VType::Str ? "vor_dict_contains_str"
                                                     : "vor_dict_contains_int";
                llvm::Value* fn =
                    decl_vor(f, VType::Int,
                             k.type == VType::Str
                                 ? std::vector<VType>{VType::Dict, VType::Str}
                                 : std::vector<VType>{VType::Dict, VType::Int});
                llvm::Value* r = B->CreateCall(llvm::cast<llvm::Function>(fn),
                                               {obj.val, k.val});
                return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
            }
            if (m->member == "put" && c->args.size() >= 2) {
                LVal k = gen_expr(c->args[0].get());
                LVal v = gen_expr(c->args[1].get());
                const bool ks = (k.type == VType::Str);
                if (v.type == VType::Str) {
                    llvm::Value* fn = decl_vor(
                        ks ? "vor_dict_set_str_vstr" : "vor_dict_set_int_vstr",
                        VType::Void,
                        ks ? std::vector<VType>{VType::Dict, VType::Str,
                                                VType::Str}
                           : std::vector<VType>{VType::Dict, VType::Int,
                                                VType::Str});
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {obj.val, k.val, v.val});
                } else {
                    llvm::Value* fn =
                        decl_vor(ks ? "vor_dict_set_str" : "vor_dict_set_int",
                                 VType::Void,
                                 ks ? std::vector<VType>{VType::Dict,
                                                         VType::Str, VType::Int}
                                    : std::vector<VType>{
                                          VType::Dict, VType::Int, VType::Int});
                    B->CreateCall(llvm::cast<llvm::Function>(fn),
                                  {obj.val, k.val, to_i64(v)});
                }
                return {VType::Void, nullptr};
            }
            if (m->member == "get" && !c->args.empty()) {
                LVal k = gen_expr(c->args[0].get());
                const bool ks = k.type == VType::Str;
                if (c->args.size() >= 2) {
                    LVal def = gen_expr(c->args[1].get());
                    const bool vs = def.type == VType::Str;
                    const char* cf = ks ? "vor_dict_contains_str"
                                        : "vor_dict_contains_int";
                    llvm::Value* contains = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            cf, VType::Int,
                            ks ? std::vector<VType>{VType::Dict, VType::Str}
                               : std::vector<VType>{VType::Dict, VType::Int})),
                        {obj.val, k.val});
                    const char* gf =
                        vs ? (ks ? "vor_dict_get_str_vstr"
                                 : "vor_dict_get_int_vstr")
                           : (ks ? "vor_dict_get_str" : "vor_dict_get_int");
                    llvm::Value* got = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            gf, vs ? VType::Str : VType::Int,
                            ks ? std::vector<VType>{VType::Dict, VType::Str}
                               : std::vector<VType>{VType::Dict, VType::Int})),
                        {obj.val, k.val});
                    llvm::Value* dval = vs ? def.val : to_i64(def);
                    llvm::Value* present = B->CreateICmpNE(
                        contains, B->getInt64(0), "dict.has");
                    return {vs ? VType::Str : VType::Int,
                            B->CreateSelect(present, got, dval, "dict.get")};
                }
                const char* f = ks ? "vor_dict_get_str" : "vor_dict_get_int";
                llvm::Value* fn =
                    decl_vor(f, VType::Int,
                             ks ? std::vector<VType>{VType::Dict, VType::Str}
                                : std::vector<VType>{VType::Dict, VType::Int});
                return {VType::Int,
                        B->CreateCall(llvm::cast<llvm::Function>(fn),
                                      {obj.val, k.val})};
            }
            if (m->member == "get_str" && !c->args.empty()) {
                LVal k = gen_expr(c->args[0].get());
                const char* f = k.type == VType::Str ? "vor_dict_get_str_vstr"
                                                     : "vor_dict_get_int_vstr";
                llvm::Value* fn =
                    decl_vor(f, VType::Str,
                             k.type == VType::Str
                                 ? std::vector<VType>{VType::Dict, VType::Str}
                                 : std::vector<VType>{VType::Dict, VType::Int});
                return {VType::Str,
                        B->CreateCall(llvm::cast<llvm::Function>(fn),
                                      {obj.val, k.val})};
            }
            if (m->member == "erase" && !c->args.empty()) {
                LVal k = gen_expr(c->args[0].get());
                const bool ks = k.type == VType::Str;
                const char* f =
                    ks ? "vor_dict_erase_str" : "vor_dict_erase_int";
                llvm::Value* fn = decl_vor(
                    f, VType::Int,
                    ks ? std::vector<VType>{VType::Dict, VType::Str}
                       : std::vector<VType>{VType::Dict, VType::Int});
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(fn), {obj.val, k.val});
                return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
            }
            if (m->member == "pop" && !c->args.empty()) {
                LVal k = gen_expr(c->args[0].get());
                const bool ks = k.type == VType::Str;
                const bool has_def = c->args.size() >= 2;
                LVal def;
                bool vs = false;
                if (has_def) {
                    def = gen_expr(c->args[1].get());
                    vs = def.type == VType::Str;
                }
                const char* rf =
                    vs ? (ks ? "vor_dict_pop_str_vstr"
                             : "vor_dict_pop_int_vstr")
                       : (ks ? "vor_dict_pop_str" : "vor_dict_pop_int");
                std::vector<VType> params{
                    VType::Dict, ks ? VType::Str : VType::Int, VType::Int,
                    vs ? VType::Str : VType::Int};
                llvm::Value* dval =
                    !has_def
                        ? (vs ? static_cast<llvm::Value*>(
                                    llvm::ConstantPointerNull::get(
                                        B->getPtrTy()))
                              : static_cast<llvm::Value*>(B->getInt64(0)))
                        : (vs ? def.val : to_i64(def));
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, vs ? VType::Str : VType::Int, params)),
                    {obj.val, k.val, B->getInt64(has_def ? 1 : 0), dval});
                return {vs ? VType::Str : VType::Int, r};
            }
            if (m->member == "setdefault" && !c->args.empty()) {
                LVal k = gen_expr(c->args[0].get());
                const bool ks = k.type == VType::Str;
                const bool has_def = c->args.size() >= 2;
                LVal def;
                bool vs = false;
                if (has_def) {
                    def = gen_expr(c->args[1].get());
                    vs = def.type == VType::Str;
                }
                const char* rf =
                    vs ? (ks ? "vor_dict_setdefault_str_vstr"
                             : "vor_dict_setdefault_int_vstr")
                       : (ks ? "vor_dict_setdefault_str_int"
                             : "vor_dict_setdefault_int_int");
                std::vector<VType> params{
                    VType::Dict, ks ? VType::Str : VType::Int,
                    vs ? VType::Str : VType::Int};
                llvm::Value* dval =
                    !has_def
                        ? (vs ? static_cast<llvm::Value*>(
                                    llvm::ConstantPointerNull::get(
                                        B->getPtrTy()))
                              : static_cast<llvm::Value*>(B->getInt64(0)))
                        : (vs ? def.val : to_i64(def));
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, vs ? VType::Str : VType::Int, params)),
                    {obj.val, k.val, dval});
                return {vs ? VType::Str : VType::Int, r};
            }
            if (m->member == "keys" || m->member == "values") {
                VType kt = obj.elem_params.size() > 0 ? obj.elem_params[0]
                                                      : VType::Int;
                VType vt = obj.elem_params.size() > 1 ? obj.elem_params[1]
                                                      : VType::Int;
                const bool keys = m->member == "keys";
                const bool is_str = keys ? kt == VType::Str : vt == VType::Str;
                const char* rf = keys ? (is_str ? "vor_dict_keys_str"
                                                : "vor_dict_keys_int")
                                      : (is_str ? "vor_dict_values_str"
                                                : "vor_dict_values_int");
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, VType::List, {VType::Dict})),
                    {obj.val});
                LVal out{is_str ? VType::StrList : VType::List, r};
                out.elem_type = is_str ? VType::Str : VType::Int;
                return out;
            }
            if (m->member == "items") {
                VType kt = obj.elem_params.size() > 0 ? obj.elem_params[0]
                                                      : VType::Int;
                VType vt = obj.elem_params.size() > 1 ? obj.elem_params[1]
                                                      : VType::Int;
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_items", VType::List,
                        {VType::Dict, VType::Int, VType::Int})),
                    {obj.val, B->getInt64(kt == VType::Str ? 1 : 0),
                     B->getInt64(vt == VType::Str ? 1 : 0)});
                LVal out{VType::List, r};
                out.elem_type = VType::Pair;
                out.elem_params = {kt, vt};
                return out;
            }
            if (m->member == "popitem") {
                VType kt = obj.elem_params.size() > 0 ? obj.elem_params[0]
                                                      : VType::Int;
                VType vt = obj.elem_params.size() > 1 ? obj.elem_params[1]
                                                      : VType::Int;
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_popitem", VType::Pair, {VType::Dict})),
                    {obj.val});
                LVal out{VType::Pair, r};
                out.elem_params = {kt, vt};
                return out;
            }
            if (m->member == "fromkeys" && !c->args.empty()) {
                LVal keys = gen_expr(c->args[0].get());
                const bool ks = keys.type == VType::StrList ||
                                keys.elem_type == VType::Str;
                llvm::Value* def = B->getInt64(0);
                bool vs = false;
                if (c->args.size() >= 2) {
                    LVal dv = gen_expr(c->args[1].get());
                    vs = dv.type == VType::Str;
                    def = vs ? dv.val : to_i64(dv);
                }
                const char* rf =
                    ks ? "vor_dict_fromkeys_str" : "vor_dict_fromkeys_int";
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, VType::Dict,
                        {VType::List, vs ? VType::Str : VType::Int})),
                    {keys.val, def});
                LVal out{VType::Dict, r};
                out.elem_params = {ks ? VType::Str : VType::Int,
                                   vs ? VType::Str : VType::Int};
                return out;
            }
            if (m->member == "clear") {
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_clear", VType::Void, {VType::Dict})),
                    {obj.val});
                return {VType::Void, nullptr};
            }
            if (m->member == "empty") {
                llvm::Value* n = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_len", VType::Int, {VType::Dict})),
                    {obj.val});
                return {VType::Bool,
                        B->CreateICmpEQ(n, B->getInt64(0), "dict.empty")};
            }
            if (m->member == "copy") {
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_copy", VType::Dict, {VType::Dict})),
                    {obj.val});
                return {VType::Dict, r};
            }
            if (m->member == "update" && !c->args.empty()) {
                LVal other = gen_expr(c->args[0].get());
                if (other.type != VType::Dict)
                    throw std::runtime_error(
                        "dict.update expects another dict");
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_update", VType::Void,
                        {VType::Dict, VType::Dict})),
                    {obj.val, other.val});
                return {VType::Void, nullptr};
            }
        }
        // stack / queue methods (i64 elements; shared VList storage).
        if (obj.type == VType::Stack || obj.type == VType::Queue) {
            const bool is_stack = obj.type == VType::Stack;
            if (m->member == "push" && !c->args.empty()) {
                llvm::Value* v = to_i64(gen_expr(c->args[0].get()));
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_push", VType::Void,
                        {VType::List, VType::Int})),
                    {obj.val, v});
                return {VType::Void, nullptr};
            }
            if (m->member == "pop" ||
                (is_stack && m->member == "top") ||
                (!is_stack &&
                 (m->member == "front" || m->member == "back"))) {
                const char* rf =
                    m->member == "pop"
                        ? (is_stack ? "vor_stack_pop" : "vor_queue_pop")
                        : m->member == "top"
                              ? "vor_stack_top"
                              : (m->member == "front" ? "vor_queue_front"
                                                      : "vor_queue_back");
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, VType::Int, {VType::List})),
                    {obj.val});
                return {VType::Int, r};
            }
            if (m->member == "empty") {
                llvm::Value* n = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_len", VType::Int, {VType::List})),
                    {obj.val});
                return {VType::Bool,
                        B->CreateICmpEQ(n, B->getInt64(0), "cq.empty")};
            }
            if (m->member == "len" || m->member == "length") {
                llvm::Value* n = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_len", VType::Int, {VType::List})),
                    {obj.val});
                return {VType::Int, n};
            }
            if (m->member == "clear") {
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_clear", VType::Void, {VType::List})),
                    {obj.val});
                return {VType::Void, nullptr};
            }
            if (m->member == "contains" && !c->args.empty()) {
                llvm::Value* v = to_i64(gen_expr(c->args[0].get()));
                llvm::Value* at = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_find", VType::Int,
                        {VType::List, VType::Int})),
                    {obj.val, v});
                return {VType::Bool,
                        B->CreateICmpNE(at, B->getInt64(-1), "cq.has")};
            }
            if (m->member == "copy") {
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_copy", VType::List, {VType::List})),
                    {obj.val});
                return {obj.type, r};
            }
        }
        // bin methods: append/erase/len/find/count/replace/slice/hex/decode.
        if (obj.type == VType::Bin) {
            auto arg_or = [&](size_t i, llvm::Value* fallback) {
                return i < c->args.size()
                           ? to_i64(gen_expr(c->args[i].get()))
                           : fallback;
            };
            if (m->member == "append" && !c->args.empty()) {
                LVal a0 = gen_expr(c->args[0].get());
                llvm::Value* n = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_len", VType::Int, {VType::Bin})),
                    {obj.val});
                llvm::Value* pos = arg_or(1, n);
                if (a0.type == VType::Bin) {
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_bin_append_bin", VType::Void,
                                      {VType::Bin, VType::Bin, VType::Int})),
                                  {obj.val, a0.val, pos});
                } else {
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_bin_append", VType::Void,
                                      {VType::Bin, VType::Int, VType::Int})),
                                  {obj.val, to_i64(a0), pos});
                }
                return {VType::Void, nullptr};
            }
            if (m->member == "erase") {
                llvm::Value* zero = B->getInt64(0);
                llvm::Value* n = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_len", VType::Int, {VType::Bin})),
                    {obj.val});
                llvm::Value* last = B->CreateSub(n, B->getInt64(1));
                llvm::Value* left = arg_or(0, zero);
                llvm::Value* right = arg_or(1, last);
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_bin_erase", VType::Void,
                                  {VType::Bin, VType::Int, VType::Int})),
                              {obj.val, left, right});
                return {VType::Void, nullptr};
            }
            if (m->member == "len" || m->member == "length") {
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_len", VType::Int, {VType::Bin})),
                    {obj.val});
                return {VType::UInt, r};
            }
            if (m->member == "find" && !c->args.empty()) {
                LVal p = gen_expr(c->args[0].get());
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_find", VType::Int, {VType::Bin, VType::Bin})),
                    {obj.val, p.val});
                return {VType::Int, r};
            }
            if (m->member == "count" && !c->args.empty()) {
                LVal p = gen_expr(c->args[0].get());
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_count", VType::Int, {VType::Bin, VType::Bin})),
                    {obj.val, p.val});
                return {VType::Int, r};
            }
            if (m->member == "replace" && c->args.size() >= 2) {
                LVal a0 = gen_expr(c->args[0].get());
                if ((a0.type == VType::Int || a0.type == VType::UInt) &&
                    c->args.size() >= 3) {
                    llvm::Value* left = a0.val;
                    llvm::Value* right =
                        to_i64(gen_expr(c->args[1].get()));
                    LVal repl = gen_expr(c->args[2].get());
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_bin_replace_range", VType::Void,
                                      {VType::Bin, VType::Int, VType::Int,
                                       VType::Bin})),
                                  {obj.val, left, right, repl.val});
                } else {
                    LVal oldp = a0;
                    LVal repl = gen_expr(c->args[1].get());
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_bin_replace_all", VType::Void,
                                      {VType::Bin, VType::Bin, VType::Bin})),
                                  {obj.val, oldp.val, repl.val});
                }
                return {VType::Void, nullptr};
            }
            if (m->member == "slice") {
                llvm::Value* zero = B->getInt64(0);
                llvm::Value* n = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_len", VType::Int, {VType::Bin})),
                    {obj.val});
                llvm::Value* start = arg_or(0, zero);
                llvm::Value* end = arg_or(1, n);
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_slice", VType::Bin,
                        {VType::Bin, VType::Int, VType::Int})),
                    {obj.val, start, end});
                return {VType::Bin, r};
            }
            if (m->member == "hex") {
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_hex", VType::Str, {VType::Bin})),
                    {obj.val});
                return {VType::Str, r};
            }
            if (m->member == "decode") {
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_bin_decode", VType::Str, {VType::Bin})),
                    {obj.val});
                return {VType::Str, r};
            }
        }
        // set / undset methods: insert/erase/contains/len/algebra. Both
        // reuse the sorted-list runtime; undset additionally accepts rehash.
        if (obj.type == VType::Set || obj.type == VType::UndSet) {
            if (m->member == "add" || m->member == "insert") {
                LVal v = gen_expr(c->args[0].get());
                llvm::Value* key = to_i64(v);
                const bool insert = m->member == "insert";
                llvm::Value* existed = nullptr;
                if (insert) {
                    existed = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_set_contains", VType::Int,
                            {VType::List, VType::Int})),
                        {obj.val, key});
                }
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_set_add", VType::Void, {VType::List, VType::Int})),
                    {obj.val, key});
                if (insert)
                    return {VType::Bool,
                            B->CreateICmpEQ(existed, B->getInt64(0))};
                return {VType::Void, nullptr};
            }
            if (m->member == "contains" || m->member == "has") {
                LVal v = gen_expr(c->args[0].get());
                llvm::Value* fn = decl_vor("vor_set_contains", VType::Int,
                                           {VType::List, VType::Int});
                llvm::Value* r = B->CreateCall(llvm::cast<llvm::Function>(fn),
                                               {obj.val, to_i64(v)});
                return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
            }
            if (m->member == "len" || m->member == "length") {
                llvm::Value* fn =
                    decl_vor("vor_set_len", VType::Int, {VType::List});
                return {
                    VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {obj.val})};
            }
            if (m->member == "remove" || m->member == "erase") {
                LVal v = gen_expr(c->args[0].get());
                llvm::Value* key = to_i64(v);
                const bool erase = m->member == "erase";
                if (erase) {
                    llvm::Value* r = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_set_contains", VType::Int,
                            {VType::List, VType::Int})),
                        {obj.val, key});
                    B->CreateCall(llvm::cast<llvm::Function>(
                                      decl_vor("vor_set_remove", VType::Void,
                                               {VType::List, VType::Int})),
                                  {obj.val, key});
                    return {VType::Bool,
                            B->CreateICmpNE(r, B->getInt64(0))};
                }
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_set_remove", VType::Void,
                                           {VType::List, VType::Int})),
                              {obj.val, key});
                return {VType::Void, nullptr};
            }
            if (m->member == "empty") {
                llvm::Value* n = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_set_len", VType::Int, {VType::List})),
                    {obj.val});
                return {VType::Bool,
                        B->CreateICmpEQ(n, B->getInt64(0), "set.empty")};
            }
            if (m->member == "clear") {
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_clear", VType::Void, {VType::List})),
                    {obj.val});
                return {VType::Void, nullptr};
            }
            if (m->member == "min" || m->member == "max") {
                const char* rf =
                    m->member == "min" ? "vor_set_min" : "vor_set_max";
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(
                        decl_vor(rf, VType::Int, {VType::List})),
                    {obj.val});
                return {VType::Int, r};
            }
            if (obj.type == VType::Set &&
                (m->member == "lower_bound" ||
                 m->member == "upper_bound")) {
                LVal v = gen_expr(c->args[0].get());
                const char* rf = m->member == "lower_bound"
                                     ? "vor_set_lower_bound"
                                     : "vor_set_upper_bound";
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, VType::Int, {VType::List, VType::Int})),
                    {obj.val, to_i64(v)});
                return {VType::Int, r};
            }
            if (m->member == "count" && !c->args.empty()) {
                LVal v = gen_expr(c->args[0].get());
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_set_count", VType::Int,
                        {VType::List, VType::Int})),
                    {obj.val, to_i64(v)});
                return {VType::Int, r};
            }
            if (m->member == "copy") {
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_set_copy", VType::Set, {VType::List})),
                    {obj.val});
                return {obj.type, r};
            }
            if (m->member == "rehash" && obj.type == VType::UndSet) {
                // The list-backed representation needs no rehashing.
                (void)c;
                return {VType::Void, nullptr};
            }
            if ((m->member == "union" || m->member == "intersection" ||
                 m->member == "difference" ||
                 m->member == "symmetric_difference") &&
                !c->args.empty()) {
                LVal other = gen_expr(c->args[0].get());
                const char* rf =
                    m->member == "union"
                        ? "vor_set_union"
                        : m->member == "intersection"
                              ? "vor_set_intersection"
                              : m->member == "difference"
                                    ? "vor_set_difference"
                                    : "vor_set_symmetric_difference";
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, VType::Set, {VType::List, VType::List})),
                    {obj.val, other.val});
                return {obj.type, r};
            }
            if ((m->member == "is_subset" || m->member == "is_superset" ||
                 m->member == "is_disjoint") &&
                !c->args.empty()) {
                LVal other = gen_expr(c->args[0].get());
                const char* rf = m->member == "is_subset"
                                     ? "vor_set_is_subset"
                                     : m->member == "is_superset"
                                           ? "vor_set_is_superset"
                                           : "vor_set_is_disjoint";
                llvm::Value* r = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        rf, VType::Int, {VType::List, VType::List})),
                    {obj.val, other.val});
                return {VType::Bool, B->CreateICmpNE(r, B->getInt64(0))};
            }
        }
        // tuple methods: len/get/swap
        if (obj.type == VType::Tuple &&
            (m->member == "len" || m->member == "length")) {
            llvm::Value* fn =
                decl_vor("vor_tuple_len", VType::Int, {VType::Tuple});
            return {VType::Int,
                    B->CreateCall(llvm::cast<llvm::Function>(fn), {obj.val})};
        }
        if (obj.type == VType::Tuple && m->member == "get" &&
            !c->args.empty()) {
            LVal idx = gen_expr(c->args[0].get());
            llvm::Value* raw = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_tuple_at_checked", VType::Int,
                    {VType::Tuple, VType::Int})),
                {obj.val, to_i64(idx)});
            VType ft = VType::Int;
            if (c->args[0]->kind == ExprKind::Literal) {
                const auto* lit =
                    static_cast<const LiteralExpr*>(c->args[0].get());
                if (lit->lit_kind == LiteralExpr::LitKind::Int &&
                    lit->int_val >= 0 &&
                    (size_t)lit->int_val < obj.elem_params.size())
                    ft = obj.elem_params[(size_t)lit->int_val];
            }
            if (ft == VType::Str)
                return {VType::Str,
                        B->CreateIntToPtr(raw, B->getPtrTy(), "tuple.get")};
            if (ft == VType::Float)
                return {VType::Float,
                        B->CreateBitCast(raw, B->getDoubleTy(), "tuple.getf")};
            return {ft, raw};
        }
        if ((obj.type == VType::Pair || obj.type == VType::Tuple) &&
            m->member == "swap" && !c->args.empty()) {
            LVal other = gen_expr(c->args[0].get());
            const bool isPair = obj.type == VType::Pair;
            llvm::Value* fn = decl_vor(
                isPair ? "vor_pair_swap" : "vor_tuple_swap", VType::Void,
                {isPair ? VType::Pair : VType::Tuple,
                 isPair ? VType::Pair : VType::Tuple});
            B->CreateCall(llvm::cast<llvm::Function>(fn),
                          {obj.val, other.val});
            return {VType::Void, nullptr};
        }
    }

    // 用户函数 / 闭包调用
    // 闭包调用：fname 是闭包变量时经函数指针间接调用（P3）
    {
        LVal cv;
        if (lookup_var(fname, cv) && cv.type == VType::Closure) {
            std::vector<llvm::Value*> args;
            std::vector<VType> argTypes;
            if (cv.lambda) {
                const auto& ps = cv.lambda->params;
                auto bound = bind_call_args(ps, c->args, c->kwargs, 0,
                                            "lambda");
                auto ptit = lambda_param_types_.find(cv.lambda);
                for (const auto& ba : bound) {
                    size_t i = ba.param_index;
                    VType want = param_type(*ps[i]);
                    if (ptit != lambda_param_types_.end() &&
                        i < ptit->second.size())
                        want = ptit->second[i];
                    args.push_back(coerce_arg(ba.value, want));
                    argTypes.push_back(want);
                }
            } else {
                if (!c->kwargs.empty())
                    throw std::runtime_error(
                        "keyword arguments require a statically known lambda");
                for (auto& a : c->args) {
                    LVal v = gen_expr(a.get());
                    args.push_back(v.val);
                    argTypes.push_back(v.type);
                }
            }
            llvm::Value* closure =
                cv.slot ? B->CreateLoad(B->getPtrTy(), cv.slot) : cv.val;
            llvm::Value* clI64 =
                B->CreateBitCast(closure, B->getInt64Ty()->getPointerTo());
            llvm::Value* fnraw = B->CreateLoad(
                B->getInt64Ty(),
                B->CreateGEP(B->getInt64Ty(), clI64, B->getInt64(0)));
            std::vector<llvm::Type*> ft;
            ft.push_back(B->getPtrTy());  // closure pointer
            std::vector<llvm::Value*> callArgs;
            callArgs.push_back(closure);
            VType retType = VType::Int;
            if (cv.lambda) {
                auto rit = lambda_ret_types_.find(cv.lambda);
                if (rit != lambda_ret_types_.end()) retType = rit->second;
                for (size_t i = 0; i < args.size(); ++i)
                    ft.push_back(llvm_type(argTypes[i]));
            } else {
                for (auto& t : argTypes) ft.push_back(llvm_type(t));
            }
            for (auto& a : args) callArgs.push_back(a);
            llvm::FunctionType* Ftype =
                llvm::FunctionType::get(llvm_type(retType), ft, false);
            llvm::Value* fn = B->CreateIntToPtr(fnraw, Ftype->getPointerTo());
            llvm::Value* r = B->CreateCall(Ftype, fn, callArgs, "call");
            return {retType, r};
        }
    }
    // 目标 Function（签名首参数为 closure 指针，普通调用传 null 占位）
    llvm::Function* callee = mod_->getFunction(fname);
    if (callee) {
        if (deleted_fns_.count(fname))
            throw std::runtime_error("function '" + fname +
                                     "' was deleted by del");
        auto dit = fn_defs_.find(fname);
        std::vector<llvm::Value*> callArgs;
        callArgs.push_back(llvm::ConstantPointerNull::get(B->getPtrTy()));
        std::vector<VType> argTypes;
        if (dit != fn_defs_.end()) {
            const auto& ps = dit->second->params;
            auto bound = bind_call_args(ps, c->args, c->kwargs, 0,
                                        "function '" + fname + "'");
            auto pit = fn_param_types_.find(fname);
            for (const auto& ba : bound) {
                size_t i = ba.param_index;
                VType want = param_type(*ps[i]);
                if (pit != fn_param_types_.end() && i < pit->second.size() &&
                    !ps[i]->type && !ps[i]->is_vararg)
                    want = pit->second[i];
                callArgs.push_back(coerce_arg(ba.value, want));
                argTypes.push_back(want);
            }
        } else {
            if (!c->kwargs.empty())
                throw std::runtime_error("unknown function '" + fname +
                                         "' does not accept keyword arguments");
            for (auto& a : c->args) {
                LVal v = gen_expr(a.get());
                callArgs.push_back(v.val);
                argTypes.push_back(v.type);
            }
            auto pit = fn_param_types_.find(fname);
            for (size_t i = 1; i < callArgs.size(); ++i) {
                size_t ai = i - 1;
                if (pit == fn_param_types_.end() || ai >= pit->second.size())
                    continue;
                VType want = pit->second[ai];
                LVal from{argTypes[ai], callArgs[i]};
                callArgs[i] = coerce_arg(from, want);
            }
        }
        llvm::Value* r = B->CreateCall(callee, callArgs, "call");
        LVal result{fn_ret_of(fname), r};
        auto rit = fn_ret_elem_params_.find(fname);
        if (rit != fn_ret_elem_params_.end())
            result.elem_params = rit->second;
        if (result.type == VType::Object && dit != fn_defs_.end())
            result.obj_class = ret_class_of(dit->second);
        return result;
    }
    // 未转发扩展模块调用（如 render3d./game2d. 等 P4
    // 按需裁减项）：明确报错而非崩溃
    if (fname.find('.') != std::string::npos) {
        throw std::runtime_error(
            "编译错误：不支持的模块调用 '" + fname +
            "'（编译器尚未转发该扩展模块，请改用解释器运行）");
    }
    if (!fname.empty()) {
        throw std::runtime_error(
            "unknown function or builtin '" + fname + "'" +
            vortex::suggest::did_you_mean(fname, ident_candidates()));
    }
    throw std::runtime_error(
        "unsupported method call on a non-identifier receiver");
}

VType Gen::fn_ret_of(const std::string& fnname) {
    auto it = fn_ret_map_.find(fnname);
    if (it != fn_ret_map_.end())
        return it->second;  // 用户函数：per-function 推断
    return fn_ret_;
}

// 静态推断表达式类型（不发射代码）。只覆盖能确定底型的常见形式；未知一律 Int。
VType Gen::infer_expr_type(const Expr* e) {
    if (!e) return VType::Int;
    switch (e->kind) {
        case ExprKind::Literal: {
            auto* l = static_cast<const LiteralExpr*>(e);
            switch (l->lit_kind) {
                case LiteralExpr::LitKind::Float:
                    return VType::Float;
                case LiteralExpr::LitKind::ExtFloat:
                    return VType::ExtFloat;
                case LiteralExpr::LitKind::String:
                case LiteralExpr::LitKind::UniString:
                    return VType::Str;
                case LiteralExpr::LitKind::Bool:
                    return VType::Bool;
                case LiteralExpr::LitKind::None:
                    return VType::None;
                default:
                    return VType::Int;
            }
        }
        case ExprKind::Identifier: {
            auto* id = static_cast<const IdentifierExpr*>(e);
            if (scan_fn_) {
                auto pit = fn_param_types_.find(scan_fn_->name);
                if (pit != fn_param_types_.end())
                    for (size_t i = 0; i < scan_fn_->params.size() &&
                                    i < pit->second.size();
                         ++i)
                        if (scan_fn_->params[i]->name == id->name)
                            return pit->second[i];
            }
            LVal v;
            if (lookup_var(id->name, v)) return v.type;
            auto git = top_level_types_.find(id->name);
            if (git != top_level_types_.end()) return git->second;
            return VType::Int;
        }
        case ExprKind::Cast: {
            auto* c = static_cast<const CastExpr*>(e);
            std::string t = c->target_type;
            if (t == "float" || t == "double") return VType::Float;
            if (t == "str" || t == "unistr") return VType::Str;
            if (t == "bin") return VType::Bin;
            if (t == "bool") return VType::Bool;
            if (t == "char") return VType::Char;
            if (t == "unichar") return VType::Unichar;
            if (t == "uint" || t == "ulong" || t == "ushort")
                return VType::UInt;
            return VType::Int;
        }
        case ExprKind::UnaryOp: {
            auto* u = static_cast<const UnaryOpExpr*>(e);
            if (u->op == "!" || u->op == "not") return VType::Bool;
            if (u->op == "~") {  // 解引用 Ref 按其 pointee（纯类型推断，不发码）
                if (u->operand->kind == ExprKind::Identifier) {
                    LVal v;
                    if (lookup_var(static_cast<const IdentifierExpr*>(
                                       u->operand.get())->name,
                                   v) &&
                        v.ref_pointee != VType::Void)
                        return v.ref_pointee;
                }
                return VType::Int;
            }
            if (u->op == "@") return VType::Ref;
            return infer_expr_type(u->operand.get());
        }
        case ExprKind::BinaryOp: {
            auto* b = static_cast<const BinaryOpExpr*>(e);
            VType l = infer_expr_type(b->left.get());
            VType r = infer_expr_type(b->right.get());
            const std::string& op = b->op;
            if (op == "==" || op == "!=" || op == "<" || op == ">" ||
                op == "<=" || op == ">=" || op == "&&" || op == "||" ||
                op == "&" || op == "|" || op == "^")
                return VType::Int;
            if (l == VType::Float || r == VType::Float)
                return VType::Float;  // 浮点算术
            if (op == "+" && (l == VType::Str || r == VType::Str))
                return VType::Str;  // 字符串拼接
            if (op == "+" && l == VType::Bin && r == VType::Bin)
                return VType::Bin;
            return VType::Int;
        }
        case ExprKind::TernaryOp: {
            auto* t = static_cast<const TernaryOpExpr*>(e);
            return infer_expr_type(t->then_e.get());
        }
        case ExprKind::Call: {
            // 构造调用 Class(...) ->
            // Object（供方法/函数返回类型推断出指针返回）
            auto* c = static_cast<const CallExpr*>(e);
            std::string nm;
            if (c->callee->kind == ExprKind::Identifier) {
                nm = static_cast<const IdentifierExpr*>(c->callee.get())->name;
                if (classes_.count(nm)) return VType::Object;
            } else if (c->callee->kind == ExprKind::MemberAccess) {
                auto* m = static_cast<const MemberAccessExpr*>(c->callee.get());
                if (m->object->kind == ExprKind::Identifier)
                    nm = static_cast<const IdentifierExpr*>(m->object.get())->name +
                         "." + m->member;
            }
            auto rit = fn_ret_map_.find(nm);
            if (rit != fn_ret_map_.end()) return rit->second;
            if (nm == "thread.try_recv") return VType::Optional;
            // 阶段 3.0b：仅当 module.fn 命中表内 Generic 行时返回该行逻辑返回
            // 类型（如 Str），使 base64.decode(base64.encode(s)) 嵌套调用静态
            // 类型正确；Custom/未命中行维持原 VType::Int 默认路径不变。
            if (c->callee->kind == ExprKind::MemberAccess &&
                nm.find('.') != std::string::npos) {
                const size_t dot = nm.find('.');
                const std::string mod = nm.substr(0, dot);
                const std::string fnm = nm.substr(dot + 1);
                stdlib::ModuleDecls md = stdlib::module_decls(mod.c_str());
                bool any_generic_arity = false;
                for (size_t i = 0; i < md.count; ++i) {
                    const stdlib::FnDecl& d = md.rows[i];
                    if (d.cg_mode == stdlib::CgMode::Generic &&
                        !(d.flags & stdlib::EditorOnly) && d.name &&
                        fnm == d.name &&
                        stdlib::decl_arity_matches(d, c->args.size(), false)) {
                        any_generic_arity = true;
                        break;
                    }
                }
                if (any_generic_arity) {
                    std::vector<stdlib::Ty> arg_tys;
                    arg_tys.reserve(c->args.size());
                    for (const auto& a : c->args)
                        arg_tys.push_back(
                            stdlib_vtype_to_ty(infer_expr_type(a.get())));
                    const stdlib::FnDecl* out = nullptr;
                    if (stdlib::find_generic(mod.c_str(), fnm.c_str(),
                                            c->args.size(), arg_tys, out) &&
                        out)
                        return stdlib_ty_to_vtype(out->ret_ty);
                }
            }
            return VType::Int;
        }
        default:
            return VType::Int;
    }
}

// Infer the common return type of a statement block. This is shared by named
// functions and lambdas; nested control-flow blocks are visited conservatively.
VType Gen::infer_block_ret(const std::vector<StmtPtr>& body) {
    VType rt = VType::Int;
    bool sawNone = false;
    bool sawValue = false;
    auto widen = [&](VType t) {
        if (t == VType::None) {
            sawNone = true;
            return;
        }
        sawValue = true;
        if (t == VType::Object) {
            rt = VType::Object;
            return;
        }
        if (rt == VType::Object) return;
        if (t == VType::Float)
            rt = VType::Float;
        else if (t == VType::Str && rt != VType::Float)
            rt = VType::Str;
        else if (t == VType::Bool && rt == VType::Int)
            rt = VType::Bool;
    };
    std::vector<const std::vector<StmtPtr>*> blocks{&body};
    for (size_t bi = 0; bi < blocks.size(); ++bi) {
        for (const auto& st : *blocks[bi]) {
            switch (st->kind) {
                case StmtKind::Return: {
                    auto* r = static_cast<const ReturnStmt*>(st.get());
                    if (r->value) widen(infer_expr_type(r->value.get()));
                    break;
                }
                case StmtKind::Block:
                    blocks.push_back(&static_cast<const BlockStmt*>(st.get())->stmts);
                    break;
                case StmtKind::If: {
                    auto* i = static_cast<const IfStmt*>(st.get());
                    blocks.push_back(&i->then_body->stmts);
                    for (auto& el : i->elif_list) blocks.push_back(&el.body->stmts);
                    if (i->else_body) blocks.push_back(&i->else_body->stmts);
                    break;
                }
                case StmtKind::ForIn:
                    blocks.push_back(&static_cast<const ForInStmt*>(st.get())->body->stmts);
                    break;
                case StmtKind::While:
                    blocks.push_back(&static_cast<const WhileStmt*>(st.get())->body->stmts);
                    break;
                case StmtKind::TryCatch: {
                    auto* t = static_cast<const TryCatchStmt*>(st.get());
                    blocks.push_back(&t->try_body->stmts);
                    if (t->catch_body) blocks.push_back(&t->catch_body->stmts);
                    if (t->finally_body) blocks.push_back(&t->finally_body->stmts);
                    break;
                }
                default:
                    break;
            }
        }
    }
    if (sawNone && !sawValue) return VType::None;
    return rt;
}

VType Gen::infer_fn_ret(const FunctionDefStmt* fd) {
    return infer_block_ret(fd->body->stmts);
}

// ---- signature pre-registration / call-site parameter inference ----
//
// Untyped `def f(x)` parameters historically defaulted to i64, which made
// `f("text")` produce a ptr-vs-i64 LLVM verifier error (and depended on the
// caller being generated after the callee). We first register every top-level
// function, then scan call sites and use obvious literal/expression types to
// refine untyped parameters before any function body is emitted.

static std::string call_name_of(const CallExpr* c) {
    if (c->callee->kind == ExprKind::Identifier)
        return static_cast<const IdentifierExpr*>(c->callee.get())->name;
    if (c->callee->kind == ExprKind::MemberAccess) {
        auto* m = static_cast<const MemberAccessExpr*>(c->callee.get());
        if (m->object->kind == ExprKind::Identifier)
            return static_cast<const IdentifierExpr*>(m->object.get())->name +
                   "." + m->member;
    }
    return "";
}

void Gen::note_call(const CallExpr* c) {
    std::string name = call_name_of(c);
    if (name.empty()) return;

        auto pit = fn_param_types_.find(name);
        if (pit != fn_param_types_.end()) {
            auto uit = fn_param_unknown_.find(name);
            auto observe = [&](size_t i, const Expr* arg) {
                if (i >= pit->second.size()) return;
                if (uit != fn_param_unknown_.end() && i < uit->second.size() &&
                    !uit->second[i])
                    return;  // explicitly typed by the user
                VType observed = infer_expr_type(arg);
                if (observed == VType::Str || observed == VType::Float ||
                    observed == VType::Object || observed == VType::List ||
                    observed == VType::Dict || observed == VType::UInt ||
                    observed == VType::Set || observed == VType::UndSet ||
                    observed == VType::Bin || observed == VType::Json)
                    pit->second[i] = observed;
            };
            for (size_t i = 0; i < c->args.size() && i < pit->second.size(); ++i)
                observe(i, c->args[i].get());
            auto dit = fn_defs_.find(name);
            if (dit != fn_defs_.end()) {
                for (const auto& [kw, arg] : c->kwargs) {
                    for (size_t i = 0; i < dit->second->params.size(); ++i) {
                        if (dit->second->params[i]->name == kw) {
                            observe(i, arg.get());
                            break;
                        }
                    }
                }
            }

            // Propagate through wrappers: if `def shout(x) { return greet(x); }`
            // and greet's parameter is known to be Str, then x is Str too.
            if (scan_fn_) {
                auto callerPit = fn_param_types_.find(scan_fn_->name);
                if (callerPit == fn_param_types_.end()) return;
                auto propagate = [&](size_t i, const Expr* arg) {
                    if (i >= pit->second.size() ||
                        arg->kind != ExprKind::Identifier)
                        return;
                    const std::string& an =
                        static_cast<const IdentifierExpr*>(arg)->name;
                    for (size_t j = 0; j < scan_fn_->params.size(); ++j) {
                        const auto& p = scan_fn_->params[j];
                        if (p->type || p->name != an ||
                            j >= callerPit->second.size())
                            continue;
                        VType known = pit->second[i];
                        if (known == VType::Str || known == VType::Float ||
                            known == VType::Object || known == VType::List ||
                            known == VType::Dict)
                            callerPit->second[j] = known;
                    }
                };
                for (size_t i = 0; i < c->args.size(); ++i)
                    propagate(i, c->args[i].get());
                if (dit != fn_defs_.end()) {
                    for (const auto& [kw, arg] : c->kwargs) {
                        for (size_t i = 0; i < dit->second->params.size(); ++i) {
                            if (dit->second->params[i]->name == kw) {
                                propagate(i, arg.get());
                                break;
                            }
                        }
                    }
                }
            }
        }

    // Inside a function body, operators/builtins can reveal an untyped
    // parameter: `"x" + p` / `print(p)` etc. Handle the common concatenation
    // case here via scan_calls_in_expr for binary nodes (see below).
}

void Gen::scan_calls_in_expr(const Expr* e) {
    if (!e) return;
    switch (e->kind) {
        case ExprKind::Literal:
        case ExprKind::Identifier:
            return;
        case ExprKind::UnaryOp:
            scan_calls_in_expr(static_cast<const UnaryOpExpr*>(e)->operand.get());
            return;
        case ExprKind::BinaryOp: {
            auto* b = static_cast<const BinaryOpExpr*>(e);
            // String concatenation with a parameter proves it is a string.
            if (b->op == "+" && scan_fn_) {
                auto isParam = [&](const Expr* x, std::string& pn) {
                    if (x->kind != ExprKind::Identifier) return false;
                    pn = static_cast<const IdentifierExpr*>(x)->name;
                    for (auto& p : scan_fn_->params)
                        if (!p->type && p->name == pn) return true;
                    return false;
                };
                std::string pn;
                bool leftStr = infer_expr_type(b->left.get()) == VType::Str;
                bool rightStr = infer_expr_type(b->right.get()) == VType::Str;
                if (leftStr && isParam(b->right.get(), pn)) {
                    auto pit = fn_param_types_.find(scan_fn_->name);
                    if (pit == fn_param_types_.end()) return;
                    for (size_t i = 0; i < scan_fn_->params.size(); ++i)
                        if (scan_fn_->params[i]->name == pn && i < pit->second.size())
                            pit->second[i] = VType::Str;
                } else if (rightStr && isParam(b->left.get(), pn)) {
                    auto pit = fn_param_types_.find(scan_fn_->name);
                    if (pit == fn_param_types_.end()) return;
                    for (size_t i = 0; i < scan_fn_->params.size(); ++i)
                        if (scan_fn_->params[i]->name == pn && i < pit->second.size())
                            pit->second[i] = VType::Str;
                }
            }
            scan_calls_in_expr(b->left.get());
            scan_calls_in_expr(b->right.get());
            return;
        }
        case ExprKind::TernaryOp: {
            auto* t = static_cast<const TernaryOpExpr*>(e);
            scan_calls_in_expr(t->cond.get());
            scan_calls_in_expr(t->then_e.get());
            scan_calls_in_expr(t->else_e.get());
            return;
        }
        case ExprKind::AssignOp: {
            auto* a = static_cast<const AssignOpExpr*>(e);
            scan_calls_in_expr(a->target.get());
            scan_calls_in_expr(a->value.get());
            return;
        }
        case ExprKind::Call: {
            auto* c = static_cast<const CallExpr*>(e);
            if (c->callee->kind == ExprKind::Identifier) {
                const std::string& cn =
                    static_cast<const IdentifierExpr*>(c->callee.get())->name;
                auto decls = lambda_var_decls_.find(cn);
                if (decls != lambda_var_decls_.end()) {
                    for (const LambdaExpr* le : decls->second) {
                        auto& hints = lambda_param_hints_[le];
                        hints.assign(le->params.size(), VType::Void);
                        auto observe = [&](size_t pi, const Expr* arg) {
                            if (pi >= hints.size() || pi >= le->params.size())
                                return;
                            if (le->params[pi]->type) return;
                            VType t = infer_expr_type(arg);
                            if (t != VType::Int && t != VType::Void)
                                hints[pi] = t;
                        };
                        for (size_t i = 0; i < c->args.size(); ++i)
                            observe(i, c->args[i].get());
                        for (const auto& [kw, arg] : c->kwargs) {
                            for (size_t i = 0; i < le->params.size(); ++i)
                                if (le->params[i]->name == kw) {
                                    observe(i, arg.get());
                                    break;
                                }
                        }
                    }
                }
            }
            note_call(c);
            scan_calls_in_expr(c->callee.get());
            for (auto& a : c->args) scan_calls_in_expr(a.get());
            for (auto& kv : c->kwargs) scan_calls_in_expr(kv.second.get());
            return;
        }
        case ExprKind::MemberAccess:
            scan_calls_in_expr(static_cast<const MemberAccessExpr*>(e)->object.get());
            return;
        case ExprKind::Subscript: {
            auto* s = static_cast<const SubscriptExpr*>(e);
            scan_calls_in_expr(s->object.get());
            scan_calls_in_expr(s->index.get());
            return;
        }
        case ExprKind::ListInit:
            for (auto& el : static_cast<const ListInitExpr*>(e)->elements)
                scan_calls_in_expr(el.get());
            return;
        case ExprKind::DictInit:
            for (auto& kv : static_cast<const DictInitExpr*>(e)->pairs) {
                scan_calls_in_expr(kv.key.get());
                scan_calls_in_expr(kv.value.get());
            }
            return;
        case ExprKind::Lambda: {
            auto* l = static_cast<const LambdaExpr*>(e);
            for (auto& st : l->body) scan_calls_in_stmt(st.get());
            return;
        }
        case ExprKind::Cast:
            scan_calls_in_expr(static_cast<const CastExpr*>(e)->value.get());
            return;
        default:
            return;
    }
}

void Gen::scan_calls_in_stmt(const Stmt* s) {
    if (!s) return;
    switch (s->kind) {
        case StmtKind::VarDecl:
            for (auto& nm : static_cast<const VarDeclStmt*>(s)->names) {
                if (nm.second && nm.second->kind == ExprKind::Lambda)
                    lambda_var_decls_[nm.first].push_back(
                        static_cast<const LambdaExpr*>(nm.second.get()));
                scan_calls_in_expr(nm.second.get());
            }
            return;
        case StmtKind::ConstDecl:
            scan_calls_in_expr(static_cast<const ConstDeclStmt*>(s)->value.get());
            return;
        case StmtKind::Assign:
            scan_calls_in_expr(static_cast<const AssignStmt*>(s)->assign.get());
            return;
        case StmtKind::ExprStmt:
            scan_calls_in_expr(static_cast<const ExprStmt*>(s)->expr.get());
            return;
        case StmtKind::Return:
            scan_calls_in_expr(static_cast<const ReturnStmt*>(s)->value.get());
            return;
        case StmtKind::Block:
            for (auto& st : static_cast<const BlockStmt*>(s)->stmts)
                scan_calls_in_stmt(st.get());
            return;
        case StmtKind::If: {
            auto* i = static_cast<const IfStmt*>(s);
            scan_calls_in_expr(i->cond.get());
            for (auto& st : i->then_body->stmts) scan_calls_in_stmt(st.get());
            for (auto& el : i->elif_list) {
                scan_calls_in_expr(el.cond.get());
                for (auto& st : el.body->stmts) scan_calls_in_stmt(st.get());
            }
            if (i->else_body)
                for (auto& st : i->else_body->stmts) scan_calls_in_stmt(st.get());
            return;
        }
        case StmtKind::ForIn: {
            auto* f = static_cast<const ForInStmt*>(s);
            scan_calls_in_expr(f->container.get());
            for (auto& st : f->body->stmts) scan_calls_in_stmt(st.get());
            return;
        }
        case StmtKind::While: {
            auto* w = static_cast<const WhileStmt*>(s);
            scan_calls_in_expr(w->cond.get());
            for (auto& st : w->body->stmts) scan_calls_in_stmt(st.get());
            return;
        }
        case StmtKind::TryCatch: {
            auto* t = static_cast<const TryCatchStmt*>(s);
            for (auto& st : t->try_body->stmts) scan_calls_in_stmt(st.get());
            if (t->catch_body)
                for (auto& st : t->catch_body->stmts) scan_calls_in_stmt(st.get());
            if (t->finally_body)
                for (auto& st : t->finally_body->stmts) scan_calls_in_stmt(st.get());
            return;
        }
        case StmtKind::Raise:
            scan_calls_in_expr(static_cast<const RaiseStmt*>(s)->value.get());
            return;
        case StmtKind::Del:
            for (auto& e : static_cast<const DelStmt*>(s)->targets)
                scan_calls_in_expr(e.get());
            return;
        case StmtKind::Match: {
            auto* m = static_cast<const MatchStmt*>(s);
            scan_calls_in_expr(m->subject.get());
            for (auto& c : m->cases)
                for (auto& st : c.body->stmts) scan_calls_in_stmt(st.get());
            return;
        }
        case StmtKind::ClassDecl: {
            auto* cd = static_cast<const ClassDeclStmt*>(s);
            for (auto& method : cd->methods) {
                scan_fn_ = method.get();
                for (auto& st : method->body->stmts) scan_calls_in_stmt(st.get());
                scan_fn_ = nullptr;
            }
            return;
        }
        default:
            return;
    }
}

void Gen::register_top_level_signatures() {
    // Record top-level variable types first so default expressions such as
    // `def f(x = prefix)` can infer the parameter type before code generation.
    for (const auto& st : prog_.stmts) {
        if (st->kind == StmtKind::ConstDecl) {
            const auto* cd = static_cast<const ConstDeclStmt*>(st.get());
            const Expr* init = cd->value.get();
            const TypeSpec* ts = cd->type.get();
            VType t = ts ? type_from_name(ts->base_name) : VType::Int;
            if (init && (!ts || ts->base_name == "auto"))
                t = infer_expr_type(init);
            else if (init && t == VType::Int) {
                VType it = infer_expr_type(init);
                if (it == VType::Str || it == VType::Float ||
                    it == VType::Object || it == VType::List ||
                    it == VType::Dict || it == VType::UInt ||
                    it == VType::Set || it == VType::UndSet ||
                    it == VType::Bin)
                    t = it;
            }
            top_level_types_[cd->name] = t;
            continue;
        }
        if (st->kind != StmtKind::VarDecl) continue;
        const auto* vd = static_cast<const VarDeclStmt*>(st.get());
        for (size_t i = 0; i < vd->names.size(); ++i) {
            const Expr* init = vd->names[i].second.get();
            VType t = VType::Int;
            if (vd->type) t = type_from_name(vd->type->base_name);
            if (init && (!vd->type || vd->type->base_name == "auto"))
                t = infer_expr_type(init);
            else if (init && t == VType::Int) {
                VType it = infer_expr_type(init);
                if (it == VType::Str || it == VType::Float ||
                    it == VType::Object || it == VType::List ||
                    it == VType::Dict || it == VType::UInt ||
                    it == VType::Set || it == VType::UndSet ||
                    it == VType::Bin)
                    t = it;
            }
            top_level_types_[vd->names[i].first] = t;
        }
    }

    // Pass 1: parameter types + explicit returns.
    for (auto& st : prog_.stmts) {
        if (st->kind != StmtKind::FunctionDef) continue;
        auto* fd = static_cast<const FunctionDefStmt*>(st.get());
        fn_defs_[fd->name] = fd;
        std::vector<VType> pts;
        std::vector<bool> unknown;
        std::vector<std::vector<VType>> pparams;
        for (auto& p : fd->params) {
            if (p->type) {
                pts.push_back(type_from_name(p->type->base_name));
                unknown.push_back(false);
                std::vector<VType> inner;
                for (auto& tp : p->type->params)
                    inner.push_back(type_from_name(tp->base_name));
                pparams.push_back(std::move(inner));
            } else {
                pts.push_back(param_type(*p));
                unknown.push_back(!p->is_vararg);
                pparams.push_back({});
            }
        }
        fn_param_types_[fd->name] = pts;
        fn_param_unknown_[fd->name] = unknown;
        fn_param_elem_params_[fd->name] = std::move(pparams);
        if (fd->ret_type_spec) {
            std::vector<VType> rparams;
            for (auto& tp : fd->ret_type_spec->params)
                rparams.push_back(type_from_name(tp->base_name));
            fn_ret_elem_params_[fd->name] = std::move(rparams);
        }
        VType rt;
        if (fd->ret_type.empty() || fd->ret_type == "auto") {
            scan_fn_ = fd;
            rt = infer_fn_ret(fd);
            scan_fn_ = nullptr;
        } else {
            rt = type_from_name(fd->ret_type);
        }
        fn_ret_map_[fd->name] = rt;
    }
    // Pass 2/3: propagate parameter types through nested calls and recompute
    // returns until stable (a few rounds cover chains like f -> g -> "str").
    for (int round = 0; round < 4; ++round) {
        for (auto& st : prog_.stmts) {
            if (st->kind == StmtKind::FunctionDef) {
                auto* fd = static_cast<const FunctionDefStmt*>(st.get());
                scan_fn_ = fd;
                for (auto& body : fd->body->stmts) scan_calls_in_stmt(body.get());
                scan_fn_ = nullptr;
            } else {
                scan_calls_in_stmt(st.get());
            }
        }
        for (auto& st : prog_.stmts) {
            if (st->kind != StmtKind::FunctionDef) continue;
            auto* fd = static_cast<const FunctionDefStmt*>(st.get());
            if (fd->ret_type.empty() || fd->ret_type == "auto") {
                scan_fn_ = fd;
                fn_ret_map_[fd->name] = infer_fn_ret(fd);
                scan_fn_ = nullptr;
            }
        }
    }

    // Create declarations up front so forward calls and calls to modules that
    // are emitted later in the merged program have a valid callee.
    for (auto& st : prog_.stmts) {
        if (st->kind != StmtKind::FunctionDef) continue;
        auto* fd = static_cast<const FunctionDefStmt*>(st.get());
        if (mod_->getFunction(fd->name)) continue;
        std::vector<llvm::Type*> llvmParams{B->getPtrTy()};
        for (VType t : fn_param_types_[fd->name])
            llvmParams.push_back(llvm_type(t));
        VType rt = fn_ret_map_[fd->name];
        llvm::FunctionType* ft =
            llvm::FunctionType::get(llvm_type(rt), llvmParams, false);
        llvm::Function::Create(ft, llvm::Function::ExternalLinkage, fd->name,
                               mod_);
    }
}

std::vector<std::string> Gen::ident_candidates() const {
    std::vector<std::string> c;
    for (const auto& frame : scopes_)
        for (const auto& kv : frame) c.push_back(kv.first);
    for (const auto& f : fns_) {
        std::string k = f.first;
        auto d = k.find('.');
        if (d == std::string::npos) c.push_back(k);  // 非模块成员的内建名
    }
    static const char* base[] = {
        // 常见内置 / 类型名 / 模块名
        "print",  "int",   "long",   "float",  "double",   "str",     "bool",
        "uint",   "char",  "unistr", "bin",    "memadr",   "size",    "len",
        "abs",    "max",   "min",    "range",  "math",     "time",    "random",
        "thread", "log",   "file",   "zip",    "xml",      "html",    "sql",
        "os",     "regex", "json",   "base64", "datetime", "csv",     "hash",
        "text",   "net",   "sys",    "gui",    "game2d",   "render3d"};
    for (const char* b : base) c.push_back(b);
    return c;
}

// 输出一个值到 stdout
void Gen::emit_any(LVal v) {
    if (v.deleted_dynamic) {
        llvm::Function* F = cur_bb()->getParent();
        auto* deletedBB =
            llvm::BasicBlock::Create(B->getContext(), "print.deleted", F);
        auto* liveBB =
            llvm::BasicBlock::Create(B->getContext(), "print.live", F);
        auto* endBB =
            llvm::BasicBlock::Create(B->getContext(), "print.end", F);
        B->CreateCondBr(v.deleted_dynamic, deletedBB, liveBB);
        B->SetInsertPoint(deletedBB);
        llvm::Value* none = B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(
                "vor_str_from_cstr", VType::Str, {VType::Str})),
            {B->CreateGlobalString("None", "deleted_none")});
        B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                          "vor_print_str", VType::Void, {VType::Str})),
                      {none});
        B->CreateBr(endBB);
        B->SetInsertPoint(liveBB);
        emit_any_live(v);
        B->CreateBr(endBB);
        B->SetInsertPoint(endBB);
        return;
    }
    emit_any_live(v);
}

void Gen::emit_any_live(LVal v) {
    switch (v.type) {
        case VType::Int:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_i64", VType::Void, {VType::Int})),
                          {v.val});
            break;
        case VType::UInt:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_u64", VType::Void, {VType::UInt})),
                          {v.val});
            break;
        case VType::Float:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_double", VType::Void, {VType::Float})),
                          {v.val});
            break;
        case VType::Bool:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_bool", VType::Void, {VType::Int})),
                          {B->CreateZExt(v.val, B->getInt64Ty())});
            break;
        case VType::Char:
        case VType::Unichar: {
            llvm::Value* fn = decl_vor(
                v.type == VType::Char ? "vor_print_char"
                                      : "vor_print_unichar",
                VType::Void, {VType::Int});
            B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val});
            break;
        }
        case VType::Str:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_str", VType::Void, {VType::Str})),
                          {v.val});
            break;
        case VType::Bin:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_bin", VType::Void, {VType::Bin})),
                          {v.val});
            break;
        case VType::Json:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_str", VType::Void, {VType::Str})),
                          {v.val});
            break;
        case VType::ExtFloat:  // 精确十进制本身就是文本指针
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_str", VType::Void, {VType::Str})),
                          {v.val});
            break;
        case VType::Optional:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_optional_print", VType::Void,
                              {VType::Optional})),
                          {v.val});
            break;
        case VType::List:
        case VType::StrList:
        case VType::Stack:
        case VType::Queue:
            if (v.elem_type == VType::Pair) {
                auto code = [](VType t) -> int {
                    return t == VType::Str ? 1 : (t == VType::Float ? 2 : 0);
                };
                int ft = v.elem_params.size() > 0 ? code(v.elem_params[0]) : 0;
                int st = v.elem_params.size() > 1 ? code(v.elem_params[1]) : 0;
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_print_pair_list", VType::Void,
                        {VType::List, VType::Int, VType::Int})),
                    {v.val, B->getInt64(ft), B->getInt64(st)});
                break;
            }
            if (v.elem_type == VType::Tuple) {
                long long mask = 0;
                for (size_t j = 0; j < v.elem_params.size() && j < 30; ++j) {
                    int code = v.elem_params[j] == VType::Str
                                   ? 1
                                   : (v.elem_params[j] == VType::Float ? 2 : 0);
                    mask |= ((long long)code) << (2 * j);
                }
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_print_tuple_list", VType::Void,
                        {VType::List, VType::Int, VType::Int})),
                    {v.val, B->getInt64(mask),
                     B->getInt64((int)v.elem_params.size())});
                break;
            }
            if (v.type == VType::StrList || v.elem_type == VType::Str) {
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_print_str_list", VType::Void,
                                  {VType::List})),
                              {v.val});
                break;
            }
            if (v.elem_type == VType::Char ||
                v.elem_type == VType::Unichar) {
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_print_char_list", VType::Void,
                                  {VType::List})),
                              {v.val});
                break;
            }
            if (v.elem_type == VType::Float) {
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_print_float_list", VType::Void,
                                  {VType::List})),
                              {v.val});
                break;
            }
            B->CreateCall(
                llvm::cast<llvm::Function>(
                    decl_vor("vor_print_int_list", VType::Void, {VType::List})),
                {v.val});
            break;
        case VType::Dict:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_dict", VType::Void, {VType::Dict})),
                          {v.val});
            break;
        case VType::Set:
        case VType::UndSet:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_set", VType::Void, {VType::Set})),
                          {v.val});
            break;
        case VType::Pair: {
            llvm::Value* fn = decl_vor(
                "vor_print_pair_typed", VType::Void,
                {VType::Pair, VType::Int, VType::Int});
            auto code = [](VType t) -> int {
                return t == VType::Str ? 1 : (t == VType::Float ? 2 : 0);
            };
            int ft = v.elem_params.size() > 0 ? code(v.elem_params[0]) : 0;
            int st = v.elem_params.size() > 1 ? code(v.elem_params[1]) : 0;
            B->CreateCall(llvm::cast<llvm::Function>(fn),
                          {v.val, B->getInt64(ft), B->getInt64(st)});
            break;
        }
        case VType::Tuple:
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_print_tuple", VType::Void, {VType::Tuple})),
                          {v.val});
            break;
        case VType::Void:
            // Void calls print as None in the interpreter.
            {
                llvm::Value* none = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_from_cstr", VType::Str, {VType::Str})),
                    {B->CreateGlobalString("None", "none_print")});
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_print_str", VType::Void, {VType::Str})),
                              {none});
            }
            break;
        case VType::None:
            {
                llvm::Value* none = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_from_cstr", VType::Str, {VType::Str})),
                    {B->CreateGlobalString("None", "none_value")});
                B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  "vor_print_str", VType::Void, {VType::Str})),
                              {none});
            }
            break;
        default:
            break;
    }
}

llvm::Value* Gen::to_i64(LVal v) {
    switch (v.type) {
        case VType::Int:
        case VType::UInt:
            return v.val;
        case VType::Char:
        case VType::Unichar:
            return v.val;
        case VType::Bool:
            return B->CreateZExt(v.val, B->getInt64Ty());
        case VType::Float:
            return B->CreateBitCast(v.val, B->getInt64Ty());
        case VType::Optional: {
            llvm::Value* fn = decl_vor("vor_optional_get", VType::Int,
                                       {VType::Optional});
            return B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val});
        }
        default:
            if (v.val && v.val->getType()->isPointerTy())
                return B->CreatePtrToInt(v.val, B->getInt64Ty(), "v.p2i");
            return v.val;
    }
}

llvm::Value* Gen::gen_truthiness(const LVal& v) {
    if (!v.val) return B->getFalse();
    switch (v.type) {
        case VType::Void:
        case VType::None:
            return B->getFalse();
        case VType::Bool:
            return v.val;
        case VType::Int:
        case VType::UInt:
            return B->CreateICmpNE(v.val, B->getInt64(0));
        case VType::Char:
        case VType::Unichar:
            return B->CreateICmpNE(v.val, B->getInt64(0));
        case VType::Ref:
            return B->CreateIsNotNull(v.val);
        case VType::Optional:
            return B->CreateIsNotNull(v.val);
        case VType::Float:
            // Match the interpreter: NaN is true because NaN != 0.0.
            return B->CreateFCmpUNE(
                v.val, llvm::ConstantFP::get(B->getDoubleTy(), 0.0));
        case VType::Str:
            return B->CreateICmpNE(
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_len", VType::Int, {VType::Str})),
                    {v.val}),
                B->getInt64(0));
        case VType::ExtFloat: {
            llvm::Value* fn = decl_vor("vor_ext_to_f64", VType::Float,
                                       {VType::ExtFloat});
            llvm::Value* d = B->CreateCall(
                llvm::cast<llvm::Function>(fn), {v.val}, "ext.truth");
            return B->CreateFCmpUNE(
                d, llvm::ConstantFP::get(B->getDoubleTy(), 0.0));
        }
        case VType::List:
        case VType::StrList:
        case VType::StrListList:
        case VType::Bin:
        case VType::Set:
        case VType::UndSet:
        case VType::Stack:
        case VType::Queue:
            return B->CreateICmpNE(
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_len", VType::Int, {VType::List})),
                    {v.val}),
                B->getInt64(0));
        case VType::Dict:
            return B->CreateICmpNE(
                B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_dict_len", VType::Int, {VType::Dict})),
                    {v.val}),
                B->getInt64(0));
        case VType::Tuple:
        case VType::Pair:
        case VType::Object:
        case VType::Closure:
            return B->CreateIsNotNull(v.val);
    }
    return B->getTrue();
}

llvm::Value* Gen::gen_i64_compound(const std::string& op, llvm::Value* old,
                                   llvm::Value* rhs, const std::string& tag) {
    if (op == "+=") return B->CreateAdd(old, rhs, tag + ".add");
    if (op == "-=") return B->CreateSub(old, rhs, tag + ".sub");
    if (op == "*=") return B->CreateMul(old, rhs, tag + ".mul");
    if (op == "/=") {
        // Native object/container slots are i64; "/" still performs a floating
        // division before the result is stored back into that integer slot.
        llvm::Value* of = B->CreateSIToFP(old, B->getDoubleTy());
        llvm::Value* rf = B->CreateSIToFP(rhs, B->getDoubleTy());
        llvm::Value* div = B->CreateFDiv(of, rf, tag + ".fdiv");
        return B->CreateFPToSI(div, B->getInt64Ty(), tag + ".div");
    }
    if (op == "//=") {
        llvm::Function* fn = llvm::cast<llvm::Function>(decl_vor(
            "vor_floordiv_i64", VType::Int, {VType::Int, VType::Int}));
        return B->CreateCall(fn, {old, rhs}, tag + ".floordiv");
    }
    if (op == "%=") {
        llvm::Function* fn = llvm::cast<llvm::Function>(decl_vor(
            "vor_mod_i64", VType::Int, {VType::Int, VType::Int}));
        return B->CreateCall(fn, {old, rhs}, tag + ".mod");
    }
    if (op == "**=") {
        llvm::Value* of = B->CreateSIToFP(old, B->getDoubleTy());
        llvm::Value* rf = B->CreateSIToFP(rhs, B->getDoubleTy());
        llvm::Function* fn = llvm::cast<llvm::Function>(
            decl_vor("vor_pow", VType::Float, {VType::Float, VType::Float}));
        llvm::Value* pw = B->CreateCall(fn, {of, rf}, tag + ".pow");
        return B->CreateFPToSI(pw, B->getInt64Ty(), tag + ".powi");
    }
    if (op == "&=") return B->CreateAnd(old, rhs, tag + ".and");
    if (op == "|=") return B->CreateOr(old, rhs, tag + ".or");
    if (op == "^=") return B->CreateXor(old, rhs, tag + ".xor");
    if (op == "<<=") return B->CreateShl(old, rhs, tag + ".shl");
    if (op == ">>=") return B->CreateLShr(old, rhs, tag + ".shr");
    return rhs;
}

llvm::Value* Gen::to_str_value(LVal v) {
    if (v.type == VType::Str || v.type == VType::ExtFloat) return v.val;
    if (v.type == VType::Int) {
        llvm::Function* fn = llvm::cast<llvm::Function>(
            decl_vor("vor_i64_to_str", VType::Str, {VType::Int}));
        return B->CreateCall(fn, {v.val});
    }
    if (v.type == VType::Float) {
        llvm::Function* fn = llvm::cast<llvm::Function>(
            decl_vor("vor_double_to_str", VType::Str, {VType::Float}));
        return B->CreateCall(fn, {v.val});
    }
    if (v.type == VType::Char || v.type == VType::Unichar) {
        llvm::Function* fn = llvm::cast<llvm::Function>(decl_vor(
            v.type == VType::Char ? "vor_char_to_str" : "vor_unichar_to_str",
            VType::Str, {VType::Int}));
        return B->CreateCall(fn, {v.val});
    }
    if (v.type == VType::Bool) {
        llvm::Value* tstr = B->CreateGlobalString("true", "bstr");
        llvm::Value* fstr = B->CreateGlobalString("false", "bstr");
        llvm::Value* sel = B->CreateSelect(v.val, tstr, fstr);
        llvm::Function* fn = llvm::cast<llvm::Function>(
            decl_vor("vor_str_from_cstr", VType::Str, {VType::Str}));
        return B->CreateCall(fn, {sel});
    }
    // Containers and other pointer values have no stable scalar text form
    // in the native ABI yet; use an empty string instead of invalid IR.
    llvm::Function* fn = llvm::cast<llvm::Function>(
        decl_vor("vor_str_from_cstr", VType::Str, {VType::Str}));
    return B->CreateCall(fn, {B->CreateGlobalString("", "estr")});
}

// ==================== 语句 ====================
void Gen::gen_block(const std::vector<StmtPtr>& body) {
    scopes_.emplace_back();
    for (auto& s : body) {
        if (block_has_term(B->GetInsertBlock())) break;
        gen_stmt(s.get());
    }
    scopes_.pop_back();
}

void Gen::emit_frame_push(const std::string& name) {
    llvm::Value* cl = B->CreateCall(
        declare_runtime("vor_last_line", B->getInt64Ty(), {}), {}, "call.line");
    B->CreateCall(declare_runtime("vor_frame_push", B->getVoidTy(),
                                  {B->getPtrTy(), B->getInt64Ty()}),
                  {cstr(name), cl});
}

void Gen::emit_frame_pop() {
    B->CreateCall(
        declare_runtime("vor_frame_pop", B->getVoidTy(), {}), {});
}

void Gen::emit_eh_cleanups(size_t base) {
    if (base > eh_cleanups_.size()) base = eh_cleanups_.size();
    for (size_t i = eh_cleanups_.size(); i > base; --i) {
        llvm::Value* g = eh_cleanups_[i - 1];
        if (!g) {
            B->CreateCall(
                declare_runtime("vor_ex_pop", B->getVoidTy(), {}), {});
        } else {
            B->CreateCall(declare_runtime("vor_ex_end_catch", B->getVoidTy(),
                                          {B->getPtrTy()}),
                          {g});
        }
    }
}

void Gen::gen_return(const ReturnStmt* s) {
    if (!s->value) {
        emit_eh_cleanups(0);
        if (!function_scope_indices_.empty()) emit_frame_pop();
        B->CreateRetVoid();
        return;
    }
    LVal v = gen_expr(s->value.get());
    fn_ret_ = v.type;
    // 按函数声明的返回类型规整（float/int/bool 互转）
    if (cur_fn_) {
        VType rt = VType::Void;
        auto it = fn_ret_map_.find(cur_fn_->getName().str());
        if (it != fn_ret_map_.end())
            rt = it->second;
        else if (cur_fn_->getReturnType() == B->getInt64Ty())
            rt = VType::Int;  // lambda 固定 i64
        else if (cur_fn_->getReturnType() == B->getDoubleTy())
            rt = VType::Float;
        if (rt != VType::Void && rt != v.type) {
            if (rt == VType::Float && v.type == VType::Int)
                v.val = B->CreateSIToFP(v.val, B->getDoubleTy());
            else if (rt == VType::Float && v.type == VType::Bool)
                v.val = B->CreateUIToFP(v.val, B->getDoubleTy());
            else if (rt == VType::Int && v.type == VType::Float)
                v.val = B->CreateFPToSI(v.val, B->getInt64Ty());
            else if (rt == VType::Int && v.type == VType::Bool)
                v.val = B->CreateZExt(v.val, B->getInt64Ty());
            else if (rt == VType::Bool)
                v.val = B->CreateICmpNE(to_i64(v), B->getInt64(0));
            else if (rt == VType::Object && v.type == VType::Int)
                v.val = B->CreateIntToPtr(v.val,
                                          B->getPtrTy());  // 指针经 i64 槽透传
            else if (rt == VType::Int && v.type == VType::Object)
                v.val = B->CreatePtrToInt(v.val, B->getInt64Ty());
            else if (rt == VType::Object)
                v.val = B->CreateBitCast(v.val, B->getPtrTy());
            else if (rt == VType::Str && v.type != VType::Str)
                v.val = to_str_value(v);
            v.type = rt;
        }
    }
    emit_eh_cleanups(0);
    if (!function_scope_indices_.empty()) emit_frame_pop();
    B->CreateRet(v.val);
}

// 闭包（P3）：生成 lambda 匿名函数并构造闭包值
// 捕获策略：把生成时当前作用域所有具槽变量按引用（槽地址）打包进闭包；
// 闭包结构 [0]=函数指针,[i+1]=第 i 个捕获变量的槽地址。lambda 函数第 0
// 参为闭包指针， 捕获变量经闭包槽地址读写，与解释器"环境链实时取值"语义一致。
LVal Gen::gen_lambda(const LambdaExpr* le) {
    // Defaults are evaluated at lambda creation, matching function registration.
    for (auto& p : le->params)
        if (p->default_value) (void)gen_expr(p->default_value.get());
    // 1) 收集捕获候选（当前可见、具槽、非闭包、非 lambda 参数）
    std::vector<std::string> cap_names;
    std::vector<VType> cap_types;
    std::vector<llvm::Value*> cap_slots;
    std::vector<VType> cap_ref_pointees;
    std::vector<std::vector<VType>> cap_ref_chains;
    std::vector<bool> cap_const;
    std::vector<bool> cap_ref_const;
    std::vector<llvm::Value*> cap_live;
    {
        std::set<std::string> params;
        for (auto& p : le->params) params.insert(p->name);
        std::set<std::string> seen;
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            for (auto& kv : *it) {
                const std::string& nm = kv.first;
                LVal lv = kv.second;
                if (!lv.slot || lv.type == VType::Closure || params.count(nm) ||
                    seen.count(nm))
                    continue;
                seen.insert(nm);
                cap_names.push_back(nm);
                cap_types.push_back(lv.type);
                cap_slots.push_back(lv.slot);
                cap_ref_pointees.push_back(lv.ref_pointee);
                cap_ref_chains.push_back(lv.ref_chain);
                cap_const.push_back(lv.is_const);
                cap_ref_const.push_back(lv.ref_const);
                cap_live.push_back(ensure_live_flag(nm, lv));
            }
        }
    }
    size_t nc = cap_names.size();

    // 2) Anonymous function prototype with inferred return type.
    std::string fname = "__lam" + std::to_string(lam_seq_++);
    std::vector<llvm::Type*> argT;
    argT.push_back(B->getPtrTy());  // closure pointer
    std::vector<VType> ptypes;
    for (auto& p : le->params) {
        VType t = param_type(*p);
        argT.push_back(llvm_type(t));
        ptypes.push_back(t);
    }
    VType retType = VType::Int;
    fn_ret_map_[fname] = retType;
    // Infer untyped lambda parameters from string concatenation as well as
    // literal defaults. This mirrors the named-function scan for `"x" + p`.
    for (size_t pi = 0; pi < le->params.size(); ++pi) {
        if (le->params[pi]->type) continue;
        bool seesString = false;
        std::function<void(const Expr*)> scan = [&](const Expr* ex) {
            if (!ex || seesString) return;
            if (ex->kind == ExprKind::BinaryOp) {
                auto* b = static_cast<const BinaryOpExpr*>(ex);
                auto touches = [&](const Expr* x) {
                    if (x->kind != ExprKind::Identifier) return false;
                    return static_cast<const IdentifierExpr*>(x)->name ==
                           le->params[pi]->name;
                };
                if (b->op == "+" &&
                    ((touches(b->left.get()) &&
                      infer_expr_type(b->right.get()) == VType::Str) ||
                     (touches(b->right.get()) &&
                      infer_expr_type(b->left.get()) == VType::Str))) {
                    seesString = true;
                    return;
                }
                scan(b->left.get());
                scan(b->right.get());
            } else if (ex->kind == ExprKind::Call) {
                auto* c = static_cast<const CallExpr*>(ex);
                for (const auto& a : c->args) scan(a.get());
            } else if (ex->kind == ExprKind::UnaryOp) {
                scan(static_cast<const UnaryOpExpr*>(ex)->operand.get());
            }
        };
        for (const auto& st : le->body) {
            if (st->kind == StmtKind::Return)
                scan(static_cast<const ReturnStmt*>(st.get())->value.get());
            else if (st->kind == StmtKind::ExprStmt)
                scan(static_cast<const ExprStmt*>(st.get())->expr.get());
            if (seesString) break;
        }
        if (seesString) ptypes[pi] = VType::Str;
    }
    if (auto hints = lambda_param_hints_.find(le);
        hints != lambda_param_hints_.end()) {
        for (size_t pi = 0; pi < ptypes.size() && pi < hints->second.size();
             ++pi) {
            if (!le->params[pi]->type && hints->second[pi] != VType::Void)
                ptypes[pi] = hints->second[pi];
        }
    }
    lambda_param_types_[le] = ptypes;
    {
        scopes_.emplace_back();
        for (size_t i = 0; i < le->params.size(); ++i)
            scopes_.back()[le->params[i]->name] = LVal{ptypes[i], nullptr};
        retType = infer_block_ret(le->body);
        scopes_.pop_back();
    }
    lambda_ret_types_[le] = retType;
    fn_ret_map_[fname] = retType;
    argT.clear();
    argT.push_back(B->getPtrTy());
    for (VType t : ptypes) argT.push_back(llvm_type(t));
    llvm::FunctionType* FT =
        llvm::FunctionType::get(llvm_type(retType), argT, false);
    llvm::Function* fn = llvm::Function::Create(
        FT, llvm::Function::InternalLinkage, fname, mod_);

    // 2b) 在 lambda 函数内绑定捕获与参数并生成函数体（作用域内替换 Builder
    // 插入点，
    //     块结束时由 InsertPointGuard 恢复调用点位置，供第 3
    //     步在当前上下文构造闭包值）
    {
        llvm::Function* saved = cur_fn_;
        cur_fn_ = fn;
        llvm::IRBuilderBase::InsertPointGuard guard(*B);
        llvm::BasicBlock* entry =
            llvm::BasicBlock::Create(B->getContext(), "entry", fn);
        B->SetInsertPoint(entry);
        llvm::DISubprogram* saved_sp = cur_sp_;
        unsigned saved_dbg_line = dbg_line_;
        VType saved_fn_ret = fn_ret_;
        fn_ret_ = retType;
        if (debug_on()) dbg_begin_func(fn, fname.c_str());
        emit_frame_push("<lambda>");
        auto saved_eh = std::move(eh_cleanups_);
        auto saved_loop_eh = std::move(loop_eh_marks_);
        auto saved_breaks = std::move(break_blocks_);
        auto saved_conts = std::move(continue_blocks_);
        eh_cleanups_.clear();
        loop_eh_marks_.clear();
        break_blocks_.clear();
        continue_blocks_.clear();
        scopes_.emplace_back();
        function_scope_indices_.push_back(scopes_.size() - 1);
        bool saved_toplevel = top_level_;
        top_level_ = false;

        llvm::Value* closPtr = fn->arg_begin();  // 闭包指针
        closPtr->setName("$closure");
        llvm::Value* clI64 = B->CreateBitCast(
            closPtr, B->getInt64Ty()->getPointerTo(), "cl.bits");
        // 捕获变量绑定：[j+1] 为槽地址，[nc+j+1] 为共享存活标志。
        for (size_t j = 0; j < nc; ++j) {
            llvm::Value* elem = B->CreateGEP(B->getInt64Ty(), clI64,
                                             B->getInt64((long long)(j + 1)));
            llvm::Value* raw = B->CreateLoad(B->getInt64Ty(), elem);
            llvm::Value* slot = B->CreateIntToPtr(raw, B->getPtrTy());
            llvm::Value* liveElem = B->CreateGEP(
                B->getInt64Ty(), clI64,
                B->getInt64((long long)(nc + j + 1)));
            llvm::Value* liveRaw =
                B->CreateLoad(B->getInt64Ty(), liveElem);
            llvm::Value* live =
                B->CreateIntToPtr(liveRaw, B->getPtrTy());
            LVal captured{cap_types[j],
                           B->CreateLoad(llvm_type(cap_types[j]), slot), slot,
                           cap_ref_pointees[j]};
            captured.ref_chain = cap_ref_chains[j];
            captured.is_const = cap_const[j];
            captured.ref_const = cap_ref_const[j];
            captured.live_slot = liveRaw == nullptr ? nullptr : live;
            scopes_.back()[cap_names[j]] = captured;
        }
        // 参数绑定
        for (size_t i = 0; i < le->params.size(); ++i) {
            llvm::Argument* a = fn->arg_begin() + (i + 1);
            a->setName(le->params[i]->name);
            llvm::AllocaInst* aa =
                make_alloca(ptypes[i], fn, le->params[i]->name.c_str());
            B->CreateStore(a, aa);
            scopes_.back()[le->params[i]->name] =
                LVal{ptypes[i], B->CreateLoad(llvm_type(ptypes[i]), aa), aa};
            if (debug_on()) dbg_declare(le->params[i]->name, ptypes[i], aa);
        }
        for (auto& st : le->body) {
            if (block_has_term(B->GetInsertBlock())) break;
            gen_stmt(st.get());
        }
        if (!block_has_term(B->GetInsertBlock())) {
            emit_frame_pop();
            if (retType == VType::Void || retType == VType::None)
                B->CreateRet(llvm::Constant::getNullValue(B->getInt64Ty()));
            else
                B->CreateRet(llvm::Constant::getNullValue(llvm_type(retType)));
        }
        scopes_.pop_back();
        function_scope_indices_.pop_back();
        eh_cleanups_ = std::move(saved_eh);
        loop_eh_marks_ = std::move(saved_loop_eh);
        break_blocks_ = std::move(saved_breaks);
        continue_blocks_ = std::move(saved_conts);
        cur_sp_ = saved_sp;
        dbg_line_ = saved_dbg_line;
        top_level_ = saved_toplevel;
        cur_fn_ = saved;
        fn_ret_ = saved_fn_ret;
    }

    // 3) Construct closure value: [0] = function pointer, [i+1] = slot address.
    llvm::Value* alloc =
        B->CreateCall(llvm::cast<llvm::Function>(declare_runtime(
                          "vor_closure_new", B->getPtrTy(),
                          {B->getInt64Ty()})),
                      {B->getInt64((long long)(nc * 2))});
    llvm::Value* cl =
        B->CreateBitCast(alloc, B->getInt64Ty()->getPointerTo(), "cl");
    B->CreateStore(B->CreatePtrToInt(fn, B->getInt64Ty()),
                   B->CreateGEP(B->getInt64Ty(), cl, B->getInt64(0)));
    for (size_t j = 0; j < nc; ++j) {
        B->CreateStore(
            B->CreatePtrToInt(cap_slots[j], B->getInt64Ty()),
            B->CreateGEP(B->getInt64Ty(), cl, B->getInt64((long long)(j + 1))));
        llvm::Value* live = cap_live[j]
                                ? cap_live[j]
                                : llvm::ConstantPointerNull::get(B->getPtrTy());
        B->CreateStore(
            B->CreatePtrToInt(live, B->getInt64Ty()),
            B->CreateGEP(B->getInt64Ty(), cl,
                         B->getInt64((long long)(nc + j + 1))));
    }
    return {VType::Closure, alloc};
}

void Gen::gen_const_decl(const ConstDeclStmt* cd) {
    if (!cd->value)
        throw std::runtime_error("const variable '" + cd->name +
                                 "' requires an initializer");
    LVal sv = gen_expr(cd->value.get());
    VType t = sv.type;
    if (cd->type) {
        VType declared = type_from_name(cd->type->base_name);
        if (declared != VType::Int || cd->type->base_name == "int")
            t = declared;
    }
    llvm::Value* store = sv.val;
    if (t == VType::Float && sv.type != VType::Float)
        store = B->CreateSIToFP(to_i64(sv), B->getDoubleTy());
    else if (t == VType::Bool && sv.type != VType::Bool)
        store = B->CreateICmpNE(to_i64(sv), B->getInt64(0));
    else if (t == VType::Int && sv.type == VType::Float)
        store = B->CreateFPToSI(sv.val, B->getInt64Ty());
    else if (t == VType::Str && sv.type != VType::Str)
        store = to_vstr(sv);

    llvm::Value* slot = nullptr;
    if (top_level_) {
        auto* gv = new llvm::GlobalVariable(
            *mod_, llvm_type(t), false, llvm::GlobalValue::InternalLinkage,
            llvm::Constant::getNullValue(llvm_type(t)), "g_const_" + cd->name);
        B->CreateStore(store, gv);
        slot = gv;
    } else {
        slot = make_alloca(t, cur_bb()->getParent(), cd->name.c_str());
        B->CreateStore(store, slot);
    }
    LVal out{t, B->CreateLoad(llvm_type(t), slot), slot};
    out.is_const = true;
    out.elem_type = sv.elem_type;
    out.elem_params = sv.elem_params;
    if (t == VType::Object)
        out.obj_class = cd->type ? cd->type->base_name : sv.obj_class;
    scopes_.back()[cd->name] = out;
    top_level_types_[cd->name] = t;
}

void Gen::gen_del(const DelStmt* ds) {
    if (ds->delete_all) {
        if (scopes_.empty()) return;
        // Interpreted `del *` clears only the current environment. Removing
        // compiler bindings makes subsequent reads and writes fail clearly.
        for (auto& [name, value] : scopes_.back()) {
            (void)name;
            if (value.live_slot)
                B->CreateStore(B->getFalse(), value.live_slot);
        }
        scopes_.back().clear();
        if (top_level_)
            for (const auto& [name, def] : fn_defs_) {
                (void)def;
                deleted_fns_.insert(name);
            }
        return;
    }
    for (const auto& target : ds->targets) {
        if (target->kind == ExprKind::Identifier) {
            const std::string& name =
                static_cast<const IdentifierExpr*>(target.get())->name;
            bool removed = false;
            for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
                auto found = it->find(name);
                if (found == it->end() || found->second.binding_deleted)
                    continue;
                found->second.binding_deleted = true;
                if (found->second.live_slot)
                    B->CreateStore(B->getFalse(), found->second.live_slot);
                removed = true;
                break;
            }
            if (!removed) {
                if (fn_defs_.count(name)) {
                    deleted_fns_.insert(name);
                    removed = true;
                }
            }
            if (!removed)
                throw std::runtime_error("undefined variable '" + name +
                                         "' in del");
            continue;
        }
        if (target->kind == ExprKind::UnaryOp &&
            static_cast<const UnaryOpExpr*>(target.get())->op == "~") {
            const Expr* operand =
                static_cast<const UnaryOpExpr*>(target.get())->operand.get();
            LVal ref = gen_expr(operand);
            if (ref.type != VType::Ref || ref.ref_pointee == VType::Void)
                throw std::runtime_error("del ~ requires an address value");
            if (ref.ref_const)
                throw std::runtime_error(
                    "cannot delete value through const address");
            B->CreateStore(
                llvm::Constant::getNullValue(llvm_type(ref.ref_pointee)),
                ref.val);
            if (ref.ref_deleted_slot)
                B->CreateStore(B->getTrue(), ref.ref_deleted_slot);
            continue;
        }
        throw std::runtime_error("del target must be a variable or '~address'");
    }
}

void Gen::gen_stmt(const Stmt* s) {
    dbg_step_line();
    // 语句级源码坐标（与解释器 execute() 一样仅在 line>0 时更新）
    if (s && s->line > 0 && cur_bb() && !block_has_term(cur_bb())) {
        B->CreateCall(declare_runtime("vor_set_loc", B->getVoidTy(),
                                      {B->getInt64Ty(), B->getInt64Ty()}),
                      {B->getInt64(s->line),
                       B->getInt64(s->col > 0 ? s->col : 1)});
    }
    switch (s->kind) {
        case StmtKind::VarDecl: {
            auto* vd = static_cast<const VarDeclStmt*>(s);
            // 解构绑定：auto [a, b, c] = 表达式;
            if (vd->destructuring) {
                gen_destructure(vd);
                break;
            }
            const std::string tb =
                vd->type ? vd->type->base_name : std::string();
            const bool is_auto = (tb == "auto");
            VType t = VType::Int;
            if (vd->type) {
                if (vd->type->base_name == "float")
                    t = VType::Float;
                else if (vd->type->base_name == "uint" ||
                         vd->type->base_name == "ulong" ||
                         vd->type->base_name == "ushort")
                    t = VType::UInt;
                else if (vd->type->base_name == "bool")
                    t = VType::Bool;
                else if (vd->type->base_name == "str" ||
                         vd->type->base_name == "string")
                    t = VType::Str;
                else if (vd->type->base_name == "bin")
                    t = VType::Bin;
                else if (vd->type->base_name == "char")
                    t = VType::Char;
                else if (vd->type->base_name == "unichar")
                    t = VType::Unichar;
                else if (vd->type->base_name == "list")
                    t = VType::List;
                else if (vd->type->base_name == "dict")
                    t = VType::Dict;
                else if (vd->type->base_name == "set")
                    t = VType::Set;
                else if (vd->type->base_name == "undset")
                    t = VType::UndSet;
                else if (vd->type->base_name == "stack")
                    t = VType::Stack;
                else if (vd->type->base_name == "queue")
                    t = VType::Queue;
                else if (vd->type->base_name == "pair")
                    t = VType::Pair;
                else if (vd->type->base_name == "tuple")
                    t = VType::Tuple;
                else if (vd->type->base_name == "extfloat")
                    t = VType::ExtFloat;
                else if (classes_.count(vd->type->base_name))
                    t = VType::Object;  // 用户 class
                else
                    t = VType::Int;
            }
            for (size_t ni = 0; ni < vd->names.size(); ++ni) {
                const std::string& nm = vd->names[ni].first;
                const ExprPtr& init = vd->names[ni].second;
                const char sg =
                    ni < vd->sigils.size() ? vd->sigils[ni] : 0;

                // Reference alias: the name denotes the exact same storage as
                // the target. Aliases therefore chain and work across scopes
                // without introducing a new slot.
                if (sg == '~') {
                    if (!init || init->kind != ExprKind::Identifier)
                        throw std::runtime_error(
                            "reference variable '" + nm +
                            "' requires a variable initializer");
                    const std::string& target =
                        static_cast<const IdentifierExpr*>(init.get())->name;
                    LVal tv;
                    if (!lookup_var(target, tv) || !tv.slot)
                        throw std::runtime_error("undefined variable '" +
                                                 target +
                                                 "' in reference alias '" + nm +
                                                 "'");
                    scopes_.back()[nm] = tv;
                    continue;
                }

                LVal sv;
                VType tEff = t;
                llvm::Value* store = nullptr;
                VType refPointee = VType::Void;
                std::vector<VType> refChain;
                bool refConst = false;
                llvm::Value* refDeleted = nullptr;

                if (sg == '@') {
                    // Address variable: a pointer-sized slot containing the
                    // address of another variable. A bare identifier is
                    // addressed directly, matching interpreter semantics.
                    if (!init)
                        throw std::runtime_error("address variable '" + nm +
                                                 "' requires an initializer");
                    if (init->kind == ExprKind::Identifier) {
                        const std::string& target =
                            static_cast<const IdentifierExpr*>(init.get())
                                ->name;
                        LVal tv;
                        if (!lookup_var(target, tv) || !tv.slot)
                            throw std::runtime_error(
                                "undefined variable '" + target +
                                "' in address variable '" + nm + "'");
                        store = tv.slot;
                        if (tv.type == VType::Ref) {
                            refPointee = VType::Ref;
                            refChain.push_back(VType::Ref);
                            refChain.insert(refChain.end(),
                                            tv.ref_chain.begin(),
                                            tv.ref_chain.end());
                            refConst = tv.ref_const;
                        } else {
                            refPointee = tv.type;
                            refChain.push_back(tv.type);
                            refConst = tv.is_const;
                        }
                        refDeleted = ensure_deleted_flag(target, tv);
                    } else {
                        sv = gen_expr(init.get());
                        if (sv.type != VType::Ref || !sv.val ||
                            sv.ref_pointee == VType::Void)
                            throw std::runtime_error(
                                "address variable '" + nm +
                                "' requires a variable or memory address");
                        store = sv.val;
                        refPointee = sv.ref_pointee;
                        refChain = sv.ref_chain;
                        refConst = sv.ref_const;
                        refDeleted = sv.ref_deleted_slot;
                    }
                    tEff = VType::Ref;
                } else {
                    sv = init ? gen_expr(init.get())
                              : LVal{t, llvm::Constant::getNullValue(
                                            llvm_type(t)),
                                     nullptr};
                    // `dict d = [(k, v), ...]` — convert the pair list at
                    // declaration time instead of binding the list directly.
                    if (init && t == VType::Dict && sv.type == VType::List) {
                        if (sv.elem_type != VType::Pair &&
                            sv.elem_type != VType::Tuple)
                            throw std::runtime_error(
                                "dict initializer requires (key, value) "
                                "pairs");
                        VType kt = sv.elem_params.size() > 0
                                       ? sv.elem_params[0]
                                       : VType::Int;
                        VType vt = sv.elem_params.size() > 1
                                       ? sv.elem_params[1]
                                       : VType::Int;
                        if (kt == VType::Void) kt = VType::Int;
                        if (vt == VType::Void) vt = VType::Int;
                        llvm::Value* r = B->CreateCall(
                            llvm::cast<llvm::Function>(decl_vor(
                                "vor_dict_from_pairs", VType::Dict,
                                {VType::List, VType::Int, VType::Int})),
                            {sv.val, B->getInt64(kt == VType::Str ? 1 : 0),
                             B->getInt64(vt == VType::Str ? 1 : 0)});
                        sv = {VType::Dict, r};
                        sv.elem_params = {kt, vt};
                    }
                    if (!init &&
                        (t == VType::List || t == VType::StrList ||
                         t == VType::Stack || t == VType::Queue ||
                         t == VType::Set || t == VType::UndSet)) {
                        llvm::Value* fn =
                            decl_vor("vor_list_new", VType::List, {});
                        sv = {t, B->CreateCall(
                                     llvm::cast<llvm::Function>(fn), {})};
                    } else if (!init && t == VType::Bin) {
                        llvm::Value* fn =
                            decl_vor("vor_bin_new", VType::Bin, {});
                        sv = {VType::Bin,
                              B->CreateCall(
                                  llvm::cast<llvm::Function>(fn), {})};
                    } else if (!init && t == VType::Dict) {
                        llvm::Value* fn =
                            decl_vor("vor_dict_new", VType::Dict, {});
                        sv = {t, B->CreateCall(
                                     llvm::cast<llvm::Function>(fn), {})};
                    }
                    // 动态绑定：容器/字符串/实例按初值实际类型（list
                    // 声明等）；auto 完全按初值类型
                    if (is_auto)
                        tEff = sv.type;
                    else if (init &&
                             (sv.type == VType::List ||
                              sv.type == VType::Str ||
                              sv.type == VType::Bin ||
                              sv.type == VType::Json ||
                              sv.type == VType::Dict ||
                              sv.type == VType::StrList ||
                              sv.type == VType::Set ||
                              sv.type == VType::UndSet ||
                              sv.type == VType::Pair ||
                              sv.type == VType::Tuple ||
                              sv.type == VType::Closure ||
                              sv.type == VType::Optional ||
                              sv.type == VType::None ||
                              sv.type == VType::Object ||
                              // Integer declarations keep the initializer's
                              // signedness, e.g. `uint b = 5` stays int while
                              // `ulong c = ulong(-1)` stays uint.
                              (((t == VType::Int || t == VType::UInt)) &&
                               (sv.type == VType::Int ||
                                sv.type == VType::UInt))))
                        tEff = sv.type;
                    store = sv.val;
                    if (tEff == VType::Bool && sv.type != VType::Bool)
                        store = B->CreateICmpNE(sv.val, B->getInt64(0));
                }

                llvm::Value* slot = nullptr;
                LVal previous;
                bool had_previous = false;
                if (auto pit = scopes_.back().find(nm);
                    pit != scopes_.back().end()) {
                    previous = pit->second;
                    had_previous = true;
                }
                if (!store)
                    store = llvm::Constant::getNullValue(llvm_type(tEff));
                if (had_previous && previous.slot &&
                    previous.type == tEff && sg != '@') {
                    // Redefinition in the same environment updates the existing
                    // storage, so closures that captured it observe the new
                    // value (and revive after `del x; int x = ...`).
                    slot = previous.slot;
                    B->CreateStore(store, slot);
                } else if (top_level_) {
                    // 顶层变量提升为模块全局，使函数可跨作用域访问
                    auto* gv = new llvm::GlobalVariable(
                        *mod_, llvm_type(tEff), false,
                        llvm::GlobalValue::InternalLinkage,
                        llvm::Constant::getNullValue(llvm_type(tEff)),
                        "g_" + nm);
                    B->CreateStore(store, gv);
                    slot = gv;
                } else {
                    slot = make_alloca(tEff, cur_bb()->getParent(), nm.c_str());
                    B->CreateStore(store, slot);
                    if (debug_on()) dbg_declare(nm, tEff, slot);
                }
                // 记录槽 + 类型；标识符访问时按需重新 load
                std::string oc;
                if (tEff == VType::Object)
                    oc = !sv.obj_class.empty() ? sv.obj_class
                                               : (is_auto ? std::string() : tb);
                // 元组：记录元素类型描述，供 type() 使用
                std::string tdesc;
                if (tEff == VType::Tuple && init)
                    tdesc = type_desc_of_expr(init.get());
                scopes_.back()[nm] =
                    LVal{tEff, B->CreateLoad(llvm_type(tEff), slot),
                         slot, refPointee, oc, tdesc};
                if (init && init->kind == ExprKind::Lambda)
                    scopes_.back()[nm].lambda =
                        static_cast<const LambdaExpr*>(init.get());
                scopes_.back()[nm].ref_chain = std::move(refChain);
                scopes_.back()[nm].ref_const = refConst;
                scopes_.back()[nm].ref_deleted_slot = refDeleted;
                if (had_previous && previous.live_slot) {
                    scopes_.back()[nm].live_slot = previous.live_slot;
                    B->CreateStore(B->getTrue(), previous.live_slot);
                }
                if (had_previous && previous.deleted_slot) {
                    scopes_.back()[nm].deleted_slot = previous.deleted_slot;
                    B->CreateStore(B->getFalse(), previous.deleted_slot);
                }
                scopes_.back()[nm].elem_params = sv.elem_params;
                scopes_.back()[nm].elem_arg_types = sv.elem_arg_types;
                // Preserve generic element types from explicit declarations
                // such as pair<int, str> / tuple<int, str, float>.
                if (vd->type && !vd->type->params.empty() &&
                    (tEff == VType::Pair || tEff == VType::Tuple)) {
                    std::vector<VType> declared;
                    for (auto& tp : vd->type->params)
                        declared.push_back(type_from_name(tp->base_name));
                    scopes_.back()[nm].elem_params = std::move(declared);
                }
                if (tEff == VType::List || tEff == VType::StrList) {
                    if (vd->type && !vd->type->params.empty()) {
                        std::string et = vd->type->params[0]->base_name;
                        if (et == "str" || et == "string")
                            scopes_.back()[nm].elem_type = VType::Str;
                        else if (et == "float")
                            scopes_.back()[nm].elem_type = VType::Float;
                        else if (et == "bool")
                            scopes_.back()[nm].elem_type = VType::Bool;
                        else
                            scopes_.back()[nm].elem_type = VType::Int;
                    } else if (sv.elem_type != VType::Void) {
                        scopes_.back()[nm].elem_type = sv.elem_type;
                    }
                }
            }
            break;
        }
        case StmtKind::ConstDecl: {
            gen_const_decl(static_cast<const ConstDeclStmt*>(s));
            break;
        }
        case StmtKind::Del: {
            gen_del(static_cast<const DelStmt*>(s));
            break;
        }
        case StmtKind::ClassDecl: {
            gen_class(static_cast<const ClassDeclStmt*>(s));
            break;
        }
        case StmtKind::OperatorDecl: {
            // 按源码顺序生成 operator 函数体（其引用的类/方法此时已生成）
            gen_operator_fn(static_cast<const OperatorDeclStmt*>(s));
            break;
        }
        case StmtKind::ExtDef: {
            // 声明外部 C 函数（无函数体；调用点见 gen_call）
            gen_extdef(static_cast<const ExtDefStmt*>(s));
            break;
        }
        case StmtKind::ExprStmt: {
            gen_expr(static_cast<const ExprStmt*>(s)->expr.get());
            break;
        }
        case StmtKind::If: {
            auto* ifs = static_cast<const IfStmt*>(s);
            llvm::Function* F = cur_bb()->getParent();
            auto mkBB = [&](const char* n) {
                return llvm::BasicBlock::Create(B->getContext(), n, F);
            };
            llvm::BasicBlock* mergeBB = mkBB("if.end");
            // 主 if
            llvm::BasicBlock* thenBB = mkBB("if.then");
            llvm::BasicBlock* nextBB = mkBB("if.next");
            LVal cond = gen_expr(ifs->cond.get());
            B->CreateCondBr(gen_truthiness(cond), thenBB, nextBB);
            B->SetInsertPoint(thenBB);
            for (auto& st : ifs->then_body->stmts) {
                if (block_has_term(cur_bb())) break;
                gen_stmt(st.get());
            }
            if (!block_has_term(cur_bb())) B->CreateBr(mergeBB);
            // elif 链：各自独立 cond->body 块，串在 next 上
            llvm::BasicBlock* cur = nextBB;
            for (auto& el : ifs->elif_list) {
                llvm::BasicBlock* eThen = mkBB("elif.then");
                llvm::BasicBlock* eNext = mkBB("elif.next");
                B->SetInsertPoint(cur);
                LVal ec = gen_expr(el.cond.get());
                B->CreateCondBr(gen_truthiness(ec), eThen, eNext);
                B->SetInsertPoint(eThen);
                for (auto& st : el.body->stmts) {
                    if (block_has_term(cur_bb())) break;
                    gen_stmt(st.get());
                }
                if (!block_has_term(cur_bb())) B->CreateBr(mergeBB);
                cur = eNext;
            }
            // else（或缺省）汇入 merge
            B->SetInsertPoint(cur);
            if (ifs->else_body) {
                for (auto& st : ifs->else_body->stmts) {
                    if (block_has_term(cur_bb())) break;
                    gen_stmt(st.get());
                }
            }
            if (!block_has_term(cur_bb())) B->CreateBr(mergeBB);
            B->SetInsertPoint(mergeBB);
            break;
        }
        case StmtKind::While: {
            auto* w = static_cast<const WhileStmt*>(s);
            llvm::Function* F = cur_bb()->getParent();
            llvm::BasicBlock* condBB =
                llvm::BasicBlock::Create(B->getContext(), "while.cond", F);
            llvm::BasicBlock* bodyBB =
                llvm::BasicBlock::Create(B->getContext(), "while.body", F);
            llvm::BasicBlock* endBB =
                llvm::BasicBlock::Create(B->getContext(), "while.end", F);

            B->CreateBr(condBB);
            B->SetInsertPoint(condBB);
            LVal cond = gen_expr(w->cond.get());
            B->CreateCondBr(gen_truthiness(cond), bodyBB, endBB);

            B->SetInsertPoint(bodyBB);
            continue_blocks_.push_back(condBB);
            break_blocks_.push_back(endBB);
            loop_eh_marks_.push_back(eh_cleanups_.size());
            for (auto& st : w->body->stmts) {
                if (block_has_term(cur_bb())) break;
                gen_stmt(st.get());
            }
            if (!block_has_term(cur_bb())) B->CreateBr(condBB);
            break_blocks_.pop_back();
            continue_blocks_.pop_back();
            loop_eh_marks_.pop_back();

            B->SetInsertPoint(endBB);
            break;
        }
        case StmtKind::ForIn: {
            auto* fi = static_cast<const ForInStmt*>(s);
            llvm::Function* F = cur_bb()->getParent();
            LVal cont = gen_expr(fi->container.get());
            // 支持遍历 int list / set / tuple / int-key dict
            if (cont.type != VType::List && cont.type != VType::Dict &&
                cont.type != VType::Set && cont.type != VType::UndSet &&
                cont.type != VType::Tuple &&
                cont.type != VType::StrList && cont.type != VType::StrListList)
                break;
            const bool isDict = (cont.type == VType::Dict);
            const bool dictStrKeys =
                isDict && !cont.elem_params.empty() &&
                cont.elem_params[0] == VType::Str;
            const bool isTuple = (cont.type == VType::Tuple);
            const bool isStrList = (cont.type == VType::StrList);
            const bool isStrListList = (cont.type == VType::StrListList);

            llvm::BasicBlock* condBB =
                llvm::BasicBlock::Create(B->getContext(), "for.cond", F);
            llvm::BasicBlock* bodyBB =
                llvm::BasicBlock::Create(B->getContext(), "for.body", F);
            llvm::BasicBlock* updBB =
                llvm::BasicBlock::Create(B->getContext(), "for.upd", F);
            llvm::BasicBlock* endBB =
                llvm::BasicBlock::Create(B->getContext(), "for.end", F);

            llvm::AllocaInst* idxSlot = make_alloca(VType::Int, F, "for.idx");
            B->CreateStore(B->getInt64(0), idxSlot);
            B->CreateBr(condBB);

            // 索引
            B->SetInsertPoint(
                updBB);  // 先建 upd（含计数递增），供 continue/下次迭代使用
            llvm::Value* i1 = B->CreateLoad(B->getInt64Ty(), idxSlot);
            B->CreateStore(B->CreateAdd(i1, B->getInt64(1)), idxSlot);
            B->CreateBr(condBB);

            B->SetInsertPoint(condBB);
            llvm::Value* len =
                isDict
                    ? B->CreateCall(llvm::cast<llvm::Function>(
                                        decl_vor(dictStrKeys
                                                     ? "vor_dict_str_key_count"
                                                     : "vor_dict_int_key_count",
                                                 VType::Int, {VType::Dict})),
                                    {cont.val})
                    : (isTuple
                           ? B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                               "vor_tuple_len", VType::Int,
                                               {VType::Tuple})),
                                           {cont.val})
                           : B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                               "vor_list_len", VType::Int,
                                               {VType::List})),
                                           {cont.val}));
            llvm::Value* ic = B->CreateLoad(B->getInt64Ty(), idxSlot);
            llvm::Value* less = B->CreateICmpSLT(ic, len);
            B->CreateCondBr(less, bodyBB, endBB);

            // 主题：把元素 bind 到 var（按容器元素类型选择 int/str）
            B->SetInsertPoint(bodyBB);
            const VType elType =
                dictStrKeys
                    ? VType::Str
                    : (isStrList
                    ? VType::Str
                    : (isStrListList
                           ? VType::StrList
                           : (cont.type == VType::List &&
                                              (cont.elem_type == VType::Pair ||
                                               cont.elem_type == VType::Tuple)
                                          ? cont.elem_type
                                          : VType::Int)));
            llvm::AllocaInst* varSlot = make_alloca(elType, F, fi->var.c_str());
            llvm::Value* idxv = B->CreateLoad(B->getInt64Ty(), idxSlot);
            llvm::Value* elem;
            if (isDict)
                elem = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        dictStrKeys ? "vor_dict_str_key_at"
                                    : "vor_dict_int_key_at",
                        dictStrKeys ? VType::Str : VType::Int,
                        {VType::Dict, VType::Int})),
                    {cont.val, idxv});
            else if (isTuple)
                elem = B->CreateCall(llvm::cast<llvm::Function>(
                                         decl_vor("vor_tuple_at", VType::Int,
                                                  {VType::Tuple, VType::Int})),
                                     {cont.val, idxv});
            else if (isStrList)
                elem = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                         "vor_list_get_str", VType::Str,
                                         {VType::StrList, VType::Int})),
                                     {cont.val, idxv});
            else if (isStrListList)
                elem = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                         "vor_list_get_strlist", VType::StrList,
                                         {VType::StrListList, VType::Int})),
                                     {cont.val, idxv});
            else
                elem = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_list_get", VType::Int, {VType::List, VType::Int})),
                    {cont.val, idxv});
            if (elType == VType::Pair || elType == VType::Tuple)
                elem = B->CreateIntToPtr(elem, B->getPtrTy(), "for.complex");
            B->CreateStore(elem, varSlot);
            scopes_.emplace_back();
            LVal loop_val{
                elType, B->CreateLoad(llvm_type(elType), varSlot), varSlot};
            loop_val.elem_params = cont.elem_params;
            scopes_.back()[fi->var] = loop_val;
            continue_blocks_.push_back(updBB);
            break_blocks_.push_back(endBB);
            loop_eh_marks_.push_back(eh_cleanups_.size());
            for (auto& st : fi->body->stmts) {
                if (block_has_term(B->GetInsertBlock())) break;
                gen_stmt(st.get());
            }
            if (!block_has_term(cur_bb())) B->CreateBr(updBB);
            break_blocks_.pop_back();
            continue_blocks_.pop_back();
            loop_eh_marks_.pop_back();
            scopes_.pop_back();

            B->SetInsertPoint(endBB);
            break;
        }
        case StmtKind::TryCatch: {
            auto* tc = static_cast<const TryCatchStmt*>(s);
            llvm::Function* F = cur_bb()->getParent();
            auto mkBB = [&](const char* n) {
                return llvm::BasicBlock::Create(B->getContext(), n, F);
            };
            llvm::BasicBlock* tryBB = mkBB("try.body");
            llvm::BasicBlock* catchBB = mkBB("try.catch");
            llvm::BasicBlock* endBB = mkBB("try.end");
            llvm::AllocaInst* jb =
                B->CreateAlloca(B->getInt64Ty(), B->getInt64(512), "jb");
            // int vor_ex_setjmp(void*) —— runtime 自实现，返回 0 首次/非 0 异常
            llvm::Function* sjf = llvm::cast<llvm::Function>(declare_runtime(
                "vor_ex_setjmp", B->getInt32Ty(), {B->getPtrTy()}));
            llvm::Value* sj = B->CreateCall(sjf, {jb});
            llvm::Value* isexc = B->CreateICmpEQ(sj, B->getInt32(0), "isexc");
            B->CreateCondBr(isexc, tryBB, catchBB);

            auto gen_finally = [&]() {
                if (tc->finally_body) {
                    for (auto& st : tc->finally_body->stmts) {
                        if (block_has_term(B->GetInsertBlock())) break;
                        gen_stmt(st.get());
                    }
                }
            };

            // ---- try 体：注册 handler，执行，弹出 ----
            B->SetInsertPoint(tryBB);
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_ex_push", VType::Void, {VType::Str})),
                          {B->CreatePointerCast(jb, B->getPtrTy())});
            size_t saved_eh = eh_cleanups_.size();
            eh_cleanups_.push_back(nullptr);
            for (auto& st : tc->try_body->stmts) {
                if (block_has_term(B->GetInsertBlock())) break;
                gen_stmt(st.get());
            }
            if (!block_has_term(B->GetInsertBlock())) {
                B->CreateCall(llvm::cast<llvm::Function>(
                                  decl_vor("vor_ex_pop", VType::Void, {})),
                              {});
                gen_finally();
                B->CreateBr(endBB);
            }
            eh_cleanups_.resize(saved_eh);

            // ---- catch 分支 ----
            // 进入 catchBB 时，抛出方已在 longjmp 前把该 handler 从 rt_ex_top_
            // 摘下并填好异常记录；vor_ex_begin_catch 激活该异常上下文供
            // `raise;` / 错误对象变量重抛，并返回 guard 供退出 catch 时恢复。
            B->SetInsertPoint(catchBB);
            llvm::Value* guard = B->CreateCall(
                declare_runtime("vor_ex_begin_catch", B->getPtrTy(), {}), {},
                "catch.guard");
            if (tc->catch_body) {
                // 写了类型：先按类型过滤；不匹配则保留原类型/坐标/调用栈向上抛
                llvm::BasicBlock* bodyBB = mkBB("try.catch.body");
                if (!tc->exception_type.empty() &&
                    tc->exception_type != "Error") {
                    llvm::BasicBlock* mismatchBB = mkBB("try.catch.mismatch");
                    llvm::Value* ty =
                        B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                          "vor_ex_type", VType::Str, {})),
                                      {});
                    llvm::Value* cmp = B->CreateCall(
                        llvm::cast<llvm::Function>(declare_runtime(
                            "vor_str_cmp", B->getInt32Ty(),
                            {B->getPtrTy(), B->getPtrTy()})),
                        {ty, vstr_const(tc->exception_type)});
                    B->CreateCondBr(B->CreateICmpEQ(cmp, B->getInt32(0)),
                                    bodyBB, mismatchBB);
                    B->SetInsertPoint(mismatchBB);
                    B->CreateCall(
                        declare_runtime("vor_ex_rethrow_guard",
                                        B->getVoidTy(), {B->getPtrTy()}),
                        {guard});
                    B->CreateUnreachable();
                } else {
                    B->CreateBr(bodyBB);
                }
                B->SetInsertPoint(bodyBB);
                llvm::Value* msgv =
                    B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                      "vor_ex_caught", VType::Str, {})),
                                  {});
                bool has_var = !tc->exception_var.empty();
                bool saved_top = top_level_;
                top_level_ = false;
                scopes_.emplace_back();
                if (has_var) {
                    llvm::AllocaInst* slot =
                        make_alloca(VType::Str, F, tc->exception_var.c_str());
                    B->CreateStore(msgv, slot);
                    LVal lv{VType::Str, B->CreateLoad(B->getPtrTy(), slot), slot};
                    lv.is_caught_error = !tc->exception_type.empty();
                    scopes_.back()[tc->exception_var] = lv;
                }
                eh_cleanups_.push_back(guard);
                for (auto& st : tc->catch_body->stmts) {
                    if (block_has_term(B->GetInsertBlock())) break;
                    gen_stmt(st.get());
                }
                if (!block_has_term(B->GetInsertBlock())) {
                    B->CreateCall(
                        declare_runtime("vor_ex_end_catch", B->getVoidTy(),
                                        {B->getPtrTy()}),
                        {guard});
                    gen_finally();
                    B->CreateBr(endBB);
                }
                eh_cleanups_.resize(saved_eh);
                scopes_.pop_back();
                top_level_ = saved_top;
            } else {
                // 无 catch：运行 finally 后按原异常记录重新抛出（对父级 handler）
                gen_finally();
                B->CreateCall(
                    declare_runtime("vor_ex_rethrow_guard", B->getVoidTy(),
                                    {B->getPtrTy()}),
                    {guard});
                B->CreateUnreachable();
            }

            B->SetInsertPoint(endBB);
            break;
        }
        case StmtKind::Assert: {
            auto* a = static_cast<const AssertStmt*>(s);
            llvm::Function* F = cur_bb()->getParent();
            llvm::BasicBlock* passBB =
                llvm::BasicBlock::Create(B->getContext(), "assert.pass", F);
            llvm::BasicBlock* failBB =
                llvm::BasicBlock::Create(B->getContext(), "assert.fail", F);
            LVal cond = gen_expr(a->cond.get());
            B->CreateCondBr(gen_truthiness(cond), passBB, failBB);
            // fail: throw "Assertion failed[: <msg>]"
            B->SetInsertPoint(failBB);
            // 内联 message->string 转换（与 gen_call 内 val_to_str
            // 等价，跨函数复用）
            llvm::Value* msgStr = B->CreateCall(
                llvm::cast<llvm::Function>(
                    decl_vor("vor_str_from_cstr", VType::Str, {VType::Str})),
                {B->CreateGlobalString("Assertion failed", "afail")});
            if (a->message) {
                LVal mv = gen_expr(a->message.get());
                llvm::Value* part = nullptr;
                if (mv.type == VType::Str)
                    part = mv.val;
                else if (mv.type == VType::Int)
                    part = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_i64_to_str", VType::Str, {VType::Int})),
                        {mv.val});
                else if (mv.type == VType::Float)
                    part = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_double_to_str", VType::Str, {VType::Float})),
                        {mv.val});
                else if (mv.type == VType::Bool) {
                    llvm::Value* t = B->CreateGlobalString("true", "bstr");
                    llvm::Value* f = B->CreateGlobalString("false", "bstr");
                    part = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_str_from_cstr", VType::Str, {VType::Str})),
                        {B->CreateSelect(mv.val, t, f)});
                } else {
                    part = B->CreateCall(
                        llvm::cast<llvm::Function>(decl_vor(
                            "vor_str_from_cstr", VType::Str, {VType::Str})),
                        {B->CreateGlobalString("", "estr")});
                }
                llvm::Value* sep = B->CreateCall(
                    llvm::cast<llvm::Function>(decl_vor(
                        "vor_str_from_cstr", VType::Str, {VType::Str})),
                    {B->CreateGlobalString(": ", "asep")});
                llvm::Value* head =
                    B->CreateCall(llvm::cast<llvm::Function>(
                                      decl_vor("vor_str_concat", VType::Str,
                                               {VType::Str, VType::Str})),
                                  {msgStr, sep});
                msgStr = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                           "vor_str_concat", VType::Str,
                                           {VType::Str, VType::Str})),
                                       {head, part});
            }
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_throw_str", VType::Void, {VType::Str})),
                          {msgStr});
            B->CreateUnreachable();
            B->SetInsertPoint(passBB);
            break;
        }
        case StmtKind::Raise: {
            auto* rs = static_cast<const RaiseStmt*>(s);
            llvm::Function* throwFn = llvm::cast<llvm::Function>(decl_vor(
                "vor_throw_typed", VType::Void, {VType::Str, VType::Str}));
            if (!rs->value) {
                // raise;  重抛当前捕获的异常记录（保留原始类型/坐标/调用栈）
                B->CreateCall(
                    declare_runtime("vor_rethrow", B->getVoidTy(), {}), {});
                B->CreateUnreachable();
                break;
            }
            // 类型化 catch 得到的错误对象变量：`raise e;` 原样重抛原始异常记录
            if (rs->value->kind == ExprKind::Identifier) {
                const std::string& nm =
                    static_cast<const IdentifierExpr*>(rs->value.get())->name;
                LVal lv;
                if (lookup_var(nm, lv) && lv.is_caught_error) {
                    B->CreateCall(
                        declare_runtime("vor_rethrow", B->getVoidTy(), {}),
                        {});
                    B->CreateUnreachable();
                    break;
                }
            }
            // raise 表达式;  内建错误构造器 -> 取其类型名与首个实参作消息
            std::string etype = "Error";
            const Expr* msgExpr = rs->value.get();
            if (msgExpr->kind == ExprKind::Call) {
                auto* c = static_cast<const CallExpr*>(msgExpr);
                if (c->callee->kind == ExprKind::Identifier) {
                    const std::string& cn =
                        static_cast<const IdentifierExpr*>(c->callee.get())
                            ->name;
                    if (is_builtin_error_type(cn)) {
                        etype = cn;
                        msgExpr = c->args.empty() ? nullptr : c->args[0].get();
                    }
                }
            }
            llvm::Value* msgStr =
                msgExpr ? to_vstr(gen_expr(msgExpr)) : vstr_const("");
            B->CreateCall(throwFn, {vstr_const(etype), msgStr});
            B->CreateUnreachable();
            break;
        }
        case StmtKind::Match: {
            auto* m = static_cast<const MatchStmt*>(s);
            llvm::Function* F = cur_bb()->getParent();
            auto mkBB = [&](const char* n) {
                return llvm::BasicBlock::Create(B->getContext(), n, F);
            };
            llvm::BasicBlock* endBB = mkBB("match.end");
            LVal subj = gen_expr(m->subject.get());
            // 每个 case 生成一个条件跳转；default/绑定模式 = 无条件 else
            llvm::BasicBlock* cur = cur_bb();
            bool emitted = false;
            for (auto& cs : m->cases) {
                llvm::BasicBlock* bodyBB = mkBB("match.body");
                llvm::BasicBlock* nextBB = mkBB("match.next");
                if (!cs.pattern || cs.pattern->kind == ExprKind::Identifier) {
                    // default / 绑定模式：无条件进入（编译器不绑定，视作通配）
                    B->SetInsertPoint(cur);
                    B->CreateBr(bodyBB);
                } else {
                    // 字面量：subject == pattern
                    B->SetInsertPoint(cur);
                    // 构造比较：subject 与 case 字面量相等
                    // 复用 gen_expr 对 BinaryOpExpr "==" 的处理，但需 subject
                    // 作为操作数。 直接构造临时表达式不可行（gen_expr
                    // 需新节点），改用手动比较。
                    LVal pv = gen_expr(cs.pattern.get());
                    llvm::Value* cmp;
                    if (subj.type == VType::Str || pv.type == VType::Str) {
                        llvm::Value* fn = llvm::cast<llvm::Function>(
                            declare_runtime("vor_str_cmp", B->getInt32Ty(),
                                            {B->getPtrTy(), B->getPtrTy()}));
                        llvm::Value* l =
                            subj.type == VType::Str
                                ? subj.val
                                : B->CreateCall(
                                      llvm::cast<llvm::Function>(
                                          decl_vor("vor_i64_to_str", VType::Str,
                                                   {VType::Int})),
                                      {to_i64(subj)});
                        llvm::Value* r =
                            pv.type == VType::Str
                                ? pv.val
                                : B->CreateCall(
                                      llvm::cast<llvm::Function>(
                                          decl_vor("vor_i64_to_str", VType::Str,
                                                   {VType::Int})),
                                      {to_i64(pv)});
                        llvm::Value* c = B->CreateCall(
                            llvm::cast<llvm::Function>(fn), {l, r});
                        cmp = B->CreateICmpEQ(c, B->getInt32(0));
                    } else {
                        cmp = B->CreateICmpEQ(to_i64(subj), to_i64(pv));
                    }
                    B->CreateCondBr(cmp, bodyBB, nextBB);
                }
                B->SetInsertPoint(bodyBB);
                for (auto& st : cs.body->stmts) gen_stmt(st.get());
                if (!block_has_term(cur_bb())) B->CreateBr(endBB);
                cur = nextBB;
                emitted = true;
            }
            if (emitted) {
                B->SetInsertPoint(cur);
                B->CreateBr(endBB);
            }
            B->SetInsertPoint(endBB);
            break;
        }
        case StmtKind::Return:
            gen_return(static_cast<const ReturnStmt*>(s));
            break;
        case StmtKind::GlobalDecl: {
            auto* gd = static_cast<const GlobalDeclStmt*>(s);
            auto& globals = scopes_.front();
            for (const auto& name : gd->names) {
                auto found = globals.find(name);
                if (found == globals.end())
                    throw std::runtime_error("undefined global variable '" +
                                             name + "'");
                // At module scope this is a no-op; inside a function it
                // replaces a same-named local with the global storage.
                if (scopes_.size() >= 2) {
                    size_t target = function_scope_indices_.empty()
                                        ? scopes_.size() - 1
                                        : function_scope_indices_.back();
                    scopes_[target][name] = found->second;
                }
            }
            break;
        }
        case StmtKind::FunctionDef: {
            auto* fd = static_cast<const FunctionDefStmt*>(s);
            bool redefined_after_del = deleted_fns_.erase(fd->name) > 0;
            // The interpreter evaluates defaults while registering the
            // function, then evaluates an omitted default again at the call.
            for (auto& p : fd->params)
                if (p->default_value) (void)gen_expr(p->default_value.get());
            // 函数原型：返回类型默认
            // i64，参数按类型；首参数为闭包指针（供一等函数传参统一签名）
            std::vector<llvm::Type*> params;
            std::vector<VType> ptypes;
            params.push_back(B->getPtrTy());  // closure 参数（函数体内忽略）
            for (auto& p : fd->params) {
                VType t = param_type(*p);
                // Pre-registered inferred type wins for untyped parameters
                // (e.g. a string argument observed at a call site).
                auto pit = fn_param_types_.find(fd->name);
                size_t idx = ptypes.size();
                if (pit != fn_param_types_.end() && idx < pit->second.size() &&
                    !p->type)
                    t = pit->second[idx];
                params.push_back(llvm_type(t));
                ptypes.push_back(t);
            }
            llvm::FunctionType* FT =
                llvm::FunctionType::get(llvm_type(VType::Int), params, false);
            // 返回类型：声明了就用声明类型，否则（def / auto）按 return
            // 语句推断
            scopes_.emplace_back();
            for (size_t k = 0; k < fd->params.size() && k < ptypes.size();
                 ++k) {
                LVal lv{ptypes[k], nullptr};
                if (ptypes[k] == VType::Object && fd->params[k]->type)
                    lv.obj_class = fd->params[k]->type->base_name;
                scopes_.back()[fd->params[k]->name] = lv;
            }
            VType rt;
            if (auto rit = fn_ret_map_.find(fd->name); rit != fn_ret_map_.end())
                rt = rit->second;  // pre-registered (call-site aware) signature
            else
                rt = (fd->ret_type.empty() || fd->ret_type == "auto")
                         ? infer_fn_ret(fd)
                         : type_from_name(fd->ret_type);
            scopes_.pop_back();
            fn_ret_map_[fd->name] = rt;
            FT = llvm::FunctionType::get(llvm_type(rt), params, false);
            llvm::Function* fn = mod_->getFunction(fd->name);
            if (fn && redefined_after_del) {
                // Keep the old body alive for references already emitted, but
                // make the source-level name resolve to the new definition.
                fn->setName(fd->name + ".deleted." +
                            std::to_string(lam_seq_++));
                fn = nullptr;
            }
            if (!fn)
                fn = llvm::Function::Create(FT, llvm::Function::ExternalLinkage,
                                            fd->name, mod_);

            // 失败：无法递归生成已存在（首次）。设入口不做，此处仅声明。
            // LLVM 需要函数体在此生成；这里直接生成体。
            llvm::Function* saved = cur_fn_;
            cur_fn_ = fn;
            llvm::IRBuilderBase::InsertPointGuard guard(*B);
            llvm::BasicBlock* entry =
                llvm::BasicBlock::Create(B->getContext(), "entry", fn);
            B->SetInsertPoint(entry);
            llvm::DISubprogram* saved_sp = cur_sp_;
            unsigned saved_dbg_line = dbg_line_;
            if (debug_on()) dbg_begin_func(fn, fd->name.c_str());
            emit_frame_push(fd->name);
            auto saved_eh = std::move(eh_cleanups_);
            auto saved_loop_eh = std::move(loop_eh_marks_);
            auto saved_breaks = std::move(break_blocks_);
            auto saved_conts = std::move(continue_blocks_);
            eh_cleanups_.clear();
            loop_eh_marks_.clear();
            break_blocks_.clear();
            continue_blocks_.clear();
            scopes_.emplace_back();
            function_scope_indices_.push_back(scopes_.size() - 1);
            bool saved_toplevel = top_level_;
            top_level_ = false;  // 函数体内变量为局部
            unsigned i = 0;
            for (auto& p : fd->params) {
                llvm::Argument* arg =
                    fn->arg_begin() + i + 1;  // 跳过 closure 参数
                arg->setName(p->name);
                llvm::AllocaInst* a =
                    make_alloca(ptypes[i], fn, p->name.c_str());
                B->CreateStore(arg, a);
                LVal lv{ptypes[i], B->CreateLoad(llvm_type(ptypes[i]), a), a};
                if (ptypes[i] == VType::Object && p->type)
                    lv.obj_class = p->type->base_name;
                if (p->type)
                    for (auto& tp : p->type->params)
                        lv.elem_params.push_back(
                            type_from_name(tp->base_name));
                scopes_.back()[p->name] = lv;
                if (debug_on()) dbg_declare(p->name, ptypes[i], a);
                ++i;
            }
            for (auto& st : fd->body->stmts) {
                if (block_has_term(B->GetInsertBlock())) break;
                gen_stmt(st.get());
            }
            if (!block_has_term(B->GetInsertBlock())) {
                emit_frame_pop();
                B->CreateRet(llvm::Constant::getNullValue(llvm_type(rt)));
            }
            scopes_.pop_back();
            function_scope_indices_.pop_back();
            eh_cleanups_ = std::move(saved_eh);
            loop_eh_marks_ = std::move(saved_loop_eh);
            break_blocks_ = std::move(saved_breaks);
            continue_blocks_ = std::move(saved_conts);
            cur_sp_ = saved_sp;
            dbg_line_ = saved_dbg_line;
            top_level_ = saved_toplevel;
            cur_fn_ = saved;
            fn_ret_ = rt;
            break;
        }
        case StmtKind::Assign: {
            auto* as = static_cast<const AssignStmt*>(s);
            gen_expr(as->assign.get());
            break;
        }
        case StmtKind::Break: {
            if (break_blocks_.empty())
                throw std::runtime_error("break outside of a loop");
            if (!block_has_term(cur_bb())) {
                if (!loop_eh_marks_.empty())
                    emit_eh_cleanups(loop_eh_marks_.back());
                B->CreateBr(break_blocks_.back());
            }
            break;
        }
        case StmtKind::Continue: {
            if (continue_blocks_.empty())
                throw std::runtime_error("continue outside of a loop");
            if (!block_has_term(cur_bb())) {
                if (!loop_eh_marks_.empty())
                    emit_eh_cleanups(loop_eh_marks_.back());
                B->CreateBr(continue_blocks_.back());
            }
            break;
        }
        default:
            break;
    }
}

// ==================== class / 实例（运行时装箱） ====================
void Gen::collect_classes() {
    for (auto& st : prog_.stmts) {
        if (st->kind != StmtKind::ClassDecl) continue;
        auto* cd = static_cast<const ClassDeclStmt*>(st.get());
        ClassInfo ci;
        ci.name = cd->name;
        ci.parent = cd->parent;
        for (auto& f : cd->fields) ci.fields.emplace_back(f.type, f.name);
        for (auto& m : cd->methods) ci.methods.push_back(m.get());
        classes_[cd->name] = std::move(ci);
    }
}

const Gen::ClassInfo* Gen::find_class(const std::string& n) const {
    auto it = classes_.find(n);
    return it == classes_.end() ? nullptr : &it->second;
}

// 沿父链查找方法（子类优先）；owner 回传定义所在类名
const FunctionDefStmt* Gen::find_method(const std::string& cls,
                                        const std::string& name,
                                        std::string* owner) const {
    const ClassInfo* ci = find_class(cls);
    while (ci) {
        for (auto* m : ci->methods)
            if (m->name == name) {
                if (owner) *owner = ci->name;
                return m;
            }
        ci = ci->parent.empty() ? nullptr : find_class(ci->parent);
    }
    return nullptr;
}

llvm::GlobalVariable* Gen::class_global(const std::string& name) {
    const std::string gname = "g_cls_" + name;
    if (llvm::GlobalVariable* gv = mod_->getGlobalVariable(gname)) return gv;
    return new llvm::GlobalVariable(
        *mod_, B->getPtrTy(), false, llvm::GlobalValue::InternalLinkage,
        llvm::Constant::getNullValue(B->getPtrTy()), gname);
}

llvm::Value* Gen::cstr(const std::string& s) {
    return B->CreateGlobalString(s, "cstr");
}

llvm::Value* Gen::coerce_arg(LVal v, VType target) {
    if (target == VType::Str && v.type != VType::Str)
        return to_vstr(v);
    if (target == VType::Float && v.type != VType::Float) {
        if (v.type == VType::Int || v.type == VType::Bool)
            return B->CreateSIToFP(v.val, B->getDoubleTy(), "a.f");
        if (v.type == VType::ExtFloat)
            return B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_ext_to_f64", VType::Float, {VType::ExtFloat})),
                {v.val});
    }
    if (target == VType::Bool && v.type != VType::Bool)
        return gen_truthiness(v);
    if (target == VType::Int && v.type == VType::Float)
        return B->CreateFPToSI(v.val, B->getInt64Ty(), "a.i");
    if (target == VType::Int && v.type == VType::UInt)
        return v.val;
    if (target == VType::UInt && v.type != VType::UInt)
        return to_i64(v);
    if (target == VType::Int && v.type == VType::Bool)
        return B->CreateZExt(v.val, B->getInt64Ty(), "a.i");
    if (target == VType::Char || target == VType::Unichar) {
        llvm::Value* iv = to_i64(v);
        if (target == VType::Char)
            iv = B->CreateAnd(iv, B->getInt64(0xFF), "a.char");
        return iv;
    }
    // 类实例与整型槽互转（64 位同宽，按位透传，避免 IR 类型不匹配）
    if (target == VType::Int && v.type == VType::Object)
        return B->CreatePtrToInt(v.val, B->getInt64Ty(), "a.p2i");
    if (target == VType::Object && v.type == VType::Int)
        return B->CreateIntToPtr(v.val, B->getPtrTy(), "a.i2p");
    return v.val;  // int / 指针同宽
}

std::vector<Gen::BoundArg> Gen::bind_call_args(
    const std::vector<std::unique_ptr<ParamDecl>>& params,
    const std::vector<ExprPtr>& positional,
    const std::vector<std::pair<std::string, ExprPtr>>& kwargs,
    size_t param_offset, const std::string& owner_desc) {
    std::vector<BoundArg> bound;
    size_t np = params.size();
    std::vector<bool> filled(np, false);
    size_t vararg_index = np;
    for (size_t i = param_offset; i < np; ++i) {
        if (params[i]->is_vararg) {
            vararg_index = i;
            break;
        }
    }
    size_t available = np > param_offset ? np - param_offset : 0;
    if (positional.size() > available && vararg_index == np)
        throw std::runtime_error(owner_desc + " accepts at most " +
                                 std::to_string(available) +
                                 " arguments, got " +
                                 std::to_string(positional.size()));
    size_t positional_count = positional.size();
    if (vararg_index < np) {
        size_t before_vararg = vararg_index - param_offset;
        if (positional_count > before_vararg)
            positional_count = before_vararg;
    }
    for (size_t i = 0; i < positional_count; ++i) {
        size_t pi = param_offset + i;
        bound.push_back({gen_expr(positional[i].get()), pi});
        filled[pi] = true;
    }
    if (vararg_index < np) {
        size_t first_extra = vararg_index - param_offset;
        llvm::Value* list = B->CreateCall(
            llvm::cast<llvm::Function>(
                decl_vor("vor_list_new", VType::List, {})),
            {});
        VType elem = VType::Void;
        for (size_t i = first_extra; i < positional.size(); ++i) {
            LVal v = gen_expr(positional[i].get());
            if (elem == VType::Void)
                elem = v.type;
            else if (elem != v.type)
                elem = VType::Int;
            B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_list_push", VType::Void,
                    {VType::List, VType::Int})),
                {list, to_i64(v)});
        }
        LVal packed{VType::List, list};
        packed.elem_type = elem;
        bound.push_back({packed, vararg_index});
        filled[vararg_index] = true;
    }
    for (const auto& [name, expr] : kwargs) {
        size_t pi = np;
        for (size_t i = param_offset; i < np; ++i) {
            if (params[i]->name == name) {
                pi = i;
                break;
            }
        }
        if (pi == np || params[pi]->is_vararg)
            throw std::runtime_error("unexpected keyword argument '" + name +
                                     "' for " + owner_desc);
        if (filled[pi])
            throw std::runtime_error("multiple values for argument '" + name +
                                     "'");
        bound.push_back({gen_expr(expr.get()), pi});
        filled[pi] = true;
    }
    for (size_t pi = param_offset; pi < np; ++pi) {
        if (params[pi]->is_vararg) continue;
        if (filled[pi]) continue;
        const ParamDecl& p = *params[pi];
        if (!p.default_value)
            throw std::runtime_error("missing argument '" + p.name + "' for " +
                                     owner_desc);
        bound.push_back({gen_expr(p.default_value.get()), pi});
        filled[pi] = true;
    }
    // Sort into declaration order so the LLVM call matches the callee ABI.
    std::sort(bound.begin(), bound.end(),
              [](const BoundArg& a, const BoundArg& b) {
                  return a.param_index < b.param_index;
              });
    return bound;
}

// 常量 C 字符串 -> VStr*（需要 VStr* 形参的运行时函数使用）
llvm::Value* Gen::vstr_const(const std::string& s) {
    return B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                             "vor_str_from_cstr", VType::Str, {VType::Str})),
                         {B->CreateGlobalString(s, "vs")});
}

// 把值规整为 VStr*（供 raise 消息使用；str 直接返回，标量转字符串）
llvm::Value* Gen::to_vstr(LVal v) {
    auto cvt = [&](const char* fn, std::vector<VType> p, llvm::Value* a) {
        return B->CreateCall(
            llvm::cast<llvm::Function>(decl_vor(fn, VType::Str, p)), {a});
    };
    if (v.type == VType::Str) return v.val;
    if (v.type == VType::Json) return v.val;
    if (v.type == VType::Bin)
        return cvt("vor_bin_decode", {VType::Bin}, v.val);
    if (v.type == VType::Int)
        return cvt("vor_i64_to_str", {VType::Int}, v.val);
    if (v.type == VType::UInt)
        return cvt("vor_u64_to_str", {VType::UInt}, v.val);
    if (v.type == VType::Float)
        return cvt("vor_double_to_str", {VType::Float}, v.val);
    if (v.type == VType::Char || v.type == VType::Unichar)
        return cvt(v.type == VType::Char ? "vor_char_to_str"
                                         : "vor_unichar_to_str",
                   {VType::Int}, v.val);
    if (v.type == VType::Bool) {
        llvm::Value* t = B->CreateGlobalString("true", "bstr");
        llvm::Value* f = B->CreateGlobalString("false", "bstr");
        return cvt("vor_str_from_cstr", {VType::Str},
                   B->CreateSelect(v.val, t, f));
    }
    auto type_code = [](VType t) -> int {
        if (t == VType::Str) return 1;
        if (t == VType::Float) return 2;
        if (t == VType::Char || t == VType::Unichar) return 3;
        return 0;
    };
    if (v.type == VType::List || v.type == VType::StrList ||
        v.type == VType::Stack || v.type == VType::Queue ||
        v.type == VType::Set || v.type == VType::UndSet) {
        int code = 0;
        if (v.type == VType::StrList || v.elem_type == VType::Str)
            code = 1;
        else if (v.elem_type == VType::Float)
            code = 2;
        else if (v.elem_type == VType::Char ||
                 v.elem_type == VType::Unichar)
            code = 3;
        llvm::Value* fn = decl_vor("vor_list_to_str", VType::Str,
                                   {VType::List, VType::Int});
        return B->CreateCall(llvm::cast<llvm::Function>(fn),
                             {v.val, B->getInt64(code)});
    }
    if (v.type == VType::Dict) {
        llvm::Value* fn = decl_vor("vor_dict_to_str", VType::Str,
                                   {VType::Dict});
        return B->CreateCall(llvm::cast<llvm::Function>(fn), {v.val});
    }
    if (v.type == VType::Pair) {
        int ft = v.elem_params.size() > 0 ? type_code(v.elem_params[0]) : 0;
        int st = v.elem_params.size() > 1 ? type_code(v.elem_params[1]) : 0;
        llvm::Value* fn = decl_vor(
            "vor_pair_to_str", VType::Str,
            {VType::Pair, VType::Int, VType::Int});
        return B->CreateCall(llvm::cast<llvm::Function>(fn),
                             {v.val, B->getInt64(ft), B->getInt64(st)});
    }
    if (v.type == VType::Tuple) {
        long long mask = 0;
        for (size_t i = 0; i < v.elem_params.size() && i < 30; ++i)
            mask |= ((long long)type_code(v.elem_params[i])) << (2 * i);
        llvm::Value* fn = decl_vor(
            "vor_tuple_to_str", VType::Str,
            {VType::Tuple, VType::Int, VType::Int});
        return B->CreateCall(
            llvm::cast<llvm::Function>(fn),
            {v.val, B->getInt64(mask),
             B->getInt64((long long)v.elem_params.size())});
    }
    return cvt("vor_str_from_cstr", {VType::Str},
               B->CreateGlobalString("", "estr"));
}

void Gen::gen_class(const ClassDeclStmt* cd) {
    llvm::GlobalVariable* gv = class_global(cd->name);
    llvm::Value* basePtr = llvm::Constant::getNullValue(B->getPtrTy());
    if (!cd->parent.empty()) {
        if (!classes_.count(cd->parent))
            throw std::runtime_error("unknown parent class '" + cd->parent +
                                     "' (in class " + cd->name + ")");
        basePtr =
            B->CreateLoad(B->getPtrTy(), class_global(cd->parent), "base");
    }
    llvm::Function* newFn = llvm::cast<llvm::Function>(declare_runtime(
        "vor_class_new", B->getPtrTy(), {B->getPtrTy(), B->getPtrTy()}));
    llvm::Value* cls = B->CreateCall(newFn, {cstr(cd->name), basePtr}, "cls");
    B->CreateStore(cls, gv);
    llvm::Function* addFn = llvm::cast<llvm::Function>(declare_runtime(
        "vor_class_add_field", B->getVoidTy(), {B->getPtrTy(), B->getPtrTy()}));
    for (auto& f : cd->fields) B->CreateCall(addFn, {cls, cstr(f.name)});
    for (auto& m : cd->methods) gen_method_fn(cd->name, m.get());
}

// 方法：签名 (self, 形参...)；self 为 Object，其余形参按声明类型
void Gen::gen_method_fn(const std::string& cls, const FunctionDefStmt* fd) {
    const std::string mname = cls + "." + fd->name;
    if (mod_->getFunction(mname)) return;
    // Match top-level function registration: evaluate defaults once when the
    // method is declared, in the enclosing class-declaration scope.
    for (auto& p : fd->params)
        if (p->default_value) (void)gen_expr(p->default_value.get());
    auto pv = [this](const ParamDecl& p) -> VType { return param_type(p); };
    auto ptn = [](const auto& p) -> std::string {
        return (p && p->type) ? p->type->base_name : std::string();
    };
    std::vector<llvm::Type*> params{B->getPtrTy()};  // self
    std::vector<VType> ptypes;
    std::vector<std::string> ptnames;  // 形参声明的类型名（供 obj_class 记录）
    for (size_t i = 1; i < fd->params.size(); ++i) {
        VType t = pv(*fd->params[i]);
        params.push_back(llvm_type(t));
        ptypes.push_back(t);
        ptnames.push_back(ptn(fd->params[i]));
    }
    // 推断返回类型：临时作用域放入 self 与形参
    scopes_.emplace_back();
    scopes_.back()["self"] =
        LVal{VType::Object, nullptr, nullptr, VType::Void, cls};
    for (size_t i = 0; i < ptypes.size(); ++i) {
        LVal lv{ptypes[i], nullptr};
        if (ptypes[i] == VType::Object) lv.obj_class = ptnames[i];
        if (fd->params[i + 1]->type)
            for (auto& tp : fd->params[i + 1]->type->params)
                lv.elem_params.push_back(type_from_name(tp->base_name));
        scopes_.back()[fd->params[i + 1]->name] = lv;
    }
    VType rt = (fd->ret_type.empty() || fd->ret_type == "auto")
                   ? infer_fn_ret(fd)
                   : type_from_name(fd->ret_type);
    scopes_.pop_back();
    fn_ret_map_[mname] = rt;

    llvm::FunctionType* FT =
        llvm::FunctionType::get(llvm_type(rt), params, false);
    llvm::Function* fn = llvm::Function::Create(
        FT, llvm::Function::ExternalLinkage, mname, mod_);
    llvm::Function* saved = cur_fn_;
    cur_fn_ = fn;
    llvm::IRBuilderBase::InsertPointGuard guard(*B);
    llvm::BasicBlock* entry =
        llvm::BasicBlock::Create(B->getContext(), "entry", fn);
    B->SetInsertPoint(entry);
    llvm::DISubprogram* saved_sp = cur_sp_;
    unsigned saved_dbg_line = dbg_line_;
    if (debug_on()) dbg_begin_func(fn, mname.c_str());
    emit_frame_push(fd->name);
    auto saved_eh = std::move(eh_cleanups_);
    auto saved_loop_eh = std::move(loop_eh_marks_);
    auto saved_breaks = std::move(break_blocks_);
    auto saved_conts = std::move(continue_blocks_);
    eh_cleanups_.clear();
    loop_eh_marks_.clear();
    break_blocks_.clear();
    continue_blocks_.clear();
    scopes_.emplace_back();
    function_scope_indices_.push_back(scopes_.size() - 1);
    bool saved_toplevel = top_level_;
    top_level_ = false;
    fn->arg_begin()->setName("self");
    scopes_.back()["self"] =
        LVal{VType::Object, fn->getArg(0), nullptr, VType::Void, cls};
    for (size_t i = 0; i < ptypes.size(); ++i) {
        const std::string& pn = fd->params[i + 1]->name;
        llvm::Argument* arg = fn->arg_begin() + (unsigned)i + 1;
        arg->setName(pn);
        llvm::AllocaInst* a = make_alloca(ptypes[i], fn, pn.c_str());
        B->CreateStore(arg, a);
        LVal lv{ptypes[i], B->CreateLoad(llvm_type(ptypes[i]), a)};
        if (ptypes[i] == VType::Object) lv.obj_class = ptnames[i];
        if (fd->params[i + 1]->type)
            for (auto& tp : fd->params[i + 1]->type->params)
                lv.elem_params.push_back(type_from_name(tp->base_name));
        scopes_.back()[pn] = lv;
        if (debug_on()) dbg_declare(pn, ptypes[i], a);
    }
    for (auto& st : fd->body->stmts) {
        if (block_has_term(B->GetInsertBlock())) break;
        gen_stmt(st.get());
    }
    if (!block_has_term(B->GetInsertBlock())) {
        emit_frame_pop();
        B->CreateRet(llvm::Constant::getNullValue(llvm_type(rt)));
    }
    scopes_.pop_back();
    function_scope_indices_.pop_back();
    eh_cleanups_ = std::move(saved_eh);
    loop_eh_marks_ = std::move(saved_loop_eh);
    break_blocks_ = std::move(saved_breaks);
    continue_blocks_ = std::move(saved_conts);
    cur_sp_ = saved_sp;
    dbg_line_ = saved_dbg_line;
    top_level_ = saved_toplevel;
    cur_fn_ = saved;
    fn_ret_ = rt;
}

LVal Gen::gen_construct(const std::string& cls, const CallExpr* c) {
    if (!classes_.count(cls))
        throw std::runtime_error("unknown class '" + cls + "'");
    auto pv = [this](const ParamDecl& p) -> VType { return param_type(p); };
    llvm::Value* clsPtr =
        B->CreateLoad(B->getPtrTy(), class_global(cls), "cls");
    llvm::Function* newFn = llvm::cast<llvm::Function>(
        declare_runtime("vor_obj_new", B->getPtrTy(), {B->getPtrTy()}));
    llvm::Value* obj = B->CreateCall(newFn, {clsPtr}, "obj");
    // init：沿父链解析（子类优先）
    std::string owner;
    const FunctionDefStmt* init = find_method(cls, "init", &owner);
    if (init) {
        llvm::Function* fn = mod_->getFunction(owner + ".init");
        if (!fn)
            throw std::runtime_error("method '" + owner +
                                     ".init' not generated");
        std::vector<llvm::Value*> args{obj};
        auto bound = bind_call_args(init->params, c->args, c->kwargs, 1,
                                    "constructor of '" + cls + "'");
        for (const auto& ba : bound) {
            const ParamDecl& p = *init->params[ba.param_index];
            args.push_back(coerce_arg(ba.value, pv(p)));
        }
        B->CreateCall(fn, args);
    }
    return LVal{VType::Object, obj, nullptr, VType::Void, cls};
}

std::string Gen::ret_class_of(const FunctionDefStmt* fd, int depth) const {
    if (!fd || depth > 8) return {};
    const std::string declared =
        fd->ret_type_spec ? fd->ret_type_spec->base_name : fd->ret_type;
    if (!declared.empty() && declared != "auto" && declared != "def" &&
        classes_.count(declared))
        return declared;
    // 未显式标注返回类：从 return 的类构造调用或转发函数调用推导
    std::string found;
    std::function<void(const Expr*)> scan_expr = [&](const Expr* e) {
        if (!e || !found.empty()) return;
        if (e->kind == ExprKind::Call) {
            auto* c = static_cast<const CallExpr*>(e);
            if (c->callee->kind == ExprKind::Identifier) {
                const std::string& nm =
                    static_cast<const IdentifierExpr*>(c->callee.get())->name;
                if (classes_.count(nm)) {
                    found = nm;
                    return;
                }
                auto it = fn_defs_.find(nm);
                if (it != fn_defs_.end())
                    found = ret_class_of(it->second, depth + 1);
            }
        } else if (e->kind == ExprKind::TernaryOp) {
            auto* t = static_cast<const TernaryOpExpr*>(e);
            scan_expr(t->then_e.get());
            scan_expr(t->else_e.get());
        }
    };
    std::function<void(const std::vector<StmtPtr>&)> scan_stmts =
        [&](const std::vector<StmtPtr>& stmts) {
            for (const auto& s : stmts) {
                if (!found.empty()) return;
                if (!s) continue;
                if (s->kind == StmtKind::Return) {
                    scan_expr(
                        static_cast<const ReturnStmt*>(s.get())->value.get());
                } else if (s->kind == StmtKind::Block) {
                    scan_stmts(
                        static_cast<const BlockStmt*>(s.get())->stmts);
                } else if (s->kind == StmtKind::If) {
                    auto* is = static_cast<const IfStmt*>(s.get());
                    if (is->then_body) scan_stmts(is->then_body->stmts);
                    for (auto& el : is->elif_list)
                        if (el.body) scan_stmts(el.body->stmts);
                    if (is->else_body) scan_stmts(is->else_body->stmts);
                }
            }
        };
    if (fd->body) scan_stmts(fd->body->stmts);
    return found;
}

LVal Gen::gen_method_call(const LVal& obj, const std::string& name,
                          const CallExpr* c) {
    auto pv = [this](const ParamDecl& p) -> VType { return param_type(p); };
    std::string owner;
    const FunctionDefStmt* fd = find_method(obj.obj_class, name, &owner);
    if (!fd)
        throw std::runtime_error("class '" + obj.obj_class +
                                 "' has no method '" + name + "'");
    const std::string mname = owner + "." + name;
    llvm::Function* fn = mod_->getFunction(mname);
    if (!fn) throw std::runtime_error("method '" + mname + "' not generated");
    std::vector<llvm::Value*> args{obj.val};
    auto bound = bind_call_args(fd->params, c->args, c->kwargs, 1,
                                "method '" + mname + "'");
    for (const auto& ba : bound) {
        const ParamDecl& p = *fd->params[ba.param_index];
        args.push_back(coerce_arg(ba.value, pv(p)));
    }
    VType rt = fn_ret_map_.count(mname) ? fn_ret_map_[mname] : VType::Int;
    LVal out{rt, B->CreateCall(fn, args, "mcall")};
    if (rt == VType::Object) out.obj_class = ret_class_of(fd);
    return out;
}

LVal Gen::gen_obj_field_read(const LVal& obj, const std::string& member) {
    llvm::Function* fn = llvm::cast<llvm::Function>(declare_runtime(
        "vor_obj_get", B->getInt64Ty(), {B->getPtrTy(), B->getPtrTy()}));
    return {VType::Int, B->CreateCall(fn, {obj.val, cstr(member)}, "fld")};
}

// ==================== operator 重载（静态分派） ====================
void Gen::collect_operators() {
    for (auto& st : prog_.stmts) {
        if (st->kind != StmtKind::OperatorDecl) continue;
        auto* od = static_cast<const OperatorDeclStmt*>(st.get());
        op_overloads_[op_key(od->op, od->left_type, od->right_type,
                             od->form)] = od;
    }
}

// ---------- Lib-O3：外部 C 函数 ----------
// 预处理：扫描顶层 extdef 声明
void Gen::collect_extdefs() {
    for (auto& st : prog_.stmts) {
        if (st->kind != StmtKind::ExtDef) continue;
        auto* ed = static_cast<const ExtDefStmt*>(st.get());
        extdefs_[ed->name] = ed;
    }
}

// C 类型名 -> LLVM 类型；未知类型返回 nullptr
llvm::Type* Gen::c_abi_type(const std::string& n) const {
    if (n == "cint" || n == "cuint") return B->getInt32Ty();
    if (n == "clong" || n == "culong") return B->getInt64Ty();
    if (n == "cdouble") return B->getDoubleTy();
    if (n == "cstr" || n == "cptr") return B->getPtrTy();
    return nullptr;
}

// 发射 extdef 函数声明（外部链接；符号名原样，C ABI）
void Gen::gen_extdef(const ExtDefStmt* ed) {
    if (mod_->getFunction(ed->name)) return;
    llvm::Type* rt = c_abi_type(ed->ret_type);
    if (!rt)
        throw std::runtime_error("extdef '" + ed->name + "': unknown C type '" +
                                 ed->ret_type + "'");
    std::vector<llvm::Type*> pts;
    for (auto& [pt, pn] : ed->params) {
        llvm::Type* t = c_abi_type(pt);
        if (!t)
            throw std::runtime_error("extdef '" + ed->name +
                                     "': unknown C type '" + pt + "'");
        pts.push_back(t);
    }
    llvm::FunctionType* ft = llvm::FunctionType::get(rt, pts, false);
    llvm::Function::Create(ft, llvm::Function::ExternalLinkage, ed->name, mod_);
}

// 外部函数调用：把 Vortex 值转成 C ABI 实参，返回值再转回 Vortex 值
LVal Gen::gen_ext_call(const ExtDefStmt* ed, const CallExpr* c) {
    if (c->args.size() != ed->params.size())
        throw std::runtime_error("extdef '" + ed->name + "' expects " +
                                 std::to_string(ed->params.size()) +
                                 " args, got " +
                                 std::to_string(c->args.size()));
    llvm::Function* fn = mod_->getFunction(ed->name);
    if (!fn) {
        gen_extdef(ed);
        fn = mod_->getFunction(ed->name);
    }

    std::vector<llvm::Value*> cargs;
    for (size_t i = 0; i < c->args.size(); ++i) {
        const std::string& pt = ed->params[i].first;
        LVal a = gen_expr(c->args[i].get());
        llvm::Value* av = nullptr;
        if (pt == "cint" || pt == "cuint") {
            if (a.type == VType::Float)
                av = B->CreateFPToSI(a.val, B->getInt32Ty(), "x.i32");
            else if (a.type == VType::Bool)
                av = B->CreateZExt(a.val, B->getInt32Ty(), "x.i32");
            else if (a.type == VType::Str) {  // str -> 数值（解析）
                llvm::Value* iv = B->CreateCall(
                    llvm::cast<llvm::Function>(
                        decl_vor("vor_cast_i64", VType::Int, {VType::Str})),
                    {a.val});
                av = B->CreateTrunc(iv, B->getInt32Ty(), "x.i32");
            } else
                av = B->CreateTrunc(a.val, B->getInt32Ty(), "x.i32");
        } else if (pt == "clong" || pt == "culong") {
            av = to_i64(a);
        } else if (pt == "cdouble") {
            if (a.type == VType::Float)
                av = a.val;
            else if (a.type == VType::Bool)
                av = B->CreateUIToFP(a.val, B->getDoubleTy(), "x.f64");
            else if (a.type == VType::Str)
                av = B->CreateCall(
                    llvm::cast<llvm::Function>(
                        decl_vor("vor_cast_f64", VType::Float, {VType::Str})),
                    {a.val});
            else
                av = B->CreateSIToFP(to_i64(a), B->getDoubleTy(), "x.f64");
        } else if (pt == "cstr") {
            llvm::Value* vs = (a.type == VType::Str) ? a.val : to_vstr(a);
            av = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                   "vor_str_cstr", VType::Str, {VType::Str})),
                               {vs}, "x.cstr");
        } else {  // cptr：不透明指针（整型按位转指针，指针类直接透传）
            if (a.type == VType::Object || a.type == VType::Str ||
                a.type == VType::List || a.type == VType::Dict ||
                a.type == VType::Closure || a.type == VType::ExtFloat)
                av = a.val;
            else
                av = B->CreateIntToPtr(to_i64(a), B->getPtrTy(), "x.ptr");
        }
        cargs.push_back(av);
    }

    llvm::CallInst* call = B->CreateCall(fn, cargs, ed->name + ".call");
    const std::string& rt = ed->ret_type;
    if (rt == "cint")
        return {VType::Int, B->CreateSExt(call, B->getInt64Ty(), "x.sext")};
    if (rt == "cuint")
        return {VType::Int, B->CreateZExt(call, B->getInt64Ty(), "x.zext")};
    if (rt == "clong" || rt == "culong") return {VType::Int, call};
    if (rt == "cdouble") return {VType::Float, call};
    if (rt == "cstr")
        return {
            VType::Str,
            B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                              "vor_str_from_cstr", VType::Str, {VType::Str})),
                          {call})};
    // cptr
    return {VType::Int, B->CreatePtrToInt(call, B->getInt64Ty(), "x.p2i")};
}

VType Gen::param_type(const ParamDecl& p) {
    if (p.is_vararg) return VType::List;
    if (p.type) return type_from_name(p.type->base_name);
    if (p.default_value) {
        VType dt = infer_expr_type(p.default_value.get());
        if (dt != VType::Int) return dt;
    }
    return VType::Int;
}

VType Gen::type_from_name(const std::string& n) const {
    if (n == "float" || n == "double") return VType::Float;
    if (n == "bool") return VType::Bool;
    if (n == "str" || n == "string" || n == "unistr") return VType::Str;
    if (n == "bin") return VType::Bin;
    if (n == "char") return VType::Char;
    if (n == "unichar") return VType::Unichar;
    if (n == "extfloat") return VType::ExtFloat;
    // Scalar declarations preserve the initializer's dynamic type in the
    // interpreter (e.g. `uint x = -1` stays int), so integer aliases all map
    // to Int here. UInt is produced by uint()/ulong() casts and hex literals.
    if (n == "uint" || n == "ulong" || n == "ushort") return VType::Int;
    if (n == "stack") return VType::Stack;
    if (n == "queue") return VType::Queue;
    if (n == "set") return VType::Set;
    if (n == "undset") return VType::UndSet;
    if (n == "list") return VType::List;
    if (n == "dict") return VType::Dict;
    if (n == "pair") return VType::Pair;
    if (n == "tuple") return VType::Tuple;
    if (classes_.count(n)) return VType::Object;
    return VType::Int;
}

std::string Gen::lval_type_name(const LVal& v) const {
    if (!v.obj_class.empty()) return v.obj_class;
    switch (v.type) {
        case VType::Int:
            return "int";
        case VType::UInt:
            return "uint";
        case VType::Float:
            return "float";
        case VType::Bool:
            return "bool";
        case VType::Str:
            return "str";
        case VType::Bin:
            return "bin";
        case VType::Json:
            return "json";
        case VType::ExtFloat:
            return "extfloat";
        case VType::List:
            return "list";
        case VType::Dict:
            return "dict";
        default:
            return "";
    }
}

std::string Gen::vtype_desc(VType t) {
    switch (t) {
        case VType::Int:
            return "int";
        case VType::UInt:
            return "uint";
        case VType::Float:
            return "double";  // 对齐解释器 Value::type_name
        case VType::Bool:
            return "bool";
        case VType::Char:
            return "char";
        case VType::Unichar:
            return "unichar";
        case VType::Str:
            return "str";
        case VType::Bin:
            return "bin";
        case VType::Json:
            return "json";
        case VType::List:
        case VType::StrList:
        case VType::StrListList:
            return "list";
        case VType::Dict:
            return "dict";
        case VType::Set:
            return "set";
        case VType::UndSet:
            return "undset";
        case VType::Stack:
            return "stack";
        case VType::Queue:
            return "queue";
        case VType::Pair:
            return "pair";
        case VType::Tuple:
            return "tuple";
        case VType::Object:
            return "instance";
        case VType::ExtFloat:
            return "extfloat";
        case VType::Closure:
            return "function";
        case VType::Ref:
            return "memadr";
        default:
            return "None";
    }
}

// type() 的静态类型描述：字面量/元组/实例按源码精确给出，其余按静态类型
std::string Gen::type_desc_of_expr(const Expr* e) {
    if (!e) return "None";
    if (e->kind == ExprKind::Literal) {
        auto* l = static_cast<const LiteralExpr*>(e);
        switch (l->lit_kind) {
            case LiteralExpr::LitKind::Char:
                return "char";
            case LiteralExpr::LitKind::Unichar:
                return "unichar";
            case LiteralExpr::LitKind::Float:
                return "double";
            case LiteralExpr::LitKind::ExtFloat:
                return "extfloat";
            case LiteralExpr::LitKind::String:
            case LiteralExpr::LitKind::UniString:
                return "str";
            case LiteralExpr::LitKind::Bool:
                return "bool";
            case LiteralExpr::LitKind::None:
                return "None";
            default:
                if (l->str_val.size() >= 2 && l->str_val[0] == '0' &&
                    (l->str_val[1] == 'x' || l->str_val[1] == 'X'))
                    return "uint";
                return "int";
        }
    }
    if (e->kind == ExprKind::ListInit || e->kind == ExprKind::ListComp)
        return "list";
    if (e->kind == ExprKind::DictInit || e->kind == ExprKind::DictComp)
        return "dict";
    if (e->kind == ExprKind::Call) {
        auto* c = static_cast<const CallExpr*>(e);
        if (c->callee->kind == ExprKind::Identifier) {
            const std::string& cn =
                static_cast<const IdentifierExpr*>(c->callee.get())->name;
            // 元组字面量：(a, b, c) 被解析为 make_tuple(...)
            if (cn == "make_tuple") {
                std::string s = "auto_generated_class(";
                for (size_t i = 0; i < c->args.size(); ++i) {
                    if (i) s += ",";
                    s += type_desc_of_expr(c->args[i].get());
                }
                return s + ")";
            }
            if (cn == "__set_literal__" || cn == "set") return "set";
            if (cn == "undset") return "undset";
            if (cn == "uint" || cn == "ulong" || cn == "ushort")
                return "uint";
            if (cn == "make_pair" || cn == "pair") return "pair";
            if (classes_.count(cn)) return cn;  // 构造调用 -> 类名
        }
        return vtype_desc(infer_expr_type(e));
    }
    if (e->kind == ExprKind::Identifier) {
        LVal v;
        if (lookup_var(static_cast<const IdentifierExpr*>(e)->name, v)) {
            if (!v.type_desc.empty()) return v.type_desc;  // 元组等已记录的描述
            if (v.type == VType::Object)
                return v.obj_class.empty() ? std::string("instance")
                                           : v.obj_class;
            return vtype_desc(v.type);
        }
        return "None";
    }
    return vtype_desc(infer_expr_type(e));
}

std::string Gen::op_fn_name(const OperatorDeclStmt* od) const {
    const std::string suffix =
        (od->form == 'b' || od->form == 'x')
            ? (od->right_type.empty() ? "object" : od->right_type)
            : "x";
    return std::string("op$") + od->form + "$" +
           (od->left_type.empty() ? "object" : od->left_type) + "$" +
           op_mnemonic(od->op) + "$" + suffix;
}

const OperatorDeclStmt* Gen::find_operator_decl(const std::string& op,
                                                const std::string& lt,
                                                const std::string& rt,
                                                char form) const {
    const OperatorDeclStmt* best = nullptr;
    auto consider = [&](const std::string& a, const std::string& b) {
        auto it = op_overloads_.find(op_key(op, a, b, form));
        if (it == op_overloads_.end()) return;
        if (!best || it->second->priority < best->priority) best = it->second;
    };
    consider(lt, rt);
    auto chain_of = [&](const std::string& cls) {
        std::vector<std::string> out;
        const ClassInfo* ci = find_class(cls);
        while (ci) {
            out.push_back(ci->name);
            ci = ci->parent.empty() ? nullptr : find_class(ci->parent);
        }
        return out;
    };
    auto lc = chain_of(lt);
    for (size_t i = 1; i < lc.size(); ++i) consider(lc[i], rt);
    auto rc = chain_of(rt);
    for (size_t i = 1; i < rc.size(); ++i) consider(lt, rc[i]);
    return best;
}

void Gen::gen_operator_fn(const OperatorDeclStmt* od) {
    const std::string fnname = op_fn_name(od);
    if (mod_->getFunction(fnname)) return;
    VType lt = type_from_name(od->left_type);
    const bool binary = (od->form == 'b' || od->form == 'x');
    VType rpt = binary ? type_from_name(od->right_type) : VType::Void;
    VType ret = type_from_name(od->ret_type);
    const bool mutate_left = (od->form == 's');
    std::vector<llvm::Type*> params{
        mutate_left ? B->getPtrTy() : llvm_type(lt)};
    std::vector<VType> ptypes{lt};
    if (binary) {
        params.push_back(llvm_type(rpt));
        ptypes.push_back(rpt);
    }
    fn_ret_map_[fnname] = ret;
    llvm::FunctionType* FT =
        llvm::FunctionType::get(llvm_type(ret), params, false);
    llvm::Function* fn = llvm::Function::Create(
        FT, llvm::Function::ExternalLinkage, fnname, mod_);
    llvm::Function* saved = cur_fn_;
    cur_fn_ = fn;
    llvm::IRBuilderBase::InsertPointGuard guard(*B);
    llvm::BasicBlock* entry =
        llvm::BasicBlock::Create(B->getContext(), "entry", fn);
    B->SetInsertPoint(entry);
    llvm::DISubprogram* saved_sp = cur_sp_;
    unsigned saved_dbg_line = dbg_line_;
    if (debug_on()) dbg_begin_func(fn, fnname.c_str());
    emit_frame_push("operator" + od->op);
    auto saved_eh = std::move(eh_cleanups_);
    auto saved_loop_eh = std::move(loop_eh_marks_);
    auto saved_breaks = std::move(break_blocks_);
    auto saved_conts = std::move(continue_blocks_);
    eh_cleanups_.clear();
    loop_eh_marks_.clear();
    break_blocks_.clear();
    continue_blocks_.clear();
    scopes_.emplace_back();
    function_scope_indices_.push_back(scopes_.size() - 1);
    bool saved_toplevel = top_level_;
    VType saved_ret = fn_ret_;
    top_level_ = false;
    const std::string pnames[2] = {od->left_name, od->right_name};
    const std::string ptypename[2] = {od->left_type, od->right_type};
    for (size_t i = 0; i < ptypes.size(); ++i) {
        llvm::Argument* arg = fn->arg_begin() + (unsigned)i;
        arg->setName(pnames[i]);
        if (i == 0 && mutate_left) {
            // The first argument is the caller's storage pointer. Keep it as
            // the variable slot so assignments alias the caller's object.
            LVal lv{ptypes[i], B->CreateLoad(llvm_type(ptypes[i]), arg), arg};
            if (ptypes[i] == VType::Object) lv.obj_class = ptypename[i];
            scopes_.back()[pnames[i]] = lv;
            if (debug_on()) dbg_declare(pnames[i], ptypes[i], arg);
            continue;
        }
        llvm::AllocaInst* a = make_alloca(ptypes[i], fn, pnames[i].c_str());
        B->CreateStore(arg, a);
        LVal lv{ptypes[i], B->CreateLoad(llvm_type(ptypes[i]), a)};
        if (ptypes[i] == VType::Object) lv.obj_class = ptypename[i];
        scopes_.back()[pnames[i]] = lv;
        if (debug_on()) dbg_declare(pnames[i], ptypes[i], a);
    }
    fn_ret_ = ret;
    for (auto& st : od->body->stmts) {
        if (block_has_term(B->GetInsertBlock())) break;
        gen_stmt(st.get());
    }
    if (!block_has_term(B->GetInsertBlock())) {
        emit_frame_pop();
        B->CreateRet(llvm::Constant::getNullValue(llvm_type(ret)));
    }
    scopes_.pop_back();
    function_scope_indices_.pop_back();
    eh_cleanups_ = std::move(saved_eh);
    loop_eh_marks_ = std::move(saved_loop_eh);
    break_blocks_ = std::move(saved_breaks);
    continue_blocks_ = std::move(saved_conts);
    cur_sp_ = saved_sp;
    dbg_line_ = saved_dbg_line;
    top_level_ = saved_toplevel;
    fn_ret_ = saved_ret;
    cur_fn_ = saved;
}

LVal Gen::call_operator_fn(const OperatorDeclStmt* od, const LVal& l,
                           const LVal& r) {
    const std::string fnname = op_fn_name(od);
    llvm::Function* fn = mod_->getFunction(fnname);
    if (!fn)
        throw std::runtime_error("operator '" + od->op + "' (" + fnname +
                                 ") not generated");
    std::vector<llvm::Value*> args;
    if (od->form == 's') {
        if (!l.slot)
            throw std::runtime_error("postfix operator '" + od->op +
                                     "' requires a mutable variable");
        args.push_back(l.slot);
    } else {
        args.push_back(coerce_arg(l, type_from_name(od->left_type)));
    }
    if (od->form == 'b' || od->form == 'x')
        args.push_back(coerce_arg(r, type_from_name(od->right_type)));
    VType rt = fn_ret_map_.count(fnname) ? fn_ret_map_[fnname] : VType::Int;
    LVal out{rt, B->CreateCall(fn, args, "opcall")};
    if (rt == VType::Object) out.obj_class = od->ret_type;
    return out;
}

// ==================== auto 解构绑定 ====================
void Gen::gen_destructure(const VarDeclStmt* vd) {
    LVal src = gen_expr(vd->unpack_init.get());
    const size_t n = vd->names.size();
    // 绑定一个名字（顶层提升为模块全局，局部用 alloca）；元素统一按 int 处理
    auto bind = [&](size_t i, llvm::Value* v) {
        const std::string& nm = vd->names[i].first;
        if (top_level_) {
            auto* gv = new llvm::GlobalVariable(
                *mod_, B->getInt64Ty(), false,
                llvm::GlobalValue::InternalLinkage, B->getInt64(0), "g_" + nm);
            B->CreateStore(v, gv);
            scopes_.back()[nm] =
                LVal{VType::Int, B->CreateLoad(B->getInt64Ty(), gv), gv};
        } else {
            llvm::AllocaInst* a =
                make_alloca(VType::Int, cur_bb()->getParent(), nm.c_str());
            B->CreateStore(v, a);
            if (debug_on()) dbg_declare(nm, VType::Int, a);
            scopes_.back()[nm] =
                LVal{VType::Int, B->CreateLoad(B->getInt64Ty(), a), a};
        }
    };
    if (src.type == VType::Object) {
        // 实例：字段沿父链由根到子展开，不展开方法
        std::vector<const ClassInfo*> chain;  // 子 → 父
        for (const ClassInfo* ci = find_class(src.obj_class); ci;
             ci = ci->parent.empty() ? nullptr : find_class(ci->parent))
            chain.push_back(ci);
        std::vector<std::string> fields;
        for (auto it = chain.rbegin(); it != chain.rend(); ++it)
            for (auto& f : (*it)->fields) fields.push_back(f.second);
        if (fields.size() != n)
            throw std::runtime_error(
                "cannot unpack " + std::to_string(fields.size()) +
                " field(s) of class '" + src.obj_class + "' into " +
                std::to_string(n) + " name(s)");
        for (size_t i = 0; i < n; ++i) {
            llvm::Value* v =
                B->CreateCall(llvm::cast<llvm::Function>(declare_runtime(
                                  "vor_obj_get", B->getInt64Ty(),
                                  {B->getPtrTy(), B->getPtrTy()})),
                              {src.val, cstr(fields[i])}, "ufld");
            bind(i, v);
        }
        return;
    }
    for (size_t i = 0; i < n; ++i) {
        llvm::Value* v = nullptr;
        if (src.type == VType::Tuple) {
            v = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor(
                    "vor_tuple_at", VType::Int, {VType::Tuple, VType::Int})),
                {src.val, B->getInt64((long long)i)}, "utup");
        } else if (src.type == VType::List || src.type == VType::StrList ||
                   src.type == VType::StrListList) {
            v = B->CreateCall(
                llvm::cast<llvm::Function>(decl_vor("vor_list_get", VType::Int,
                                                    {VType::List, VType::Int})),
                {src.val, B->getInt64((long long)i)}, "ulst");
        } else if (src.type == VType::Pair && i < 2) {
            v = B->CreateCall(llvm::cast<llvm::Function>(decl_vor(
                                  i == 0 ? "vor_pair_first" : "vor_pair_second",
                                  VType::Int, {VType::Pair})),
                              {src.val}, "upair");
        } else {
            throw std::runtime_error(
                "cannot unpack a value of this type into " + std::to_string(n) +
                " name(s)");
        }
        bind(i, v);
    }
}

// ==================== 顶层：模块生成 ====================
std::string Gen::run(llvm::Module& mod) {
    mod_ = &mod;
    B = new llvm::IRBuilder<>(mod.getContext());
    (void)cfg_;
    if (debug_on()) dbg_begin(mod);

    // main() -> i32  （参数：int argc, char** argv）
    llvm::FunctionType* mainFT = llvm::FunctionType::get(
        B->getInt32Ty(), {B->getInt32Ty(), B->getPtrTy()}, false);
    llvm::Function* mainF = llvm::Function::Create(
        mainFT, llvm::Function::ExternalLinkage, "main", mod_);
    llvm::BasicBlock* entry =
        llvm::BasicBlock::Create(mod.getContext(), "entry", mainF);
    B->SetInsertPoint(entry);
    if (debug_on()) dbg_begin_func(mainF, "main");

    // 把命令行参数交给运行时（供 os.argc / os.arg 使用）
    llvm::Function* setArgsFn = llvm::cast<llvm::Function>(declare_runtime(
        "vor_set_args", B->getVoidTy(), {B->getInt32Ty(), B->getPtrTy()}));
    B->CreateCall(setArgsFn, {mainF->getArg(0), mainF->getArg(1)});

    // 把脚本源文件路径交给运行时（运行期未捕获错误据此打印路径与源码行）
    B->CreateCall(declare_runtime("vor_set_source_path", B->getVoidTy(),
                                  {B->getPtrTy()}),
                  {cstr(source_path_)});

    // 全局作用域
    top_level_ = true;
    scopes_.emplace_back();
    collect_classes();    // 先扫描 class 声明，供 VarDecl / 构造 / 方法调用解析
    collect_operators();  // 再扫描顶层 operator 声明，供二元/一元运算静态分派
    collect_extdefs();    // 再扫描顶层 extdef 声明，供外部 C 函数调用解析
    register_top_level_signatures();  // 函数签名先于函数体/调用点确定

    // 遍历顶层语句（P1：顺序生成，函数定义内置在 gen_stmt 中）

    for (size_t si = 0; si < prog_.stmts.size() && B->GetInsertBlock(); ++si) {
        try {
            gen_stmt(prog_.stmts[si].get());
        } catch (const std::exception& e) {
            return std::string("[codegen] ") + e.what();
        }
    }

    scopes_.pop_back();
    llvm::BasicBlock* curBB = B->GetInsertBlock();
    if (curBB && !block_has_term(curBB)) B->CreateRet(B->getInt32(0));

    if (debug_on()) dbg_end();
    delete B;
    B = nullptr;
    return {};
}

// ==================== build_vortex_exe：编译为 exe ====================
static bool lex_parse(const std::string& src, std::string& err, Program& prog,
                      const std::string& path = "") {
    auto src_lines = split_source_lines(src);
    auto fmt_diags = [&](const std::vector<Diagnostic>& diags) {
        std::string out;
        for (const auto& d : diags)
            out += format_diagnostic(path, d.line, d.col, d.message, src_lines);
        return out;
    };
    Lexer lex(src);
    auto toks = lex.tokenize();
    if (!lex.diagnostics().empty()) {
        err = fmt_diags(lex.diagnostics());
        return false;
    }
    Parser parser(std::move(toks));
    std::unique_ptr<Program> p;
    try {
        p = parser.parse_program();
    } catch (const std::runtime_error&) {
        if (!parser.diagnostics().empty()) err = fmt_diags(parser.diagnostics());
        else
            err = "parse failed";
        return false;
    }
    if (!parser.diagnostics().empty()) {
        err = fmt_diags(parser.diagnostics());
        return false;
    }
    if (!p) {
        err = "parse failed";
        return false;
    }
    prog = std::move(*p);
    return true;
}

}  // namespace cg

// ==================== Lib-O3：外部库与工具链探测 ====================
#if defined(_WIN32) || defined(VORTEX_LLD)
// 在 PATH 中查找可执行文件（纯文件系统探测，不依赖 where/which 子进程）。
// 找到返回规范化绝对路径，找不到返回空串。
static std::string find_program_on_path(const std::string& name) {
    namespace fs = std::filesystem;
    const char* pv = std::getenv("PATH");
    if (!pv || !*pv) return {};
    std::error_code ec;
    std::string pathEnv(pv);
#ifdef _WIN32
    const char sep = ';';
    const std::vector<std::string> exts = {".exe", ".bat", ".cmd", ""};
#else
    const char sep = ':';
    const std::vector<std::string> exts = {""};
#endif
    size_t pos = 0;
    while (pos <= pathEnv.size()) {
        size_t end = pathEnv.find(sep, pos);
        std::string dir = pathEnv.substr(
            pos, end == std::string::npos ? std::string::npos : end - pos);
        if (!dir.empty()) {
            for (const auto& ext : exts) {
                fs::path cand = fs::path(dir) / (name + ext);
                if (fs::is_regular_file(cand, ec)) {
                    fs::path absP = fs::absolute(cand, ec);
                    return (ec ? cand : absP).lexically_normal().string();
                }
            }
        }
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    return {};
}
#endif

#ifdef VORTEX_LLD
// MinGW 根目录：优先 $VORTEX_GCC_DIR，其次 PATH 中 g++ 的安装前缀，最后编译期默认值
static std::string resolve_gcc_root() {
    namespace fs = std::filesystem;
    if (const char* gp = std::getenv("VORTEX_GCC_DIR")) {
        if (*gp) return gp;
    }
    std::string gpp = find_program_on_path("g++");
    if (!gpp.empty())
        return fs::path(gpp).parent_path().parent_path().string();
#ifdef VORTEX_DEFAULT_GCC_DIR
    return VORTEX_DEFAULT_GCC_DIR;
#else
    return {};
#endif
}
#endif

// 解析 extdef 的 from 库路径：绝对路径原样；相对路径先按"源文件目录"再按 CWD
static std::string resolve_lib_path(const std::string& lib,
                                    const std::string& source_path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(lib);
    if (p.is_absolute()) return lib;
    if (!source_path.empty()) {
        fs::path cand = fs::path(source_path).parent_path() / p;
        if (fs::exists(cand, ec)) return cand.lexically_normal().string();
    }
    if (fs::exists(p, ec)) return p.string();
    return lib;
}

#ifdef _WIN32
// MinGW 工具目录（gendef/dlltool 所在）：优先 $VORTEX_GCC_DIR（含其 bin/），
// 其次探测 PATH 中 gendef/dlltool 所在目录；找不到返回空串（按裸命令名由 PATH 解析）。
static std::string gcc_tools_dir() {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (const char* gp = std::getenv("VORTEX_GCC_DIR")) {
        std::string root(gp);
        for (const std::string& cand : {root + "/bin", root}) {
            if (fs::is_regular_file(fs::path(cand) / "gendef.exe", ec) ||
                fs::is_regular_file(fs::path(cand) / "dlltool.exe", ec))
                return cand;
        }
    }
    std::string g = find_program_on_path("gendef");
    if (!g.empty()) return fs::path(g).parent_path().string();
    std::string d = find_program_on_path("dlltool");
    if (!d.empty()) return fs::path(d).parent_path().string();
    return {};
}

// 为 DLL 生成 MinGW 导入库(.a)：gendef -> dlltool。返回 .a 路径（空=失败）
static std::string make_import_lib(const std::string& dllPath,
                                   std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(dllPath, ec)) {
        err = "library not found: " + dllPath;
        return {};
    }
    if (fs::path(dllPath).extension().string() != ".dll") {
        // 非 DLL 的直接作为链接输入（.a/.o/.lib）
        return dllPath;
    }
    const std::string base = fs::path(dllPath).stem().string();
    fs::path tmp =
        fs::temp_directory_path(ec) /
        ("vortex_imp_" + std::to_string(std::hash<std::string>{}(dllPath)));
    fs::create_directories(tmp, ec);
    const std::string defN = base + ".def";
    const std::string aFile = (tmp / ("lib" + base + ".a")).string();
    const std::string tools = gcc_tools_dir();
    const std::string gendefExe =
        tools.empty() ? "gendef.exe" : tools + "/gendef.exe";
    const std::string dlltoolExe =
        tools.empty() ? "dlltool.exe" : tools + "/dlltool.exe";
    const std::string dllAbs = fs::absolute(dllPath, ec).string();

    std::string gen = "cd /d \"" + tmp.string() + "\" && \"" + gendefExe +
                      "\" \"" + dllAbs + "\" >NUL 2>&1";
    if (std::system(gen.c_str()) != 0) {
        err = "gendef failed for " + dllPath;
        return {};
    }

    std::string mk = "cd /d \"" + tmp.string() + "\" && \"" + dlltoolExe +
                     "\" -d \"" + defN + "\" -l \"" + aFile +
                     "\" -D \"" + base + ".dll\" >NUL 2>&1";
    if (std::system(mk.c_str()) != 0) {
        err = "dlltool failed for " + dllPath;
        return {};
    }
    if (!fs::exists(aFile, ec)) {
        err = "import library not produced for " + dllPath;
        return {};
    }
    return aFile;
}
#else
// POSIX：链接一个 extdef / link_files 库，不依赖 gendef/dlltool。
// - 本地存在的库文件：标准 lib<name>.so 走 -L<dir> -l<name>，版本化 .so / .dylib /
//   .a / .o 直接链路径；.so/.dylib 所在目录写入 rpath 以便产物直接运行；
// - 非路径形式的库名（如 "m"、"libz.so"）：转为 -l<name>。
static bool posix_add_link_lib(const std::string& lib,
                               const std::string& source_path,
                               std::string& linkArgs,
                               std::vector<std::string>& rpathDirs,
                               std::string& err) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const std::string resolved = resolve_lib_path(lib, source_path);
    fs::path rp(resolved);
    if (fs::exists(rp, ec)) {
        fs::path absP = fs::absolute(rp, ec).lexically_normal();
        if (ec) absP = rp;
        const std::string fn = absP.filename().string();
        const std::string dir = absP.parent_path().string();
        const std::string ext = absP.extension().string();
        const bool isShared = (ext == ".so" || ext == ".dylib" ||
                               fn.find(".so.") != std::string::npos);
        if (isShared) {
            linkArgs += " -L\"" + dir + "\"";
            // 标准 lib<name>.so 用 -l<name>；版本化或非标准命名直接给全路径（兼容 GNU ld 与 ld64）
            if (ext == ".so" && fn.rfind("lib", 0) == 0 && fn.size() > 6) {
                linkArgs += " -l" + fn.substr(3, fn.size() - 6);
            } else {
                linkArgs += " \"" + absP.string() + "\"";
            }
            if (std::find(rpathDirs.begin(), rpathDirs.end(), dir) ==
                rpathDirs.end())
                rpathDirs.push_back(dir);
        } else {
            linkArgs += " \"" + absP.string() + "\"";
        }
        return true;
    }

    const std::string libExt = fs::path(lib).extension().string();
    const bool looksPath = lib.find('/') != std::string::npos ||
                           lib.find('\\') != std::string::npos ||
                           lib.find(".so") != std::string::npos ||
                           libExt == ".dylib" || libExt == ".a";
    if (looksPath) {
        err = "library not found: " + resolved;
        return false;
    }
    std::string name = lib;
    if (name.rfind("-l", 0) == 0) name = name.substr(2);
    if (name.rfind("lib", 0) == 0) name = name.substr(3);
    if (name.size() > 3 && name.compare(name.size() - 3, 3, ".so") == 0)
        name = name.substr(0, name.size() - 3);
    else if (name.size() > 6 && name.compare(name.size() - 6, 6, ".dylib") == 0)
        name = name.substr(0, name.size() - 6);
    if (name.empty() || name.find_first_not_of(
                           "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_.+-") !=
                           std::string::npos) {
        err = "invalid library name: " + lib;
        return false;
    }
    linkArgs += " -l" + name;
    return true;
}
#endif

// 编译 .vt 源码 -> LLVM 模块 IR（text）；返回错误串
std::string cg::compile_program(const Program& prog, std::string& ir_text,
                                const BuildConfig& cfg) {
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::LLVMContext ctx;
    auto mod = std::make_unique<llvm::Module>("vortex", ctx);
    Gen gen(prog, cfg);
    std::string err = gen.run(*mod);
    if (!err.empty()) return err;
    std::string s;
    llvm::raw_string_ostream os(s);
    mod->print(os, nullptr);
    ir_text = os.str();
    return {};
}

// 顶层：编译 .vt 源码 -> 独立 exe
std::string build_vortex_exe(const std::string& src, const BuildConfig& cfg,
                             const std::string& source_path) {
    // 1. 解析（含用户模块合并）
    Program prog;
    std::string err;
    if (!cg::collect_modules(src, source_path, prog, err)) return err;

    // 2. 生成 LLVM 模块
    llvm::LLVMContext ctx;
    auto mod = std::make_unique<llvm::Module>("vortex", ctx);
    cg::Gen gen(prog, cfg, source_path);
    try {
        err = gen.run(*mod);
    } catch (const std::exception& e) {
        return std::string("[Gen-exception] ") + e.what();
    }
    if (!err.empty()) return err;

    // 3. 校验（无论成败都保留 IR 到 .ll 便于诊断）
    std::string irTxt;
    llvm::raw_string_ostream rio(irTxt);
    mod->print(rio, nullptr);
    {
        std::ofstream of(cfg.output + ".ll");
        of << rio.str();
    }
    std::string verr;
    llvm::raw_string_ostream vos(verr);
    if (llvm::verifyModule(*mod, &vos)) return "[Verifier] " + vos.str();

    // 4. 生成目标文件并用 g++ 链接
    llvm::InitializeAllTargets();
    llvm::InitializeAllTargetMCs();
    llvm::InitializeAllAsmParsers();
    llvm::InitializeAllAsmPrinters();

    std::string triple = llvm::sys::getDefaultTargetTriple();
    std::string error;
#if LLVM_VERSION_MAJOR >= 22
    llvm::Triple tripleArg(triple);  // 新版本接口收 const llvm::Triple&
#else
    const std::string& tripleArg = triple;  // 旧版本接口收 StringRef
#endif
    const llvm::Target* target =
        llvm::TargetRegistry::lookupTarget(tripleArg, error);
    if (!target) return "[Target] " + error;

    auto RL = std::make_unique<llvm::TargetOptions>();
    llvm::Reloc::Model RM = llvm::Reloc::PIC_;
#if LLVM_VERSION_MAJOR >= 18
    llvm::CodeGenOptLevel optLevel = llvm::CodeGenOptLevel::Default;
#else
    llvm::CodeGenOpt::Level optLevel = llvm::CodeGenOpt::Default;
#endif
    std::unique_ptr<llvm::TargetMachine> tm(target->createTargetMachine(
        tripleArg, "generic", "", *RL, RM, std::nullopt, optLevel));
    mod->setDataLayout(tm->createDataLayout());

    // 目标文件
    std::string objPath = cfg.output + ".o";
    std::error_code ec;
    llvm::raw_fd_ostream out(objPath, ec, llvm::sys::fs::OF_None);
    if (ec) return "[Object] " + ec.message();

    {
        llvm::legacy::PassManager pass;
#if LLVM_VERSION_MAJOR >= 18
        llvm::CodeGenFileType fileType = llvm::CodeGenFileType::ObjectFile;
#else
        llvm::CodeGenFileType fileType = llvm::CGFT_ObjectFile;
#endif
        bool fail = tm->addPassesToEmitFile(pass, out, nullptr, fileType);
        if (fail) return "[Object] addPassesToEmitFile failed";
        pass.run(*mod);
    }
    out.close();

    // 4b. 收集 extdef 依赖库（Lib-O3）：Windows 下 DLL 用 gendef/dlltool 生成导入库；
    // POSIX 下直接链接本地 .so/.a 或 -L/-l，不依赖 gendef/dlltool。
    std::string extraArgs;
    std::vector<std::string> rpathDirs;
    {
        std::set<std::string> seenLibs;
        std::string ierr;
        auto add_lib = [&](const std::string& lib) -> bool {
            if (lib.empty() || !seenLibs.insert(lib).second) return true;
#ifdef _WIN32
            std::string a =
                make_import_lib(resolve_lib_path(lib, source_path), ierr);
            if (a.empty()) return false;
            extraArgs += " \"" + a + "\"";
            return true;
#else
            return posix_add_link_lib(lib, source_path, extraArgs, rpathDirs,
                                      ierr);
#endif
        };
        for (auto& st : prog.stmts) {
            if (st->kind != StmtKind::ExtDef) continue;
            auto* ed = static_cast<const ExtDefStmt*>(st.get());
            if (!add_lib(ed->lib)) return "[Link] " + ierr;
        }
        for (auto& f : cfg.link_files) {
            if (!add_lib(f)) return "[Link] " + ierr;
        }
    }
    std::string rpathArgs;
#ifndef _WIN32
    for (const auto& d : rpathDirs) rpathArgs += " -Wl,-rpath,\"" + d + "\"";
#endif

    // 5. 链接：g++ obj + runtime -> exe
    std::string rtLib;
#ifdef VORTEX_RT_LIB
    rtLib = VORTEX_RT_LIB;
#else
    if (const char* rt = std::getenv("VORTEX_RT"))
        rtLib = rt;
    else
        rtLib = "libvortex_runtime.a";
#endif
    std::string cmd;
    // Optional libraries resolved by the build system. Passing the absolute
    // path (instead of -lsqlite3) keeps `-static` from rejecting MSYS2 import
    // libraries such as libsqlite3.dll.a.
    std::string linkLibs = "-lz";
#ifdef _WIN32
    linkLibs += " -lwinhttp";
#else
    linkLibs += " -lm";
#endif
#ifdef VORTEX_RT_SQLITE
    linkLibs += std::string(" \"") + VORTEX_RT_SQLITE + "\"";
#else
    linkLibs += " -lsqlite3";
#endif
#ifdef VORTEX_LOCAL_OPT_LIB
    linkLibs += std::string(" -L\"") + VORTEX_LOCAL_OPT_LIB + "\"";
#endif
#ifdef VORTEX_LLD
    // ---------- 用 LLVM lld 链接（Windows MinGW：生成 exe 不依赖外部 g++） ----------
    // 仍需要 MinGW 的 C++ 运行库/启动对象（runtime 是 C++）。其目录优先取
    // 环境变量 VORTEX_GCC_DIR，否则自动探测 PATH 中 g++ 的安装前缀。
    std::string gccDir = resolve_gcc_root();
    if (gccDir.empty())
        return "[Link] MinGW gcc root not found (set VORTEX_GCC_DIR)";
    cmd = "\"" + std::string(VORTEX_LLD) + "\" \"" + objPath + "\" \"" + rtLib +
          "\"" + extraArgs + " -o \"" + cfg.output + "\" -static -L\"" +
          gccDir + "/lib\" \"" + gccDir + "/lib/crt2.o" +
          "\" -lmingw32 -lgcc -lstdc++ -lmoldname -lmingwex -lmsvcrt" +
          " -ladvapi32 -lshell32 -luser32 -lkernel32 -limagehlp -lws2_32 " +
          linkLibs;
    if (cfg.debug) cmd += " -g";
    int rc = std::system(cmd.c_str());
    if (rc != 0) return "[Link] lld failed (code " + std::to_string(rc) + ")";
#else
#ifdef _WIN32
    cmd = "g++ \"" + objPath + "\" \"" + rtLib + "\"" + extraArgs + " -o \"" +
          cfg.output +
          "\" -static -static-libgcc -static-libstdc++ -pthread " + linkLibs;
#else
    // POSIX：外部 extdef 库可为共享库 (.so)，不能整链 -static；libgcc/libstdc++ 仍静态。
    cmd = "g++ \"" + objPath + "\" \"" + rtLib + "\"" + extraArgs + rpathArgs +
          " -o \"" + cfg.output +
          "\" -static-libgcc -static-libstdc++ -pthread " + linkLibs;
#endif
    if (cfg.debug) cmd += " -g";
    int rc = std::system(cmd.c_str());
    if (rc != 0) return "[Link] g++ failed (code " + std::to_string(rc) + ")";
#endif
    return {};
}

}  // namespace vortex
