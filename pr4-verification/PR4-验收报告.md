# Vortex PR #4 修补交付验收报告（含 D1 复测）

| 项 | 内容 |
| --- | --- |
| 验收对象（第 2 轮，当前） | bundle 分支 `trae/agent-fab27148b7f0db26`，**HEAD `0fd8107`，tree `4d8f4ca`**，基于 main `632adad`，共 **5** 个提交 |
| 验收对象（第 1 轮） | 同一 bundle 的上一版：HEAD `da1b383`，tree `a8136e7`，4 个提交（结论：有条件通过，遗留 D1） |
| 交接方式 | `git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle`；补丁 `patches/pr4-minpatch-all.mbox.patch`（5 个提交）+ `patches/000{1..5}-*.patch` |
| 验收环境 | Debian 13 (trixie) / g++ 14.2.0 / CMake 3.31.6 / Ninja 1.12.1 / LLVM 19.1.7 / zlib 1.3.1 / liblzma / sqlite3 3.46.1；**无 Windows、无 macOS、无 PowerShell** |
| 结论 | **通过**：D1 已关闭（Linux 实测 + Windows 归一化模拟双向验证）；无新增缺陷 |

---

## 0. 结论先行（第 2 轮）

| 复验重点 | 结果 |
| --- | --- |
| 1. D1 是否关闭 | **关闭**。同一份 CRLF 源码下解释器 stderr 与 `vtcc` 产物 stderr 的 `\r` 计数**都是 0**，且两者**逐字节相同**；在 `core.autocrlf=true` 的 CRLF 工作区里，`err_callstack` / `err_nested_catch` / `err_reraise` / `err_typed_reraise` 四个运行期基准的编译产物 stderr 也全部 `\r`=0 且与解释器逐字节一致——不是靠 POSIX 条件消隐 |
| 2. 全量 golden | **122/122 通过、1 跳过（`test_ffi`，Windows-only）、0 失败**；LF 工作区与 CRLF（模拟 Windows）工作区各跑一遍，结果相同 |
| 2b. 新基准的锁定能力 | **反向验证已做**：在临时副本里移除那 5 行 CR 剥离后，5 个 CRLF 用例的编译产物 stderr 全部回退到 `\r`=1；按 Windows 归一化**转红**，按 POSIX 归一化仍绿（与 `err_lex_crlf` 同一边界）。即：Windows 上是硬锁，Linux 上退化为冒烟用例（见 §6 建议） |
| 3. C ABI 未动 | **确认**。`libvortex_runtime.a` 的导出符号集合（1137 个）与未定义外部引用集合与 `da1b383` **完全一致**；`include/`、`runtime/runtime.h` 无改动；只有 `runtime/runtime.cpp` +5 行 |
| 4. 补丁可应用性 | **通过**。`git am --keep-cr` 应用 5 个提交，最终 tree `4d8f4ca` 与 bundle 相同，**5 个提交的 tree 逐一相同**；单文件补丁路径同样一致 |

---

## 1. 补丁可应用性与 tree 一致性（重点 4）

```bash
cd /tmp/pr5 && git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle amtest
cd amtest && git checkout -b am-main 632adad
git am --keep-cr /home/trae/shared/pr4-patch/patches/pr4-minpatch-all.mbox.patch
```

| 项 | 结果 |
| --- | --- |
| `git am` 退出码 / 应用数 | 0 / **5**（R2 → R3+R5 → R4 → R1+R8 → D1） |
| 最终 tree | `4d8f4cac776c6305ca38a084820fb94cf342a2bb` = bundle `4d8f4ca…` **完全一致** |
| 每提交 tree | `7bd8d8d` / `ba74ff0` / `8aca139` / `a8136e7` / `4d8f4ca`，与 bundle 的 `e7d6e68` / `1d0bb94` / `667f84e` / `da1b383` / `0fd8107` **逐一相同** |
| `git diff HEAD origin/trae/agent-fab27148b7f0db26` | 空 |
| 工作区 | 干净 |
| 单文件补丁 `0001..0005` | 逐个 `git am --keep-cr` 全部成功，最终 tree 同为 `4d8f4ca` |
| 元数据 | author / author date / subject 保持；committer date 被本地重写（`git am` 正常行为） |

第 5 个提交的改动面（`git diff --stat da1b383..0fd8107`）：**3 个文件 / +28 行 / 0 删除**——`runtime/runtime.cpp` +5、`tests/err_callstack_crlf.vt` +17、`tests/err_callstack_crlf.err.expected` +6。上一轮 4 个提交的内容一字未变。

---

## 2. D1 复验（重点 1）

### 2.1 修复内容核对

`runtime/runtime.cpp:548` 起，在 `vor_set_source_path()` 的切行分支里新增：

```cpp
if (!line.empty() && line.back() == '\r') line.pop_back();
```

与 `include/diagnostics.h:24-38` `split_source_lines()` 逐字等价（含「最后一行不剥」的同款边界）；`vor_set_source_path` 的签名、`runtime.h`、其余 runtime 代码均未动。

### 2.2 同一份 CRLF 源码：两端 `\r` 计数都归零（LF 工作区）

```
bin/vortex tests/err_callstack_crlf.vt          -> rc=1，stderr \r 计数 = 0
bin/vtcc build … && ./x.bin                     -> rc=1，stderr \r 计数 = 0
interp stderr == compiled stderr（逐字节）      -> 相同
两者与 err_callstack_crlf.err.expected 归一化后 -> 相等
```

第 1 轮的同一实验是「解释器 0 / 编译产物 1」，本轮已归零。

### 2.3 CRLF 工作区（模拟 Windows `autocrlf=true`）下的 4 个运行期基准

用 `git -c core.autocrlf=true clone` 造出 CRLF 工作区（实测 162 `w/crlf` + 2 `w/crlf(attr/text)` + 2 空文件），逐用例比较：

| 用例 | 解释器 rc | 解释器 `\r` | 编译产物 rc | 编译产物 `\r` | stderr 逐字节 |
| --- | --- | --- | --- | --- | --- |
| `err_callstack` | 1 | 0 | 1 | 0 | 一致 |
| `err_nested_catch` | 1 | 0 | 1 | 0 | 一致 |
| `err_reraise` | 1 | 0 | 1 | 0 | 一致 |
| `err_typed_reraise` | 1 | 0 | 1 | 0 | 一致 |
| `err_callstack_crlf`（新增） | 1 | 0 | 1 | 0 | 一致 |

结论：这 4 个运行期基准在 Windows 口径下会**靠修复转绿**，而不是靠 POSIX 的行尾合并消隐——因为 `\r` 已经在源头被剥离，不存在可被消隐的残留。

### 2.4 反向验证：移除剥离后是否转红（重点 2b）

在**临时副本** `/tmp/pr5/neg`（仅拷出，不动交付仓库）删掉那 5 行后重新构建，再跑同一批用例：

| 版本 | 编译产物 `\r` | POSIX 归一化（Linux CI 口径） | Windows 归一化（Windows CI 口径） |
| --- | --- | --- | --- |
| 修复版 `0fd8107` | 0 | 相等（绿） | 相等（绿） |
| 回退版（临时副本） | **1** | **相等（仍绿 → 条件消隐）** | **不相等（红，残留 1 个 `\r`）** |

5 个 CRLF 用例（4 个运行期基准 + 新增基准）在回退版下编译产物 stderr 全部 `\r`=1，且与解释器 stderr 不再逐字节相同。

**能力边界（须写进验收口径）**：`err_callstack_crlf` 与上一轮的 `err_lex_crlf` 完全同构——**Windows 上是硬锁，POSIX 上只是「CRLF 源可解析且两端产物一致」的冒烟用例**。想在 Linux 上也锁住，需要一条 `runtest.ps1` 目前不做的断言：**err 用例里解释器 stderr 与编译产物 stderr 逐字节相同**（本轮修复后这条断言在全部 8 个 err 用例上都成立，可作为后续增强项，属改测试脚本、不改产品语义）。

### 2.5 新基准的质量

- `tests/err_callstack_crlf.vt`：18 行，CRLF=17、bareLF=0；除第 1 行注释外与 `err_callstack.vt` **逐行相同**，因此 `3:5` 的诊断位置与 `8/12/16` 三条 `at` 调用栈行号与原基准对齐（已逐行比对）。
- `tests/err_callstack_crlf.err.expected`：6 行、0 个 `\r`；文件名前缀已替换，含 3 条调用栈行。
- `.gitattributes`：`tests/*_crlf.vt text eol=crlf` 命中两个新基准（`i/lf w/crlf attr/text eol=crlf`），Blob 仍是 LF，diff 可读。

---

## 3. 全量 golden 重跑（重点 2）

| 运行 | 工作区行尾 | 结果 |
| --- | --- | --- |
| interp / vtcc / vtcc --debug 三方逐字节互校 | LF（默认检出） | **ok 122、skipped 1、失败 0**（约 223s） |
| 同上 | CRLF（`core.autocrlf=true` 模拟 Windows） | **ok 122、skipped 1、失败 0**（约 226s） |

用例口径（与上一轮的差异请注意）：

| 口径 | 数量 | 说明 |
| --- | --- | --- |
| 仓库 `.vt` 总数 | **123** | 上一轮 122，本轮 +1（`err_callstack_crlf`） |
| Linux / macOS 实跑 | **122** | 跳过 `test_ffi`（Windows-only） |
| Windows 实跑（预期） | **121** | 跳过 `test_extdef_posix`、`test_net_posix` |

> 交接说明里写的「Windows 122 用例口径」与脚本逻辑不一致：`tests/runtest.ps1` 的平台跳过表在 Windows 上会跳过 **2** 个 POSIX 用例（`test_extdef_posix`、`test_net_posix`），只跳过 1 个 `test_ffi` 的是 Linux/macOS。按 123 个 `.vt` 计算，Windows 应为 **121**。这只是口径差 1，不影响结论，但建议在 CI 基线文档里更正，否则门禁里的「测试数」预期会对不上。

其它计数：`.expected` 39 个（31 correctness + 8 err），`tests/` 受控文件 166 个（上一轮 164），其中只有 2 个 `w/crlf`（两个新增 `*_crlf.vt`），其余 `w/lf` 162 + 空文件 2。

---

## 4. C ABI 复核（重点 3）

对同一编译器/同一选项下构建的两份静态库做符号比对：

```bash
nm -g --defined-only old/lib/libvortex_runtime.a | awk 'NF==3{print $2,$3}' | sort > old.txt
nm -g --defined-only new/lib/libvortex_runtime.a | awk 'NF==3{print $2,$3}' | sort > new.txt
diff old.txt new.txt            # 无输出
```

| 项 | 结果 |
| --- | --- |
| 导出符号数量 | 1137 → **1137** |
| 导出符号集合（名称 + 类型 T/D/B/R） | **完全一致**（`diff` 无输出） |
| 未定义外部引用集合（`nm -u`） | **完全一致** |
| `runtime/runtime.h` | 未改动（`git diff 632adad..0fd8107 -- runtime/ include/` 只有 `runtime.cpp`） |
| 改动性质 | 纯函数体内的行切分，函数签名 `void vor_set_source_path(const char*)` 不变 |
| 实证 | 全量 golden 里 122 个用例的 `vtcc` 编译产物均正常链接并运行（链接对象就是这份 `libvortex_runtime.a`） |

结论：**C ABI 未触碰**，与提交说明一致。

---

## 5. 门禁与既有修补回归（未回退）

`ci.yml` 自上轮起未变（`git diff da1b383..0fd8107` 不含它），仍完整复跑一遍确认：

- A–K 夹具 **37/37 通过**（未启用项中性化、`publish_extension=false` / `run_tests=false` 可发布、已启用项失败判红、F 仅 Linux、G 降级 `-beta`、H 复现 Q3 截断、K 无 zip 硬断言 + 三平台全关校验）。
- 静态自检：`$(gate "` 调用 8 处；`hashFiles('dist/*.zip')` 守卫已移除；`Replace("\`r","")` 已移除；`linkCxx.find("clang++")` 已移除；`git ls-files .attachments` = 0；`ci.yml` YAML 可解析（5 个 job）。
- 行尾复核：`tests/` 166 个受控文件中只有两个新增 `*_crlf.vt` 含 `\r`，收紧归一化仍未误伤既有 `err_*`。

> 复跑提示（不是缺陷）：抽取出的门禁脚本含 `${{ inputs.version }}`，本地必须替换成实际值，随附脚本已处理。

---

## 6. 缺陷与建议清单（本轮状态）

| ID | 状态 | 说明 |
| --- | --- | --- |
| **D1** | **已关闭** | 修复有效且与 `diagnostics.h` 语义一致；两端 `\r`=0 且逐字节相同。**遗留建议（不阻塞）**：① 若要 Linux 侧也能锁住，给 `runtest.ps1` 的 err 分支加「解释器 stderr == 编译产物 stderr 逐字节」断言；② 现有两个 `*_crlf` 基准都只覆盖各自平台的一半，属于方案 §6.3 已登记的后续项 |
| D2 | 维持观察（P2） | `test_summary.json` 缺失时门禁以 Python traceback 失败（判红方向正确，报错不可读）。本轮未涉及 |
| D3 | 维持观察（P3） | `prepare` 的 `in ("true","")` 与 `gate()` 空串语义相反；当前 `workflow_dispatch` 下不可达 |
| D4 | 维持观察（P3，文档） | 「仓库内 0 个 CRLF 测试源」只在 blob 层成立；Windows runner 默认 `autocrlf=true` 会让工作区全 CRLF。建议回填方案描述 |
| — | 明确不计失败 | `$((TOTAL / 3))` 整数截断（场景 H 已复现）、33%/75% 阈值取值，均属用户待决项 |
| — | 环境项（P3） | `src/sql_module.cpp` 无条件 `#include <sqlite3.h>`，而 CMake 把 sqlite 当可选项；缺包即构建中断（需装 `libsqlite3-dev`）。非本轮引入 |

本轮**未发现新缺陷**。

---

## 7. 未覆盖清单（如实说明）

| 未覆盖 | 原因 | 影响 |
| --- | --- | --- |
| Windows / macOS CI 实跑 | 本沙箱无对应 runner | D1 的「Windows 上转绿」用「CRLF 工作区 + 文本模式归一化模拟」验证，最终仍建议跑一次 Windows job 复核 |
| `pwsh` 真执行 `runtest.ps1` | 未安装 PowerShell | 用等价 Python 重放（判定语义逐条对齐：correctness / err / golden 三类、err 的「编译失败比编译器 stderr / 编译成功比可执行文件 stderr」分支、平台跳过表） |
| R5 的真实 CRT 文本模式 | 同上 | 仅按行为学模拟（`\n → \r\n`） |
| R4 的 Windows 链接运行时效果 | Linux 无法生成 MSYS2 目标 | 已做 `VORTEX_LLD` 下编译验证 + 逐字抽取函数跑 10 条行为用例（含带引号路径、`CLANG++.EXE`、旧实现误判用例、`c++→clang++` 软链） |
| Qt 编辑器 / QIF installer / vmake smoke / SDL2 / OpenGL | 本次 `-DVORTEX_BUILD_EDITOR=OFF -DVORTEX_BUILD_VMAKE=OFF`，未装 Qt/QIF/SDL2 | 与改动面无交集 |
| `test_ffi`、`test_net_posix` 的 Windows 分支 | 平台限制 | 按 ps1 平台表跳过 |
| 完整三平台 dispatch 与 release 上传 | 约束「不 push、不动远端」 | 门禁判定用夹具覆盖；`action-gh-release` 对未匹配 glob 的行为未验证 |

---

## 8. 复现步骤

```bash
# 0) 取新代码
git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle /tmp/pr5/repo   # HEAD = 0fd8107, tree = 4d8f4ca

# 1) 补丁可应用性
git clone /home/trae/shared/pr4-patch/vortex-pr4.bundle /tmp/pr5/amtest
cd /tmp/pr5/amtest && git checkout -b am-main 632adad \
  && git am --keep-cr /home/trae/shared/pr4-patch/patches/pr4-minpatch-all.mbox.patch \
  && git diff --stat HEAD origin/trae/agent-fab27148b7f0db26        # 期望：无输出
git rev-parse HEAD^{tree}                                            # 期望：4d8f4ca…

# 2) 构建（解释器 + vtcc）
cmake -S /tmp/pr5/repo -B /tmp/pr5/build -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DVORTEX_WITH_LLVM=ON -DLLVM_DIR=/usr/lib/llvm-19/lib/cmake/llvm -DVORTEX_USE_LLD=OFF \
  -DVORTEX_BUILD_EDITOR=OFF -DVORTEX_BUILD_VMAKE=OFF -DVORTEX_USE_CPM=OFF
ninja -C /tmp/pr5/build

# 3) D1 正向验证（两端 \r 都应为 0，且 stderr 逐字节相同）
cd /tmp/pr5/repo/tests
/tmp/pr5/build/bin/vortex err_callstack_crlf.vt 2>/tmp/pr5/i.err;  echo "interp rc=$? CR=$(tr -cd '\r' </tmp/pr5/i.err|wc -c)"
/tmp/pr5/build/bin/vtcc build err_callstack_crlf.vt -o /tmp/pr5/x && /tmp/pr5/x 2>/tmp/pr5/x.err
echo "exe rc=$? CR=$(tr -cd '\r' </tmp/pr5/x.err|wc -c)";  cmp /tmp/pr5/i.err /tmp/pr5/x.err && echo "stderr 一致"

# 4) CRLF 工作区（模拟 Windows autocrlf=true）下 4 个运行期基准
git -c core.autocrlf=true clone /home/trae/shared/pr4-patch/vortex-pr4.bundle /tmp/pr5/winwt
cd /tmp/pr5/winwt/tests && cc -shared -fPIC -o libextdef_posix.so.1 extdef_posix.c
python3 /workspace/Vortex-vajgusx3/pr4-verification/replay_golden.py /tmp/pr5/build/bin /tmp/pr5/winwt
# 期望：ok 122 / skipped 1 / 失败 0

# 5) 反向验证（临时副本移除 CR 剥离，不动交付仓库）
cp -a /tmp/pr5/repo /tmp/pr5/neg     # 删掉 runtime.cpp 的那 5 行后重新构建
# 期望：编译产物 stderr 的 \r 回到 1；Windows 归一化转红，POSIX 归一化仍绿

# 6) C ABI 比对
nm -g --defined-only /tmp/pr4/build-llvm/lib/libvortex_runtime.a | awk 'NF==3{print $2,$3}' | sort > /tmp/a.txt
nm -g --defined-only /tmp/pr5/build/lib/libvortex_runtime.a        | awk 'NF==3{print $2,$3}' | sort > /tmp/b.txt
diff /tmp/a.txt /tmp/b.txt          # 期望：无输出（1137 = 1137）

# 7) 门禁夹具
bash /workspace/Vortex-vajgusx3/pr4-verification/verify_publish_gate.sh /tmp/pr5/repo   # 期望 PASS=37 FAIL=0
```

随附文件：

- `verify_publish_gate.sh`：从 `ci.yml` 现抽门禁主体 + A–K 夹具一键复跑。
- `replay_golden.py`：`runtest.ps1`（golden 模式）的等价重放，无 pwsh 环境下做三端互校。

---

## 9. 最终结论

| 验证重点 | 结论 |
| --- | --- |
| 1. D1 关闭 | **通过**（两端 `\r`=0 且逐字节相同；CRLF 工作区 4 个运行期基准全部转绿） |
| 2. 全量 golden + 新基准锁定能力 | **通过**（122/122，0 失败；反向验证证明 Windows 上是硬锁，POSIX 为冒烟） |
| 3. C ABI 未动 | **通过**（1137 个导出符号与外部引用集合与 `da1b383` 完全一致） |
| 4. 补丁可应用性 + tree 一致 | **通过**（5 提交，tree `4d8f4ca` 逐级一致） |

**整体：通过。** 第 1 轮遗留的 D1（运行期诊断的 CR 漂移）已按要求在源头（`runtime/runtime.cpp`）修掉，未触 C ABI、未改语言语义；新增的 `err_callstack_crlf` 补上了运行期通道的 CRLF 回归锁，其平台严格性边界与上一轮 `err_lex_crlf` 一致（Windows 硬锁 / POSIX 冒烟），已在报告与建议中显式登记。D2/D3/D4 仍为观察项，不阻塞；`$((TOTAL / 3))` 与 33%/75% 阈值仍按约定保留待决。
