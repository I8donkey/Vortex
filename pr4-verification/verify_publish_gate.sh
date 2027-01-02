#!/usr/bin/env bash
# ============================================================
# PR #4 发布门禁夹具矩阵 A–K 独立复跑（不依赖网络、编译器、pwsh）
#
# 用法:
#   bash verify_publish_gate.sh <Vortex 仓库根目录>
#   例: bash verify_publish_gate.sh /tmp/pr4/repo
#
# 做法:
#   1) 从 .github/workflows/ci.yml 抽出 `Evaluate publish gate` 的 run: 主体；
#   2) 把 GitHub Actions 的 ${{ inputs.version }} 替换为可注入变量（GH 在运行前会做
#      同样的文本替换，本地必须等价处理，否则 bash 报 bad substitution）；
#   3) 在脚本末尾追加与 ci.yml `Publish gate report` 等价的判红逻辑；
#   4) 用 dist/ + test_summary.json 夹具逐场景断言 can_publish / prerelease / tag / rc。
# ============================================================
set -uo pipefail
REPO=${1:?用法: bash verify_publish_gate.sh <Vortex 仓库根目录>}
REPO=$(cd "$REPO" && pwd)
WORK=$(mktemp -d /tmp/pr4gate.XXXXXX)
GATE="$WORK/gate_extracted.sh"
PASS=0; FAIL=0

python3 - "$REPO/.github/workflows/ci.yml" "$GATE" <<'PY'
import re, sys
y = open(sys.argv[1], encoding='utf-8').read()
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
text = '\n'.join(out).replace('${{ inputs.version }}', '${VERSION_INPUT:-v0.1.0}')
with open(sys.argv[2], 'w', encoding='utf-8') as fh:
    fh.write(text + '\n')
PY
cat >> "$GATE" <<'EOF'
# 与 ci.yml `Publish gate report` 末尾等价的判红逻辑
if [ "$CAN_PUBLISH" != "true" ]; then
  echo "::error::Publish conditions not met (see Publish gate report)"
  exit 1
fi
EOF
bash -n "$GATE" || { echo "门禁脚本语法检查失败"; exit 1; }

mkfull() { # $1=目录 $2=test_summary.json 内容
  local d=$1
  rm -rf "$d"; mkdir -p "$d/dist"
  mkdir -p "$d/dist/staged-ubuntu-latest/vortex" "$d/dist/staged-windows-latest/vortex" "$d/dist/staged-macos-latest/vortex"
  touch "$d/dist/staged-ubuntu-latest/vortex/vortex" \
        "$d/dist/staged-macos-latest/vortex/vortex" \
        "$d/dist/staged-windows-latest/vortex/vortex.exe"
  for os in ubuntu-latest windows-latest macos-latest; do
    mkdir -p "$d/dist/installer-$os"; echo x > "$d/dist/installer-$os/a.pkg"
  done
  printf '%s\n' "$2" > "$d/test_summary.json"
}
run_gate() { local d=$1; shift; : > "$d/gh_out.txt"
  ( cd "$d" && env "$@" GITHUB_OUTPUT="$d/gh_out.txt" bash "$GATE" >"$d/stdout.log" 2>&1 ); RC=$?; }
check() { local got; got=$(grep -m1 "^$2=" "$CUR/gh_out.txt" | cut -d= -f2-)
  if [ "$got" = "$3" ]; then echo "  ok   $1: $2=$got"; PASS=$((PASS+1));
  else echo "  FAIL $1: $2=$got (期望 $3)"; FAIL=$((FAIL+1)); fi; }
checkrc() { if [ "$RC" = "$2" ]; then echo "  ok   $1: rc=$RC"; PASS=$((PASS+1));
  else echo "  FAIL $1: rc=$RC (期望 $2)"; FAIL=$((FAIL+1)); sed -n '1,10p' "$CUR/stdout.log" | sed 's/^/       /'; fi; }

J119='{"totals":{"tests":119,"failed":0,"skipped":0}}'
JZERO='{"totals":{"tests":0,"failed":0,"skipped":0}}'
JALLE='{"totals":{"tests":119,"failed":119,"skipped":0}}'
J50='{"totals":{"tests":119,"failed":60,"skipped":0}}'
J2E='{"totals":{"tests":2,"failed":2,"skipped":0}}'
ALLTRUE="LINUX_ENABLED=true WIN_ENABLED=true MACOS_ENABLED=true EXT_ENABLED=true TESTS_ENABLED=true"

echo "=== A 全启用 119/119 ==="; CUR=$WORK/A; mkfull "$CUR" "$J119"
run_gate "$CUR" $ALLTRUE VSCE_RESULT=success
checkrc A 0; check A can_publish true; check A prerelease false; check A tag v0.1.0

echo "=== B publish_extension=false (VSCE=skipped) ==="; CUR=$WORK/B; mkfull "$CUR" "$J119"
run_gate "$CUR" LINUX_ENABLED=true WIN_ENABLED=true MACOS_ENABLED=true EXT_ENABLED=false TESTS_ENABLED=true VSCE_RESULT=skipped
checkrc B 0; check B can_publish true; check B prerelease false
grep -q "VS Code 插件（未启用）" "$CUR/gh_out.txt" && { echo "  ok   B: skipped 列出插件"; PASS=$((PASS+1)); } || { echo "  FAIL B: skipped 未列插件"; FAIL=$((FAIL+1)); }

echo "=== C run_tests=false (totals 0) ==="; CUR=$WORK/C; mkfull "$CUR" "$JZERO"
run_gate "$CUR" LINUX_ENABLED=true WIN_ENABLED=true MACOS_ENABLED=true EXT_ENABLED=true TESTS_ENABLED=false VSCE_RESULT=success
checkrc C 0; check C can_publish true; check C total 0

echo "=== D 扩展启用但构建失败 ==="; CUR=$WORK/D; mkfull "$CUR" "$J119"
run_gate "$CUR" $ALLTRUE VSCE_RESULT=failure
checkrc D 1; check D can_publish false

echo "=== E 测试启用但 0/119 ==="; CUR=$WORK/E; mkfull "$CUR" "$JALLE"
run_gate "$CUR" $ALLTRUE VSCE_RESULT=success
checkrc E 1; check E can_publish false

echo "=== F 仅 Linux ==="; CUR=$WORK/F; mkfull "$CUR" "$J119"
rm -rf "$CUR/dist/staged-windows-latest" "$CUR/dist/staged-macos-latest" "$CUR/dist/installer-windows-latest" "$CUR/dist/installer-macos-latest"
run_gate "$CUR" LINUX_ENABLED=true WIN_ENABLED=false MACOS_ENABLED=false EXT_ENABLED=true TESTS_ENABLED=true VSCE_RESULT=success
checkrc F 0; check F can_publish true; check F prerelease false

echo "=== G 通过率 50% -> prerelease + -beta ==="; CUR=$WORK/G; mkfull "$CUR" "$J50"
run_gate "$CUR" $ALLTRUE VSCE_RESULT=success
checkrc G 0; check G can_publish true; check G prerelease true; check G tag v0.1.0-beta

echo "=== H TOTAL=2 PASSED=0（Q3 截断，已知待决）==="; CUR=$WORK/H; mkfull "$CUR" "$J2E"
run_gate "$CUR" $ALLTRUE VSCE_RESULT=success
checkrc H 0; check H can_publish true; check H prerelease true; check H tag v0.1.0-beta

echo "=== I 扩展关闭 + macOS installer 缺失 ==="; CUR=$WORK/I; mkfull "$CUR" "$J119"
rm -rf "$CUR/dist/installer-macos-latest"
run_gate "$CUR" LINUX_ENABLED=true WIN_ENABLED=true MACOS_ENABLED=true EXT_ENABLED=false TESTS_ENABLED=true VSCE_RESULT=skipped
checkrc I 1; check I can_publish false

echo "=== J Windows 已启用但 staged 二进制缺失 ==="; CUR=$WORK/J; mkfull "$CUR" "$J119"
rm -f "$CUR/dist/staged-windows-latest/vortex/vortex.exe"
run_gate "$CUR" $ALLTRUE VSCE_RESULT=success
checkrc J 1; check J can_publish false

echo "=== J3 补充：Linux installer 缺失 -> 仅降级不判红 ==="; CUR=$WORK/J3; mkfull "$CUR" "$J119"
rm -rf "$CUR/dist/installer-ubuntu-latest"; mkdir -p "$CUR/dist/installer-ubuntu-latest"
run_gate "$CUR" $ALLTRUE VSCE_RESULT=success
checkrc J3 0; check J3 can_publish true; check J3 prerelease true

echo "=== K 补充：无 vortex-*.zip 硬断言 / 三平台全关校验 ==="
K=$WORK/K; mkdir -p "$K/dist"; cd "$K/dist"
python3 - "$REPO/.github/workflows/ci.yml" "$WORK/zip_assert.sh" <<'PY'
import sys
y = open(sys.argv[1], encoding='utf-8').read()
body = y.split('- name: Build release zips')[1].split('- name: Collect commit log')[0]
lines = body.splitlines()
idx = [i for i, l in enumerate(lines) if 'zips=(vortex-*.zip)' in l][0]
open(sys.argv[2], 'w', encoding='utf-8').write('\n'.join(l[10:] for l in lines[idx-1:]) + '\n')
PY
bash "$WORK/zip_assert.sh" >/dev/null 2>&1; RC=$?; checkrc K-empty-dist 1
touch vortex-linux.zip; bash "$WORK/zip_assert.sh" >/dev/null 2>&1; RC=$?; checkrc K-with-zip 0

python3 - "$REPO/.github/workflows/ci.yml" "$WORK/validate_platform.sh" <<'PY'
import re, sys
y = open(sys.argv[1], encoding='utf-8').read()
body = y.split('- name: Validate platform selection')[1].split('  vscode-extension:')[0]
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
text = '\n'.join(out)
for k, v in (('build_linux', 'LINUX'), ('build_windows', 'WIN'), ('build_macos', 'MACOS')):
    text = text.replace('${{ inputs.%s }}' % k, '${%s:-true}' % v)
open(sys.argv[2], 'w', encoding='utf-8').write(text + '\n')
PY
( cd "$WORK" && LINUX=false WIN=false MACOS=false bash validate_platform.sh >/dev/null 2>&1 ); RC=$?; checkrc K-all-platforms-off 1
( cd "$WORK" && LINUX=false WIN=true MACOS=false bash validate_platform.sh >/dev/null 2>&1 ); RC=$?; checkrc K-one-platform-on 0

echo
echo "夹具目录保留在 $WORK （可查看各场景 gh_out.txt / stdout.log）"
echo "===== 汇总: PASS=$PASS FAIL=$FAIL ====="
[ "$FAIL" -eq 0 ]
