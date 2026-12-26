# operator 任意拼写 & `$` 编译期指令：改动说明与影响范围

本文件记录 V1.0（S0–S6）在 Vortex 仓库中的实现结果、语义取舍、测试与验证方式。
设计依据：`/home/trae/handoff/vortex-operator-directives/` 下的 01–04 章。

## 1. 交付范围

| 段 | 内容 | 状态 |
| --- | --- | --- |
| S0 | 共享运算符元信息、双后端类型折叠、生成函数名唯一化、重复声明/未知类型诊断 | 完成 |
| S1 | 任意符号拼写（最长吞噬 + 声明集修补） | 完成 |
| S2 | 字母拼写（反引号 `` `delta` ``） | 完成 |
| S3 | `bind(p[, assoc])` 解析优先级与结合性 | 完成 |
| S4 | 声明校验与诊断（禁止集合、bind 冲突、重复声明、关键字拼写） | 完成 |
| S5 | `$` 指令框架（行首识别、未知指令报错、与 `$` 运算符共存） | 完成 |
| S6 | `$define/$undef/$if/$elif/$else/$endif/$error/$warning` | 完成 |

未包含（按方案属于 V1.1/V2）：`$use_op`、复合赋值触发运算符重载、`$include/$pragma once`、函数式宏、跨文件自定义运算符优先级声明、错误用例运行器 `run_err.py`。

## 2. 设计决策落地

- **D1 字母拼写使用反引号**：`` a `plus` b ``、`` `neg` x ``、`` x `incr` ``。反引号只包裹非关键字标识符，不占用普通标识符空间（`int plus = 100;` 与 `` `plus` `` 可共存）。
- **D2 类型别名折叠**：`int/long/short/uint/ulong/ushort → int`，`float/double → float`（另沿用既有 `str/unistr → str`）。解释器与 vtcc 都调用同一份 `canon_op_type_name()`；`print(type(uint(1)))` 仍输出 `uint`，折叠只作用于重载键。
- **D3 同签名重复声明是编译错误**：解析期统一判定（解释器与 vtcc 共用 Parser 路径），错误信息包含首次声明位置。**发布说明需注明：现存代码中同 `(拼写, form, 左类型, 右类型)` 的重复声明会开始构建失败。**

## 3. 主要改动

### 3.1 新增共享头/源

- `include/op_table.h`
  - `builtin_op_info()`：内置拼写 → 优先级/结合性/是否可二元/是否可重载。
  - `canon_op_type_name()`：重载键类型规范化（D2）。
  - `is_forbidden_op_spelling()`：`&& || =`/复合赋值/`~ @ ? : => . []`/`and or not` 的禁止集合及原因（D4）。
  - `is_reserved_word()`：关键字不可作字母拼写/宏名。
- `include/op_scan.h` + `src/op_scan.cpp`
  - `scan_operator_decls(tokens)`：容错扫描顶层 `operator` 声明（拼写、form、bind），供词法期修补与解析期共用。

### 3.2 `src/lexer.cpp` / `include/lexer.h`

- 新增 `TokenType::WordOp`；反引号词法（未闭合报 `unterminated word operator`）。
- 符号字符集扩展为 `+ - * / % & | ^ < > = ! ? ~ @ $`；符号串按“最大吞噬”成一个 token。
- 新增**修补阶段**：已声明拼写保留；同字符重复 ≥2（历史行为）保留；其余按内置拼写贪心最长切分。由此 `a=-1`、`a<<-1`、`a==-1`、`x=>y` 的解析不变。
- 新增行首指令层：逻辑行首（前导仅空白）`$` + 字母/下划线 ⇒ 指令行，不产 token；其余 `$` 仍按运算符处理（`print($100)`、`$` 前缀/中缀、`$$` 不变）。
- `$define` 宏表按 Lexer 实例隔离（每个文件/模块独立）；展开上限 64、直接自引用不展开、循环引用报错；展开 token 使用使用点位置。
- 条件编译只认 `defined(NAME)`、`!defined(NAME)`、`NAME == TOKEN`；未激活分支不产 token 且其中的 `$define/$undef` 不生效；嵌套必须闭合。
- 预处理诊断走 Lexer 错误通道，统一 `[Preprocess] line:col: error: ...`；`$warning` 输出到 stderr 且不改变退出码。

### 3.3 `src/parser.cpp` / `include/parser.h`

- `operator` 声明支持 `bind(p[, left|right|none])`，并记录每种拼写的 form 与优先级。
- 表达式解析改为**表驱动优先级爬升** `parse_binary(min_prec)`；内置优先级固定：
  `**`(3,右) → `* / // %`(4) → `+ -`(5) → `<< >>`(6) → 关系(7) → 相等(8) → `&`(9) → `^`(10) → `|`(11) → `&&`(12) → `||`(13)；自定义二元运算符未写 `bind` 时默认 5（与 `+ -` 同级左结合），保证既有程序解析结果零变化。
- 前缀/后缀判定优先使用声明表：仅声明后缀则按后缀、仅声明中缀则按中缀、两者都声明才退回“后面能否开始操作数”的启发式。
- 声明校验：E3 禁止拼写、E4 bind 冲突（带两处位置）、E5 内置拼写禁止 bind、E6 前缀/后缀禁止 bind、E7 重复签名、E10 关键字作字母拼写；语法错误均带 `[line:col]`。
- 后缀作用于字面量（如 `` 5 `incr` ``）在解析期报 `requires a variable operand`，保证两侧退出码非 0。

### 3.4 `src/interpreter.cpp`

- `canon_op_type` 改为调用共享 `canon_op_type_name()`。
- `exec_operator_decl` 增加同键重复登记保护（与解析期错误一致）。
- 后缀运算符对非变量操作数给出 `requires a variable operand`。
- 分发逻辑、模块导入、`&&/||` 短路路径保持原样。

### 3.5 `src/codegen/CodeGen.cpp`

- `canon_type_name` 改为共享实现。
- `op_fn_name` 唯一化：内置拼写保留可读助记名，其余拼写按 UTF-8 字节编码（如 `%%` → `_25_25`），消除 `unk` 兜底导致的函数名冲突（D1）。
- `collect_operators` 对重复签名报错（与解释器同语义）。
- `gen_operator_fn` 校验操作数/返回类型名必须是已声明类型；拼错类型名不再是静默退化为 `int`（D4），错误由生成阶段统一加 `[codegen]` 前缀。
- 后缀运算符非变量操作数的错误文案与解释器对齐。

### 3.6 测试与构建

- `tests/runtest.ps1` 白名单新增：
  `test_op_sym`、`test_op_word`、`test_op_prec`、`test_op_foundation_cc`、
  `test_directive_define`、`test_directive_if`、`test_directive_module_cc`、`test_op_module_cc`。
- 新增正向基准：
  - `tests/test_op_sym.vt` + `.expected`（任意符号）
  - `tests/test_op_word.vt` + `.expected`（字母拼写）
  - `tests/test_op_prec.vt` + `.expected`（bind）
  - `tests/test_directive_define.vt` + `.expected`（宏）
  - `tests/test_directive_if.vt` + `.expected`（条件编译）
  - `tests/test_directive_module_cc.vt` + `.expected` + 模块 `test_directive_mod.vt`（宏表隔离）
  - `tests/test_op_module_cc.vt` + `.expected` + 模块 `test_op_mod.vt`（模块 operator 双后端）
  - `tests/test_op_foundation_cc.vt`（golden，无 `.expected`）：`%%`/`$$` 同签名不互串、`long`/`double` 生效、`uint` 命中 `operator int`、`type(uint(1))` 仍为 `uint`
- 新增编译期错误用例 `tests/errorts/*.vtcase` + `.err`（16 条），覆盖重复声明、别名重复、bind 越界/冲突/非结合、禁止拼写、关键字拼写、未声明符号/字母、后缀非左值、未知指令、未闭合 `$if`、宏重定义/环、`$error`。

## 4. 兼容性与已知边界

- 未写 `bind` 的自定义二元运算符解析优先级仍为 5，既有 100 个基线用例的解释器输出与改动前逐字节一致。
- `$` 的行首规则：行首 `$` 后紧跟字母/下划线会被当指令；`` $x `` 写在语句开头会被当作未知指令 `$x`。其余位置（`print($100)`、`a $ b`、`$$`、`int operator(5) $ int a`）行为不变。
- 跨文件使用模块导出的自定义运算符时，解析优先级按默认 5；精确控制留给 V1.1 的 `$use_op`。
- 复合赋值 `a op= b` 仍不触发运算符重载（S8/V1.1）。
- `$warning` 在词法/编译阶段直接写 stderr，因此 golden 用例的 stdout 不受影响，但 stderr 不参与 `vtcc` 生成程序的运行期比对。
- 未改动 `runtime/`、`compile_commands.json`、`.vortex-deps`、`packaging/`，无 ABI 变更。

## 5. 本地构建与验证结果

构建环境（本沙箱临时安装，位于 `/home/trae/toolchain`）：GCC 16.2、CMake 4.5、Ninja、LLVM 23.1、zlib/liblzma/sqlite3。

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DVORTEX_WITH_LLVM=ON -DLLVM_DIR=$CONDA_PREFIX/lib/cmake/llvm \
  -DVORTEX_USE_CPM=OFF -DVORTEX_USE_LLD=OFF -DVORTEX_BUILD_EDITOR=OFF
cmake --build build -j 5
```

- `VORTEX_WITH_LLVM=OFF` 的 `build-no-llvm` 单独配置并成功构建解释器。
- 解释器基线：107 个「有 `.expected` 或白名单」用例全部通过（107/107），其中既有 100 个用例与改动前 HEAD 构建的输出逐字节一致。
- 双后端：8 个新增 golden 用例在 `vortex`、`vtcc`、`vtcc --debug` 三方输出一致（8/8）。
- 语言回归：43 个语言类用例做 vtcc 差分，39 个一致；`test_raise/test_assert/test_bounds_errors_cc/test_mathpow` 的不一致在改动前基线构建中完全相同（try/raise 生成程序在 Linux 上段错误、math.ipow 错误消息差异），非本次引入。
- 编译期错误：16 个 `.vtcase` 在 `vortex` 与 `vtcc` 下均退出码非 0，stderr 命中全部期望片段且行号一致（16/16）。
