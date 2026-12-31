# 阶段 3 设计：标准库「单一声明表」

> 状态：设计稿（只做设计，不改业务代码）
> 基线：`main` @ `c8598bf`（阶段 0/1/2 已完成，全量三方 golden 120/120 通过）
> 约束：不新增语言特性；不把 `src/codegen/CodeGen.cpp` 拆成多文件；阶段 3 每批独立可回滚；`gui` 保持编辑器内可用、不接入 vtcc。
> 目标：让「模块声明」成为解释器注册、vtcc 转发、文档校验的单一数据源，降低新增/修改标准库函数的边际成本。

---

## 1. 现状盘点（基于 `c8598bf` 实测）

### 1.1 vtcc 手写转发链（`src/codegen/CodeGen.cpp`）

- `Gen::gen_call` 起于 `:2508`；`fname` 在 `:2541-2551` 组装（`Identifier` 或 `MemberAccess` 的 `obj.member`）。
- 模块函数转发集中在 `:2553-5485` 的一长串 `if (fname == "...")` 中，之后是容器构造/成员方法等内置分支；未知模块调用在 `:7136-7145` 统一报错。
- 实测计数：
  - 全文件 `fname == "` 共 **379** 处；
  - 含 `.` 的 `module.fn` 形态 **343** 处，其中真正的模块前缀 **341** 处，另 2 处是 `dict.fromkeys` / `bin.encode`（内置，不属于标准库模块）；
  - 341 处对应 **313 个唯一 `module.fn` 名称**（含 `||` 合并分支与同名多分支）；
  - 其余 36 处为无点号内置函数分支。
- 特殊路径（不属于上述 `fname ==` 计数，设计必须覆盖）：
  - `math.pow` / `math.sqrt` 走 `fns_` 内置表（`:213-214`），不在转发链里；
  - `log.debug/info/warn/error/fatal` 在 `:3536-3550` 通过 `log_emit_names[5]` 循环匹配；`:4553-4597` 还有一段同名的 `log_emit` lambda + 显式 `if (fname == "log.*")`，因前面已 `return` 实际不可达（历史重复代码，建议在 `log` 批次内顺手清理，不改行为）。
- 分支形态（决定表字段需要表达什么）：
  - 纯标量转发：`mf1/mf2/mi1`（`:2952-2973`）、`F(...)`（`:4869-4871`）；
  - 字符串参数统一转换：`val_to_str`（`:3491`）、`toStre`（`:4164`）、`as_cstr`（`:4872`）；
  - 可选参数/默认值：`c->args.size() >= N ? ... : 默认`，实测转发链内 101 处 `args.size()`；
  - 同名重载/别名：如 `math.log`（1/2 参）、`math.abs/min/max`（按静态 `LVal.type` 选 int/float 符号）、`text.ljust/rjust`、`text.pad_left/right`、`hash.md5/sha1/sha256`、`os.basename/dirname/extname`、`regex.*`；
  - 特殊语义：`json.stringify`（按静态类型分派多个 runtime 符号）、`json.get`（按 `Json`/非 `Json` 选符号）、`thread.run`/`thread.pool_submit`（函数指针）、`thread.try_recv`（`Optional`）、`game2d` getter/setter 双态、`render3d` 的 `vec3opt` 向量参数与默认值；
  - 句柄（`game2d`/`render3d`/`sql`/`thread`）统一占用 `VType::Str` 的指针槽，直接传 `LVal.val`，**不能**走 `val_to_str`。
- 运行时符号：`runtime/runtime.h` 含 481 个 `vor_*` 声明，按模块分节（数学 `:411`、time `:473`、sys `:480`、random `:487`、log `:500`、file `:508`、zip `:524`、xml `:531`、html `:536`、sql `:541`、os `:550`、regex `:563`、json `:574`、base64 `:599`、datetime `:603`、csv `:611`、hash `:619`、str `:624`、net `:671`、time 批B `:684`、random 批B `:690`、thread `:696`）；`game2d`/`render3d` 的 68 个符号声明在 `runtime/r3d_g2d.h`（实现于 `runtime/g2d_rt.cpp`、`runtime/r3d_rt.cpp`）。vtcc 模块区引用 342 个唯一 `vor_*`，均可对应到上述头文件。

### 1.2 解释器侧模块注册

- 19 个扩展模块文件（`src/*_module.cpp`，`gui` 仅编辑器使用）+ `math/time/random` 内建于 `src/interpreter.cpp:836-1359`。
- 每个模块都重复同一套 `mk_fn`/`add` 样板（如 `src/base64_module.cpp:82-108`），且**同一段 arity 校验与错误文案复制了 19+3 份**。
- `game2d_module.cpp:426-476` 的 `mk_fn` 变体多一个 `Environment&` 参数；其余模块忽略 `Environment`。
- 实测函数数：**321** 个模块函数（不含 `gui` 的 15 个、不含模块常量）。
  - `text` 模块 6 个 `is*` 由循环 `str_pred(...)` 注册（`src/str_module.cpp:103-117`）；
  - 模块常量不属于函数表：`math.pi/e/tau/inf/nan`（`interpreter.cpp:847-866`）、`game2d.running/backend`、`log.DEBUG..FATAL`、`os.SEP/LINE_END`、`render3d.gpu_available`、`time.TIME_UTC`、`random.DEFAULT_SEED` 等。
- 模块注册总入口 `register_extension_modules`（`src/vortex_modules.cpp:29-51`）**不包含 `gui`**；`gui` 由 `editor/MainWindow.cpp:306` 单独注入。

### 1.3 实测差异/遗留（声明表必须如实记录，不能静默改变）

| 项 | 实测 |
|---|---|
| `os.path_join` | 解释器 `add("path_join", 2, 10, ...)`（`os_module.cpp:136`），vtcc 分支只支持 2 参（`CodeGen.cpp:3842-3849`） |
| `thread.channel_len` | 仅 vtcc 分支存在；解释器只有 `len`（`thread_module.cpp`） |
| `time.strptime` | 仅解释器；vtcc 无分支 |
| `math.pow` / `math.sqrt` | vtcc 走 `fns_` 内置表，不在 `fname ==` 链；解释器在 math 模块 |
| `game2d` | 解释器 40 个函数，vtcc 34 个名字：9 个解释器独有（`load_sound`、`mouse_*`、`music_*`、`play_sound` 等），3 个 vtcc 独有（`image_w`、`image_h`、`running`） |
| `log` 发射 | 存在一段不可达的重复实现（`:4530-4597`） |

### 1.4 文档现状（`USAGE.md` / `USAGE_zh.md`）

- 标准库章节为 `USAGE.md:624-974`（4.1–4.20），手写表格/要点，与代码无单一来源；英文版与中文版结构对应。
- 明显缺口：`log` 小节为空（10 个函数未列）；`text` 只按类别概述（43 个函数未逐项列出）；`game2d`/`render3d` 用合并 bullet（`image_w/image_h/running` 等缺失）；`math` 表格仅列部分函数（`abs/min/max/comb/perm/radians/degrees/copysign/remainder/factorial/isqrt/isclose/isfinite` 等未列）；`net` 仍写 Windows（阶段 2 已补 POSIX）。

### 1.5 逐模块盘点（实测）

> `vtcc 名称` = 唯一 `module.fn` 名称数（含 `||` 合并与同名多分支）；`vtcc 命中` = 源码中 `fname == "module.fn"` 出现次数；`复杂度` 为需特殊处理的典型点。

| 模块 | 解释器函数 | vtcc 名称 | vtcc 命中 | 主要复杂度 |
|---|---:|---:|---:|---|
| base64 | 2 | 2 | 2 | 纯泛型 |
| hash | 3 | 3 | 5 | 3 名合并分支 |
| html | 3 | 3 | 3 | 纯泛型 |
| xml | 3 | 3 | 3 | 纯泛型 |
| net | 4 | 4 | 4 | 纯泛型 |
| zip | 5 | 5 | 5 | 纯泛型 |
| csv | 6 | 6 | 6 | `to_line` 变参；其余 5 个可选 `sep`（默认空指针） |
| datetime | 6 | 6 | 6 | 纯泛型 |
| sql | 6 | 6 | 6 | 句柄按 Str 指针槽传递 |
| sys | 6 | 6 | 6 | `exit` 0/1 可选；`platform` 符号跨模块（`vor_os_platform`） |
| regex | 9 | 9 | 15 | 多组合并分支；`bool` 结果由 runtime `Int` 返回 |
| log | 10 | 10 | 10 | 5 个变参 emit（空格拼接）+ 5 个普通函数；含死代码清理 |
| time | 10 | 9 | 10 | `gmtime/localtime` 0/1 参（默认 now）+ 符号二选一；`strptime` 仅解释器 |
| file | 13 | 13 | 14 | `write/append` 合并；`bool`/`strlist` 返回 |
| json | 13 | 13 | 13 | `get` 按静态类型选符号；`stringify` 静态分派；`parse` 返回 `Json` |
| random | 16 | 16 | 16 | 3 处可选参（`randrange` step、`triangular` mode 中点、`choices` w/k）；4 个列表交互 |
| os | 17 | 17 | 19 | 多组合并；`path_join` 两端 arity 不一致（2..10 vs 2） |
| thread | 26 | 27 | 27 | 句柄/闭包；`run`/`pool_submit` 函数指针；`try_recv` 返回 `Optional`；`channel_len` 仅 vtcc |
| render3d | 28 | 28 | 33 | 9 处可选参、2 组多分支、`vec3opt` 向量参数、句柄、`Pair` 返回 |
| game2d | 40 | 34 | 38 | 13 处可选参、getter/setter 双态、`vec3opt`、句柄；9 个仅解释器 + 3 个仅 vtcc |
| text | 43 | 43 | 45 | 6 处可选参、2 组多分支、`format/join` 变参、pad 默认 `' '` |
| math | 52 | 50 | 55 | 3 处可选参（`log/round/isclose`）、`abs/min/max` 类型重载；`pow/sqrt` 在内置表 |
| **合计** | **321** | **313** | **341** | 另有 `gui` 15 个函数仅编辑器注册 |

---

## 2. 声明表设计

### 2.1 目标与非目标

- 目标：
  1. 一份声明描述每个模块函数的「名称 / 参数与返回类型 / runtime 符号 / 解释器绑定入口 / 文档摘要」；
  2. 解释器注册改为表驱动，`std_modules` 对外行为不变；
  3. vtcc 逐步用通用查表发射替换手写 `fname ==` 分支，**不改变现有行为**；
  4. 为文档一致性校验提供单一数据源。
- 非目标：不新增语言特性；不修改运行时 C ABI；不把 `CodeGen.cpp` 拆文件；不在本阶段重做 `USAGE` 文案（只做校验与缺口补齐）。

### 2.2 文件布局与共享方式

| 文件 | 内容 | 谁包含 |
|---|---|---|
| `include/stdlib_decl.h`（新增，header-only C++17） | 枚举与 `FnDecl`/`ParamSpec` 结构、逐模块 `.inc` 汇总、查表辅助（`module_decls` / `find_by_name` / `find_generic`） | 解释器模块实现、`src/interpreter.cpp`、`src/codegen/CodeGen.cpp` |
| `include/stdlib_decl/<module>.inc`（新增，22 个模块各一） | 该模块的 `inline constexpr FnDecl` 行数组（如 `kBase64Decls[]`） | 仅被 `stdlib_decl.h` include |
| `include/stdlib_register.h`（新增，header-only） | 解释器侧 `StdModuleBuilder` / `make_stdlib_fn`，封装 `FunctionValue` 构造与 arity 校验 | 仅解释器侧（`src/*_module.cpp`、`src/interpreter.cpp`） |
| `src/codegen/CodeGen.cpp`（改动） | 新增通用发射成员函数（见 2.6），按批次删除已迁移模块的手写分支 | vtcc |
| `.github/scripts/check_stdlib_docs.py`（新增） | 声明表/解释器/vtcc 分支/`USAGE*.md` 一致性校验 | CI |

设计要点：
- `stdlib_decl.h` 只依赖 `<cstdint>/<cstddef>/<string_view>` 等标准库，**不包含 `value.h` 或 LLVM 头**，因此 vtcc 与解释器核心都能零耦合包含。
- 3.0 一次性建立 22 个空 `.inc` 占位并在 `stdlib_decl.h` 中固定包含顺序；每个批次只改自己模块的 `.inc` 与 `CodeGen.cpp` 中该模块分支段，**不改中心文件**，保证 revert 无冲突。
- 声明表 header-only，无需改 `CMakeLists.txt`；`CodeGen.cpp` 新增的发射逻辑仍是同一文件内的成员函数（约 150–250 行），满足「不拆分 CodeGen.cpp」。

### 2.3 `FnDecl` 字段

```cpp
// include/stdlib_decl.h（示意）
namespace vortex::stdlib {

enum class Ty : uint8_t {
    Void, Int, UInt, Float, Bool, Str, StrList, StrListList,
    List, Dict, Tuple, Pair, Json, Bin, Handle, Optional, Any
};

enum class Conv : uint8_t {
    Direct,   // 直接传 LVal.val（容器/句柄/Str 指针）
    ToInt,    // Gen::to_i64
    ToFloat,  // gen_call 内 to_fp（Int→SIToFP，Float 直通）
    ToStr,    // gen_call 内 val_to_str（Str/Json 直通，Int/Float/Bool 转串）
    ToCStr    // vor_str_cstr(v.val)
};

enum class RetConv : uint8_t {
    Direct,        // {ret_ty, call}
    BoolCmpNeZero, // {Bool, ICmpNE(call, 0)}（game2d 部分 bool 分支）
    VoidNothing    // 调完返回 {Void, nullptr}
};

enum class DefKind : uint8_t { None, Int, Float, Str, NullPtr, Custom };
enum class CgMode : uint8_t { Custom, Generic, Unsupported };

struct ParamSpec {
    Ty abi;            // runtime C ABI 参数类型
    Conv conv;         // 实参转换方式
    DefKind def_kind;  // None=必填；其余=省略时默认值
    long long def_i;
    double def_f;
    const char* def_s;
};

struct FnDecl {
    const char* module;       // "base64"
    const char* name;         // "encode"
    const char* interp_entry; // 解释器绑定入口 id，如 "base64.encode"
    const char* rt_symbol;    // runtime C 符号，如 "vor_base64_encode"；无则 nullptr
    Ty ret_ty;                // LVal 逻辑返回类型（如 Bool）
    Ty abi_ret;               // runtime C ABI 返回类型（如 Bool 常用 Int）
    RetConv ret_conv;
    uint8_t interp_min, interp_max; // 解释器 arity（0xFF=variadic；来自现有 add()）
    uint8_t cg_min, cg_max;         // vtcc 当前支持 arity（可与 interp 不同）
    uint8_t nparams;                // params 有效长度（上限 kMaxParams=10）
    ParamSpec params[10];
    CgMode cg_mode;
    uint16_t flags;           // Variadic / InterpOnly / VtccOnly / EditorOnly / Alias / Overload / NoKwargs
    const char* doc_key;      // 文档校验键，建议 "module.name"
    const char* summary;      // 一句话摘要（中文；后续可扩 summary_en）
};

}  // namespace vortex::stdlib
```

字段说明（对应需求）：
- **模块 / 函数名**：`module`、`name`；`doc_key` 固定为 `module.name` 便于文档匹配。
- **参数与返回类型**：`params[].abi` + `ret_ty`/`abi_ret` 分离逻辑类型与 ABI 类型（例如 `bool` 逻辑类型对 runtime 的 `Int`）；`interp_min/max` 与 `cg_min/max` 分离，如实记录 `os.path_join` 等差异。
- **runtime 符号**：`rt_symbol` 为 C 符号名（`vor_*`），可直接校验是否存在于 `runtime/runtime.h` 或 `runtime/r3d_g2d.h`。
- **解释器绑定入口**：`interp_entry` 是稳定字符串 id（如 `"base64.encode"`，与 `doc_key` 同值即可），由模块 `.cpp` 的 `StdModuleBuilder` 用同名 key 绑定实现；CI 校验每条解释器行都有对应绑定、且无多余绑定。
- **文档摘要**：`summary` 一行中文摘要，供文档生成/校验；`doc_key` 用于与 `USAGE.md`/`USAGE_zh.md` 名称对齐。

`stdlib_decl.h` 末尾汇总：

```cpp
struct ModuleDecls { const char* module; const FnDecl* rows; size_t count; };
inline constexpr ModuleDecls kModules[] = {
    {"base64", kBase64Decls, std::size(kBase64Decls)}, ...
};
inline const FnDecl* find_decl(const char* module, const char* name);
inline bool find_generic(const char* module, const char* name,
                         size_t argc, /*静态实参类型*/ const std::vector<Ty>& arg_tys,
                         const FnDecl*& out);
```

查找复杂度：约 321 行线性扫描或按模块分组扫描即可（每个调用点编译期一次），不引入运行时开销。

### 2.4 类型 / 转换映射（与现有实现逐项对齐）

| 表字段 | 对应现有实现 | 说明 |
|---|---|---|
| `Ty` | `CodeGen.cpp:465-513` `llvm_type(VType)` | `Int/UInt/Char/Unichar→i64`、`Float→double`、`Bool→i1`、`Str/Bin/Json/List/StrList/Dict/Set/Pair/Tuple/Object/Handle/Optional→ptr`、`Void→void` |
| `Conv::Direct` | 现有分支直接传 `LVal.val`（句柄/容器/Str 指针） | 用于 `sql`/`thread`/`game2d`/`render3d` 句柄与容器参数 |
| `Conv::ToInt` | `Gen::to_i64`（`:7997`） | 含 Bool/Char 零扩、Float bitcast 等既有语义，原样复用 |
| `Conv::ToFloat` | `gen_call` 局部 `to_fp`（`:2944`） | Int→`SIToFP`，Float 直通 |
| `Conv::ToStr` | `gen_call` 局部 `val_to_str`（`:3491`） | Str/Json 直通；Int/Float/Bool 转字符串；其余空串（既有行为） |
| `Conv::ToCStr` | `game2d` 的 `as_cstr`（`vor_str_cstr`） | 仅 `set_window`/`set_title` 等需要 |
| `RetConv::Direct` | 现有 `return {VType::X, call}` | 逻辑类型与 ABI 类型可不同（如 Bool 对 Int） |
| `RetConv::BoolCmpNeZero` | 现有 `return {VType::Bool, ICmpNE(call, 0)}` | 仅保留给实际这样写的分支（如部分 game2d 分支） |
| `RetConv::VoidNothing` | 现有 `return nothing()` | 先发射 call，再返回 `{Void, nullptr}` |

不引入任何新的隐式转换规则；通用发射器只调用与现有分支完全相同的转换函数/等价成员函数（为避免改动旧分支，可在 `CodeGen.cpp` 内新增私有成员 `to_fp_val/val_to_str_val/nothing` 复制原逻辑，旧分支保持不动）。

### 2.5 同名重载与可选参数

1. **同名多行**：同一 `(module, name)` 允许多条 `FnDecl`，表示重载/别名/不同 arity。
   - 先按 `cg_min <= argc <= cg_max` 过滤；若仍多行，再按静态 `LVal.type` 与 `params[].abi` 匹配（精确匹配优先于 `Any`，`Int`/`Float` 规则与现有分支一致）。
   - 例：`math.log` 两行（1 参 `vor_log`、2 参 `vor_logbase`）；`math.abs/min/max` 各自 Int 行与 Float 行（选 `vor_iabs`/`vor_fabs`、`vor_imin`/`vor_fmin` 等）；`text.ljust/rjust`、`pad_left/right`、`hash.*`、`os.basename/dirname/extname` 仍各占一行，只共享实现模式。
   - 别名（如 `text.strip`→`vor_str_trim`、`text.startswith`→`vor_str_starts_with`）各自成行，不设隐式 alias 跳转，避免查表歧义；`flags |= Alias` 仅作标记。
2. **可选参数**：
   - 行内用 `interp_min/max`、`cg_min/max` 描述允许 arity；`params[i].def_kind` 描述省略时的常量默认值（`Int/Float/Str/NullPtr`）。
   - 通用发射器按 `c->args` 从左到右**只对已提供的实参求值一次**，未提供的尾部参数用常量默认值补齐；这与现有分支（如 `random.randrange` step=1、`text.slice` end=-1、`csv` sep=空指针、`text.pad_*` 默认 `' '`、`sys.exit` 默认 0、`thread.channel` 默认 0）一致。
   - 默认值依赖其他参数或需运行时计算的行标为 `CgMode::Custom`，保留原分支：`random.triangular` 的 mode 中点、`render3d.new_material` 的参数计数、`game2d` 的 getter/setter 双态与 `vec3opt`、`time.gmtime` 0 参取当前时间、`json.stringify` 静态分派等。
3. **arity 校验**：
   - `interp_min/max` 来自现有 `add(...)`，解释器表驱动后错误文案逐字不变（见 2.7）。
   - `cg_min/max` 如实记录 vtcc 现状（如 `os.path_join` 为 2/2，与解释器 2..10 不同）；通用发射器对 `Generic` 行做 `cg_min/max` 校验，错误使用与解释器同风格的 `module.name expects min~max args, got N`（编译期 `std::runtime_error`，由阶段 1 诊断层补 `file:line:col`）。对原本就无校验、且不想改变非法调用行为的分支，可先保持 `Custom`，迁移时再统一。
4. **kwargs**：现有模块分支不读取 `CallExpr::kwargs`，只处理 `args`；通用发射器保持一致（仅使用 `args`），不新增命名参数语义。

### 2.6 vtcc 查表替换与行为不变保证

- **落点**：在 `Gen::gen_call` 中 `fname` 组装完成后（`:2551` 之后、`dict.fromkeys` 分支 `:2553` 之前）插入一次模块查表：
  ```cpp
  if (c->callee->kind == ExprKind::MemberAccess && fname.find('.') != std::string::npos) {
      if (const stdlib::FnDecl* d = /* 匹配 Generic 行 */ nullptr) {
          return gen_stdlib_generic(d, c);   // 新成员函数，定义仍在 CodeGen.cpp
      }
  }
  // 未命中则原样落入现有 if (fname == "...") 链
  ```
- **只匹配 `CgMode::Generic`**：`Custom`/`Unsupported` 行一律跳过，继续由现有手写分支处理。这样每个批次可以只把本模块部分/全部行从 `Custom` 翻成 `Generic`，其余分支原封不动。
- **通用发射器流程**（`Gen::gen_stdlib_generic`，仍在 `CodeGen.cpp`）：
  1. 按 `c->args` 从左到右求值，得到 `std::vector<LVal>`（保证副作用与现有分支一致、每个实参只求值一次）；
  2. 若同名多行，按 arity → 静态 `LVal.type` 选行；无法唯一匹配则返回 `false` 回落到旧链（不改变旧行为）；
  3. 校验 arity；
  4. 逐参转换：`Direct` 取 `LVal.val`，`ToInt/ToFloat/ToStr/ToCStr` 调用与旧分支相同的转换逻辑；缺省尾部参数填 `ParamSpec` 常量；
  5. `decl_vor(d->rt_symbol, d->abi_ret, abi_param_types)` 声明/复用 runtime 函数（`declare_runtime` 已按名缓存），`CreateCall`；
  6. 按 `RetConv` 构造并返回 `LVal`（`Direct`/`BoolCmpNeZero`/`VoidNothing`）；需要 `elem_params`/`elem_arg_types` 等附加元数据的行在迁移时逐条核对，无法由表表达则保持 `Custom`。
- **行为不变要点**：
  - 异常：runtime 函数抛错走现有 `vor_throw_typed`→`vor_ex_longjmp`，通用发射器不包裹 try/catch、不改 ABI；编译期错误仍按 `gen_call` 现有方式抛 `std::runtime_error`；未知模块调用仍落到 `:7136-7145` 的既有报错。
  - 返回值：逻辑类型与 ABI 类型分离（Bool/Int、Json/Str、Optional/ptr、Handle/ptr），`ret_conv` 精确复刻旧分支；不新增引用计数操作。
  - 句柄：`Ty::Handle` 映射为指针 + `Conv::Direct`，避免误用 `ToStr` 把句柄转成字符串。
  - 求值顺序：先按位置求值再按类型选重载，与 `math.abs/min/max` 等旧分支一致；依赖条件求值/跳过参数的分支（如 `thread.run` 只看 `IdentifierExpr` 不 `gen_expr`）保持 `Custom`。
  - 同名重载匹配失败/类型未知时回退旧链，确保不改变旧程序行为。

### 2.7 解释器侧表驱动注册（不改 `std_modules` 对外行为）

`include/stdlib_register.h` 提供：

```cpp
using InterpFn = std::function<ValuePtr(const ValueVec&, Environment&)>;

class StdModuleBuilder {
public:
    StdModuleBuilder(const char* module,
                     std::unordered_map<std::string, ValuePtr>& std_modules);
    // 1 参/2 参两种 lambda 均支持；按 interp_entry 绑定实现
    void impl(const char* interp_entry, InterpFn fn);
    void finish();  // 遍历 module_decls(module) 生成 FunctionValue 并写入 module_rep
};
```

`finish()` 对每条非 `EditorOnly`/`VtccOnly` 行：
- `interp_entry` 查实现；缺实现/多余实现直接抛错（测试期即暴露，避免静默漏注册）；
- 构造 `FunctionValue`：`fv->name = d.name`、`fv->is_builtin = true`、`fv->builtin_fn = [d, fn](args, env){ 校验 arity; return fn(args, env); }`，再包成 `ValueType::Function` 写入 `module_rep[d.name]`；
- arity 错误文案严格保持现有格式：
  `mname + "." + name + " expects " + std::to_string(min) + "~" + std::to_string(max) + " args, got " + std::to_string(args.size())`
  其中 variadic 的 `max` 必须还原成 `(size_t)-1` 再 `to_string`（得到与现在完全相同的 `18446744073709551615`）；
- `std_modules[d.module] = mod` 仍在模块注册函数末尾执行一次，key 不变（注意 `str_module.cpp` 的 key 是 `"text"`）；
- 模块常量（`math.pi` 等、`game2d.running/backend` 等）继续在 builder 外手写注册，`finish()` 只写函数项、不清空 `module_rep`；
- 循环注册的 `text.isalpha/isdigit/isalnum/isspace/isupper/islower` 改为 6 条显式 `impl`（行为不变）；
- `game2d` 的 `Environment&` 实现在 builder 中以 2 参 `InterpFn` 绑定，其余模块 1 参 lambda 由重载包装为忽略 `env`；
- `gui`（`editor/MainWindow.cpp:306`）不在 `register_extension_modules` 内，本阶段表行标 `EditorOnly`，可保持原注册不动或后续单独迁移。

迁移示例（`base64`）：

```cpp
// before: mk_fn + add 样板（base64_module.cpp:82-108）
// after:
StdModuleBuilder b("base64", std_modules);
b.impl("base64.encode", [](const ValueVec& a, Environment&) {
    return Value::make_str(b64_encode(a[0]->to_string()));
});
b.impl("base64.decode", [](const ValueVec& a, Environment&) {
    return Value::make_str(b64_decode(a[0]->to_string()));
});
b.finish();
```

行为等价验收：现有解释器 `.expected` 与 golden 全量通过；额外用临时测试核对 `std_modules` 的模块 key 集合、每个模块函数名集合与 arity 错误文案逐字一致（可放进测试脚本/一次性核对，不入业务代码）。

### 2.8 异常 / 返回值转换落点汇总

| 场景 | 落点 |
|---|---|
| runtime 抛错/类型化异常 | 不变：`runtime/runtime.cpp` 的 `vor_throw_typed`→`vor_ex_longjmp`；通用发射器只发普通 call，异常由生成的 try/catch 帧捕获 |
| 编译期参数个数/未知模块 | 通用发射器内 arity 校验抛 `std::runtime_error`；未知 `module.fn` 仍由 `gen_call:7136-7145` 报错 |
| 参数转换 | `Conv` 字段决定，逐项复用 `to_i64`/`to_fp`/`val_to_str`/`as_cstr` 语义 |
| 返回值 | `ret_ty`（LVal 类型）+ `abi_ret`（`decl_vor` 类型）+ `ret_conv`（Direct/BoolCmpNeZero/VoidNothing）三件套精确复刻旧分支 |
| 句柄/容器 | `Ty::Handle`/容器用 `Conv::Direct` 传指针槽，不做字符串化 |
| 所有权/引用计数 | 不变：不插入额外 retain/release，runtime 返回值生命周期规则沿用现状 |

---

## 3. 分批计划（每批独立可回滚）

### 3.0 基础设施（不改行为）

| 项 | 内容 |
|---|---|
| 涉及文件 | 新增 `include/stdlib_decl.h`、`include/stdlib_register.h`、`include/stdlib_decl/*.inc`（22 个占位）；`.github/scripts/check_stdlib_docs.py`（warn-only）；`src/codegen/CodeGen.cpp` 仅新增通用发射成员函数与查表入口（所有行仍为 `Custom`，不删任何旧分支） |
| 验收 | 构建通过；全量三方 golden 120/120；声明表为空/全 Custom 时行为零变化；脚本可运行（只报告） |
| 回归命令 | 见 3.3 通用命令 |

### 3.1 模块批次表（建议顺序：先小后大、先易后难）

| 批次 | 模块 | 解释器函数 | vtcc 名称/命中 | 预计 Custom 行 | 批次说明 |
|---|---|---:|---:|---:|---|
| 3.1 | base64 | 2 | 2 / 2 | 0 | 试点：验证表驱动注册 + 通用发射 + 回滚路径 |
| 3.2 | html | 3 | 3 / 3 | 0 | 纯泛型 |
| 3.3 | xml | 3 | 3 / 3 | 0 | 纯泛型 |
| 3.4 | hash | 3 | 3 / 5 | 0 | 合并分支→3 行 |
| 3.5 | datetime | 6 | 6 / 6 | 0 | 纯泛型 |
| 3.6 | zip | 5 | 5 / 5 | 0 | `Void`/`StrList` 返回 |
| 3.7 | sys | 6 | 6 / 6 | 0 | `exit` 可选参、跨模块符号 `vor_os_platform` |
| 3.8 | sql | 6 | 6 / 6 | 0 | 句柄 `Handle+Direct`、`StrListList` 返回 |
| 3.9 | net | 4 | 4 / 4 | 0 | 纯泛型 |
| 3.10 | file | 13 | 13 / 14 | 0 | `write/append` 合并、bool/strlist 返回 |
| 3.11 | regex | 9 | 9 / 15 | 0 | 多组合并、`bool` 由 Int 返回 |
| 3.12 | csv | 6 | 6 / 6 | 1 | `to_line` 变参保留 Custom；5 个可选 sep |
| 3.13 | os | 17 | 17 / 19 | 1 | `path_join` arity 差异保留 Custom 或标 `cg 2/2`；其余泛型 |
| 3.14 | log | 10 | 10 / 10 | 5 | 5 个变参 emit 保留 Custom（含清理不可达重复块）；5 个普通函数泛型 |
| 3.15 | time | 10 | 9 / 10 | 2 | `gmtime/localtime` 默认 now+符号选择；`strptime` 标 `InterpOnly` |
| 3.16 | random | 16 | 16 / 16 | 3 | `triangular` 中点等默认保留 Custom；其余泛型 |
| 3.17 | json | 13 | 13 / 13 | 2 | `get` 类型选符号、`stringify` 静态分派保留 Custom；其余泛型 |
| 3.18 | thread | 26 | 27 / 27 | 3 | `run`/`pool_submit` 函数指针、`try_recv` Optional 保留 Custom；`channel_len` 标 `VtccOnly` |
| 3.19 | math | 52 | 50 / 55 | 4 | `abs/min/max` 类型重载、`log/round/isclose` 可选参；`pow/sqrt` 标内置表（`Unsupported` 或单独标注） |
| 3.20 | text | 43 | 43 / 45 | 8 | `format/join` 变参、pad 默认 `' '`、可选参分支；其余泛型 |
| 3.21 | render3d | 28 | 28 / 33 | 12 | 可选参/`vec3opt`/双态分支保留 Custom；其余泛型 |
| 3.22 | game2d | 40 | 34 / 38 | 13 | getter/setter 双态、`vec3opt`、仅解释器函数；风险最高放最后 |
| 3.23 | 收尾 | — | — | — | 文档补齐（`USAGE.md`/`USAGE_zh.md`）、CI 校验切为阻断、清理遗留标注 |

> 说明：`Custom 行` 为按现状预估的需保留手写分支数量，实际在批次内逐函数确认；「泛型行」也不要求一次翻完，可同一批次先翻简单行、复杂行留 Custom（模块内仍可独立回滚到本批提交）。

### 3.2 每批改动面与回滚方式

每批只触及：
1. `include/stdlib_decl/<module>.inc`（本模块行，Custom→Generic）；
2. `src/<module>_module.cpp`（`mk_fn/add` 样板 → `StdModuleBuilder`，函数实现不变）；
3. `src/codegen/CodeGen.cpp`（删除该模块已迁移的 `fname ==` 分支段；新增内容在 3.0 已完成）；
4. `USAGE.md` / `USAGE_zh.md`（同步该模块函数清单；可放同批或紧邻文档提交）；
5. 可选 `tests/test_<module>*.vt` 补缺口。

回滚：
- 每批一个独立提交（或分支 `stage3/<module>` 合并为单提交），因 3.0 已预置全部 `.inc` 占位且中心文件不再改动，`git revert <batch-commit>` 可无冲突恢复旧分支与旧注册；
- 批次间无相互依赖（除 3.0 基础设施）；回滚任一批不影响其它已迁移模块；
- 若某批验收失败，直接 revert 该批，不改动其它模块代码。

### 3.3 每批验收命令（本地/CI 通用）

```bash
# 配置（Linux 示例：LLVM 19 + 静态 sqlite；Windows/macOS 按 CI 配置）
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DVORTEX_USE_CPM=OFF -DVORTEX_WITH_LLVM=ON -DVORTEX_USE_LLD=OFF \
  -DVORTEX_BUILD_EDITOR=OFF \
  -DLLVM_DIR=/usr/lib/llvm-19/lib/cmake/llvm \
  -DVORTEX_SQLITE_LIB=/usr/lib/x86_64-linux-gnu/libsqlite3.a \
  -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++
cmake --build build -j$(nproc)
mkdir -p bin && cp -f build/bin/* bin/ && chmod +x bin/*

# 解释器侧回归
pwsh -NoProfile -File tests/runtest.ps1 -InterpOnly -a -j 4 -t 90

# 三方 golden（interp / vtcc / vtcc --debug）
pwsh -NoProfile -File tests/runtest.ps1 -a -j 4 -t 90 -Retries 2

# 模块定向验证（以 base64 为例）
./build/bin/vortex run tests/test_base64.vt
./build/bin/vtcc build tests/test_base64.vt -o /tmp/t_b64 && /tmp/t_b64
```

验收标准：全量三方 golden 通过（当前基线 120/120，新增用例后按新总数）；解释器 `.expected` 全过；`check_stdlib_docs.py` 无新增告警；本模块函数无遗漏/重复键。

---

## 4. 文档一致性校验

- 脚本：`.github/scripts/check_stdlib_docs.py`（与现有 CI 脚本同目录，由 CI 调用）。
- 校验内容：
  1. **声明表自洽**：`(module,name,arity,静态类型)` 无重复键；`Generic` 行必须有 `rt_symbol` 且符号存在于 `runtime/runtime.h` 或 `runtime/r3d_g2d.h`；解释器行必须有 `interp_entry`。
  2. **覆盖率**：解释器侧每个注册函数（含循环注册的 `text.is*`）都有对应行；vtcc 侧每个 `module.fn` 分支都有对应行（迁移期允许白名单临时豁免，3.23 清零）。
  3. **文档一致**：`USAGE.md` 与 `USAGE_zh.md` 第 4 章各模块的函数名集合与声明表一致（别名按显式名称列出）；漂移即失败。
- 放置时机建议：
  - **3.0 先接入 warn-only**：只报告、不阻断，作为迁移看板（能实时看到哪些模块已对齐/仍有缺口）；
  - **每批同步更新文档**：该批触及的模块在 `USAGE.md`/`USAGE_zh.md` 补齐函数名与摘要（`summary` 可作为生成附录的来源）；
  - **3.23 阶段末切为阻断**：此时 321 个函数与两份文档已全部对齐，CI 强制失败；不把阻断提前到阶段 3 开头，避免早期批次因文档未补齐而长期红灯，也避免把文档补齐拖到最后一次性返工。
- 现有文档缺口（在 3.23 批次补齐）：`log` 空节、`text` 未逐项列出、`game2d`/`render3d` 遗漏 `image_w/image_h/running` 等、`math` 表格缺项、`net` 去掉「仅 Windows」表述并同步 POSIX 说明。

---

## 5. 风险与回滚策略

| 风险 | 说明 | 缓解 |
|---|---|---|
| 返回值/类型漂移 | Bool 逻辑类型 vs runtime `Int`、`Pair`/`StrList` 元数据、`Optional` 等 | 表分离 `ret_ty`/`abi_ret`/`ret_conv`；无法表达的行保持 Custom；每批三方 golden |
| 参数转换漂移 | `ToStr`/`ToInt`/`ToFloat` 对非预期类型有既有宽松行为（如 `val_to_str` 非标量返回空串） | 复用现有转换实现而非“改进”；逐模块对比 IR/输出 |
| 句柄误转换 | 句柄占 `Str` 指针槽，若用 `ToStr` 会出错 | `Ty::Handle` + `Conv::Direct`，表校验禁止 Handle 配 `ToStr` |
| 求值顺序/条件求值 | 先求值后选重载与条件跳过参数的分支 | 通用发射器固定从左到右单次求值；特殊分支留 Custom |
| arity 差异 | `os.path_join` 2..10 vs 2；旧分支多数无 arity 校验 | `interp_min/max` 与 `cg_min/max` 分离；未确认行保持 Custom；新校验只用于明确迁移的行并补错误用例 |
| 大模块冲突 | `math`/`text`/`game2d`/`render3d` 分支多 | 每模块单独提交；3.0 预置占位；必要时按「简单行先迁、复杂行留 Custom」拆两次提交 |
| 文档滞后 | 321 个函数双语对齐工作量大 | 3.0 起 warn-only 看板；每批随改；3.23 阻断 |

---

## 6. 关键位置索引

| 结论 | 位置 |
|---|---|
| `gen_call` 入口 / `fname` 组装 | `src/codegen/CodeGen.cpp:2508`、`:2541-2551` |
| 模块转发链起止 | `src/codegen/CodeGen.cpp:2553-5485` |
| 未知模块报错 | `src/codegen/CodeGen.cpp:7136-7145` |
| `math.pow/sqrt` 内置表 | `src/codegen/CodeGen.cpp:213-214` |
| 转换/声明辅助 | `to_fp` `:2944`、`val_to_str` `:3491`、`to_i64` `:7997`、`decl_vor` `:613`、`llvm_type` `:465-513` |
| log 双实现 | `src/codegen/CodeGen.cpp:3536-3550`、`:4553-4597` |
| 解释器 `mk_fn` | `src/interpreter.cpp:808-831` |
| math/time/random 注册段 | `src/interpreter.cpp:836-1106`、`:1109-1227`、`:1230-1359` |
| 扩展模块注册入口 | `src/vortex_modules.cpp:29-51`（无 gui） |
| gui 编辑器注入 | `editor/MainWindow.cpp:306` |
| 运行时模块符号分节 | `runtime/runtime.h:411-735`；`runtime/r3d_g2d.h` |
| 文档标准库章节 | `USAGE.md:624-974`、`USAGE_zh.md` 对应章节 |
| golden 命令/CI | `tests/runtest.ps1`；`.github/workflows/ci.yml:492-505` |
