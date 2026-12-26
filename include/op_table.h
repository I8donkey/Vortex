#ifndef VORTEX_OP_TABLE_H
#define VORTEX_OP_TABLE_H

// 共享的运算符元信息：解释器与 vtcc 都必须使用这里的同一份判定，
// 避免"两侧各写一套"造成语义分叉（对齐 03 章 3.1）。

#include <string>

namespace vortex {

enum class OpAssoc { Left, Right, None };

struct OpInfo {
    int prec;            // 解析优先级：数字越小绑定越紧
    OpAssoc assoc;       // 结合性
    bool binary;         // 能否出现在二元位置
    bool overloadable;   // 是否允许 operator 重载声明
};

// 解析优先级默认值：未写 bind 的自定义二元运算符与 + - 同级（保持既有解析结果）。
constexpr int kDefaultCustomPrec = 5;
constexpr int kMinBindPrec = 3;
constexpr int kMaxBindPrec = 14;

// 内置拼写表（固定，不可由 bind 改写）。返回 nullptr 表示不是内置拼写。
inline const OpInfo* builtin_op_info(const std::string& s) {
    static const struct Entry {
        const char* spelling;
        OpInfo info;
    } kTable[] = {
        // prec 3: 幂（右结合）
        {"**", {3, OpAssoc::Right, true, true}},
        // prec 4: 乘除
        {"*", {4, OpAssoc::Left, true, true}},
        {"/", {4, OpAssoc::Left, true, true}},
        {"//", {4, OpAssoc::Left, true, true}},
        {"%", {4, OpAssoc::Left, true, true}},
        // prec 5: 加减
        {"+", {5, OpAssoc::Left, true, true}},
        {"-", {5, OpAssoc::Left, true, true}},
        // prec 6: 移位
        {"<<", {6, OpAssoc::Left, true, true}},
        {">>", {6, OpAssoc::Left, true, true}},
        // prec 7: 关系
        {"<", {7, OpAssoc::Left, true, true}},
        {">", {7, OpAssoc::Left, true, true}},
        {"<=", {7, OpAssoc::Left, true, true}},
        {">=", {7, OpAssoc::Left, true, true}},
        // prec 8: 相等
        {"==", {8, OpAssoc::Left, true, true}},
        {"!=", {8, OpAssoc::Left, true, true}},
        // prec 9-11: 位运算
        {"&", {9, OpAssoc::Left, true, true}},
        {"^", {10, OpAssoc::Left, true, true}},
        {"|", {11, OpAssoc::Left, true, true}},
        // prec 12-13: 逻辑（短路，禁止重载）
        {"&&", {12, OpAssoc::Left, true, false}},
        {"||", {13, OpAssoc::Left, true, false}},
        // 一元前缀（语法位置固定，bind 无效）
        {"!", {2, OpAssoc::Right, false, true}},
        {"~", {2, OpAssoc::Right, false, false}},
        {"@", {2, OpAssoc::Right, false, false}},
        // 三元 / 赋值 / 箭头 / 成员（语句结构相关，禁止重载）
        {"?", {14, OpAssoc::Right, false, false}},
        {":", {14, OpAssoc::Right, false, false}},
        {"=", {15, OpAssoc::Right, false, false}},
        {"+=", {15, OpAssoc::Right, false, false}},
        {"-=", {15, OpAssoc::Right, false, false}},
        {"*=", {15, OpAssoc::Right, false, false}},
        {"/=", {15, OpAssoc::Right, false, false}},
        {"//=", {15, OpAssoc::Right, false, false}},
        {"%=", {15, OpAssoc::Right, false, false}},
        {"**=", {15, OpAssoc::Right, false, false}},
        {"&=", {15, OpAssoc::Right, false, false}},
        {"|=", {15, OpAssoc::Right, false, false}},
        {"^=", {15, OpAssoc::Right, false, false}},
        {"<<=", {15, OpAssoc::Right, false, false}},
        {">>=", {15, OpAssoc::Right, false, false}},
        {"=>", {15, OpAssoc::Right, false, false}},
        {".", {1, OpAssoc::Left, false, false}},
    };
    for (const auto& e : kTable)
        if (s == e.spelling) return &e.info;
    return nullptr;
}

// 类型名规范化（决策 D2）：整数别名折叠到 int，浮点别名折叠到 float。
// 只用于"重载键/签名"，不改变 print(type(x)) 的对外语义。
inline std::string canon_op_type_name(const std::string& n) {
    if (n == "int" || n == "long" || n == "short" || n == "uint" ||
        n == "ulong" || n == "ushort")
        return "int";
    if (n == "float" || n == "double" || n == "f32" || n == "f64")
        return "float";
    if (n == "str" || n == "string" || n == "unistr") return "str";
    return n;
}

// 语言关键字（含类型关键字）：不能作为字母拼写或宏名。
inline bool is_reserved_word(const std::string& s) {
    static const char* kWords[] = {
        "def",      "const",   "del",    "if",       "else",   "elif",
        "for",      "while",   "break",  "continue", "return", "lambda",
        "import",   "from",    "as",     "in",       "is",     "global",
        "try",      "catch",   "finally","assert",   "match",  "case",
        "default",  "class",   "operator","and",     "or",     "not",
        "raise",    "extdef",  "true",   "false",    "None",
        "int",      "uint",    "short",  "ushort",   "long",   "ulong",
        "float",    "double",  "char",   "unichar",  "memadr", "bool",
        "str",      "unistr",  "bin",    "list",     "stack",  "queue",
        "set",      "undset",  "dict",   "pair",     "tuple",  "object",
        "function", "auto",    "extfloat"};
    for (const char* w : kWords)
        if (s == w) return true;
    return false;
}

// 禁止重载集合（决策 D4）。失败时写入 why（用于错误文案）。
inline bool is_forbidden_op_spelling(const std::string& s, std::string* why) {
    auto set = [&](const char* reason) {
        if (why) *why = reason;
        return true;
    };
    if (s == "&&" || s == "||")
        return set("short-circuit semantics are fixed");
    if (s == "=" || s == "+=" || s == "-=" || s == "*=" || s == "/=" ||
        s == "//=" || s == "%=" || s == "**=" || s == "&=" || s == "|=" ||
        s == "^=" || s == "<<=" || s == ">>=")
        return set("assignment is a statement form and cannot be overloaded");
    if (s == "~" || s == "@")
        return set("reference/address semantics are tied to storage");
    if (s == "?" || s == ":" || s == "=>" || s == "." || s == "[]")
        return set("this token is part of the language grammar");
    if (s == "and" || s == "or" || s == "not")
        return set("reserved keyword; use '&&'/'||'/'!' or a backtick spelling "
                   "such as `_and`");
    return false;
}

}  // namespace vortex

#endif  // VORTEX_OP_TABLE_H
