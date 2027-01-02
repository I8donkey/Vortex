#!/usr/bin/env python3
"""runtest.ps1（golden 模式）的等价重放 —— 无 pwsh 环境下做双后端互校用。

判定语义严格对齐 tests/runtest.ps1：
  correctness(<n>.expected)  : 解释器 rc=0 且 stdout（CRLF->LF、去尾部换行）与期望相同；
                               再要求 vtcc 与 vtcc --debug 产物的 rc/stdout/stderr 与解释器逐字节相同
  error(<n>.err.expected)    : 解释器 rc∈[1,127] 且 stderr（CRLF->LF、去 tests 目录前缀、去尾部换行）
                               与期望相同；编译阶段失败 = 前端错误，比编译器 stderr；编译成功则比可执行文件 stderr
  golden                     : 解释器 / vtcc / vtcc --debug 三方 rc+stdout+stderr 逐字节相同
平台跳过同 ps1：非 Windows 跳过 test_ffi，Windows 跳过 test_extdef_posix / test_net_posix。
test_extdef_posix 需要的共享库由本脚本按 ps1 的方式现场编译（cc -shared -fPIC）。

用法:
  python3 replay_golden.py <bin目录> <仓库根目录>
  例: python3 replay_golden.py /tmp/pr4/build-llvm/bin /tmp/pr4/repo
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time

TIMEOUT = 120

def norm(s: str, tests_dir: str) -> str:
    s = s.replace("\r\n", "\n")
    s = s.replace(tests_dir + os.sep, "").replace(tests_dir + "/", "")
    return s.rstrip("\n")

def run(cmd, cwd):
    try:
        p = subprocess.run(cmd, cwd=cwd, timeout=TIMEOUT,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return -1, b"", b"timeout"

def dec(b: bytes) -> str:
    return b.decode("utf-8", "surrogateescape")

def read(p: str) -> str:
    with open(p, "rb") as fh:
        return dec(fh.read())

def build_extdef_helper(tests_dir: str) -> None:
    src = os.path.join(tests_dir, "extdef_posix.c")
    if not os.path.exists(src):
        return
    so = os.path.join(tests_dir, "libextdef_posix.so.1")
    if os.path.exists(so):
        return
    cc = os.environ.get("CC", "cc")
    flags = ["-dynamiclib"] if os.uname().sysname == "Darwin" else ["-shared", "-fPIC"]
    subprocess.run([cc] + flags + ["-o", so, src], check=False)

def main() -> int:
    bindir = os.path.abspath(sys.argv[1])
    root = os.path.abspath(sys.argv[2])
    tests_dir = os.path.join(root, "tests")
    interp = os.path.join(bindir, "vortex")
    vtcc = os.path.join(bindir, "vtcc")
    for p in (interp, vtcc):
        if not os.path.exists(p):
            print(f"[ERROR] 缺少构建产物: {p}")
            return 2
    skipped = {"test_ffi"} if os.name != "nt" else {"test_extdef_posix", "test_net_posix"}
    if "test_extdef_posix" not in skipped:
        build_extdef_helper(tests_dir)

    outdir = tempfile.mkdtemp(prefix="golden-")
    names = sorted(f[:-3] for f in os.listdir(tests_dir) if f.endswith(".vt"))
    results = []
    t0 = time.time()
    for name in names:
        if name in skipped:
            results.append((name, "skipped", ""))
            continue
        vt = os.path.join(tests_dir, name + ".vt")
        exe, dbg = os.path.join(outdir, name), os.path.join(outdir, name + ".dbg")
        ic, io, ie = run([interp, vt], tests_dir)
        if ic < 0:
            results.append((name, "timeout", ""))
            continue
        exp_path = os.path.join(tests_dir, name + ".expected")
        err_path = os.path.join(tests_dir, name + ".err.expected")
        if os.path.exists(exp_path):
            if ic != 0 or norm(dec(io), tests_dir) != norm(read(exp_path), tests_dir):
                results.append((name, "expected_mismatch", f"rc={ic}"))
                continue
            kind = "correctness"
        elif os.path.exists(err_path):
            want = norm(read(err_path), tests_dir)
            if not (0 < ic < 128 and norm(dec(ie), tests_dir) == want):
                results.append((name, "error_mismatch_interp", f"rc={ic}"))
                continue
            kind = "error"
        else:
            kind, want = "golden", None

        ok = True
        for extra in ([], ["--debug"]):
            out = dbg if extra else exe
            cc, co, ce = run([vtcc, "build", vt, "-o", out] + extra, tests_dir)
            suffix = "_dbg" if extra else ""
            if kind == "error":
                if cc != 0:
                    if not (cc == ic and 0 < cc < 128 and norm(dec(ce), tests_dir) == want):
                        results.append((name, "error_mismatch_cc" + suffix, f"rc={cc}"))
                        ok = False
                else:
                    rc, ro, re_ = run([out], tests_dir)
                    if not (rc == ic and 0 < rc < 128 and norm(dec(re_), tests_dir) == want):
                        results.append((name, "error_mismatch_run" + suffix, f"rc={rc}"))
                        ok = False
            else:
                if cc != 0:
                    results.append((name, "cc_compile_fail" + suffix, f"rc={cc}"))
                    ok = False
                else:
                    rc, ro, re_ = run([out], tests_dir)
                    if (rc, ro, re_) != (ic, io, ie):
                        results.append((name, "cc_output_mismatch" + suffix, f"rc={rc} vs {ic}"))
                        ok = False
            for p in (exe, dbg):
                if os.path.exists(p):
                    os.remove(p)
            if not ok:
                break
        if ok:
            results.append((name, "ok", kind))

    shutil.rmtree(outdir, ignore_errors=True)
    counts = {}
    for _, s, _ in results:
        counts[s] = counts.get(s, 0) + 1
    for n, s, d in results:
        if s not in ("ok", "skipped"):
            print(f"FAIL {n}: {s} {d}")
    print("\n--- 汇总 ---")
    for k in sorted(counts):
        print(f"{k}: {counts[k]}")
    ran = sum(v for k, v in counts.items() if k != "skipped")
    bad = ran - counts.get("ok", 0)
    print(f"TOTAL_RUN={ran} OK={counts.get('ok',0)} FAILURES={bad} 用时={time.time()-t0:.0f}s")
    return 1 if bad else 0

if __name__ == "__main__":
    sys.exit(main())
