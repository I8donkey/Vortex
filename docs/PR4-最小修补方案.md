# PR #4「Trae/agent 73322eb31a5cd7fd」最小修补实现方案

> 适用仓库：I8donkey/Vortex（默认分支 `main`，当前 HEAD = `Merge pull request #4`）
> 评审结论：**采纳（有条件）、不回滚、追加最小修补后重跑一次完整 CI**
> 本文档是给开发工程师（照着改）与测试工程师（照着验收）的执行方案，不含已确认结论的重述争议。
> 本轮**只提交不推送**：改动留在工作区（本地 commit 由用户自行 push）。

---

## 0. 一句话结论

PR #4 修复的两类故障真实、未越边界，**不回滚**；本轮只做 6 项已定修补 + 2 项我方补充的最小项（R1–R8），**不改语言语义、不改 `runtime/`、不动 `compile_commands.json` / `.vortex-deps`**；`can_publish=false` 仍应让 workflow 判红，但「未启用的输入」必须从失败集合里摘出去（改为中性），并额外补一条「三平台全关」的输入校验与「无 zip 即失败」的显式断言。

修补后**必须重跑一次完整三平台 CI**（含 `create_release=true` + `publish_extension=false` 组合的手动 dispatch），因为本机沙箱没有 g++/clang、没有 LLVM、没有 pwsh，编译类与 PowerShell 类验证无法在本地闭环（详见 §13）。

---

## 1. 事实基线（评审已确认，本方案以此为输入）

| 编号 | 事实 | 证据位置 | 结论 |
| --- | --- | --- | --- |
| F1 | Windows 119/119 全红，`g++ failed (code 1)` + `std::codecvt` undefined reference | `src/codegen/CodeGen.cpp` L10631-L10653 `resolve_link_cxx()` | 真实故障：链接驱动被 PATH 上的 MinGW GCC 抢走，与构建 `libvortex_runtime.a` 的工具链不同源。修法有效。 |
| F2 | 6 个 `err_*` 用例 `error diagnostics != expected` | `include/diagnostics.h` L22-L38 `split_source_lines()` CR 剥离 | 真实故障：Windows checkout 的 CRLF 源码把 `\r` 带进诊断回显行，与 LF 的 `.err.expected` 不匹配。修法有效。 |
| F3 | PR 由作者 opened 后 10s 自合并，无描述、无 review | — | 流程问题，不在本轮代码修补范围（见 §15 流程建议）。 |
| F4 | 未越三条硬边界（双后端语义 / `runtime/` C ABI / 库内 `compile_commands.json` 与 `.vortex-deps`） | — | 成立，故不回滚。 |

当前仓库有 121 个 `tests/*.vt`，实跑数按平台不同：**Windows 119**（跳过 `test_extdef_posix` / `test_net_posix`）、**Linux/macOS 120**（跳过 `test_ffi`）。全部为 LF：`git ls-files --eol tests/*.vt` 显示 `121 × i/lf w/lf`，**仓库内 0 个 CRLF 测试源** —— 这正是 F2 的修复在仓库里「不可见」的原因，也是 R3 的存在理由。

---

## 2. 硬约束（实现时不可越线）

1. **双后端语义一致**：任何语言特性必须在树遍历解释器（`vortex`）与 LLVM 编译器（`vtcc`）中行为一致。本轮改动不得引入只在某一后端生效的语义差异；`err_*` 基准的契约就是「interpreter / vtcc / vtcc `--debug` 三者 stderr 逐字节相同」，新增基准必须继续满足该契约。
2. **不改 `runtime/` 生成的 C ABI**：R4 只改 Windows 非 LLD 链接路径的**命令行参数选择**，不碰导出符号、调用约定与生成的目标文件。
3. **不改库内 `compile_commands.json`**（含 Windows `D:/` 路径）**与 `.vortex-deps` 产物**。
4. **不提交构建产物**：`bin/`、`build*/`、`dist/`、`*.o/*.exe/*.ll/*.vsix` 等一律不入库（`tests/*_crlf.vt` 是测试源码，不属于构建产物）。
5. **不在本轮扩大范围**：不引入 C++ 单元测试框架、不改测试发现规则（仍为 `tests/*.vt`）、不加 `-Filter` 参数（见 §10）。

---

## 3. 修补项总览

| ID | 优先级 | 修补项 | 落地文件 | 类型 | 验证方式 |
| --- | --- | --- | --- | --- | --- |
| R1 | P1 | 发布门禁「未启用即不阻塞」+ 判红语义明确 | `.github/workflows/ci.yml` | CI 逻辑 | 夹具矩阵（静态）+ 完整 CI 手动 dispatch |
| R2 | P1 | 删除已入库调试产物 `.attachments/` 并 ignore | `.attachments/`（删）、`.gitignore` | 仓库卫生 | `git ls-files`（静态） |
| R3 | P1 | 新增 CRLF 版 `err_*` 基准 + `.gitattributes` | `tests/err_lex_crlf.vt`、`tests/err_lex_crlf.err.expected`、`.gitattributes`（新） | 测试基准 | `git ls-files --eol`（静态）+ Windows CI 严格锁定 |
| R4 | P1 | 链接驱动改按 basename 大小写不敏感判定 | `src/codegen/CodeGen.cpp` L10979-L10988 | 代码 | 完整 CI（编译类） |
| R5 | P1 | 收紧 `runtest.ps1` 归一化，只处理 CRLF | `tests/runtest.ps1` L361-L362、L397-L406 | 测试脚本 | 完整 CI（需 pwsh） |
| R6 | P1 | 33% 门槛与整数截断：**标为待产品确认**，本轮不改数值 | `.github/workflows/ci.yml` L803-L808 | 决策项 | 文档评审 |
| R7 | P1 | 范围外两项（`vmake` 探测、`VORTEX_GCC_DIR` 语义）处置意见 | 本文档 §10 | 决策项 | 文档评审 |
| R8 | P1（补充） | 三平台全关的输入校验 + 「无 zip 即失败」显式断言 | `.github/workflows/ci.yml` `prepare` / `Build release zips` | CI 逻辑 | 夹具矩阵（静态） |

实施顺序与提交切分见 §12；不可省略的验收口径见 §13。

---

## 4. R1 发布门禁：未启用即不阻塞（核心项）

### 4.1 现状缺陷（三个独立断点）

| 断点 | 位置（当前行） | 现象 |
| --- | --- | --- |
| `EXT_OK` 硬要求 | L789 `EXT_OK=$([ "$VSCE_RESULT" = "success" ]`、L814-L817 `can_publish` 判定 | `publish_extension=false` 时 `vscode-extension` 作业被 L87 跳过，`needs.vscode-extension.result = skipped` → `EXT_OK=false` → `can_publish` 永假 |
| 测试报告依赖 | L542-L550 上传条件含 `inputs.run_tests` | `run_tests=false` 时不上传 `test-report-*`，release job 的 `dist/` 里没有报告 → `TOTAL=0` → `PASS_THIRD=false`（L804 已排除 `TOTAL=0`，但结果仍是 false）→ `can_publish` 永假 |
| 判红无出口 | L973-L976 `if can_publish != true → ::error:: + exit 1` | 上面两种情况都会把整条 workflow 判红，且「未启用」与「真失败」在报告里无法区分 |

附带问题：L933 `if: ${{ steps.gate.outputs.can_publish == 'true' && hashFiles('dist/*.zip') != '' }}` —— 这是本轮引入的**回归式守卫**。它在「门禁通过但没有 zip」时**静默不建 release 且 workflow 保持绿**，制造出第三种状态（通过但不发布），且与门禁的单一判定源冲突。R1 移除该守卫，把「必须有 zip」的要求变成打包步骤里的显式硬断言（见 R8）。

另有一处同类缺陷（评审未列，属同一类）：`build_linux/build_windows/build_macos` 任一为 false 时，`BUILD_*`/`INST_*` 仍按三平台硬要求判定，同样永假。R1 一并纳入「未启用即中性」。

### 4.2 判定规则（明确 `can_publish=false` 是否判红）

- **未启用（enabled=false）** ⇒ 该项视为 **pass（中性）**，不进入 `REASONS`，进入新增的 `SKIPPED` 列表，输出 `::notice::`。
- **已启用但未达条件** ⇒ 该项 `false` ⇒ `can_publish=false` ⇒ **保留 L973-L976 的 `::error::` + `exit 1`（整条 workflow 判红）**。

理由：判红的语义是「发布被中止，需要人介入」。如果把「未启用」也算失败，正常的手动发布路径（只发二进制不发插件）会被判红，判红就失去信息量；反之如果 `can_publish=false` 却不判红，则「编译失败/installer 失败」也会静默变绿，比现在更糟。因此**判红语义不变，只把「未启用」从失败集合里摘出去**。

移除 `hashFiles` 守卫后，「门禁通过」⇔「创建 release」，只剩两个状态：绿=已发布，红=未发布且有原因。

### 4.3 落地做法

**（a）`prepare` 作业新增输入校验（R8，防「三平台全关」空矩阵）**

放在 `prepare` 的 `Build matrix JSON` 之后：

```yaml
      - name: Validate platform selection
        shell: bash
        run: |
          if [ "${{ inputs.build_linux }}" != "true" ] && \
             [ "${{ inputs.build_windows }}" != "true" ] && \
             [ "${{ inputs.build_macos }}" != "true" ]; then
            echo "::error::build_linux / build_windows / build_macos 至少要启用一个平台"
            exit 1
          fi
```

原因：`build` 作业用 `fromJson(needs.prepare.outputs.matrix)`，三个开关全关时 `include` 为空，`build` 会以「Matrix vector does not contain any values」直接报错，报错信息与真实原因无关；提前给出可读错误。

**（b）`Evaluate publish gate` 作业步骤整体替换**

`env` 增加 5 个启用位（`VSCE_RESULT` 保持不变）：

```yaml
      - name: Evaluate publish gate
        id: gate
        env:
          VSCE_RESULT: ${{ needs.vscode-extension.result }}
          # 启用位：未启用项不参与门禁（未启用即不阻塞）
          EXT_ENABLED: ${{ inputs.publish_extension }}
          TESTS_ENABLED: ${{ inputs.run_tests }}
          LINUX_ENABLED: ${{ inputs.build_linux }}
          WIN_ENABLED: ${{ inputs.build_windows }}
          MACOS_ENABLED: ${{ inputs.build_macos }}
        shell: bash
        run: |
```

`run: |` 的主体替换为下面这段（缩进 10 空格，与现有风格一致；**这是经夹具验证的最终版本**）：

```bash
          set -euo pipefail

          # gate <enabled> <actual>：enabled=true 时取实际结果；enabled=false 时一律视为通过。
          gate() {
            if [ "$1" = "true" ]; then
              if [ "$2" = "true" ]; then echo true; else echo false; fi
            else
              echo true
            fi
          }
          build_ok() {
            case "$1" in
              windows-latest) [ -f "dist/staged-$1/vortex/vortex.exe" ] ;;
              *)              [ -f "dist/staged-$1/vortex/vortex" ] ;;
            esac
          }
          installer_ok() {
            [ -d "dist/installer-$1" ] && \
              [ -n "$(find "dist/installer-$1" -type f -print -quit 2>/dev/null)" ]
          }

          BUILD_LINUX=$(gate "$LINUX_ENABLED" "$(build_ok ubuntu-latest  && echo true || echo false)")
          BUILD_WIN=$(gate "$WIN_ENABLED" "$(build_ok windows-latest && echo true || echo false)")
          BUILD_MACOS=$(gate "$MACOS_ENABLED" "$(build_ok macos-latest   && echo true || echo false)")
          INST_LINUX=$(gate "$LINUX_ENABLED" "$(installer_ok ubuntu-latest  && echo true || echo false)")
          INST_WIN=$(gate "$WIN_ENABLED" "$(installer_ok windows-latest && echo true || echo false)")
          INST_MACOS=$(gate "$MACOS_ENABLED" "$(installer_ok macos-latest   && echo true || echo false)")
          EXT_OK=$(gate "$EXT_ENABLED" "$([ "$VSCE_RESULT" = "success" ] && echo true || echo false)")

          COUNTS=$(python3 -c '
          import json
          d = json.load(open("test_summary.json", encoding="utf-8"))
          t = d.get("totals", {})
          total = int(t.get("tests", 0))
          failed = int(t.get("failed", 0))
          skipped = int(t.get("skipped", 0))
          print(total, total - failed - skipped)
          ')
          read -r TOTAL PASSED <<< "$COUNTS"
          [ -n "${TOTAL:-}" ] || { TOTAL=0; PASSED=0; }

          # 阈值保持现状（33%），整数截断问题见待确认项 Q3
          if [ "$TOTAL" -gt 0 ] && [ "$PASSED" -ge $((TOTAL / 3)) ]; then
            PASS_THIRD=true
          else
            PASS_THIRD=false
          fi
          TEST_OK=$(gate "$TESTS_ENABLED" "$PASS_THIRD")
          PASS_BELOW_75=$(python3 -c "print('true' if $PASSED * 4 < $TOTAL * 3 else 'false')")

          ANY_INST_FAILED=false
          [ "$INST_WIN" = "true" ] || ANY_INST_FAILED=true
          [ "$INST_MACOS" = "true" ] || ANY_INST_FAILED=true

          CAN_PUBLISH=true
          for v in "$BUILD_LINUX" "$BUILD_WIN" "$BUILD_MACOS" \
                   "$INST_WIN" "$INST_MACOS" "$EXT_OK" "$TEST_OK"; do
            [ "$v" = "true" ] || CAN_PUBLISH=false
          done

          PRERELEASE=false
          TAG="${{ inputs.version }}"
          if [ "$CAN_PUBLISH" = "true" ]; then
            if [ "$PASS_BELOW_75" = "true" ] || [ "$ANY_INST_FAILED" = "true" ]; then
              PRERELEASE=true
              case "$TAG" in
                *-beta) : ;;
                *) TAG="$TAG-beta" ;;
              esac
            fi
          fi

          REASONS=""
          SKIPPED=""
          [ "$LINUX_ENABLED" = "true" ]   || SKIPPED+=" Linux 编译（未启用）;"
          [ "$WIN_ENABLED" = "true" ]     || SKIPPED+=" Windows 编译（未启用）;"
          [ "$MACOS_ENABLED" = "true" ]   || SKIPPED+=" macOS 编译（未启用）;"
          [ "$EXT_ENABLED" = "true" ]     || SKIPPED+=" VS Code 插件（未启用）;"
          [ "$TESTS_ENABLED" = "true" ]   || SKIPPED+=" 测试（未启用）;"
          [ "$BUILD_LINUX" = "true" ] || REASONS+=" Linux 编译失败;"
          [ "$BUILD_WIN" = "true" ]   || REASONS+=" Windows 编译失败;"
          [ "$BUILD_MACOS" = "true" ] || REASONS+=" macOS 编译失败;"
          [ "$INST_WIN" = "true" ]    || REASONS+=" Windows installer 失败;"
          [ "$INST_MACOS" = "true" ]  || REASONS+=" macOS installer 失败;"
          [ "$INST_LINUX" = "true" ]  || REASONS+=" Linux installer 失败(允许，触发降级);"
          [ "$EXT_OK" = "true" ]      || REASONS+=" VS Code 插件构建失败;"
          [ "$TEST_OK" = "true" ]     || REASONS+=" 测试通过量不足总量 1/3 ($PASSED/$TOTAL);"

          {
            echo "can_publish=$CAN_PUBLISH"
            echo "prerelease=$PRERELEASE"
            echo "tag=$TAG"
            echo "total=$TOTAL"
            echo "passed=$PASSED"
            echo "reasons=$REASONS"
            echo "skipped=$SKIPPED"
          } >> "$GITHUB_OUTPUT"

          echo "Publish gate: can_publish=$CAN_PUBLISH prerelease=$PRERELEASE tag=$TAG passed=$PASSED/$TOTAL"
          [ -n "$REASONS" ] && echo "Reasons:$REASONS" || true
          [ -n "$SKIPPED" ] && echo "::notice::Not enabled (neutral, not blocking):$SKIPPED" || true
```

**（c）`Create GitHub Release` 去掉 `hashFiles` 守卫**

```yaml
      - name: Create GitHub Release
        if: ${{ steps.gate.outputs.can_publish == 'true' }}
```

**（d）`Publish gate report` 增加一行，让「未启用」在摘要里可见**

在表格的行尾追加：

```yaml
            echo "| Not enabled (neutral, not blocking) | ${{ steps.gate.outputs.skipped }} |"
```

末尾 L973-L976 的判红逻辑**保持原样**（语义见 §4.2）。

两点需在实现时确认（不阻塞本轮，观察一次 run 的日志即可）：

- `release` 作业的 `needs: [build, installer, vscode-extension]` 配合 `if: always() && inputs.create_release`，在被依赖作业 `skipped` 时仍会执行 —— 不需要额外改动。
- `Create GitHub Release` 的 `files:` 里有 `dist/vscode-extension/*.vsix`；插件关闭时该 glob 无匹配。`softprops/action-gh-release` 对未匹配 glob 历史行为是告警而非失败；若本次实测报错，再把该行拆成「插件启用时才追加」的写法（属于 3 行内的兜底，不改变门禁语义）。

### 4.4 门禁夹具矩阵（本机已实测 10/10 通过，可原样交给测试工程师）

在任意有 `bash` + `python3` 的机器（含本沙箱，**不需要编译器**）执行：

1. 用附录 A 的抽取脚本把 `Evaluate publish gate` 的 `run:` 主体抽成 `/tmp/gate_extracted.sh`；
2. 造 `dist/` 与 `test_summary.json` 夹具，用环境变量驱动，断言 `can_publish / prerelease / tag`；
3. 表里的「退出码」是**合成结果**：门禁步骤本身只产出 outputs，判红由保留原样的 L973-L976（`can_publish != true` → `::error::` + `exit 1`）决定。本地断言时在抽取脚本末尾追加下面 4 行即可等价复现（本节 10 个场景均按此实测通过）：

```bash
if [ "$CAN_PUBLISH" != "true" ]; then
  echo "::error::Publish conditions not met (see Publish gate report)"
  exit 1
fi
```

| 场景 | 输入 | 期望 |
| --- | --- | --- |
| A | 三平台 + 扩展 + 测试全启用，119/119 通过 | `can_publish=true` `prerelease=false` `tag=v0.1.0` 退出 0 |
| B | `create_release=true` + `publish_extension=false`（`VSCE_RESULT=skipped`） | `can_publish=true` 退出 0（**修复前永假**） |
| C | `create_release=true` + `run_tests=false`（无报告，`TOTAL=0`） | `can_publish=true` 退出 0（**修复前永假**） |
| D | 扩展启用但 `VSCE_RESULT=failure` | `can_publish=false` 退出 1 |
| E | 测试启用但 0/119 通过 | `can_publish=false` 退出 1 |
| F | 仅 Linux（`build_windows=false`、`build_macos=false`） | `can_publish=true` 退出 0 |
| G | 通过率 50%（>1/3 且 <75%） | `can_publish=true` `prerelease=true` `tag=v0.1.0-beta` 退出 0 |
| H | `TOTAL=2` `PASSED=0`（现实现） | `can_publish=true` `tag=v0.1.0-beta` 退出 0 → **这就是 Q3 的截断缺陷证据** |
| I | 扩展关闭 + macOS installer 缺失 | `can_publish=false` 退出 1（已启用项失败必须判红） |
| J | Windows 已启用但 `staged-windows-latest` 缺失 | `can_publish=false` 退出 1 |

---

## 5. R2 删除已入库的调试产物 `.attachments/`

**现状**：`git ls-files .attachments` 有 2 个文件，均已被 tracked：

- `.attachments/file_c6lgbepfq69edu-114b298f/file_c6lgbepfq69edu_logs_143569773119.zip`（161,999 B）
- `.attachments/file_ninqr_5jqiduop-767bd07c/file_ninqr_5jqiduop_Run $env_P....txt`（148,923 B / 799 行）

**做法**

```bash
git rm -r .attachments
```

`git rm -r` 会同时删索引与工作区副本。该目录是调试日志中转目录，后续还会被工具重新生成，因此必须配 ignore：在 `.gitignore` 的「手动下载的 CI 发布产物」段之后追加

```gitignore
# Agent/调试工具上传的附件中转目录（CI 日志等，不入库）
.attachments/
```

**不要**改成 `git rm --cached`（那只是让文件留在工作区继续被误提交）。

**验收**：`git ls-files .attachments | wc -l` 为 0；`git check-ignore -v .attachments/whatever` 命中 `.gitignore:/.attachments/`；`git status` 干净。

---

## 6. R3 补 CRLF 测试基准（让 F2 的修复可见）

### 6.1 为什么必须配 `.gitattributes`

仓库当前**没有任何 `.gitattributes`**，121 个 `.vt` 全是 LF。直接把一个 CRLF 文件 `git add` 进去，Blob 会被规范化为 LF，checkout 出来还是 LF —— 用例会静默退化成 `err_lex` 的重复品，什么都锁不住。

采用 `text eol=crlf`（**不要用 `-text`**）：

| 方案 | 库内 Blob | 检出结果 | `git diff` | 评价 |
| --- | --- | --- | --- | --- |
| `text eol=crlf`（推荐） | LF | **任何平台都是 CRLF** | 可读文本 diff | 推荐：即使有人把文件重写成 LF，checkout 仍强制 CRLF，不会失效 |
| `-text`（不推荐） | 真实 CRLF 字节 | CRLF | 显示 `Binary files differ` | 易被编辑器改坏，review 不可读 |

新增仓库根 `.gitattributes`：

```
# CRLF 基准测试源：必须在任何平台（含 Linux/macOS CI）检出为 CRLF，否则
# include/diagnostics.h 的 CR 剥离行为无法被回归锁定。
# 用 eol=crlf 而非 -text：Blob 仍是 LF（diff 可读），checkout 强制 CRLF。
tests/*_crlf.vt text eol=crlf
```

pattern 只覆盖 `*_crlf.vt`，**不要**写成 `*.vt text` 之类的全局规则（会改动现有 121 个文件的行尾行为）。

### 6.2 新增两个文件

`tests/err_lex_crlf.vt`：内容与 `tests/err_lex.vt` 逐行相同，仅行尾换成 CRLF；第 1 行注释改写为「阶段 1.2 错误用例（**CRLF 版基准**：锁定 include/diagnostics.h 的 CR 剥离）」，**保持 1 行、不改变行号**，否则行 3 的诊断位置会变。

`tests/err_lex_crlf.err.expected`：与 `tests/err_lex.err.expected` 内容相同，仅把文件名前缀换成 `err_lex_crlf.vt`，**必须保持 LF**：

```
err_lex_crlf.vt:3:9: error: Unexpected character: '\' (ASCII 92)
  | int b = \;
  |         ^
```

生成命令（避免手敲行尾出错）：

```bash
python3 - <<'PY'
src = open('tests/err_lex.vt','rb').read().replace(b'\r\n', b'\n')
open('tests/err_lex_crlf.vt','wb').write(src.replace(b'\n', b'\r\n'))
exp = open('tests/err_lex.err.expected','rb').read().replace(b'\r\n', b'\n')
open('tests/err_lex_crlf.err.expected','wb').write(
    exp.replace(b'err_lex.vt:', b'err_lex_crlf.vt:'))
PY
```

### 6.3 该用例为什么能锁住 CR 剥离（也说明它的能力边界）

- 词法器把 `\r` 当空白（`src/lexer.cpp` L255），所以 CRLF 源码能正常解析，行/列不变（`err_lex.vt` 为 4 行，`err_lex_crlf.vt` 同样是 4 个 CRLF、0 个裸 LF）。
- 诊断回显行由 `split_source_lines()` 产生，被 `src/main.cpp` L336、`src/codegen/CodeGen.cpp` L10538、`src/interpreter.cpp` L1386（运行期错误）共用 —— **一个前端用例同时覆盖解释器与编译器两个前端**，符合双后端一致性要求。
- **关键耦合**：Windows 的 CRT 文本模式会把诊断里的 `\n` 翻成 `\r\n`；若源码行尾的 `\r` 没被剥离，stderr 上就是 `\r\r\n`。R5 收紧归一化后，`\r\r\n` 单次 `CRLF→LF` 会残留一个 `\r` → **比对失败**。也就是说「R3 用例 + R5 收紧」一起才让 F2 的修复变成回归可测；只做 R3 不做 R5，Windows 上仍然会被旧的「全量删 `\r`」洗掉。
- **能力边界（必须写进验收报告）**：POSIX 的 stderr 没有文本模式翻译，源码行尾的 `\r` 会与行结束的 `\n` 拼成 `\r\n`，单次 `CRLF→LF` 后**无法与真实 CRLF 行尾区分**。因此：
  - **严格锁定只在 Windows job 生效**（正是原始故障平台）；
  - 在 Linux/macOS 上该用例的独立价值是「CRLF 源文件在三端可正常解析且诊断一致」，不是 CR 剥离本身。
  - 若将来需要跨平台严格锁定，唯一干净做法是引入最小 C++ 用例（`#include "diagnostics.h"` 断言 `split_source_lines` 剥掉 `\r`），涉及 `CMakeLists.txt` 新增 target —— **本轮不含**（见 §10 理由），登记为后续。

**验收**：`git ls-files --eol tests/err_lex_crlf.vt` 输出 `i/lf w/crlf attr/text eol=crlf`；字节统计为 `CRLF=4 bareLF=0`；`.err.expected` 为 `i/lf w/lf`；实跑数各平台 +1（Windows 119→120，Linux/macOS 120→121），`skipped` 数不变。

---

## 7. R4 `CodeGen.cpp` 链接驱动改按 basename 判定

**现状**（L10982-L10988）：

```cpp
    const std::string linkCxx = resolve_link_cxx();
    std::string cxxFlags =
        (linkCxx.find("clang++") != std::string::npos)
            ? " -pthread "
            : " -static -static-libgcc -static-libstdc++ -pthread ";
```

问题：`find()` 是**整串子串匹配**，两个方向都错：

1. 路径里偶然出现 `clang++`（如 `C:/tools/clang++stub/g++.exe`）→ 对 g++ 漏加 `-static-libstdc++`；
2. `VORTEX_CXX` 指向 `cc` / `c++` 这类实际是 clang 的软链 → 误加 `-static-libstdc++`，clang 的 libc++ 不吃这套，链接失败。

**做法**：在 `#ifdef _WIN32` 区（`resolve_link_cxx()` 之后、L10654 前后）新增两个 helper，然后把 L10983-L10986 改为调用：

```cpp
// 链接驱动器名判定（Windows）：resolve_link_cxx() 可能返回裸名（clang++）、
// 带引号的绝对路径（"C:/msys64/clang64/bin/clang++.exe"），而 VORTEX_CXX 还可能
// 是「可执行文件 + 参数」的整串。只按「第一个 token 的 basename、大小写不敏感、
// 去掉 .exe」判断，避免路径里偶然出现 clang++ 时误判；指向 clang 的 cc/c++ 软链
// 先归一化再判 basename。
static std::string to_lower_ascii(std::string s) {
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

static std::string link_driver_basename(const std::string& cmd) {
    namespace fs = std::filesystem;
    std::string first = cmd;
    bool inQuote = false;
    for (size_t i = 0; i < first.size(); ++i) {
        if (first[i] == '"') {
            inQuote = !inQuote;
        } else if (!inQuote && (first[i] == ' ' || first[i] == '\t')) {
            first.resize(i);
            break;
        }
    }
    if (first.size() >= 2 && first.front() == '"' && first.back() == '"')
        first = first.substr(1, first.size() - 2);
    std::error_code ec;
    fs::path p(first);
    // 裸名交给 PATH 解析，不能按 CWD 归一化；带路径的才解析软链
    if (p.has_parent_path()) {
        fs::path canon = fs::weakly_canonical(p, ec);
        if (!ec) p = canon;
    }
    std::string name = to_lower_ascii(p.filename().string());
    if (name.size() > 4 && name.compare(name.size() - 4, 4, ".exe") == 0)
        name.erase(name.size() - 4);
    return name;
}

// 只有 clang++ 走 libc++（无 gcc 语义的 -static-libstdc++）；g++/其他一律按
// MinGW GCC 全静态处理。
static bool is_clang_link_driver(const std::string& cmd) {
    return link_driver_basename(cmd) == "clang++";
}
```

```cpp
    const std::string linkCxx = resolve_link_cxx();
    std::string cxxFlags = is_clang_link_driver(linkCxx)
                               ? " -pthread "
                               : " -static -static-libgcc -static-libstdc++ -pthread ";
```

注意：

- `CodeGen.cpp` 全文没有 `cctype`，也没有 `tolower`（已核对），需新增 `#include <cctype>`。
- 只认 `clang++`。**不要**把裸 `clang`（C 驱动）也算进来：用 `clang` 链接 C++ 目标文件本来就需要显式 `-lstdc++/libc++`，不属于本轮要修的故障。
- 该代码块位于 `#else`（`VORTEX_LLD` 未定义）分支内，CI 用 `-DVORTEX_USE_LLD=OFF`，因此 Windows 走的就是这条路径。
- 不做进程探测（不 spawn `X --version`）：链接阶段再起子进程会让构建结果依赖运行时环境，且会拖慢每个 `.vt` 的编译。

**边界确认**：只影响 Windows 非 LLD 链接命令行参数选择；不改目标文件、不改导出符号、不改 `runtime/`、不改双后端任何语义。

---

## 8. R5 收紧 `runtest.ps1` 的策略：只处理 CRLF

**现状**

- L361-L362（correctness / golden 比对）：
  ```powershell
                  $expected = [System.IO.File]::ReadAllText($expPath).Replace("`r`n","`n").Replace("`r","").TrimEnd("`n")
                  $actual   = ([string]$gOut).Replace("`r`n","`n").Replace("`r","").TrimEnd("`n")
  ```
- L397-L406（err 用例归一化 lambdas）：同样 `.Replace("`r`n","`n").Replace("`r","")`。

**问题**：全量删 `\r` 会把两类真实差异洗白 —— (a) 源码行尾 CR 被带进诊断（F2 的故障本身）；(b) 程序输出里孤立 `\r`（进度条式覆盖写）与 LF 的差异。

**做法**：两处都只保留 `CRLF → LF`，删除 `.Replace("`r","")`：

```powershell
                $expected = [System.IO.File]::ReadAllText($expPath).Replace("`r`n","`n").TrimEnd("`n")
                $actual   = ([string]$gOut).Replace("`r`n","`n").TrimEnd("`n")
```

```powershell
                $norm = {
                    param($s)
                    # 只做 CRLF -> LF（含 Windows 文本模式 stderr/stdout 的 \r\n）。
                    # 不再删除孤立 \r：源码行尾 CR 属于真实输出差异，必须暴露；
                    # 源码行的 CR 由 include/diagnostics.h 在源头剥离。
                    $t = ([string]$s).Replace("`r`n", "`n")
                    $t = $t.Replace($workDir + [System.IO.Path]::DirectorySeparatorChar, "")
                    $t = $t.Replace($workDir + "/", "")
                    return $t.TrimEnd("`n")
                }
```

**兼容性核查（已做）**：`tests/` 下 162 个受版本控制文件里，160 个为 `w/lf`、2 个为空文件（`errtest.expected`、`test_mathmod.expected`），**没有任何文件含 `\r` 字节**（逐文件字节扫描已验证），`grep '\\r' tests/*.vt tests/*.expected` 也无命中 —— 收紧后没有现存用例依赖「孤立 `\r` 被删」这一行为。

**风险与处置**：这是本轮**风险最高**的一项。若某个用例在 Windows 上因输出里存在字面 `\r\n`（文本模式下变成 `\r\r\n`）而转红，**必须在源头（诊断/输出格式）修**，不能靠把全量 `\r` 清洗加回来。判别方法见 §13.4。

---

## 9. R6 门禁阈值：只标注，不改数值

- 现状 L804：`if [ "$TOTAL" -gt 0 ] && [ "$PASSED" -ge $((TOTAL / 3)) ]`；L803 的注释声称「`passed >= total/3` ⇔ `passed*3 >= total`」，但 `$((TOTAL / 3))` **整数截断**，二者并不等价：`TOTAL=2, PASSED=0` 时 `0 >= 0` 成立 → **0 通过也能发布**（已用夹具实测，见 §4.4 场景 H：`can_publish=true`，仅降级为 `-beta`）。
- 33% 通过门槛 + `<75%` 或 installer 失败降级 `prerelease + -beta`（L819-L829）是**产品口径**，本轮**不改任何数值**。

**待产品确认（Q1/Q3）**，默认建议：

- Q1「33% 是否就是想要的发布门槛」→ 本轮保持 33%，只记录现状与证据。
- Q3「整数截断」→ 建议本轮修（改成与注释一致的 `[ "$PASSED" -ne 0 ] && [ $((PASSED * 3)) -ge "$TOTAL" ]`），理由：这是**实现与自身注释不一致的缺陷**，不是门槛数值调整；`TOTAL=2/PASSED=0` 发布在语义上无法解释。若产品要求「本轮一个字都不动」，则保留现状并在 Q3 记录为已知缺陷。

---

## 10. R7 范围外两项：明确的含/不含

### 10.1 `vmake/vmake.cpp` L1043-L1066 默认编译器探测 → **本轮不含（保留现状，不扩测）**

- 现状：`VMAKE_CXX_COMPILER` 在 PATH 无 `g++` 时回退 `clang++`（`VMAKE_C_COMPILER` 同理回退 `clang`）；探测函数只拼 `.exe`、忽略 `PATHEXT`、只判 `is_regular_file` 不判可执行位。
- **取舍：本轮不回滚、不扩展、不加测试。** 理由：
  1. 它修的是真实故障（MSYS2 CLANG64 没有 `g++` 时生成的 Ninja 工程在配置阶段就找不到编译器），回滚会让 CI 的 `Smoke test vmake` 在 CLANG64 上重新失效；
  2. 但它是**产品默认行为变更**（用户未显式指定编译器时选谁），与「修 CI」不同范围，且会改变用户工程的可复现性；
  3. 正确做法需要设计（`PATHEXT`、可执行性判定、`--version` 探测、显式报错信息），并配 `vmake/examples` 的探测用例 —— 属于独立需求，塞进「最小修补 + 重跑 CI」会让本次评审范围失控；
  4. 现有 `Smoke test vmake (Windows/Unix)` 是 `continue-on-error: true`，本身不构成回归保护，本轮也不改它的强弱（加强它会直接改变门禁行为，需要单独评审）。
- 后续项（登记，不在本轮）：为 `vmake` 补「PATH 只有 clang 时生成的工程可配置可构建」用例，并把探测改为 `PATHEXT` + 可执行性检查。

### 10.2 `VORTEX_GCC_DIR` 语义被扩成通用工具链根 → **本轮只改注释/文档，不改名**

- 现状：`CodeGen.cpp` L10615-L10628 `resolve_gcc_root()`、L10637-L10653 `resolve_link_cxx()`、L10674-L10690 `gcc_tools_dir()` 三处都把它当「工具链根目录」用（既要 `bin/clang++`，又要 `lib/crt2.o`、`gendef/dlltool`），CI 也按此注入 `C:/msys64/clang64`（`ci.yml` L523）。
- **取舍：本轮不改变量名，只在三处函数头注释统一写明语义**：`$VORTEX_GCC_DIR` = 「运行时/工具链根目录（含 `bin/` 与 `lib/`），与构建 `libvortex_runtime.a` 的工具链同源；名字沿用历史，不表示必须是 GCC」。
- 理由：改名要同步改 CI、`README*`、`USAGE*`、用户脚本，收益仅是名字准确，风险与评审面远大于收益；且 CI 的注入点是发布链路的一部分，本轮不宜再动。改名登记为后续项（可加 `VORTEX_TOOLCHAIN_ROOT` 并保留旧名 alias，需单独评审兼容策略）。
- **不含**：不新增第二个环境变量、不改优先级顺序、不改 `resolve_gcc_root()` 的探测顺序。

---

## 11. R8 补充的两条最小项（已并入 R1 的落点）

1. **三平台全关的输入校验**（`prepare` 作业）：见 §4.3(a)。理由：三开关全关时 `matrix.include` 为空，`build` 会以无意义的「Matrix vector does not contain any values」报错；而且「什么都不构建却走发布门禁」在语义上必须提前拒绝。
2. **「无 zip 即失败」的显式断言**（`Build release zips and test-report bundle` 步骤，替代被移除的 `hashFiles` 守卫）：在该步骤 `ls -la` 之前插入

```bash
          shopt -s nullglob
          zips=(vortex-*.zip)
          if [ ${#zips[@]} -eq 0 ]; then
            echo "::error::No vortex-*.zip was produced; the staged artifacts are missing."
            exit 1
          fi
```

理由：`hashFiles` 守卫会把「门禁说通过但没打包」变成静默的绿；改成硬断言后，这种情况会以明确原因判红，且只保留「绿=已发布」一个含义。

---

## 12. 接口 / 交互变化 与 影响范围

### 12.1 对使用者可见的变化

| 变化 | 对象 | 说明 |
| --- | --- | --- |
| `publish_extension=false` 不再阻塞发布 | workflow 使用者 | 之前该组合下 release 永不创建且 workflow 判红；修补后 release 正常创建，摘要里标注「VS Code 插件（未启用）」 |
| `run_tests=false` 不再阻塞发布 | workflow 使用者 | 门禁把「测试未启用」当中性；`total=0` 会写进 gate 报告与 release notes（release notes 由 `test_summary.md` 生成，会明确写出无测试） |
| `build_*` 任一关闭不再导致门禁永假 | workflow 使用者 | 只对已启用平台要求编译/installer 成功 |
| 三平台全关 → 立即失败并给出可读原因 | workflow 使用者 | 新增校验 |
| `can_publish=true` ⇔ 一定创建 release | 维护者 | 移除 `hashFiles` 写保护；无 zip 改为硬失败 |
| Windows 上 `err_*` 的 stderr 源码回显行不再带 `\r` | CLI 用户 | 这是 F2 修复的直接效果，属预期 |
| 测试数 +1（Windows 119→120，Linux/macOS 120→121） | CI / 本地 | 新增 `err_lex_crlf` |
| Windows 链接驱动判定按 basename | 使用 `VORTEX_CXX` 的用户 | `VORTEX_CXX` 指向 clang 的 `cc`/`c++` 软链时，链接参数由「全静态」变为 `-pthread`（依赖打包收集 DLL），与本仓库 CLANG64 打包策略一致 |
| `tests/*_crlf.vt` 强制 CRLF 检出 | 开发者 | 该 pattern 下 git diff 显示 LF 归一内容，编辑不会破坏用例 |

### 12.2 影响范围矩阵

| 区域 | 受影响 | 说明 |
| --- | --- | --- |
| 解释器 `vortex` 语义 | 否 | 除错误信息的行尾 CR（F2 修复目标）外无变化 |
| 编译器 `vtcc` 生成代码 | 否 | R4 只改**链接命令行参数选择** |
| 双后端一致性 | 加强 | R3 的 err 基准要求 interp / vtcc / vtcc `--debug` 三端 stderr 一致 |
| `runtime/` C ABI | 否 | 未触碰 |
| `compile_commands.json` / `.vortex-deps` | 否 | 未触碰 |
| 三个平台 build job | 是 | 新增 1 个用例；R5 改变比对口径 |
| release job | 是 | 门禁语义、创建条件、摘要 |
| `vmake` | 否 | 本轮不改（§10.1） |

---

## 13. 验收标准

### 13.1 分层：静态可验证 vs 必须完整 CI

本机沙箱实测环境：**有** `git`、`bash`、`python3`；**没有** `g++`、`clang++`、`cmake`、`ninja`、`pwsh`、`pyyaml`。因此：

| 项 | 静态可验证（本机可做，无需编译器） | 必须完整 CI |
| --- | --- | --- |
| R1 | 抽取 gate 脚本做 `bash -n` + 10 场景夹具矩阵（§4.4） | 真实 dispatch：`create_release=true`+`publish_extension=false` 能建出 release；`run_tests=false` 组合不判红 |
| R2 | `git ls-files` / `git check-ignore` | 无 |
| R3 | `git ls-files --eol`、字节统计、与 `err_lex` 的内容 diff | Windows job 用例通过（严格锁定）；三平台 `tests` 数各 +1 |
| R4 | 不可：无编译器，只能做代码评审 | Windows 全量 `vtcc` 用例绿；`g++ failed (code 1)` 与 `std::codecvt` 不再出现 |
| R5 | 不可完整验证：无 `pwsh`，只能做文本断言 | Windows 全量套件绿（**最高风险项**） |
| R6 | 文档评审（不改代码） | 无 |
| R8 | 夹具（场景 F 覆盖平台裁剪；可用空 `dist/` 验证 zip 断言的报错文案） | 空 `dist/` 时 release job 以明确原因判红 |

### 13.2 单次完整 CI 的通过判据（一次跑完，全部满足）

1. `build` 三平台矩阵全绿；Windows 的 120 个用例全绿，**日志中不再出现** `g++ failed (code 1)` 与 `undefined reference to std::codecvt`。
2. 三平台 `report-*.xml` 的 `tests` 属性相比修补前各自 +1（Windows 120、Linux/macOS 121），`skipped` 与修补前一致；`failures=0`。
3. `vscode-extension` 作业按输入执行/跳过，`release` 作业绿。
4. 摘要里的 Publish gate 报告：`Decision: can_publish=true`，`Not enabled` 行正确列出被关闭的输入。
5. `test-reports.zip` 内含三平台报告；release 资产含 `vortex-*.zip`、`vmake-*.zip`、installer、`test_summary.md`。

### 13.3 解释器输出与编译器输出的互校口径（必须沿用，不可放宽）

runner 已内置双后端互校，本轮不得改弱：

- **correctness（`.expected`）**：`vortex` 退出 0 且 stdout == `.expected`（`runtest.ps1` L263-L375）；随后 `vtcc` 编译运行、`vtcc --debug` 编译运行的 **stdout 与退出码必须与解释器逐字节相同**（golden 分支 L508-L616）。
- **error（`.err.expected`）**：`vortex`、`vtcc`、`vtcc --debug` 三者退出码相同且 ∈ [1,127]（非信号崩溃），stderr 去掉 tests 目录前缀并 CRLF→LF 后 **三者相等且等于 `.err.expected`**（L377-L480）。
- **新增用例**：`err_lex_crlf` 同时覆盖解释器前端与 `vtcc` 前端；`err_lex.err.expected` 为 oracle，因此「两个后端 + 独立期望文件」三方对账。

手动互校（单个用例，CI 之外复现，Windows 需先 `set PATH=C:\msys64\clang64\bin;C:\msys64\usr\bin;%PATH%` 并 `set VORTEX_GCC_DIR=C:/msys64/clang64`）：

```bash
# 解释器
bin/vortex tests/err_lex_crlf.vt  >/tmp/i.out 2>/tmp/i.err; echo "interp rc=$?"
# 编译器（前端报错，链接不会发生）
bin/vtcc   tests/err_lex_crlf.vt -o /tmp/x.exe >/tmp/c.out 2>/tmp/c.err; echo "vtcc rc=$?"
# 归一并比对（把 \r\n 统一成 \n）
python3 - <<'PY'
import io
i = open('/tmp/i.err','rb').read().replace(b'\r\n', b'\n').decode('utf-8', 'replace')
c = open('/tmp/c.err','rb').read().replace(b'\r\n', b'\n').decode('utf-8', 'replace')
print('IDENTICAL' if i == c else 'DIFF\n--- interp ---\n%s--- vtcc ---\n%s' % (i, c))
PY
```

### 13.4 R5 的定向判别方法（出问题时的定位口径）

Windows 上若某用例转红：

1. 看 `ActualContent` / `ExpectedContent`（runner 已写入 JUnit 报告与 `summarize.py` 输出）；
2. `ActualContent` 中出现形如 `xxx\r`（行尾残留单个 CR）→ 说明该行文案在**源头**没做 CR 剥离，去 `include/diagnostics.h` 或对应输出点修；
3. `ActualContent` 与 `ExpectedContent` 除纯行尾风格外完全相同 → 说明输出流里有字面 `\r\n`（文本模式翻成 `\r\r\n`），在源头改成 `\n`；
4. **禁止**用「把 `.Replace("`r","")` 加回去」的方式让它变绿。

### 13.5 R3 的反向验证（证明基准真的锁得住）

在**临时分支**上做一次变异测试，不进 `main`：

1. 临时注释 `include/diagnostics.h` L29 的 `if (!line.empty() && line.back() == '\r') line.pop_back();`；
2. 手动 dispatch 一次 `ci.yml`（`create_release=false`、`publish_extension=false`、`run_tests=true`）；
3. **期望**：Windows job 的 `err_lex_crlf` 失败（`error_mismatch`，且 ActualContent 里行尾有残留 CR），现有 6 个 `err_*` 也失败（共 7 个 err 用例全红）；Linux/macOS 仍绿（这是 §6.3 说明的平台差异，属于预期）；
4. 恢复改动，重跑，期望全绿。

此验证只需一次额外 workflow run，建议与 §13.2 的正式验证 run 合并评审结论。

---

## 14. 实施顺序、提交切分、回退

| # | commit 内容 | 说明 | 回退方式 |
| --- | --- | --- | --- |
| 1 | R2：删除 `.attachments/` + `.gitignore` 增条目 | 纯清理，零风险 | `git revert` |
| 2 | R3 + R5：CRLF 基准 + `.gitattributes` + 归一化收紧 | 二者语义耦合（见 §6.3），必须同一 commit 或紧邻提交 | 单独 revert；R5 是行为变更的主体 |
| 3 | R4：`CodeGen.cpp` basename 判定 + 三处 `VORTEX_GCC_DIR` 注释 | 独立文件，独立评审 | 单行回退到 `find("clang++")` |
| 4 | R1 + R8：`ci.yml` 门禁、输入校验、创建条件、zip 断言 | 改动集中在 release/prepare 作业 | `git revert`；若线上异常，最小应急：把 `gate()` 改回直接取实际值（等价旧行为）并恢复 `hashFiles` 守卫 |

顺序理由：1→2→3 是「仓库卫生与测试基准先行」，让第 4 步的门禁重跑 CI 时基线已经是干净的（否则新用例与门禁修复混在一次 run 里，失败原因不可分离）。

实施要求：**本地 commit，不 push**（由用户自行 push 后手动 dispatch 完整 CI）。同一 PR 内不要夹带 `compile_commands.json`、`.vortex-deps/`、`bin/`、`dist/`、`*.exe`、`*.o`、`*.vsix`。

---

## 15. 待产品确认 / 待评审决策（本轮不自行改数值）

| ID | 事项 | 现状 | 建议 | 是否阻塞本轮 |
| --- | --- | --- | --- | --- |
| Q1 | 33% 通过门槛 + <75% 降级 `-beta` 是否为期望口径 | L804、L819-L829 | 保持，仅修订注释措辞 | 否 |
| Q2 | `run_tests=false` + `create_release=true` 时是否强制 `prerelease=true` | 修补后按普通 release 发布 | 建议：允许（内部构建场景），但要求 release notes 的「Test status」明确写「本轮未运行测试」 | 否 |
| Q3 | `$((TOTAL / 3))` 整数截断（`TOTAL=2/PASSED=0` 仍可发布） | 与 L803 注释不一致 | 建议本轮修成 `PASSED*3 >= TOTAL` 且要求 `PASSED>0`；若要求零数值改动，则记录为已知缺陷 | 建议是（属缺陷，不属门槛调整） |
| Q4 | 流程：作者 10 秒自合并、无描述无 review | 已发生 | 建议开启 main 分支保护（要求 1 个 review + CI 绿），PR 模板要求写明「双后端一致性验证方式」 | 否（但建议随本修补一起提） |

---

## 附录 A 静态自检命令（本机即可，全部应通过）

```bash
# ---- R2 ----
git ls-files .attachments | wc -l                 # 期望 0
git check-ignore -v .attachments/whatever         # 期望 .gitignore:/.attachments/

# ---- R3 ----
git ls-files --eol tests/err_lex_crlf.vt          # 期望 i/lf  w/crlf  attr/text eol=crlf
git ls-files --eol tests/err_lex_crlf.err.expected   # 期望 i/lf  w/lf
python3 - <<'PY'
src = open('tests/err_lex_crlf.vt','rb').read()
print('CRLF', src.count(b'\r\n'), 'bareLF', src.count(b'\n') - src.count(b'\r\n'))
PY                                                # 期望 CRLF 4 bareLF 0

# ---- R1：抽取 gate 主体做语法检查（无需编译器）----
python3 - <<'PY'
import re
y = open('.github/workflows/ci.yml', encoding='utf-8').read()
body = y.split('- name: Evaluate publish gate')[1].split('- name: Generate release notes')[0]
out, started = [], False
for ln in body.splitlines():
    if re.match(r'\s*run: \|', ln):
        started = True; continue
    if started:
        if ln.strip() == '':
            out.append(''); continue
        if len(ln) - len(ln.lstrip()) < 10:
            break
        out.append(ln[10:])
open('/tmp/gate_extracted.sh','w',encoding='utf-8').write('\n'.join(out) + '\n')
print('lines:', len(out))
PY
bash -n /tmp/gate_extracted.sh                    # 期望静默通过

# ---- R1：确认回归守卫已移除、中性化已就位 ----
grep -n "hashFiles('dist/\*.zip')" .github/workflows/ci.yml   # 期望无输出
grep -c '=$(gate "' .github/workflows/ci.yml                  # 期望 8（3 编译 + 3 installer + 插件 + 测试）

# ---- R5：确认全量 CR 清洗已移除 ----
grep -n 'Replace("`r","")' tests/runtest.ps1                 # 期望无输出

# ---- R4：确认子串匹配已移除 ----
grep -n 'linkCxx.find("clang++")' src/codegen/CodeGen.cpp    # 期望无输出
```

> `bash -n` 只能证明 shell 语法；PowerShell（`runtest.ps1`）与 C++（`CodeGen.cpp`）在本机**无法**做语法/编译验证，必须靠 CI。

## 附录 B 夹具复现（对应 §4.4，供测试工程师）

```bash
# 造一个最小 dist/：三平台制品 + 两个 installer + test_summary.json
rm -rf /tmp/gate && mkdir -p /tmp/gate/dist && cd /tmp/gate
mkdir -p dist/staged-ubuntu-latest/vortex  dist/staged-windows-latest/vortex  dist/staged-macos-latest/vortex
touch dist/staged-ubuntu-latest/vortex/vortex dist/staged-macos-latest/vortex/vortex \
      dist/staged-windows-latest/vortex/vortex.exe
mkdir -p dist/installer-windows-latest dist/installer-macos-latest
echo x > dist/installer-windows-latest/a.exe; echo x > dist/installer-macos-latest/a.dmg
printf '{"totals":{"tests":119,"failed":0,"skipped":0}}\n' > test_summary.json

# 场景 B：扩展关闭（应 can_publish=true, rc=0）
: > gh_out.txt
LINUX_ENABLED=true WIN_ENABLED=true MACOS_ENABLED=true \
EXT_ENABLED=false TESTS_ENABLED=true VSCE_RESULT=skipped \
GITHUB_OUTPUT=$PWD/gh_out.txt bash /tmp/gate_extracted.sh; echo "rc=$?"
grep -E '^(can_publish|skipped)=' gh_out.txt
```

## 附录 C 本轮明确「不做」的清单

- 不回滚 PR #4 的 `resolve_link_cxx()` 与 CR 剥离。
- 不改 33% / 75% 门槛数值（Q1/Q3 待确认）。
- 不改 `vmake` 默认编译器探测（§10.1）。
- 不重命名 `VORTEX_GCC_DIR`（§10.2）。
- 不引入 C++ 单元测试框架 / CMake 新 target（§6.3 的跨平台严格锁定登记为后续）。
- 不给 `runtest.ps1` 增加 `-Filter`（单用例验证用 §13.3 的手动命令）。
- 不改测试发现规则（仍为 `tests/*.vt`）、不改 `summarize.py` / `per_os_summary.py`。
- 不 push、不创建 PR、不手动 dispatch CI（由用户执行）。
