// ============================================================
// stdlib_decl.h — 阶段 3「标准库单一声明表」POD 声明与查表辅助
//
// Header-only C++17；只依赖标准库头，不包含 value.h 或 LLVM 头，
// 因此解释器模块与 vtcc CodeGen 均可零耦合包含。
// 阶段 3.0：22 个模块 .inc 均为空占位，所有未来填入的行 CgMode 默认 Custom。
// ============================================================
#ifndef VORTEX_STDLIB_DECL_H
#define VORTEX_STDLIB_DECL_H

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace vortex::stdlib {

enum class Ty : uint8_t {
    Void,
    Int,
    UInt,
    Float,
    Bool,
    Str,
    StrList,
    StrListList,
    List,
    Dict,
    Tuple,
    Pair,
    Json,
    Bin,
    Handle,
    Optional,
    Any
};

enum class Conv : uint8_t {
    Direct,   // 直接传 LVal.val（容器/句柄/Str 指针）
    ToInt,    // Gen::to_i64
    ToFloat,  // gen_call 内 to_fp（Int→SIToFP，Float 直通）
    ToStr,    // gen_call 内 val_to_str（Str/Json 直通，Int/Float/Bool 转串）
    ToCStr    // vor_str_cstr(v.val)
};

enum class RetConv : uint8_t {
    Direct,         // {ret_ty, call}
    BoolCmpNeZero,  // {Bool, ICmpNE(call, 0)}
    VoidNothing     // 调完返回 {Void, nullptr}
};

enum class DefKind : uint8_t { None, Int, Float, Str, NullPtr, Custom };
enum class CgMode : uint8_t { Custom, Generic, Unsupported };

// flags 位标记（uint16_t flags 字段）
enum FnFlags : uint16_t {
    NoFlags = 0,
    Variadic = 1u << 0,
    InterpOnly = 1u << 1,
    VtccOnly = 1u << 2,
    EditorOnly = 1u << 3,
    Alias = 1u << 4,
    Overload = 1u << 5,
    NoKwargs = 1u << 6
};

// interp_max 的 variadic 标记（还原为 (size_t)-1 用于解释器 arity 校验）
inline constexpr uint8_t kVariadicArity = 0xFF;
inline constexpr size_t kMaxParams = 10;

struct ParamSpec {
    Ty abi = Ty::Int;              // runtime C ABI 参数类型
    Conv conv = Conv::Direct;      // 实参转换方式
    DefKind def_kind = DefKind::None;  // None=必填；其余=省略时默认值
    long long def_i = 0;
    double def_f = 0.0;
    const char* def_s = nullptr;
};

struct FnDecl {
    const char* module = nullptr;        // "base64"
    const char* name = nullptr;          // "encode"
    const char* interp_entry = nullptr;  // 解释器绑定入口 id，如 "base64.encode"
    const char* rt_symbol = nullptr;     // runtime C 符号，如 "vor_base64_encode"
    Ty ret_ty = Ty::Int;                 // LVal 逻辑返回类型（如 Bool）
    Ty abi_ret = Ty::Int;                // runtime C ABI 返回类型（如 Bool 常用 Int）
    RetConv ret_conv = RetConv::Direct;
    uint8_t interp_min = 0, interp_max = 0;  // 0xFF = variadic
    uint8_t cg_min = 0, cg_max = 0;          // vtcc 当前支持 arity
    uint8_t nparams = 0;                     // params 有效长度（<= kMaxParams）
    ParamSpec params[kMaxParams] = {};
    CgMode cg_mode = CgMode::Custom;         // 默认 Custom：走旧手写分支
    uint16_t flags = NoFlags;
    const char* doc_key = nullptr;
    const char* summary = nullptr;
};

struct ModuleDecls {
    const char* module;
    const FnDecl* rows;
    size_t count;

    template <size_t N>
    constexpr ModuleDecls(const char* m, const std::array<FnDecl, N>& a)
        : module(m), rows(N == 0 ? nullptr : a.data()), count(N) {}

    constexpr ModuleDecls(const char* m, const FnDecl* r, size_t n)
        : module(m), rows(r), count(n) {}

    const FnDecl* begin() const { return rows; }
    const FnDecl* end() const { return rows + count; }
};

// ---- 逐模块声明数组（固定包含顺序；后续批次只改各自 .inc）----
#include "stdlib_decl/base64.inc"
#include "stdlib_decl/csv.inc"
#include "stdlib_decl/datetime.inc"
#include "stdlib_decl/file.inc"
#include "stdlib_decl/game2d.inc"
#include "stdlib_decl/hash.inc"
#include "stdlib_decl/html.inc"
#include "stdlib_decl/json.inc"
#include "stdlib_decl/log.inc"
#include "stdlib_decl/math.inc"
#include "stdlib_decl/net.inc"
#include "stdlib_decl/os.inc"
#include "stdlib_decl/random.inc"
#include "stdlib_decl/regex.inc"
#include "stdlib_decl/render3d.inc"
#include "stdlib_decl/sql.inc"
#include "stdlib_decl/sys.inc"
#include "stdlib_decl/text.inc"
#include "stdlib_decl/thread.inc"
#include "stdlib_decl/time.inc"
#include "stdlib_decl/xml.inc"
#include "stdlib_decl/zip.inc"

inline constexpr ModuleDecls kModules[] = {
    {"base64", kBase64Decls},     {"csv", kCsvDecls},
    {"datetime", kDatetimeDecls}, {"file", kFileDecls},
    {"game2d", kGame2dDecls},     {"hash", kHashDecls},
    {"html", kHtmlDecls},         {"json", kJsonDecls},
    {"log", kLogDecls},           {"math", kMathDecls},
    {"net", kNetDecls},           {"os", kOsDecls},
    {"random", kRandomDecls},     {"regex", kRegexDecls},
    {"render3d", kRender3dDecls}, {"sql", kSqlDecls},
    {"sys", kSysDecls},           {"text", kTextDecls},
    {"thread", kThreadDecls},     {"time", kTimeDecls},
    {"xml", kXmlDecls},           {"zip", kZipDecls},
};

inline constexpr size_t kModuleCount = sizeof(kModules) / sizeof(kModules[0]);

// 返回模块行视图（模块未声明时 count=0、rows=nullptr，可安全遍历）
inline ModuleDecls module_decls(const char* module) {
    if (module) {
        for (const auto& m : kModules) {
            if (std::strcmp(m.module, module) == 0) return m;
        }
    }
    return ModuleDecls(module ? module : "", nullptr, static_cast<size_t>(0));
}

inline bool decl_arity_matches(const FnDecl& d, size_t argc, bool interp_side) {
    const size_t lo = static_cast<size_t>(interp_side ? d.interp_min : d.cg_min);
    const uint8_t hi8 = interp_side ? d.interp_max : d.cg_max;
    if (argc < lo) return false;
    if (hi8 == kVariadicArity) return true;
    return argc <= static_cast<size_t>(hi8);
}

// 按名称查找模块首条声明行（含 Custom/Generic/Unsupported；不区分重载）
inline const FnDecl* find_by_name(const char* module, const char* name) {
    if (!name) return nullptr;
    ModuleDecls m = module_decls(module);
    for (size_t i = 0; i < m.count; ++i) {
        if (m.rows[i].name && std::strcmp(m.rows[i].name, name) == 0)
            return &m.rows[i];
    }
    return nullptr;
}

inline const FnDecl* find_decl(const char* module, const char* name) {
    return find_by_name(module, name);
}

// 通用发射候选匹配：只匹配 CgMode::Generic 且非 EditorOnly 的行。
// 先按 cg_min/cg_max 过滤 arity，再按静态实参类型与 Conv 评分
// （精确=4 > 提升/可转换=2 > Any=1；Direct 精确/Handle←Str，ToStr/ToInt/ToFloat
// 按旧转换函数接受的类型放宽，ToCStr 仅接受 Str 指针）。
// 无候选或最高分不唯一（重载歧义）时返回 false（out=nullptr），由调用方回落旧链。
inline bool find_generic(const char* module, const char* name, size_t argc,
                         const std::vector<Ty>& arg_tys, const FnDecl*& out) {
    out = nullptr;
    if (!name) return false;
    ModuleDecls m = module_decls(module);
    const FnDecl* best = nullptr;
    long best_score = -1;
    bool tied = false;

    for (size_t r = 0; r < m.count; ++r) {
        const FnDecl& d = m.rows[r];
        if (d.cg_mode != CgMode::Generic || (d.flags & EditorOnly)) continue;
        if (!d.name || std::strcmp(d.name, name) != 0) continue;
        if (!decl_arity_matches(d, argc, false)) continue;

        const size_t nparam = d.nparams <= kMaxParams ? d.nparams : kMaxParams;
        const size_t narg = argc < arg_tys.size() ? argc : arg_tys.size();
        long score = 0;
        bool ok = true;
        for (size_t i = 0; i < narg; ++i) {
            const Ty abi = (i < nparam) ? d.params[i].abi : Ty::Any;
            const Conv conv = (i < nparam) ? d.params[i].conv : Conv::Direct;
            const Ty at = arg_tys[i];
            if (abi == at) {
                score += 4;  // 精确匹配
            } else if (abi == Ty::Any) {
                score += 1;  // 通配（含变参超出 nparams 的实参）
            } else if (conv == Conv::Direct) {
                if (abi == Ty::Handle && at == Ty::Str)
                    score += 4;  // 句柄以 Str 指针槽表示
                else {
                    ok = false;
                    break;
                }
            } else if (conv == Conv::ToStr) {
                // 与 Gen::val_to_str 对齐的标量/Json 类型
                if (at == Ty::Str || at == Ty::Int || at == Ty::UInt ||
                    at == Ty::Float || at == Ty::Bool || at == Ty::Json)
                    score += 2;
                else {
                    ok = false;
                    break;
                }
            } else if (conv == Conv::ToInt) {
                // 与 Gen::to_i64 对齐（Char/Unichar 在 stdlib_vtype_to_ty 已映射为 Int）
                if (at == Ty::Int || at == Ty::UInt || at == Ty::Bool ||
                    at == Ty::Float || at == Ty::Optional)
                    score += 2;
                else {
                    ok = false;
                    break;
                }
            } else if (conv == Conv::ToFloat) {
                // 与 gen_call to_fp（SIToFP / Float 直通）对齐
                if (at == Ty::Int || at == Ty::UInt)
                    score += 2;
                else {
                    ok = false;
                    break;
                }
            } else {  // Conv::ToCStr：vor_str_cstr(v.val) 要求 VStr* 指针
                if ((abi == Ty::Str || abi == Ty::Handle) && at == Ty::Str)
                    score += 4;
                else {
                    ok = false;
                    break;
                }
            }
        }
        if (!ok) continue;
        if (score > best_score) {
            best_score = score;
            best = &m.rows[r];
            tied = false;
        } else if (score == best_score && best != &m.rows[r]) {
            tied = true;
        }
    }

    if (!best || tied) return false;
    out = best;
    return true;
}

}  // namespace vortex::stdlib

#endif  // VORTEX_STDLIB_DECL_H
