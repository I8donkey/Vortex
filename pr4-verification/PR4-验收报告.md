# Vortex PR #4 修补交付验收报告

| 项 | 内容 |
| --- | --- |
| 验收对象 | bundle 分支 `trae/agent-fab27148b7f0db26`，HEAD `da1b383`（基于 main `632adad`，共 4 个提交） |
| 交接方式 | `git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle`；补丁另见 `patches/pr4-minpatch-4commits.mbox.patch` 与 `patches/000{1..4}-*.patch` |
| 验收环境 | Debian 13 (trixie) / g++ 14.2.0 / CMake 3.31.6 / Ninja 1.12.1 / LLVM 19.1.7 / zlib 1.3.1 / liblzma / sqlite3 3.46.1；**无 Windows、无 macOS、无 PowerShell** |
| 验收日期 | 2027-01-02 |
| 结论 | **有条件通过**（Linux 侧全部验证项通过；1 项 P1 风险须由 Windows CI 实跑关闭，见缺陷 D1） |

---

## 0. 结论先行

**通过的部分（全部为实际执行，不是静态推断）**

1. 补丁可应用性：`git am --keep-cr` 应用 4 个提交成功，最终 tree 与 bundle 分支**逐 tree 相同**（`a8136e7`），4 个提交的 tree 亦逐一相同；单文件补丁路径结论一致。
2. 双后端互校（Linux）：解释器 + `vtcc` + `vtcc --debug` 三端全量 **121/121 通过**（跳过 `test_ffi`），无输出漂移。
3. 回归：`tests/` 下 164 个受控文件实测**只有新增的 `err_lex_crlf.vt` 含 `\r`**；在模拟 Windows 的 CRLF 工作区（`core.autocrlf=true`）下全量 golden 仍 **121/121 通过**，收紧归一化没有误伤既有 `err_*`。
4. 新增 CRLF 基准：解释器与 `vtcc` 的 stderr 逐字节相同、零 `\r`、退出码 1，确实锁住了 `include/diagnostics.h` 的前端 CR 剥离；**Windows 严格 / POSIX 不可严格区分**的边界与方案 §6.3 描述完全相符（已用归一化模拟定量验证）。
5. CI 门禁：A–K 场景夹具独立重跑 **37/37 通过**，含「未启用项中性化」「`publish_extension=false` / `run_tests=false` 可发布」「已启用项失败仍判红」「`TOTAL=2/PASSED=0` 仍能发布（Q3 已知待决）」。

**必须由 Windows CI 关闭的风险**

- **D1（P1）**：`runtime/runtime.cpp` 的源码行切分**没有**剥离行尾 `\r`，与 `include/diagnostics.h` 不一致。同一份 CRLF 源码上，解释器 stderr 无 `\r`、`vtcc` 编译产物的运行期诊断带 1 个 `\r`（已实测）。在 POSIX 上这被单次 `CRLF→LF` 洗白，但在 Windows 文本模式下会残留 `\r` → 判红。派生的后果是：R5 收紧归一化后，若 Windows runner 的工作区是 CRLF（`actions/checkout` 在 Windows 的默认 `core.autocrlf=true`），`err_callstack`、`err_nested_catch`、`err_reraise`、`err_typed_reraise` 这 4 个**运行期** err 基准会转红；而本轮新增的 CRLF 基准只覆盖**前端**路径，锁不住它。

> 若 Windows CI 实跑确实在 D1 处判红，则本 PR 应判**不通过**，须补一处 `runtime.cpp` 的 CR 剥离（不涉 C ABI，属诊断文本层）；若 Windows 工作区为 LF（`core.autocrlf=false`），D1 只是潜在漂移，可登记后续。

---

## 1. 补丁可应用性（重点 3）

```bash
cd /tmp/pr4 && git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle amtest
cd amtest && git checkout -b am-main 632adad
git am --keep-cr /home/trae/shared/pr4-patch/patches/pr4-minpatch-4commits.mbox.patch
```

结果：

| 项 | 结果 |
| --- | --- |
| `git am` 退出码 | 0（提示「警告：检测到被引用的 CRLF」，属 `--keep-cr` 的正常提示） |
| 应用提交数 | 4（R2 / R3+R5 / R4 / R1+R8，顺序与方案 §14 一致） |
| 最终 tree | bundle `a8136e7c63…` = 应用后 `a8136e7c63…` **完全一致** |
| 每提交 tree | `7bd8d8d` / `ba74ff0` / `8aca139` / `a8136e7` 与 bundle 的 `e7d6e68` / `1d0bb94` / `667f84e` / `da1b383` **逐一相同** |
| 分支整体 diff | 空（`git diff HEAD origin/trae/agent-fab27148b7f0db26` 无输出） |
| 工作区 | 干净 |
| 单文件补丁路径 | `0001..0004` 逐个 `git am --keep-cr` 亦全部成功，最终 tree 同为 `a8136e7` |
| 元数据 | author / author date / subject 保持原样；committer date 被重写为本地时间（`git am` 的正常行为，不影响内容） |

**结论：通过。**

---

## 2. 双后端互校（重点 1，本次最重要）

### 2.1 四条诊断通道的实际实现

| 通道 | 位置 | CR 剥离 | 实测 |
| --- | --- | --- | --- |
| 解释器前端（lex/parse） | `include/diagnostics.h:24` `split_source_lines()` → `src/main.cpp:336` | 有（`line.back()=='\r'` 时 `pop_back`） | 无 `\r` |
| 解释器运行期错误 | 同上 → `src/interpreter.cpp:1386` `err_lines_` → `format_diagnostic` | 有 | 无 `\r` |
| 编译器前端（vtcc lex/parse） | 同上 → `src/codegen/CodeGen.cpp:10539`、`src/codegen/ModuleLoader.cpp:21` | 有 | 无 `\r` |
| **编译产物运行期错误** | **`runtime/runtime.cpp:540` `vor_set_source_path()` + `:592` `format_rt_diagnostic()`** | **无**（只按 `'\n'` 切行，未去 `\r`） | **1 个 `\r`** |

`CodeGen.cpp` / `ModuleLoader.cpp` 与解释器确实共用同一个 `split_source_lines`，前端两后端一致（已实测 stderr 逐字节相同）。第四条约 1.3 起就是独立实现，本次补丁没有覆盖。

### 2.2 前端 CRLF 基准的锁定能力（实测）

```
bin/vortex tests/err_lex_crlf.vt   -> rc=1，stderr 与 err_lex_crlf.err.expected 归一化后相等，\r 计数 0
bin/vtcc   tests/err_lex_crlf.vt   -> rc=1，stderr 与解释器**逐字节相同**（od -c 核对），\r 计数 0
```

归一化模拟（把 CRT 文本模式与 `runtest.ps1` 的收紧逻辑按平台分别套用）：

| 场景 | 期望 vs 实际 | 残留 `\r` | 判定 |
| --- | --- | --- | --- |
| Windows（CRLF 检出 + 文本模式 + 单次 `CRLF→LF`），前端基准 | 相等 | 0 | **严格通过**（CR 未剥离时会残留 1 个 `\r` → 判红） |
| POSIX（单次 `CRLF→LF`），同样泄漏 CR | 相等 | — | **无法区分**（泄漏的 `\r` 与行尾 `\n` 拼成 `\r\n` 被一并洗掉） |

**与方案 §6.3 的描述一致**：新基准在 Windows 上是严格锁，在 POSIX 上只证明「CRLF 源可解析且三端诊断一致」，不锁定 CR 剥离本身。方案已把「跨平台严格锁定需引入 C++ 用例」登记为后续，本轮不含，符合约定。

### 2.3 运行期通道的实测差异（缺陷 D1 的证据）

用 `err_callstack.vt` 生成一份 CRLF 副本（`/tmp/pr4/crlf/err_callstack_crlf.vt`），三端对照：

```
vortex err_callstack_crlf.vt         -> rc=1，stderr 的 \r 计数 = 0
vtcc build ... -o x.bin && ./x.bin   -> rc=1，stderr 的 \r 计数 = 1   （回显的源码行是 "    int y = int(\"bad\");\r"）
```

| 归一化口径 | 解释器 vs 期望 | 编译产物 vs 期望 |
| --- | --- | --- |
| POSIX（单次 `CRLF→LF`） | 相等 | **相等（被洗白，问题不可见）** |
| Windows（文本模式 + 单次 `CRLF→LF`） | 相等 | **不相等，残留 1 个 `\r`** |

即：`runtest.ps1` 收紧归一化后，「运行期 err 用例 + CRLF 源码」在 Windows 上会红，而根因不在 `diagnostics.h`，在 `runtime/runtime.cpp`。

### 2.4 前端一致性无漂移的量化证据

- 全量 golden（interp / vtcc / vtcc --debug 三方 rc+stdout+stderr 逐字节比较）：**121 通过 / 1 跳过（`test_ffi`，Windows-only）/ 0 失败**。
- 7 个 `err_*` 基准（6 个既有 + 1 个新增）在解释器侧全部通过，`err_lex_crlf` 三端 stderr 逐字节相同。

**结论：前端两后端一致（通过）；运行期诊断存在 CR 处理漂移（D1，未关闭）。**

---

## 3. 回归复核：收紧归一化是否会误伤既有用例（重点 2）

独立复核（未采信开发结论，逐文件字节统计）：

```bash
git ls-tree -r --name-only HEAD tests | wc -l        # 164
# 逐个 blob 扫描 \r                                        -> 无命中（blob 层全 LF）
find tests -type f | 逐文件 grep $'\r'                    -> 仅 tests/err_lex_crlf.vt
git ls-files --eol tests/err_lex_crlf.vt                 # i/lf  w/crlf  attr/text eol=crlf
git ls-files --eol tests/err_lex_crlf.err.expected       # i/lf  w/lf    attr/
字节统计: CRLF=4 bareLF=0；.err.expected 3 行、0 个 \r
```

与开发结论一致：164 个受控文件中，161 个 `w/lf`、2 个空文件、1 个 `w/crlf`（即新增基准），**收紧归一化没有现存用例依赖「孤立 `\r` 被删」**。

补充验证（仅 POSIX 可做）：用 `core.autocrlf=true` 克隆一份模拟 Windows 工作区，实测 **162/164 检出为 CRLF**，在该工作区上重跑：

- 解释器路径（correctness + err）：38/38 通过、0 失败；
- 全量 golden 三端：**121/121 通过**。

说明：即便源码与 `.err.expected` 全部变成 CRLF，前端与解释器路径依然稳（`ReadAllText` 侧单次 `CRLF→LF` 足够）；运行期通道在此环境被 POSIX 洗白，见 D1。

---

## 4. CI 门禁逻辑（重点 4）

用附录 A 的抽取方式把 `Evaluate publish gate` 的 `run:` 主体抽成脚本，追加与 `Publish gate report` 末尾等价的判红逻辑，再用 `dist/` + `test_summary.json` 夹具驱动。全部 37 条断言通过：

| 场景 | 夹具 | 断言 | 结果 |
| --- | --- | --- | --- |
| A | 三平台 + 扩展 + 测试全启用，119/119 | `can_publish=true` `prerelease=false` `tag=v0.1.0` rc=0 | 通过 |
| B | `publish_extension=false`（`VSCE_RESULT=skipped`） | `can_publish=true` rc=0，`skipped` 列出「VS Code 插件（未启用）」 | 通过 |
| C | `run_tests=false`（`test_summary.json` totals=0） | `can_publish=true` rc=0，`total=0` | 通过 |
| D | 扩展启用但 `VSCE_RESULT=failure` | `can_publish=false` rc=1 | 通过 |
| E | 测试启用但 0/119 | `can_publish=false` rc=1 | 通过 |
| F | 仅 Linux（另两平台关闭） | `can_publish=true` `prerelease=false` rc=0 | 通过 |
| G | 通过率 50%（>1/3 且 <75%） | `can_publish=true` `prerelease=true` `tag=v0.1.0-beta` rc=0 | 通过 |
| H | `TOTAL=2` `PASSED=0` | `can_publish=true` `tag=v0.1.0-beta` rc=0（**Q3 截断缺陷**，按约定不计本次失败） | 通过（=缺陷复现） |
| I | 扩展关闭 + macOS installer 缺失 | `can_publish=false` rc=1（已启用项失败仍判红） | 通过 |
| J | Windows 已启用但 staged 二进制缺失 | `can_publish=false` rc=1 | 通过 |
| J3（补充） | Linux installer 缺失、win/mac 正常 | `can_publish=true` `prerelease=true`（只降级不判红） | 通过 |
| K（补充） | 空 `dist/` 无 `vortex-*.zip` | 硬断言 `::error::` + rc=1；放了 zip 后 rc=0 | 通过 |
| K（补充） | 三平台全关 | `Validate platform selection` 报可读错误 rc=1；只开一个平台 rc=0 | 通过 |

静态自检（附录 A 全部符合预期）：`grep -c '=$(gate "'` = **8**；`hashFiles('dist/*.zip')` 守卫**已移除**；`Replace("`r","")` 在 `runtest.ps1` 中**已无命中**；`linkCxx.find("clang++")` **已无命中**；`git ls-files .attachments` = 0，`git check-ignore -v .attachments/whatever` 命中 `.gitignore:81:.attachments/`；`.github/workflows/ci.yml` 可被 YAML 解析（5 个 job 齐全）。

**复跑提示（不是缺陷）**：抽取出来的脚本里含 `TAG="${{ inputs.version }}"`，本地必须把 `${{ … }}` 替换成实际值（GitHub 在运行前做同样的文本替换），否则 bash 报 `bad substitution`。随附脚本已处理。

---

## 5. 实际构建与实跑（重点 5）

### 5.1 环境与构建

```bash
sudo apt-get install -y build-essential cmake ninja-build zlib1g-dev liblzma-dev libsqlite3-dev
sudo apt-get install -y llvm-19-dev clang-19 libclang-rt-19-dev     # 仅为验证 vtcc

cmake -S repo -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DVORTEX_WITH_LLVM=OFF -DVORTEX_BUILD_EDITOR=OFF -DVORTEX_BUILD_VMAKE=OFF -DVORTEX_USE_CPM=OFF
ninja -C build                                    # 解释器 + vtpm + vortex_runtime

cmake -S repo -B build-llvm -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DVORTEX_WITH_LLVM=ON -DLLVM_DIR=/usr/lib/llvm-19/lib/cmake/llvm \
      -DVORTEX_USE_LLD=OFF -DVORTEX_BUILD_EDITOR=OFF -DVORTEX_BUILD_VMAKE=OFF -DVORTEX_USE_CPM=OFF
ninja -C build-llvm                               # 追加 bin/vtcc
```

过程记录（如实）：

- **首次构建失败**：`src/sql_module.cpp:6: fatal error: sqlite3.h`。`CMakeLists.txt:196-201` 把 sqlite 当作「找到就用」的可选项，但 `src/sql_module.cpp` 无条件 `#include <sqlite3.h>`，缺包即编译中断。安装 `libsqlite3-dev` 后通过。这属**环境依赖**问题，与本轮 4 个提交无关，登记为观察项（P3）。
- 配置期 `SDL2` / `OpenGL` 缺失按设计降级为软件光栅/无头实现，不影响纯语言测试。
- LLVM 侧提示 `Vortex LLD: LLD unavailable ... falling back to g++ for linking`，即本机走的是非 LLD 链接路径。

### 5.2 测试实跑（不把静态检查当实跑）

| 运行 | 覆盖 | 结果 |
| --- | --- | --- |
| `runtest.ps1 -InterpOnly` 等价重放（LF 工作区） | 122 个 `.vt`，仅解释器 | 38 通过（31 correctness + 7 err）、83 golden 仅解释器跑通、1 跳过、**0 失败** |
| 全量 golden 三端（LF 工作区） | interp / vtcc / vtcc --debug | **121 通过、1 跳过、0 失败**（约 172s） |
| 全量 golden 三端（CRLF 模拟 Windows 工作区） | 同上 | **121 通过、1 跳过、0 失败**（约 189s） |

说明：CI 在 Linux/macOS 上是 `pwsh -File tests/runtest.ps1 -j 4 -t 120 -Retries 2`（**full golden，不是 InterpOnly**），因此 `replay_golden.py` 按 `runtest.ps1` 的判定语义逐条对齐实现（含 `err_*` 的「编译期失败比编译器 stderr / 编译成功比可执行文件 stderr」分支、`test_extdef_posix` 现场编译 `.so.1`）；`test_ffi` 按 ps1 的平台表在非 Windows 上跳过。

---

## 6. 缺陷与风险清单

### D1（P1，阻塞判定）：`runtime/runtime.cpp` 未剥离行尾 CR，运行期诊断双后端不一致

- 位置：`runtime/runtime.cpp:540` `vor_set_source_path()`（按 `'\n'` 切行后直接 `rt_src_lines_.push_back(line)`，无 `\r` 处理）；对照 `include/diagnostics.h:24-38`。
- 症状（Linux 实测）：同一份 CRLF 源码，解释器 stderr `\r` 计数 0，`vtcc` 编译产物 `\r` 计数 1。
- 后果（推断，须 Windows 实跑确认）：`runtest.ps1` 收紧归一化后，若 Windows 工作区为 CRLF（`actions/checkout` 在 Windows 上默认 `core.autocrlf=true`，见 actions/checkout issue #135），`err_callstack`、`err_nested_catch`、`err_reraise`、`err_typed_reraise` 这 4 个运行期基准会因残留 `\r` 判红；`err_lex`、`err_parse`、`err_lex_crlf` 不受影响。
- 覆盖缺口：本轮新增的 CRLF 基准只走**前端**路径，运行期通道**没有** CRLF 基准。
- 建议（不在本轮实施，供决策）：在 `runtime.cpp` 同一处加 `if (!line.empty() && line.back()=='\r') line.pop_back();`，只改诊断文本、不触 `runtime/` 的 C ABI；并考虑补一个 CRLF 的运行期 `err_*` 基准。
- 复现：见 §2.3 的命令序列。

### D2（P2，观察）：`test_summary.json` 缺失时门禁以 Python traceback 失败

- 位置：`ci.yml` 门禁 `COUNTS=$(python3 -c 'json.load(open("test_summary.json"))…')`，脚本带 `set -euo pipefail`。
- 实测：删掉夹具里的 `test_summary.json` 后，门禁以 `FileNotFoundError` traceback + rc=1 结束。
- 评价：判红方向正确（fail loud），但报错不可读；正常链路里 `Summarize test results` 总会写出该文件（`tests/summarize.py` 在无报告时也写 `totals: 0` 并 exit 0，已核对源码与实跑），因此**非阻塞**。建议加一句文件存在性检查并给出可读 `::error::`。

### D3（P3，观察）：`prepare` 的矩阵过滤与 `gate()` 对空串的语义相反

- `ci.yml` `prepare`：`d["enabled"] in ("true","")` → 空串视为**启用**；
- 门禁 `gate()`：`[ "$1" = "true" ]` 否则视为**未启用（中性）**。
- 当前工作流只有 `workflow_dispatch` 触发且 5 个开关都有 `default: true`，空串不可达，故不影响本次结论；但若将来恢复 `push` / `pull_request` 触发，两处语义会撕裂（作业会跑，门禁却当它没启用）。建议统一为显式 `== 'true'`。

### D4（P3，文档口径）：F2 的「仓库内 0 个 CRLF 测试源 ⇒ 修复不可见」只在 blob 层成立

- 仓库 blob 层确实 0 个 CRLF（已复核）；但 `actions/checkout` 在 Windows 上的默认 `core.autocrlf=true` 会让**整个工作区**变成 CRLF（模拟实测 162/164）。也就是说：在 Windows CI 上，新基准并非唯一的 CRLF 用例，而它在 POSIX 上又是唯一的。
- 影响：不影响补丁的可用性（两个方向都成立），但方案里 F2 的因果链（「只有新增基准 + 收紧归一化才能让修复可见」）在 Windows 上不完整——真正让 Windows 6 个 `err_*` 转红的机制，与 D1 的运行期通道更相关。建议在 Windows 实跑后回填这段描述。

### 明确不计入本次失败（用户待决项）

- `$((TOTAL / 3))` 的整数截断（场景 H：`TOTAL=2/PASSED=0` 仍可发布，仅降级 `-beta`）——已复现，按约定保留待决。
- 33% 通过门槛 / 75% 降级阈值本身的取值。
- 既有 `sqlite3.h` 硬依赖导致的构建中断（P3 观察，非本轮引入）。

---

## 7. 未覆盖清单（如实说明）

| 未覆盖 | 原因 | 影响 |
| --- | --- | --- |
| Windows CI 实跑（含 D1 的最终判定） | 本沙箱无 Windows runner | D1 只能给到「Linux 实测 + Windows 归一化模拟」的证据，最终须一次 Windows job 关闭 |
| macOS CI 实跑 | 同上 | `installer-macos`、`deploy_macos.py` 路径未验证 |
| `pwsh` 执行 `tests/runtest.ps1` | 未安装 PowerShell，且镜像无对应包源 | 用等价 Python 重放（判定语义逐条对齐），但 PowerShell 自身的 `ReadAllText` / `Process` 行为由模拟代替 |
| R5 的真实文本模式 stderr | 同上 | 仅按行为学模拟（`\n → \r\n`），未在真 CRT 上观测 |
| R4 的运行时效果（Windows 链接参数） | Linux 无法生成 MSYS2 目标 | 已做：`VORTEX_LLD` 定义下 `CodeGen.cpp` 编译通过（`-fsyntax-only`，只有一处既有的 `-Wswitch` 警告）+ 逐字抽取 `link_driver_basename` / `is_clang_link_driver` 跑 10 条行为用例全过（含 `"C:/…/clang++.exe"` 带引号、`CLANG++.EXE` 大小写、`/opt/clang++stub/g++.exe` 旧实现误判用例、`c++ → clang++` 软链归一化） |
| Qt 编辑器 / QIF installer / `vmake` smoke | 本次以 `-DVORTEX_BUILD_EDITOR=OFF -DVORTEX_BUILD_VMAKE=OFF` 配置，未装 Qt/QIF | 与本次 4 个提交的改动面无交集 |
| SDL2/OpenGL/game2d/render3d 的真实 GPU 路径 | 未装 SDL2/GL，走软件回退 | 同上 |
| `test_ffi`（Windows-only）、vtcc 产物的 Windows DLL 收集 | 平台限制 | ps1 已按平台跳过 |
| 完整三平台 dispatch（含 `create_release=true` 组合） | 约束「不 push、不动远端」 | 用夹具矩阵覆盖门禁判定；release 资产上传、`softprops/action-gh-release` 对未匹配 glob 的行为未验证 |

---

## 8. 复现步骤（随附脚本）

```bash
# 0) 准备（一次性）
git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle /tmp/pr4/repo     # HEAD = da1b383
sudo apt-get install -y build-essential cmake ninja-build zlib1g-dev liblzma-dev libsqlite3-dev

# 1) 补丁可应用性
cd /tmp/pr4 && git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle amtest
cd amtest && git checkout -b am-main 632adad \
  && git am --keep-cr /home/trae/shared/pr4-patch/patches/pr4-minpatch-4commits.mbox.patch \
  && git diff --stat HEAD origin/trae/agent-fab27148b7f0db26    # 期望：无输出

# 2) 行尾复核（回归）
cd /tmp/pr4/repo && git ls-files --eol tests | awk '{print $2}' | sort | uniq -c
python3 -c "
import subprocess,glob
bad=[f for f in glob.glob('tests/*') if b'\r' in open(f,'rb').read()]
print('含 CR 的文件:', bad)"        # 期望：只有 tests/err_lex_crlf.vt

# 3) 构建 + 双后端互校（需要 LLVM；见 §5.1 的两条 cmake 命令）
bash verify_publish_gate.sh /tmp/pr4/repo    # 门禁夹具 -> 期望 PASS=37 FAIL=0
python3 replay_golden.py /tmp/pr4/build-llvm/bin /tmp/pr4/repo   # 期望 121/121 ok

# 4) D1 复现：CRLF 源码的运行期诊断三端对照
mkdir -p /tmp/pr4/crlf && cd /tmp/pr4/crlf
python3 -c "src=open('/tmp/pr4/repo/tests/err_callstack.vt','rb').read().replace(b'\r\n',b'\n'); open('err_callstack_crlf.vt','wb').write(src.replace(b'\n',b'\r\n'))"
/tmp/pr4/build-llvm/bin/vortex err_callstack_crlf.vt 2>i.err;  echo "interp rc=$? CR=$(tr -cd '\r' < i.err | wc -c)"
/tmp/pr4/build-llvm/bin/vtcc build err_callstack_crlf.vt -o x.bin && ./x.bin 2>x.err; echo "exe rc=$? CR=$(tr -cd '\r' < x.err | wc -c)"
# 期望：interp 0 个 CR；编译产物 1 个 CR（POSIX 比对时被洗白，Windows 上残留）
```

随附文件：

- `verify_publish_gate.sh`：从 `ci.yml` 现抽门禁主体 + A–K 夹具一键复跑（含 zip 硬断言与三平台校验抽取）。
- `replay_golden.py`：`runtest.ps1`（golden 模式）的等价重放，无 pwsh 环境下做双后端互校。

---

## 9. 最终结论

| 验证重点 | 结论 |
| --- | --- |
| 1. 双后端互校 | **前端/解释器一致（通过）**；运行期诊断存在 CR 处理漂移（**D1，待 Windows 实跑关闭**） |
| 2. 回归（收紧归一化） | **通过**（164 文件仅新增基准含 `\r`；CRLF 工作区全量 golden 121/121） |
| 3. 补丁可应用性 | **通过**（两条路径 tree 一致 `a8136e7`） |
| 4. CI 门禁逻辑 | **通过**（A–K 37/37；Q3 截断已复现且按约定不计失败） |
| 5. 实际构建与实跑 | **通过**（解释器 + vtcc 均本地构建成功；三端全量 121/121） |

**整体：有条件通过。** 交付内容本身没有引入新的语言语义漂移，四类修补（R2/R3+R5/R4/R1+R8）在 Linux 侧验证项全部成立；唯一需要在上线前关闭的是 **D1**——它既决定 Windows CI 这 4 个运行期 `err_*` 基准是否转红，也决定「诊断输出行尾统一」这一目标是否在两个后端真正达成。D2/D3/D4 为观察项，不阻塞。
