#ifndef VORTEX_VALUE_H
#define VORTEX_VALUE_H

#include <any>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace vortex {

// ========== 值类型枚举 ==========
enum class ValueType {
    None,
    Bool,
    Int,       // long long 内部表示（含 short/char 等）
    UInt,      // unsigned long long
    Float,     // double 内部表示
    Char,      // ASCII char
    Unichar,   // Unicode codepoint (int)
    Str,       // ASCII string
    UniStr,    // Unicode string (UTF-8 inside)
    Bin,       // bytes (vector<unsigned char>)
    MemAdr,    // memory address (reference to variable)
    List,      // doubly-linked list (use std::list<Value>)
    Stack,     // LIFO (vector as stack)
    Queue,     // FIFO (std::deque)
    Set,       // ordered set (std::set, key -> Value hash)
    UndSet,    // unordered set (std::unordered_set)
    Dict,      // hash map
    Pair,      // (a, b)
    Tuple,     // fixed tuple
    Function,  // user-defined / built-in
    Module,    // 标准库模块（math / time / random）
    Class,     // class 定义对象（module_rep 存方法表）
    Instance,  // class 实例（module_rep 存字段值）
    Opaque,    // 不透明句柄：GPU资源 / 2D精灵 / 3D节点 等扩展对象
    Error,     // 错误对象（类型名 + 消息），供 raise / catch 使用
    ExtFloat,  // 精确十进制浮点（str_val 存规范十进制文本）
};

struct Value;
using ValuePtr = std::shared_ptr<Value>;
using ValueVec = std::vector<ValuePtr>;

// ========== 前向声明 ==========
class Environment;
struct Stmt;
struct FunctionDefStmt;

// ========== 函数对象 ==========
struct FunctionValue {
    std::string name;
    std::vector<std::pair<std::string, std::string>>
        params;  // name, type (unused dynamic)
    std::vector<std::string> param_names;
    ValueVec default_args;  // parallel
    bool has_vararg = false;
    bool is_builtin = false;
    const FunctionDefStmt* def = nullptr;  // AST
    // Closure environment for lambdas; null for ordinary named functions.
    Environment* closure_env = nullptr;
    std::function<ValuePtr(const ValueVec&, Environment&)> builtin_fn;
    // Optional keyword-aware wrapper used by bound user-function methods.
    std::function<ValuePtr(
        const ValueVec&, Environment&,
        const std::unordered_map<std::string, ValuePtr>&)>
        builtin_kwargs_fn;
};

// ========== MemAdr: 引用环境中的变量 ==========
struct MemAdrValue {
    std::string var_name;        // 引用的变量名
    Environment* env = nullptr;  // 所属环境
};

// ========== 复合/容器 ==========
using ListRep = std::list<ValuePtr>;
using StackRep = std::vector<ValuePtr>;
using QueueRep = std::deque<ValuePtr>;

// 为 set / undset / dict 提供可哈希比较的 Value 包装
struct ValueHash;
struct ValueEqual;
struct ValueCompare;

using SetRep = std::set<ValuePtr, ValueCompare>;
using UndSetRep = std::unordered_set<ValuePtr, ValueHash, ValueEqual>;
using DictRep = std::unordered_map<ValuePtr, ValuePtr, ValueHash, ValueEqual>;

struct PairRep {
    ValuePtr first;
    ValuePtr second;
};
struct ErrorRep {
    std::string type;
    std::string message;
    // 抛出时的调用栈与出错位置：typing catch 拿到的错误对象保留原始帧，
    // `raise err;` 重抛时仍能输出原始栈（解释器内部使用，vtcc 不读这些字段）
    std::vector<std::string> trace;
    int line = 0;
    int col = 0;
};
using TupleRep = std::vector<ValuePtr>;
using ModuleRep =
    std::unordered_map<std::string, ValuePtr>;  // 模块成员：常量或函数

// ========== Opaque：不透明扩展对象（GPU / 2D / 3D 等资源句柄） ==========
// 具体资源由各模块分配与释放，解释器仅负责生命周期与传递。
// kind 以字符串标识资源类型（如 "g2d_sprite","r3d_mesh"），
// 便于运行时类型检查。
struct OpaqueResource {
    std::string kind;
    std::any payload;
    std::function<void(OpaqueResource*)> deleter;  // 可选自定义析构

    explicit OpaqueResource(std::string k) : kind(std::move(k)) {}
    template <class T>
    OpaqueResource(std::string k, T&& p,
                   std::function<void(OpaqueResource*)> d = nullptr)
        : kind(std::move(k)),
          payload(std::forward<T>(p)),
          deleter(std::move(d)) {}
    ~OpaqueResource() {
        if (deleter) deleter(this);
    }

    template <class T>
    T& as() {
        return *std::any_cast<T>(&payload);
    }
    template <class T>
    const T& as() const {
        return *std::any_cast<T>(&payload);
    }
    template <class T>
    T* try_as() {
        return std::any_cast<T>(&payload);
    }
};

// ========== 哈希与比较 functors ==========
struct ValueHash {
    size_t operator()(const ValuePtr& v) const;
};
struct ValueEqual {
    bool operator()(const ValuePtr& a, const ValuePtr& b) const;
};
struct ValueCompare {
    bool operator()(const ValuePtr& a, const ValuePtr& b) const;
};

// ========== Value ==========
struct Value : std::enable_shared_from_this<Value> {
    ValueType type;

    // 存储
    bool bool_val = false;
    long long int_val = 0;
    unsigned long long uint_val = 0;
    double float_val = 0.0;
    int char_val = 0;
    std::string str_val;  // for Str/UniStr
    std::vector<unsigned char> bin_val;

    std::shared_ptr<ListRep> list_rep;
    std::shared_ptr<StackRep> stack_rep;
    std::shared_ptr<QueueRep> queue_rep;
    std::shared_ptr<SetRep> set_rep;
    std::shared_ptr<UndSetRep> undset_rep;
    std::shared_ptr<DictRep> dict_rep;
    std::shared_ptr<PairRep> pair_rep;
    std::shared_ptr<ErrorRep> error_rep;
    std::shared_ptr<TupleRep> tuple_rep;
    std::shared_ptr<FunctionValue> fn_rep;
    std::shared_ptr<MemAdrValue> adr_rep;
    std::shared_ptr<ModuleRep> module_rep;
    std::shared_ptr<OpaqueResource> opaque_rep;  // 扩展对象句柄

    bool is_const = false;

    explicit Value(ValueType t = ValueType::None) : type(t) {}

    // ===== factory helpers =====
    static ValuePtr make_none();
    static ValuePtr make_bool(bool b);
    static ValuePtr make_int(long long v);
    static ValuePtr make_uint(unsigned long long v);
    static ValuePtr make_float(double v);
    static ValuePtr make_char(int c);
    static ValuePtr make_unichar(int c);
    static ValuePtr make_str(std::string s);
    static ValuePtr make_unistr(std::string s);
    static ValuePtr make_bin(std::vector<unsigned char> b);
    static ValuePtr make_list();
    static ValuePtr make_stack();
    static ValuePtr make_queue();
    static ValuePtr make_set();
    static ValuePtr make_undset();
    static ValuePtr make_dict();
    static ValuePtr make_pair(ValuePtr a, ValuePtr b);
    static ValuePtr make_error(std::string type, std::string message);
    static ValuePtr make_ext(std::string canonical);
    static ValuePtr make_tuple(std::vector<ValuePtr> items);
    static ValuePtr make_adr(std::string name, Environment* env);
    static ValuePtr make_module();
    static ValuePtr make_opaque(std::shared_ptr<OpaqueResource> res);

    // clone（深拷贝容器，浅拷贝元素）
    ValuePtr clone() const;

    // 类型名
    std::string type_name() const;
    // 转成可打印字符串
    std::string to_string() const;
    // 真值判断
    bool truthy() const;
    // 类型提升为数值（计算用）- 返回 (is_float, d, i, u)
    void promote_to_numeric(bool& is_float, double& d, long long& i,
                            unsigned long long& u) const;
};

// ========== 操作：返回新 ValuePtr，异常用字符串抛 ==========
ValuePtr value_add(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_sub(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_mul(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_div(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_floordiv(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_mod(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_pow(const ValuePtr& a, const ValuePtr& b);

ValuePtr value_bit_and(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_bit_or(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_bit_xor(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_shl(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_shr(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_bit_not(const ValuePtr& a);
ValuePtr value_neg(const ValuePtr& a);
ValuePtr value_pos(const ValuePtr& a);
ValuePtr value_not(const ValuePtr& a);

bool value_eq(const ValuePtr& a, const ValuePtr& b);
bool value_ne(const ValuePtr& a, const ValuePtr& b);
bool value_lt(const ValuePtr& a, const ValuePtr& b);
bool value_le(const ValuePtr& a, const ValuePtr& b);
bool value_gt(const ValuePtr& a, const ValuePtr& b);
bool value_ge(const ValuePtr& a, const ValuePtr& b);

// 集合运算
ValuePtr value_intersection(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_union(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_difference(const ValuePtr& a, const ValuePtr& b);
ValuePtr value_symmetric_diff(const ValuePtr& a, const ValuePtr& b);

// 类型转换
ValuePtr value_to_int(const ValuePtr& a);
ValuePtr value_to_long(const ValuePtr& a);
ValuePtr value_to_ulong(const ValuePtr& a);
ValuePtr value_to_uint(const ValuePtr& a);
ValuePtr value_to_float(const ValuePtr& a);
// 转为精确十进制浮点（str 按十进制文本解析；int/float 等按值转换）
ValuePtr value_to_extfloat(const ValuePtr& a);
ValuePtr value_to_bool(const ValuePtr& a);
ValuePtr value_to_str(const ValuePtr& a);
ValuePtr value_to_unistr(const ValuePtr& a);
ValuePtr value_to_bin(const ValuePtr& a);

// 格式化输出
std::string format_value(const ValuePtr& v, const std::string& spec);

// 异常类
class RuntimeError : public std::exception {
   public:
    explicit RuntimeError(std::string m, std::string t = "Error")
        : msg_(std::move(m)), type_(std::move(t)) {}
    const char* what() const noexcept override { return msg_.c_str(); }
    const std::string& message() const { return msg_; }
    const std::string& type() const { return type_; }

    // 错误发生时的调用帧快照（每项形如 "at fn (file:line)"，最内层在前）。
    // 由最内层的函数调用边界首次填充；异常继续上抛时保持原样，
    // 因此 catch 之后仍可拿到原始调用栈。
    bool has_trace() const { return has_trace_; }
    const std::vector<std::string>& trace() const { return trace_; }
    void set_trace(std::vector<std::string> t) {
        trace_ = std::move(t);
        has_trace_ = true;
    }

    // 出错位置（行列）。由最内层调用边界随调用栈一起记录，
    // 使 catch 后重抛仍指向原始出错点而不是 raise 语句。
    bool has_origin() const { return line_ > 0; }
    int origin_line() const { return line_; }
    int origin_col() const { return col_; }
    void set_origin(int line, int col) {
        line_ = line;
        col_ = col;
    }

   private:
    std::string msg_;
    std::string type_;
    std::vector<std::string> trace_;
    bool has_trace_ = false;
    int line_ = 0;
    int col_ = 0;
};

}  // namespace vortex

#endif  // VORTEX_VALUE_H
