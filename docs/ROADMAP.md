# Vortex 发展路径与功能建议（Roadmap）

> 定位：架构规划师的取舍建议，不涉及具体实现代码。
> 依据：对 `src/`、`editor/`、`vmake/`、`vtpm/`、`vscode-vortex/`、`tests/`、CI 配置的静态盘点（2026-12-31）。
> 注意：`docs/` 当前被 `.gitignore` 忽略，本文件如需入库，见「阶段 0」。

---

## 1. 结论摘要

1. Vortex 的**语言特性广度已经足够**（24 个标准库模块、双后端、工具链齐全），当前瓶颈不在「还能加什么语法」，而在**可调试性、跨平台完整度、每个新功能的边际成本**。
2. 建议按 **质量 → 结构 → 体验 → 生态** 的顺序推进，而不是继续堆特性或标准库模块。
3. 先做四件事（按序）：
   - **阶段 0**：测试/CI/文档基线治理（成本 S，风险低，无依赖）
   - **阶段 1**：统一错误与调用栈模型（成本 M，双端一致，解锁后续一切）
   - **阶段 2**：跨平台对齐（`net` / `extdef` / `vtpm` 去 Windows 绑定，成本 M）
   - **阶段 3**：标准库「单一声明表」收敛（替换 vtcc 侧 353 处手写转发，成本 L 但分批）
4. **明确延后**：LSP/格式化（阶段 4，依赖阶段 1+3）、生态扩展（阶段 5，仅做 lockfile 最小闭环）、更多语言特性（generators/async/泛型/多继承）。
5. 最大风险始终是**双端语义漂移**；任何阶段都必须以「解释器 + vtcc + `--debug`」三方 golden 回归为准。

---

## 2. 现状盘点（已验证）

### 2.1 代码规模

| 模块 | 位置 | 规模 |
|---|---|---|
| 词法/语法/值模型 | `src/lexer.cpp` `src/parser.cpp` `src/value.cpp` `include/ast.h` | 0.8k / 1.3k / 1.2k |
| 解释器 | `src/interpreter.cpp` | 3.8k LOC |
| 原生编译器 | `src/codegen/CodeGen.cpp`、`ModuleLoader.cpp` | 10.5k LOC（单文件） |
| 标准库模块 | `src/*_module.cpp`（20 个）+ `vortex_modules.cpp` | 每模块 100–870 LOC |
| 运行时 ABI | `runtime/runtime.cpp`、`r3d_rt.cpp`、`g2d_rt.cpp`、`extdecimal.cpp` | 独立静态库 |
| Qt 编辑器 | `editor/MainWindow.cpp`、`CodeEditor.cpp`、`SyntaxHighlighter.cpp` | 2.3k LOC |
| 构建/打包/插件 | `vmake/vmake.cpp`、`vtpm/vtpm.cpp`、`vscode-vortex/extension.js` | 单文件工具 |

### 2.2 已确认的能力（强项）

- **双端共享前端**：解释器与 vtcc 复用同一 lexer/parser/AST/value，语义分叉面被限制在后端求值层。
- **标准库模块化**：解释器侧每模块独立注册（`include/vortex_modules.h` 的 `register_*_module`），并可按 `VORTEX_WITH_GAME2D` / `VORTEX_WITH_RENDER3D` 编译期裁剪。
- **测试体系**：`tests/` 下 113 个 `.vt`；27 组 `.expected` 正确性用例 + golden（interp vs vtcc vs vtcc `--debug` 三方一致）；`tests/runtest.ps1` 支持并行、超时、重试、JUnit 输出；CI 三平台矩阵。
- **工具链闭环**：`vmake`（CMake 子集 → Ninja，`.vt` 是一等 target）、`vtpm`（pack/list/extract/init/add/install/config/publish）、编辑器（REPL、语法高亮、F5 + LLDB `run; bt`）、VS Code 扩展（高亮/片段/运行）。
- **语言特性**：`auto` 推导与解构、闭包按引用捕获、单继承类、顶层 `operator` 重载、`extfloat` 精确十进制、`@`/`~` 引用语义、`raise` + 类型化 `catch` + `finally`、`extdef`、`thread`（线程/互斥/原子/通道/线程池）、`match/case`、列表/字典推导式（两端均已实现：`src/interpreter.cpp:2382,3068,3085`；`src/codegen/CodeGen.cpp:1507,1612`）。

### 2.3 明显短板（按影响排序）

#### S1 —— 诊断/可调试性弱

- 解释器：顶层运行时错误有 `file:line:col` + 源码 caret（`src/interpreter.cpp:1404-1418`，`main.cpp` 输出），但**没有调用栈**；异常被 `catch` 后栈信息丢失。
- 解析错误格式不统一：parser 报 `[line:col] Expected ...`（`src/parser.cpp:24-29`），`main.cpp` 只打印 `[Parse] msg`，没有文件路径与 caret。
- vtcc：只有 `--debug` 才携带近似行号（README「Debug」节），默认 `-O2` 下运行期错误没有源码坐标。
- 后果：A 端用户体验差（200 行脚本出错只剩一行消息）；B 端 LSP 诊断、编辑器调试都建不起来。

#### S2 —— 跨平台半成品

- `net` 的 HTTP 仅 Windows WinHTTP 实现，非 Windows 直接抛 `net: HTTP not supported on this platform`（`include/net_core.h:212-221`）。
- `extdef`：解释器侧 `LoadLibraryA` / `GetProcAddress`（`src/interpreter.cpp:1924,1939`）；vtcc 侧依赖 MinGW `gendef` + `dlltool` 生成导入库（`src/codegen/CodeGen.cpp:10537-10571`）。
- `vtpm` 扫描 PE 导入时**硬编码** `D:/gcc/bin`，仅能用 `VORTEX_GCC_DIR` 覆盖（`vtpm/vtpm.cpp:157`）。
- CI 在 Unix 上以 `-InterpOnly` 退化为「只跑解释器」（`tests/runtest.ps1`、`.github/workflows/ci.yml`），即「双端一致 + 三平台」的承诺在非 Windows 上打折。

#### S3 —— 双端新增功能的边际成本高（结构性）

- 解释器侧是注册表驱动；vtcc 侧**没有等价机制**，是所有模块函数手写 `if (fname == "module.fn")` 转发链（起点 `src/codegen/CodeGen.cpp:4637`），共 **353 处**。
- 结果：新增/修改一个模块函数需要同步改「解释器模块文件 + CodeGen 转发分支 + runtime 符号 + USAGE 文档」四处，且没有编译期保障；这也是 `CodeGen.cpp` 膨胀到 10.5k 行的主因。

#### S4 —— 开发者工具链薄弱

- VS Code 扩展只有高亮/片段/运行/编译（`vscode-vortex/extension.js` 161 行），没有诊断、补全、跳转、格式化。
- 没有 formatter / linter / `vortex --check`。
- 编辑器有 REPL 与崩溃 backtrace，但没有断点、单步、变量查看。

#### S5 —— 包管理不可复现

- `vtpm` 的依赖值是 `name → path/version` 字符串，`resolve_dep` 只做路径拼接（`vtpm/vtpm.cpp:102-110`）：没有语义化版本范围、没有依赖冲突解决、没有 lockfile。注册表升级会直接改变用户工程的实际依赖。

#### S6 —— 文档与测试治理缺口

- `docs/` 空且被 `.gitignore` 忽略（`.gitignore:25`）。
- `USAGE.md` / `USAGE_zh.md` 是手写的 24 模块函数表，与代码无单一来源，极易漂移。
- 113 个用例中只有 27 个断言了输出（`.expected`）；错误行为、异常类型、报错文本没有系统断言；golden 只保证「三端一致」而不保证「一致地正确」。

---

## 3. 路线选择

| 路线 | 内容 | 收益 | 代价 |
|---|---|---|---|
| **A（推荐起点）** | 质量内核：诊断 + 跨平台 + 模块声明表 | 解锁 LSP/调试/文档生成；降低每个新特性的成本 | 用户可见功能增量少，偏基础设施 |
| B | 开发者体验：LSP + formatter + 编辑器调试 | 直接改善日常使用 | 依赖 A 的 S1/S3，提前做等于在沙子上盖楼 |
| C | 生态：版本解析 + lockfile + 注册表门户 + 新模块 | 吸引外部用户 | 社区尚未形成时投入回报低；新模块会放大 S3 成本 |

**取舍结论**：A → B → C。C 只先做「lockfile + 精确版本」这一最小闭环，其余等有真实用户需求再启动。

---

## 4. 分阶段计划

> 成本按相对工作量标记：S（小）/ M（中）/ L（大，需分批）。不含时间估算。

### 阶段 0 —— 基线治理（S，风险低，无依赖）

| 项 | 改动位置 | 验收 |
|---|---|---|
| 测试产物清理与忽略 | `tests/`（现有 510 个 `.exe/.ll/.o` 产物）、`.gitignore` | 工作区干净，`git status` 无产物 |
| CI 强制全量 golden | `.github/workflows/ci.yml`、`tests/runtest.ps1` 白名单或 `-All` | PR 必跑全量，不再依赖白名单 |
| `vtpm` 去硬编码工具链路径 | `vtpm/vtpm.cpp:157` | 无 `D:/gcc/bin` 字面量；`PATH` / `objdump` 探测 |
| `docs/` 纳入版本管理 | `.gitignore:25` | 本文档可入库 |

### 阶段 1 —— 统一错误与调用栈（M，风险中，无依赖；解锁阶段 4）

**为什么**：错误定位是所有工具（编辑器、LSP、CI 报表）的共同地基；也是当前用户抱怨成本最高的地方。

**范围**
1. 解释器：维护调用帧栈（函数名 + `file:line`），`RuntimeError`/`raise` 捕获时快照帧；顶层格式化输出
   `file:line:col: error: msg` + caret + `at fn (file:line)` 链；被 `catch` 的异常对象保留帧。
2. 解析/词法错误统一成同一种 `file:line:col` 格式（当前 `main.cpp` 的 `[Lexer]/[Parse]` 前缀与 parser 的 `[line:col]` 文本重复）。
3. vtcc：让运行期错误带上源码坐标——低成本方案是线程局部 `last_line`（语句级写入），高保真方案是发布行表；`-O2` 下允许近似行。
4. `runtest.ps1` 增加「错误用例」类型（断言退出码 + 规范化后的错误文本），golden 覆盖错误路径。

**验收**：嵌套 3 层函数调用出错时两端输出 ≥3 帧，规范化路径后逐字一致；`catch` 后的异常仍可打印原始栈。

**风险**：runtime ABI 变更；`-O2` 优化导致行号漂移（用「≥1 行且指向调用所在函数」的宽松断言）。

### 阶段 2 —— 跨平台对齐（M，风险中，依赖阶段 0）

| 项 | 改动位置 | 验收 |
|---|---|---|
| `net` POSIX 实现 | `include/net_core.h:212-221`、`src/net_module.cpp` | Linux/macOS 能 `http_get` 本地测试服务；https 不可用时给出明确错误而非静默失败 |
| `extdef` POSIX 路径 | `src/interpreter.cpp:1924`、`src/codegen/CodeGen.cpp:10537` | POSIX 下 `dlopen`/`dlsym`；vtcc 直接 `-L/-l`，不依赖 `gendef/dlltool` |
| CI 解禁 Unix 上的 vtcc golden | `.github/workflows/ci.yml` | Unix 上 `-InterpOnly` 仅排除 Windows 专属用例（extdef/net-Windows），其余跑 golden |

**依赖取舍**：https 若引入 libcurl，必须通过现有 CPM 开关（`VORTEX_USE_CPM`）优雅降级，不允许成为硬依赖。

### 阶段 3 —— 标准库「单一声明表」（L，风险中高，可与阶段 1 并行）

**为什么**：这是让后续每个新功能变便宜的根因修复，同时给文档与补全提供单一数据源。

**范围**
1. 定义模块声明表：函数名 / 签名 / 后端符号 / 摘要（每模块一个声明源）。
2. 解释器注册改为表驱动（替换 `register_*_module` 中的手写绑定，保持 `std_modules` 对外行为不变）。
3. vtcc 转发改为查表（**分批**替换 353 处 `fname ==` 分支，每批一个模块，逐模块 golden 回归）。
4. 文档生成/校验：CI 校验声明表与 `USAGE.md` 的函数清单一致，漂移即失败。

**风险控制**：不重写 `CodeGen.cpp` 为多文件的大重构（高冲突、无用户可见收益）；只做增量迁移，每批合入前全量 golden 通过。

### 阶段 4 —— 开发者体验（L，风险低，依赖阶段 1 + 阶段 3）

1. `vortex-lsp`：诊断（复用现有 lexer/parser + 阶段 1 坐标）、补全（数据来自阶段 3 声明表）、跳转/悬停（AST）。
2. `vortex fmt`：格式化器 + `--check` 模式供 CI 使用。
3. VS Code 扩展升级为 LSP 客户端（现 `extension.js` 仅 161 行）。
4. 编辑器断点/单步（依赖阶段 1 行表 + LLDB MI）；可最后做。

### 阶段 5 —— 生态最小闭环（M，风险低，可与其他阶段并行）

1. `vtpm.lock` + 精确版本钉住；`install` 按 lock 可复现。
2. 语义化版本范围仅支持精确匹配与 `^x.y.z`（不做 SAT 求解，避免过度设计）。
3. `vtpm search`（注册表索引缓存）+ 发布前校验（版本已存在则拒绝）。
4. 新标准库模块（http server、crypto 等）**暂不启动**，等真实需求。

---

## 5. 依赖关系

```
阶段 0 ──► 阶段 2 （CI 可观测性）
   │
   └────► 阶段 1 ──► 阶段 4 （诊断/调试/格式化）
              │
              └────► 阶段 3 ──► 阶段 4 （补全数据源、文档生成）
阶段 5 独立，可并行
```

关键点：阶段 1 先于阶段 3——分批迁移 353 处转发时必须靠错误定位来发现回归；阶段 3 先于阶段 4 的补全与文档生成，否则数据源要写两遍。

---

## 6. 明确不做（取舍）

| 不做 | 理由 |
|---|---|
| 新增语言特性（generators / async-await / 泛型 / 多继承 / `with`） | 在 S1/S3 未解决前，每个新特性都要在双端各写一遍，成本被 353 处手写转发进一步放大；先把地基做好 |
| 重写 `CodeGen.cpp` 为多文件 | 冲突面极大且没有用户可见收益；改为阶段 3 的表驱动增量替换 |
| 把 `gui` 模块接入 vtcc | Qt 运行时依赖与「vtcc 产出独立单文件 exe」的产品定位冲突；保持 editor-only 并在文档写明 |
| 提前做完整 LSP | 诊断/跳转依赖阶段 1 坐标，补全依赖阶段 3 表；提前做会产生两轮返工 |
| 提前扩张标准库模块 | 现有 24 个模块的测试与文档覆盖尚不完整，先补齐而非新增 |

---

## 7. 风险与回归策略

- **双端语义漂移**：每个阶段必须跑 `interp` + `vtcc` + `vtcc --debug` 三方对比；阶段 0 起把全量 golden 纳入 CI 必过项。
- **错误用例的脆弱性**：报错文本断言使用「规范化 + 稳定片段」匹配，避免文案微调导致大面积红灯。
- **阶段 3 的回归面最大**：以模块为单位切批，每批独立可回滚。
- **阶段 2 的依赖引入**：libcurl 等可选依赖走 CPM 开关，禁止变成编译硬依赖。

---

## 8. 关键证据索引

| 结论 | 证据 |
|---|---|
| 解释器错误有行列 + caret，但无调用栈 | `src/interpreter.cpp:1404-1418`、`:1435`、`:1388-1402` |
| 解析错误格式与运行时不一致 | `src/parser.cpp:24-29`、`src/main.cpp:345-353` |
| vtcc 侧 353 处手写模块转发 | `src/codegen/CodeGen.cpp`（`fname == "` 计数 353，起点 `:4637`） |
| 解释器侧有模块注册表 | `include/vortex_modules.h`、`src/vortex_modules.cpp` |
| 推导式双端均已实现 | `src/interpreter.cpp:2382,3068,3085`；`src/codegen/CodeGen.cpp:1507,1612` |
| `net` 非 Windows 未实现 | `include/net_core.h:212-221` |
| `extdef` 绑定 Win32 / MinGW | `src/interpreter.cpp:1924,1939`；`src/codegen/CodeGen.cpp:10537-10571` |
| `vtpm` 硬编码 `D:/gcc/bin` | `vtpm/vtpm.cpp:157` |
| `vtpm` 依赖仅路径解析 | `vtpm/vtpm.cpp:102-110` |
| `docs/` 被 git 忽略 | `.gitignore:25` |
| `gui` 仅编辑器链接 | `CMakeLists.txt:334-338`、`editor/MainWindow.cpp:306` |
| VS Code 扩展仅 161 行 | `vscode-vortex/extension.js` |
| 测试：113 `.vt` / 27 `.expected` / 510 产物 | `tests/` 目录统计 |
