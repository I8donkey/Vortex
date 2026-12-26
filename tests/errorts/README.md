# 编译期错误用例（S4/S7）

`tests/runtest.ps1` 只能校验"退出码 0 + stdout"，无法表达"必须编译失败"。因此编译期错误用独立的用例目录承载：

- 文件名后缀用 **`.vtcase`**（不是 `.vt`），不会被 `Get-ChildItem -Filter *.vt` 发现；
- `<name>.err` 为期望的 stderr 片段清单：**每行一个子串，全部必须命中**，`#` 开头的行是注释；
- 运行器 `tests/errorts/run_err.py`（S7/V1.1，尚未实现）对 `bin/vortex` 与 `bin/vtcc` 各跑一次，断言：
  1. 退出码 ≠ 0；
  2. stderr 命中 `.err` 中的全部片段；
  3. 两侧报错行号一致（若 `.err` 含 `@L<n>` 形式的行号断言，则额外比对）。

> 该脚本为新增工具，不修改 `runtest.ps1` 的既有行为；CI 可作为独立步骤接入。

## 用例清单（与 04 章追溯表对应）

| 用例 | 段 | 关键期望片段 |
| --- | --- | --- |
| `op_dup_decl` | S0/S4 | `duplicate operator declaration` |
| `op_dup_alias` | S0/S4 | `duplicate operator declaration`（int/uint 同槽） |
| `op_builtin_bind` | S3/S4 | `fixed precedence` |
| `op_bind_range` | S3 | `bind` + `out of range` |
| `op_bind_conflict` | S3/S4 | `conflicting precedence` |
| `op_bind_none` | S3 | `non-associative operator` |
| `op_forbidden_sym` | S4 | `cannot be overloaded` |
| `op_word_keyword` | S2/S4 | `cannot be used as an operator spelling` |
| `op_postfix_rvalue` | S2 | `requires a variable operand` |
| `op_undeclared_sym` | S1 | `unknown operator` |
| `op_undeclared_word` | S2 | `unknown word operator` |
| `directive_unknown` | S5 | `unknown directive` |
| `directive_unclosed` | S6 | `unterminated` |
| `macro_redefine` | S6 | `different body` |
| `macro_cycle` | S6 | `expansion exceeded` |
| `op_error_directive` | S6 | `$error` 的消息原文 |

本目录已补齐上述 16 条用例；V1.0 由本地差分脚本验证，`run_err.py` 留待 S7。
