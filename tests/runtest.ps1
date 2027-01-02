# ============================================================
# runtest.ps1 - Vortex tests: correctness (.expected) + golden (interp vs compiled)
# Multi-process parallel using built-in Start-Job.
#
# Usage:
#     powershell -ExecutionPolicy Bypass -File tests\runtest.ps1 [-j N] [-v] [-a] [-t 20]
#
# Test discovery:
#   Every tests/<name>.vt is a candidate. How it is verified:
#     * If tests/<name>.expected exists -> CORRECTNESS test.
#         The interpreter must exit 0 and its stdout must equal the
#         .expected file content (CRLF-insensitive, trailing-newline-insensitive).
#         Recommended way to add new test cases: drop a Foo.vt + Foo.expected pair.
#     * If tests/<name>.err.expected exists -> ERROR test.
#         Interpreter, vtcc and vtcc (--debug) must all exit non-zero (1..127,
#         matching exit code) and their stderr, with the tests directory stripped
#         and CRLF normalized, must equal the .err.expected content. Runtime error
#         cases are compared on the compiled executables; frontend lex/parse error
#         cases are compared on the compiler's stderr (ROADMAP 1.3). With
#         -InterpOnly only the interpreter is checked.
#     * Else -> GOLDEN test: interpreter vs compiler vs compiler(-debug) must agree.
#   Platform-specific tests (test_ffi / test_extdef_posix / test_net_posix) only
#   run on the platform that can execute them; elsewhere they are reported as
#   skipped on the console and in the JUnit report.
#   The full suite runs by default: every discovered .vt is executed, and outside
#   -InterpOnly correctness tests are compiled with vtcc and vtcc --debug too,
#   so all three ends are compared (the .expected file stays the interpreter's
#   independent oracle). -All is kept only for backwards compatibility with
#   existing command lines.
#
# Timeout: every single run/compile step is killed after -TimeoutSec seconds
#          (default 20) and reported as "run time exceeded", so a hanging test
#          cannot stall the whole suite.
#
# Exit code = number of failures.
# ============================================================
param(
    [Alias('j')]
    [int]$MaxConcurrency = 8,
    [Alias('v')]
    [switch]$Verbose,
    [Alias('a')]
    [switch]$All,
    [Alias('t')]
    [int]$TimeoutSec = 20,
    # Interpreter-only mode: skip vtcc and compare nothing (CI on Linux/macOS).
    [switch]$InterpOnly,
    # Write a JUnit XML report to this path.
    [string]$JUnit = "",
    # Test names to skip (e.g. platform-specific ones).
    [string[]]$Skip = @(),
    # Retries for a failed interpreter run (thread tests are occasionally racy).
    [int]$Retries = 1,
    [switch]$Help
)

$ErrorActionPreference = "Stop"
$isCI = ($env:CI -eq "true")

# Accept both "-Skip a,b" and "-Skip a -Skip b" (comma-separated values come
# through as one string when the script is launched with -File).
$Skip = @($Skip | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim() } | Where-Object { $_ })

if ($Help) {
    Write-Host "runtest.ps1`n"
    Write-Host "Run Vortex tests in parallel.`n"
    Write-Host "  - correctness:  tests/<name>.vt + tests/<name>.expected"
    Write-Host "                  -> assert interp stdout == expected, exit 0."
    Write-Host "  - error:        tests/<name>.vt + tests/<name>.err.expected"
    Write-Host "                  -> assert interp, compiler and compiler (--debug) all fail with matching stderr."
    Write-Host "  - golden:       interp, compiler, compiler (--debug) must agree.`n"
    Write-Host "Options:"
    Write-Host "  -j, -MaxConcurrency <num>   Parallel workers (default: 8)"
    Write-Host "  -t, -TimeoutSec <sec>       Kill a step after N seconds (default: 20)"
    Write-Host "  -v, -Verbose                Show actual build/run commands"
    Write-Host "  -a, -All                    Accepted for compatibility (full suite is default)"
    Write-Host "  -InterpOnly                 Only run the interpreter (no vtcc)"
    Write-Host "  -JUnit <path>               Write a JUnit XML report"
    Write-Host "  -Skip <name[,name...]>      Skip the listed tests"
    Write-Host "  -Retries <n>                Retry a failed interpreter run n times (default: 1)"
    Write-Host "Example:"
    Write-Host "  .\runtest.ps1"
    Write-Host "  .\runtest.ps1 -j 12 -v"
    Write-Host "  .\runtest.ps1 -InterpOnly -a -JUnit report.xml"
    if (-not $isCI) { Write-Host "Press Enter to exit..."; Read-Host }
    exit 0
}

$testsDir = $PSScriptRoot
if (-not $testsDir) {
    Write-Host "[ERROR] `$PSScriptRoot is empty. Cannot determine script directory." -ForegroundColor Red
    if (-not $isCI) { Write-Host "Press Enter to exit..."; Read-Host }
    exit 1
}

$root = Split-Path $testsDir -Parent
Set-Location $testsDir

# --- Platform-aware binary names ---
$isWin = ($env:OS -eq "Windows_NT") -or ([System.Environment]::OSVersion.Platform -eq 'Win32NT')
$exeSuffix = if ($isWin) { ".exe" } else { "" }
$binDir = Join-Path $root "bin"
$cc     = Join-Path $binDir ("vtcc" + $exeSuffix)
$interp = Join-Path $binDir ("vortex" + $exeSuffix)

# Lib-O3 (Windows only): compiled tests that link a DLL need the DLL next to the exe.
if ($isWin) {
    $depDll = Join-Path $binDir "libzlib.dll"
    if (Test-Path $depDll) { Copy-Item $depDll $testsDir -Force -ErrorAction SilentlyContinue }
} else {
    # Binaries extracted from a Windows-made archive lose the exec bit.
    foreach ($p in @($cc, $interp)) {
        if (Test-Path $p) { try { & chmod +x $p 2>$null } catch { } }
    }
}

# 平台专属用例（platform-specific skip）：只在能真正运行它的平台执行，
# 其余平台记为 skipped 并计入 JUnit，而不是"Unix 一律跳过某个用例"。
#   test_ffi           extdef 加载 Windows DLL（libzlib.dll）    -> 仅 Windows
#   test_extdef_posix  runner 现场用 cc 编 .so 后三端跑          -> 仅 POSIX
#   test_net_posix     net POSIX 分支的确定性诊断（https 等）     -> 仅 POSIX（Windows 走 WinHTTP，会真发请求）
$platformSkip = [ordered]@{
    "test_ffi"          = (-not $isWin)
    "test_extdef_posix" = $isWin
    "test_net_posix"    = $isWin
}
foreach ($platName in $platformSkip.Keys) {
    if ($platformSkip[$platName] -and ($Skip -notcontains $platName)) {
        $Skip = @($Skip) + $platName
    }
}

if ($InterpOnly) {
    if (-not (Test-Path $interp)) {
        Write-Host ("[ERROR] Missing interpreter: " + $interp) -ForegroundColor Red
        Write-Host "        Build the project first." -ForegroundColor Red
        if (-not $isCI) { Write-Host "Press Enter to exit..."; Read-Host }
        exit 1
    }
} elseif (-not (Test-Path $cc) -or -not (Test-Path $interp)) {
    Write-Host ("[ERROR] Missing build outputs: " + $cc + " or " + $interp) -ForegroundColor Red
    Write-Host "        Build the project first (or use -InterpOnly)." -ForegroundColor Red
    if (-not $isCI) { Write-Host "Press Enter to exit..."; Read-Host }
    exit 1
}

$ccExe  = Join-Path $testsDir "_cc_{0}.exe"
$dbgExe = Join-Path $testsDir "_cc_dbg_{0}.exe"

# --- Discover tests ---
$discovered = @(
    Get-ChildItem -Path $testsDir -Filter *.vt -File |
        Sort-Object BaseName |
        ForEach-Object { $_.BaseName }
)

$tests   = @()   # tests that will actually run
$skipped = @()   # *.vt excluded via -Skip (counted as skipped in the JUnit report)
$skipSet = @{}
foreach ($s in $Skip) { if ($s) { $skipSet[$s] = $true } }
foreach ($n in $discovered) {
    if ($skipSet.ContainsKey($n)) { $skipped += $n; continue }
    $tests += $n
}
$tests = @($tests | Sort-Object -Unique)

Write-Host "Discovered $($discovered.Count) .vt files."
Write-Host "Testing $($tests.Count); skipped $($skipped.Count)."
if ($Skip.Count -gt 0) { Write-Host ("Explicitly skipped: " + ($Skip -join ", ")) -ForegroundColor DarkGray }
Write-Host "Timeout per step: $TimeoutSec s"
Write-Host ("Mode: " + ($(if ($InterpOnly) { "interpreter-only" } else { "golden (interp vs compiler)" })))

# POSIX extdef 用例依赖的共享库：由 runner 现场编译。只用 POSIX 自带的
# cc（Linux=build-essential 提供，macOS=clang），不依赖 gendef/dlltool 等
# Windows 工具；Windows 平台该用例已按平台跳过，不会走到这里。
if (-not $isWin -and ($tests -contains "test_extdef_posix")) {
    $soSrc = Join-Path $testsDir "extdef_posix.c"
    # .so.1 命中 vtcc 的"版本化共享库 -> 按全路径链接"分支，Linux/macOS 通用
    $soOut = Join-Path $testsDir "libextdef_posix.so.1"
    $ccProg = if ($env:CC) { $env:CC } else { "cc" }
    $unameS = ""
    try { $unameS = ((& uname -s) | Out-String).Trim() } catch { }
    # 直接赋值数组字面量：写成 `$soFlags = if (...) { @("-dynamiclib") }` 会把
    # 单元素数组经流水线展开成字符串，后面 @soFlags splat 时按字符拆参
    # （macOS 上 clang 收到 '-','d','y','n',... 而构建失败）。
    $soFlags = @("-shared", "-fPIC")
    if ($unameS -eq "Darwin") { $soFlags = @("-dynamiclib") }
    $soErr = Join-Path $testsDir ".extdef_posix_build.err"
    & $ccProg @soFlags -o $soOut $soSrc 2> $soErr
    $soCode = $LASTEXITCODE
    if ($soCode -ne 0 -or -not (Test-Path $soOut)) {
        Write-Host "[ERROR] building $soOut with $ccProg failed (exit $soCode)" -ForegroundColor Red
        if (Test-Path $soErr) { Get-Content $soErr | ForEach-Object { Write-Host "  $_" } }
        exit 1
    }
    Write-Host "Built extdef helper: $soOut ($ccProg $($soFlags -join ' '))" -ForegroundColor DarkGray
}

$jobs = @()
foreach ($t in $tests) {
    $vt   = Join-Path $testsDir "$t.vt"
    $cexe = [string]::Format($ccExe,  $t)
    $dexe = [string]::Format($dbgExe, $t)

    $runningCount = ($jobs | Where-Object { $_.State -eq 'Running' }).Count
    while ($runningCount -ge $MaxConcurrency) {
        Start-Sleep -Milliseconds 50
        $runningCount = ($jobs | Where-Object { $_.State -eq 'Running' }).Count
    }

    $jobObj = Start-Job -ScriptBlock {
        param($testName, $vtPath, $ccBin, $interpBin, $outCcExe, $outDbgExe,
              $workDir, $timeoutSec, $interpOnly, $retries)
        $ErrorActionPreference = "Stop"
        $sw = [System.Diagnostics.Stopwatch]::StartNew()
        try {
            Set-Location $workDir

            # Run a process with a hard timeout. Kills on timeout.
            # Returns: @(ExitCode, stdout, stderr, cmdline). ExitCode = -1 on timeout.
            function Run2Job($exe, $argStr, $wd, $timeoutSec) {
                $psi = New-Object System.Diagnostics.ProcessStartInfo
                $psi.FileName = $exe
                $psi.Arguments = $argStr
                $psi.WorkingDirectory = $wd
                $psi.RedirectStandardOutput = $true
                $psi.RedirectStandardError = $true
                $psi.UseShellExecute = $false
                $p = [System.Diagnostics.Process]::Start($psi)
                # Read both streams concurrently: waiting first would deadlock
                # as soon as a test fills the OS pipe buffer.
                $soTask = $p.StandardOutput.ReadToEndAsync()
                $seTask = $p.StandardError.ReadToEndAsync()
                if (-not $p.WaitForExit($timeoutSec * 1000)) {
                    # timeout: kill before reading streams to avoid blocking
                    try { $p.Kill() } catch {}
                    $p.WaitForExit()
                    $out = $soTask.GetAwaiter().GetResult()
                    $err = $seTask.GetAwaiter().GetResult()
                    return @(-1, $out, "run time exceeded (> $timeoutSec s): $err", "$exe $argStr")
                }
                $out = $soTask.GetAwaiter().GetResult()
                $err = $seTask.GetAwaiter().GetResult()
                return @($p.ExitCode, $out, $err, "$exe $argStr")
            }

            $interpCmd = "`"$interpBin`" `"$vtPath`""
            $ccBuildCmd   = "build `"$vtPath`" -o `"$outCcExe`""
            $ccBuildDbgCmd = "build `"$vtPath`" -o `"$outDbgExe`" --debug"

            $mkStatus = {
                param($n, $s, $code, $out, $err)
                [PSCustomObject]@{
                    TestName = $n; Status = $s; IsExpected = $false
                    InterpCode = $code; InterpOut = $out; InterpErr = $err
                    CcCode = $null; CcOut = $null; CcErr = $null
                    DbgMismatch = $null; CcCompileLog = $err
                    InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd
                    CcRunCmd = $null; DbgCompileCmd = $null; DbgRunCmd = $null
                }
            }

            # ---------------- CORRECTNESS test -------------------
            $expPath = Join-Path $workDir "$testName.expected"
            if (Test-Path $expPath) {
                $gi = Run2Job $interpBin "`"$vtPath`"" $workDir $timeoutSec
                $gCode = $gi[0]; $gOut = $gi[1]; $gErr = $gi[2]
                if ($gCode -lt 0) {
                    return [PSCustomObject]@{
                        TestName = $testName; Status = "timeout"; IsExpected = $true
                        InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                        CcCode = $null; CcOut = $null; CcErr = $null
                        DbgMismatch = $null; CcCompileLog = $null
                        InterpCmd = $interpCmd; CcCompileCmd = $null; CcRunCmd = $null
                        DbgCompileCmd = $null; DbgRunCmd = $null
                    }
                }
                if (-not $interpOnly) {
                    # Stage 0: correctness tests take the same three-way golden
                    # check as the golden tests (interp vs vtcc vs vtcc --debug).
                    # The .expected file remains the interpreter's oracle.
                    $cresExp = Run2Job $ccBin $ccBuildCmd $workDir $timeoutSec
                    if ($cresExp[0] -lt 0) {
                        Remove-Item $outCcExe -ErrorAction SilentlyContinue
                        return & $mkStatus $testName "timeout" $gCode $gOut $gErr
                    }
                    if ($cresExp[0] -ne 0) {
                        Remove-Item $outCcExe -ErrorAction SilentlyContinue
                        return [PSCustomObject]@{
                            TestName = $testName; Status = "cc_compile_fail"
                            IsExpected = $true; InterpCode = $gCode
                            InterpOut = $gOut; InterpErr = $gErr
                            CcCode = $cresExp[0]; CcOut = $cresExp[1]
                            CcErr = $cresExp[2]; DbgMismatch = $null
                            CcCompileLog = $cresExp[2]
                            InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd
                            CcRunCmd = $null; DbgCompileCmd = $null
                            DbgRunCmd = $null
                        }
                    }
                    $ciExp = Run2Job $outCcExe "" $workDir $timeoutSec
                    Remove-Item $outCcExe -ErrorAction SilentlyContinue
                    if ($ciExp[0] -lt 0) {
                        return & $mkStatus $testName "timeout" $gCode $gOut $gErr
                    }
                    if ($ciExp[0] -ne $gCode -or $ciExp[1] -ne $gOut -or
                        $ciExp[2] -ne $gErr) {
                        return [PSCustomObject]@{
                            TestName = $testName; Status = "cc_output_mismatch"
                            IsExpected = $true; InterpCode = $gCode
                            InterpOut = $gOut; InterpErr = $gErr
                            CcCode = $ciExp[0]; CcOut = $ciExp[1]
                            CcErr = $ciExp[2]; DbgMismatch = $null
                            CcCompileLog = $null
                            InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd
                            CcRunCmd = "`"$outCcExe`""
                            DbgCompileCmd = $null; DbgRunCmd = $null
                        }
                    }

                    $dresExp = Run2Job $ccBin $ccBuildDbgCmd $workDir $timeoutSec
                    if ($dresExp[0] -lt 0) {
                        Remove-Item $outDbgExe -ErrorAction SilentlyContinue
                        return & $mkStatus $testName "timeout" $gCode $gOut $gErr
                    }
                    if ($dresExp[0] -ne 0) {
                        Remove-Item $outDbgExe -ErrorAction SilentlyContinue
                        return [PSCustomObject]@{
                            TestName = $testName; Status = "dbg_compile_fail"
                            IsExpected = $true; InterpCode = $gCode
                            InterpOut = $gOut; InterpErr = $gErr
                            CcCode = $dresExp[0]; CcOut = $dresExp[1]
                            CcErr = $dresExp[2]; DbgMismatch = $null
                            CcCompileLog = $dresExp[2]
                            InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd
                            CcRunCmd = "`"$outCcExe`""
                            DbgCompileCmd = $ccBuildDbgCmd; DbgRunCmd = $null
                        }
                    }
                    $diExp = Run2Job $outDbgExe "" $workDir $timeoutSec
                    Remove-Item $outDbgExe -ErrorAction SilentlyContinue
                    if ($diExp[0] -lt 0) {
                        return & $mkStatus $testName "timeout" $gCode $gOut $gErr
                    }
                    if ($diExp[0] -ne $gCode -or $diExp[1] -ne $gOut -or
                        $diExp[2] -ne $gErr) {
                        return [PSCustomObject]@{
                            TestName = $testName; Status = "dbg_output_mismatch"
                            IsExpected = $true; InterpCode = $gCode
                            InterpOut = $gOut; InterpErr = $gErr
                            CcCode = $diExp[0]; CcOut = $diExp[1]
                            CcErr = $diExp[2]; DbgMismatch = $true
                            CcCompileLog = $null
                            InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd
                            CcRunCmd = "`"$outCcExe`""
                            DbgCompileCmd = $ccBuildDbgCmd
                            DbgRunCmd = "`"$outDbgExe`""
                        }
                    }
                }
                # 只做 CRLF -> LF：孤立的 \r 属于真实输出差异，必须暴露
                #（源码行尾的 CR 由 include/diagnostics.h 在源头剥离）。
                $expected = [System.IO.File]::ReadAllText($expPath).Replace("`r`n","`n").TrimEnd("`n")
                $actual   = ([string]$gOut).Replace("`r`n","`n").TrimEnd("`n")
                $ok = ($gCode -eq 0) -and ($actual -eq $expected)
                return [PSCustomObject]@{
                    TestName = $testName
                    Status   = if ($ok) { "ok" } else { "expected_mismatch" }
                    IsExpected = $true
                    InterpCode = $gCode
                    InterpOut  = $gOut
                    InterpErr  = $gErr
                    ExpectedContent = $expected
                    ActualContent   = $actual
                    InterpCmd  = $interpCmd
                }
            }

            # ---------------- ERROR test -------------------
            # <name>.err.expected: interpreter, vtcc and vtcc --debug must fail
            # with matching exit codes (1..127, non-crash) and stderr equal to the
            # expected text. Runtime errors are checked on the compiled binaries;
            # lex/parse errors fail during compilation and are checked on the
            # compiler's stderr. Paths are normalized relative to the tests dir.
            $errExpPath = Join-Path $workDir "$testName.err.expected"
            if (Test-Path $errExpPath) {
                $gi = Run2Job $interpBin "`"$vtPath`"" $workDir $timeoutSec
                $gCode = $gi[0]; $gOut = $gi[1]; $gErr = $gi[2]
                if ($gCode -lt 0) {
                    return [PSCustomObject]@{
                        TestName = $testName; Status = "timeout"; IsExpected = $true
                        InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                        CcCode = $null; CcOut = $null; CcErr = $null
                        DbgMismatch = $null; CcCompileLog = $null
                        InterpCmd = $interpCmd; CcCompileCmd = $null; CcRunCmd = $null
                        DbgCompileCmd = $null; DbgRunCmd = $null
                    }
                }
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
                $expectedErr = & $norm ([System.IO.File]::ReadAllText($errExpPath))
                $actualErr   = & $norm $gErr
                # 1..127：非零且不是被信号杀掉的崩溃（崩溃通常 >= 128）
                $interpOk = ($gCode -gt 0) -and ($gCode -lt 128) -and ($actualErr -eq $expectedErr)
                if ($interpOnly -or -not $interpOk) {
                    return [PSCustomObject]@{
                        TestName = $testName
                        Status   = if ($interpOk) { "ok" } else { "error_mismatch" }
                        IsExpected = $true
                        InterpCode = $gCode
                        InterpOut  = $gOut
                        InterpErr  = $gErr
                        ExpectedContent = $expectedErr
                        ActualContent   = $actualErr
                        CcCode = $null; CcErr = $null
                        DbgCode = $null; DbgErr = $null
                        InterpCmd  = $interpCmd
                    }
                }

                $checkCompiled = {
                    param($buildCmd, $exePath)
                    Remove-Item $exePath -ErrorAction SilentlyContinue
                    $cr = Run2Job $ccBin $buildCmd $workDir $timeoutSec
                    if ($cr[0] -lt 0) {
                        Remove-Item $exePath -ErrorAction SilentlyContinue
                        return [PSCustomObject]@{ Ok = $false; Timeout = $true; Code = -1; Err = $cr[2] }
                    }
                    if ($cr[0] -ne 0) {
                        # 前端词法/语法错误：编译阶段失败，诊断须与解释器一致
                        $cerr = & $norm $cr[2]
                        $ok = ($cr[0] -eq $gCode) -and ($cr[0] -gt 0) -and ($cr[0] -lt 128) -and ($cerr -eq $expectedErr)
                        Remove-Item $exePath -ErrorAction SilentlyContinue
                        return [PSCustomObject]@{ Ok = $ok; Timeout = $false; Code = $cr[0]; Err = $cr[2] }
                    }
                    $rr = Run2Job $exePath "" $workDir $timeoutSec
                    Remove-Item $exePath -ErrorAction SilentlyContinue
                    if ($rr[0] -lt 0) {
                        return [PSCustomObject]@{ Ok = $false; Timeout = $true; Code = -1; Err = $rr[2] }
                    }
                    $rerr = & $norm $rr[2]
                    $ok = ($rr[0] -eq $gCode) -and ($rr[0] -gt 0) -and ($rr[0] -lt 128) -and ($rerr -eq $expectedErr)
                    return [PSCustomObject]@{ Ok = $ok; Timeout = $false; Code = $rr[0]; Err = $rr[2] }
                }

                $ccRes  = & $checkCompiled $ccBuildCmd $outCcExe
                $dbgRes = & $checkCompiled $ccBuildDbgCmd $outDbgExe
                Remove-Item $outCcExe, $outDbgExe -ErrorAction SilentlyContinue

                if ($ccRes.Timeout -or $dbgRes.Timeout) {
                    return [PSCustomObject]@{
                        TestName = $testName; Status = "timeout"; IsExpected = $true
                        InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                        CcCode = $ccRes.Code; CcOut = $null; CcErr = $ccRes.Err
                        DbgMismatch = $null; CcCompileLog = $ccRes.Err
                        InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd; CcRunCmd = "`"$outCcExe`""
                        DbgCompileCmd = $ccBuildDbgCmd; DbgRunCmd = "`"$outDbgExe`""
                    }
                }
                $ok = $interpOk -and $ccRes.Ok -and $dbgRes.Ok
                return [PSCustomObject]@{
                    TestName = $testName
                    Status   = if ($ok) { "ok" } else { "error_mismatch" }
                    IsExpected = $true
                    InterpCode = $gCode
                    InterpOut  = $gOut
                    InterpErr  = $gErr
                    ExpectedContent = $expectedErr
                    ActualContent   = $actualErr
                    CcCode = $ccRes.Code; CcErr = $ccRes.Err
                    DbgCode = $dbgRes.Code; DbgErr = $dbgRes.Err
                    InterpCmd  = $interpCmd
                }
            }

            # ---------------- INTERPRETER-ONLY mode (CI on Linux/macOS) ----
            # No compiler backend is available there, so only require a clean exit.
            if ($interpOnly) {
                if (-not (Test-Path $vtPath)) {
                    return & $mkStatus $testName "missing" $null $null $null
                }
                $gi = Run2Job $interpBin "`"$vtPath`"" $workDir $timeoutSec
                $tries = 0
                while ($gi[0] -ne 0 -and $tries -lt $retries) {
                    $tries++
                    $gi = Run2Job $interpBin "`"$vtPath`"" $workDir $timeoutSec
                }
                $gCode = $gi[0]; $gOut = $gi[1]; $gErr = $gi[2]
                $st = if ($gCode -eq 0) { "ok" } elseif ($gCode -lt 0) { "timeout" } else { "interp_fail" }
                if ($st -ne "ok") { return & $mkStatus $testName $st $gCode $gOut $gErr }
                return [PSCustomObject]@{
                    TestName = $testName; Status = $st; IsExpected = $false
                    InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                    CcCode = $null; CcOut = $null; CcErr = $null
                    DbgMismatch = $null; CcCompileLog = $null
                    InterpCmd = $interpCmd; CcCompileCmd = $null; CcRunCmd = $null
                    DbgCompileCmd = $null; DbgRunCmd = $null
                    DurationMs = $sw.ElapsedMilliseconds
                }
            }

            # ---------------- GOLDEN test (interp vs cc vs dbg) ----
            if (-not (Test-Path $vtPath)) {
                return & $mkStatus $testName "missing" $null $null $null
            }

            $gi = Run2Job $interpBin "`"$vtPath`"" $workDir $timeoutSec
            $gCode = $gi[0]; $gOut = $gi[1]; $gErr = $gi[2]
            if ($gCode -lt 0) { return & $mkStatus $testName "timeout" $gCode $gOut $gErr }

            # compile normal executable
            $cres = Run2Job $ccBin $ccBuildCmd $workDir $timeoutSec
            $ccCode = $cres[0]; $ccOut = $cres[1]; $ccErr = $cres[2]
            if ($ccCode -lt 0) {
                Remove-Item $outCcExe -ErrorAction SilentlyContinue
                return & $mkStatus $testName "timeout" $gCode $gOut $gErr
            }
            if ($ccCode -ne 0) {
                Remove-Item $outCcExe -ErrorAction SilentlyContinue
                # 不走 mkStatus：要把真实的编译器 stderr 带出去（mkStatus 的
                # CcCompileLog 填的是 interp stderr，曾把失败原因显示错）。
                return [PSCustomObject]@{
                    TestName = $testName; Status = "cc_compile_fail"; IsExpected = $false
                    InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                    CcCode = $ccCode; CcOut = $ccOut; CcErr = $ccErr
                    DbgMismatch = $null; CcCompileLog = $ccErr
                    InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd
                    CcRunCmd = $null; DbgCompileCmd = $null; DbgRunCmd = $null
                }
            }

            # run normal executable
            $ci = Run2Job $outCcExe "" $workDir $timeoutSec
            $rCode = $ci[0]; $rOut = $ci[1]; $rErr = $ci[2]
            if ($rCode -lt 0) {
                Remove-Item $outCcExe -ErrorAction SilentlyContinue
                return [PSCustomObject]@{
                    TestName = $testName; Status = "timeout"; IsExpected = $false
                    InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                    CcCode = $rCode; CcOut = $rOut; CcErr = $rErr
                    DbgMismatch = $null; CcCompileLog = $ccErr
                    InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd; CcRunCmd = "`"$outCcExe`""
                    DbgCompileCmd = $null; DbgRunCmd = $null
                }
            }
            $mismatch = ($rOut -ne $gOut -or $rErr -ne $gErr)

            # compile debug executable
            $dres = Run2Job $ccBin $ccBuildDbgCmd $workDir $timeoutSec
            $dcCode = $dres[0]; $dcOut = $dres[1]; $dcErr = $dres[2]
            $dcMismatch = $false
            $dbgRunCmd = $null
            if ($dcCode -lt 0) {
                Remove-Item $outCcExe, $outDbgExe -ErrorAction SilentlyContinue
                return [PSCustomObject]@{
                    TestName = $testName; Status = "timeout"; IsExpected = $false
                    InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                    CcCode = $rCode; CcOut = $rOut; CcErr = $rErr
                    DbgMismatch = $null; CcCompileLog = $dcErr
                    InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd; CcRunCmd = "`"$outCcExe`""
                    DbgCompileCmd = $ccBuildDbgCmd; DbgRunCmd = $null
                }
            }
            if ($dcCode -ne 0) {
                $dcMismatch = $true
            } else {
                $dbgRunCmd = "`"$outDbgExe`""
                $di = Run2Job $outDbgExe "" $workDir $timeoutSec
                $dOut = $di[1]; $dErr = $di[2]
                if ($di[0] -lt 0) {
                    Remove-Item $outCcExe, $outDbgExe -ErrorAction SilentlyContinue
                    return [PSCustomObject]@{
                        TestName = $testName; Status = "timeout"; IsExpected = $false
                        InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                        CcCode = $rCode; CcOut = $rOut; CcErr = $rErr
                        DbgMismatch = $null; CcCompileLog = $dErr
                        InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd; CcRunCmd = "`"$outCcExe`""
                        DbgCompileCmd = $ccBuildDbgCmd; DbgRunCmd = $dbgRunCmd
                    }
                }
                $dcMismatch = ($dOut -ne $gOut -or $dErr -ne $gErr)
                Remove-Item $outDbgExe -ErrorAction SilentlyContinue
            }
            Remove-Item $outCcExe -ErrorAction SilentlyContinue

            return [PSCustomObject]@{
                TestName = $testName
                Status   = if ($mismatch -or $dcMismatch) { "mismatch" } else { "ok" }
                IsExpected = $false
                InterpCode = $gCode; InterpOut = $gOut; InterpErr = $gErr
                CcCode = $rCode; CcOut = $rOut; CcErr = $rErr
                DbgMismatch = $dcMismatch; CcCompileLog = $ccErr
                InterpCmd = $interpCmd; CcCompileCmd = $ccBuildCmd; CcRunCmd = "`"$outCcExe`""
                DbgCompileCmd = $ccBuildDbgCmd; DbgRunCmd = $dbgRunCmd
            }
        } catch {
            return [PSCustomObject]@{
                TestName = $testName; Status = "job_error"; IsExpected = $false
                InterpCode = $null; InterpOut = $null; InterpErr = $null
                CcCode = $null; CcOut = $null; CcErr = $null
                DbgMismatch = $null; CcCompileLog = $_.Exception.Message
                InterpCmd = $null; CcCompileCmd = $null; CcRunCmd = $null
                DbgCompileCmd = $null; DbgRunCmd = $null
            }
        }
    } -ArgumentList $t,$vt,$cc,$interp,$cexe,$dexe,$testsDir,$TimeoutSec,$InterpOnly,$Retries

    $jobs += $jobObj
}

# ---- Real-time progress ----
$total = $tests.Count
$completed = 0
$failCount = 0
$results = @()
$jobList = $jobs

while ($jobList.Count -gt 0) {
    $finished = @()
    foreach ($j in $jobList) {
        if ($j.State -in @('Completed','Failed','Stopped')) {
            $res = Receive-Job $j -ErrorAction SilentlyContinue
            Remove-Job $j -ErrorAction SilentlyContinue

            $completed++
            $status = if ($null -ne $res -and $null -ne $res.Status) { $res.Status } else { "job_error" }
            $testName = if ($null -ne $res -and $null -ne $res.TestName) { $res.TestName } else { "Unknown" }

            $statusSymbol = switch ($status) {
                "ok"                { "ok" }
                "missing"           { "FAIL (missing test file)" }
                "cc_compile_fail"   { "FAIL (compile error)" }
                "dbg_compile_fail"  { "FAIL (vtcc --debug compile error)" }
                "cc_output_mismatch"{ "FAIL (compiled output != interpreter)" }
                "dbg_output_mismatch"{ "FAIL (vtcc --debug output != interpreter)" }
                "mismatch"          { "FAIL (golden mismatch)" }
                "expected_mismatch" { "FAIL (output != expected)" }
                "error_mismatch"    { "FAIL (error diagnostics != expected)" }
                "interp_fail"       { "FAIL (interpreter error)" }
                "timeout"           { "FAIL (timeout: run time exceeded)" }
                "job_error"         { "FAIL (internal job error)" }
                default             { "FAIL (unknown)" }
            }
            $isOk = ($status -eq "ok")
            $color = if ($isOk) { "Green" } else { "Red" }
            Write-Host ("[{0}/{1}] {2} ... {3}" -f $completed, $total, $testName, $statusSymbol) -ForegroundColor $color

            if ($Verbose -and $null -ne $res -and $res.InterpCmd) {
                Write-Host "  Interp: $($res.InterpCmd)"
                if ($res.CcCompileCmd) { Write-Host "  Compile: $($res.CcCompileCmd)" }
                if ($res.CcRunCmd)     { Write-Host "  Run: $($res.CcRunCmd)" }
                if ($res.DbgCompileCmd) { Write-Host "  Debug Compile: $($res.DbgCompileCmd)" }
                if ($res.DbgRunCmd)    { Write-Host "  Debug Run: $($res.DbgRunCmd)" }
            }

            if (-not $isOk -and $null -ne $res) {
                $failCount++
                switch ($status) {
                    "missing" { Write-Host "  Test file not found: $testName.vt" }
                    "cc_compile_fail" { Write-Host "  Compiler output:"; Write-Host $res.CcCompileLog }
                    "dbg_compile_fail" {
                        Write-Host "  vtcc --debug compiler output:"
                        Write-Host $res.CcCompileLog
                    }
                    "cc_output_mismatch" {
                        Write-Host ("  Exit code: interp " + $res.InterpCode + " vs compiled " + $res.CcCode)
                        Write-Host "  --- interp stdout ---"; Write-Host $res.InterpOut
                        Write-Host "  --- compiled stdout ---"; Write-Host $res.CcOut
                        if ($res.InterpErr -ne $res.CcErr) {
                            Write-Host "  --- interp stderr ---"; Write-Host $res.InterpErr
                            Write-Host "  --- compiled stderr ---"; Write-Host $res.CcErr
                        }
                    }
                    "dbg_output_mismatch" {
                        Write-Host ("  Exit code: interp " + $res.InterpCode + " vs vtcc --debug " + $res.CcCode)
                        Write-Host "  --- interp stdout ---"; Write-Host $res.InterpOut
                        Write-Host "  --- vtcc --debug stdout ---"; Write-Host $res.CcOut
                        if ($res.InterpErr -ne $res.CcErr) {
                            Write-Host "  --- interp stderr ---"; Write-Host $res.InterpErr
                            Write-Host "  --- vtcc --debug stderr ---"; Write-Host $res.CcErr
                        }
                    }
                    "timeout" {
                        Write-Host ("  Step took longer than $TimeoutSec s and was killed.")
                        if ($res.InterpCmd) { Write-Host "  Command: $($res.InterpCmd)" }
                        if ($res.InterpOut) { Write-Host "  --- stdout (partial) ---"; Write-Host $res.InterpOut }
                        if ($res.InterpErr) { Write-Host "  --- stderr ---"; Write-Host $res.InterpErr }
                        if ($res.CcErr) { Write-Host "  --- cc stderr ---"; Write-Host $res.CcErr }
                    }
                    "expected_mismatch" {
                        Write-Host ("  Exit code: " + $res.InterpCode)
                        Write-Host "  --- expected (tests\$testName.expected) ---"
                        Write-Host $res.ExpectedContent
                        Write-Host "  --- actual (stdout) ---"
                        Write-Host $res.ActualContent
                        if ($res.InterpErr) { Write-Host "  --- interp stderr ---"; Write-Host $res.InterpErr }
                    }
                    "error_mismatch" {
                        Write-Host ("  Exit code: " + $res.InterpCode + " (expected 1..127)")
                        Write-Host "  --- expected (tests\$testName.err.expected) ---"
                        Write-Host $res.ExpectedContent
                        Write-Host "  --- interp stderr ---"
                        Write-Host $res.ActualContent
                        if ($null -ne $res.CcErr) {
                            Write-Host ("  --- cc stderr (exit " + $res.CcCode + ") ---")
                            Write-Host $res.CcErr
                        }
                        if ($null -ne $res.DbgErr) {
                            Write-Host ("  --- cc --debug stderr (exit " + $res.DbgCode + ") ---")
                            Write-Host $res.DbgErr
                        }
                        if ($res.InterpOut) { Write-Host "  --- interp stdout ---"; Write-Host $res.InterpOut }
                    }
                    "mismatch" {
                        Write-Host ("  dbgMismatch = " + $res.DbgMismatch)
                        Write-Host ("  --- interp(stdout, " + $res.InterpCode + ") ---")
                        Write-Host $res.InterpOut
                        Write-Host ("  --- cc(stdout, " + $res.CcCode + ") ---")
                        Write-Host $res.CcOut
                        if ($res.InterpErr -ne $res.CcErr) {
                            Write-Host "  --- interp stderr ---"
                            Write-Host $res.InterpErr
                            Write-Host "  --- cc stderr ---"
                            Write-Host $res.CcErr
                        }
                    }
                    "job_error" { Write-Host "  Job error: $($res.CcCompileLog)" }
                    "interp_fail" {
                        Write-Host ("  Exit code: " + $res.InterpCode)
                        if ($res.InterpOut) { Write-Host "  --- stdout ---"; Write-Host $res.InterpOut }
                        if ($res.InterpErr) { Write-Host "  --- stderr ---"; Write-Host $res.InterpErr }
                    }
                    default { Write-Host "  Unknown failure." }
                }
            }
            if ($null -ne $res) { $results += $res }
            $finished += $j
        }
    }
    $jobList = $jobList | Where-Object { $_ -notin $finished }
    if ($jobList.Count -gt 0) { Start-Sleep -Milliseconds 100 }
}

# ---- Summary ----
Write-Host "================================"
if ($failCount -eq 0) {
    Write-Host "ALL PASS" -ForegroundColor Green
} else {
    Write-Host ("$failCount FAILED") -ForegroundColor Red
}
if ($skipped.Count -gt 0) {
    Write-Host ("Skipped: " + ($skipped -join ", ")) -ForegroundColor DarkGray
}

# ---- JUnit XML report ----
if ($JUnit -ne "") {
    function XmlEsc([string]$s) {
        if ($null -eq $s) { return "" }
        return $s.Replace("&", "&amp;").Replace("<", "&lt;").Replace(">", "&gt;").Replace('"', "&quot;")
    }
    $sb = New-Object System.Text.StringBuilder
    $wholeSec = 0.0
    foreach ($r in $results) { if ($null -ne $r.DurationMs) { $wholeSec += [double]$r.DurationMs / 1000.0 } }
    [void]$sb.AppendLine('<?xml version="1.0" encoding="UTF-8"?>')
    # tests = executed + skipped, i.e. every discovered .vt, so the report
    # total always matches the "Discovered N .vt files." line above.
    $junitTotal = $tests.Count + $skipped.Count
    [void]$sb.AppendLine(('<testsuites name="vortex" tests="{0}" failures="{1}" skipped="{2}" time="{3:F3}">' -f $junitTotal, $failCount, $skipped.Count, $wholeSec))
    $suiteName = if ($InterpOnly) { "vortex-interpreter" } else { "vortex-golden" }
    [void]$sb.AppendLine(('  <testsuite name="{0}" tests="{1}" failures="{2}" skipped="{3}" time="{4:F3}">' -f $suiteName, $junitTotal, $failCount, $skipped.Count, $wholeSec))
    foreach ($r in $results) {
        $nm = if ($r.TestName) { $r.TestName } else { "Unknown" }
        $st = if ($r.Status) { $r.Status } else { "job_error" }
        $dur = if ($null -ne $r.DurationMs) { [double]$r.DurationMs / 1000.0 } else { 0.0 }
        [void]$sb.AppendLine(('    <testcase classname="{0}" name="{1}" time="{2:F3}">' -f $suiteName, (XmlEsc $nm), $dur))
        if ($st -ne "ok") {
            $msg = switch ($st) {
                "missing"           { "missing test file" }
                "cc_compile_fail"   { "compile error" }
                "dbg_compile_fail"  { "vtcc --debug compile error" }
                "cc_output_mismatch"{ "compiled output != interpreter" }
                "dbg_output_mismatch"{ "vtcc --debug output != interpreter" }
                "mismatch"          { "golden mismatch" }
                "expected_mismatch" { "output != expected" }
                "error_mismatch"    { "error diagnostics != expected" }
                "interp_fail"       { "interpreter error" }
                "timeout"           { "timeout" }
                default             { "internal job error" }
            }
            $detail = ""
            if ($r.ExpectedContent) { $detail = "expected:`n" + $r.ExpectedContent + "`nactual:`n" + $r.ActualContent }
            elseif ($r.CcCompileLog) { $detail = $r.CcCompileLog }
            elseif ($r.InterpErr) { $detail = $r.InterpErr }
            [void]$sb.AppendLine(('      <failure message="{0}">{1}</failure>' -f (XmlEsc $msg), (XmlEsc $detail)))
        }
        [void]$sb.AppendLine('    </testcase>')
    }
    foreach ($s in $skipped) {
        [void]$sb.AppendLine(('    <testcase classname="{0}" name="{1}"><skipped/></testcase>' -f $suiteName, (XmlEsc $s)))
    }
    [void]$sb.AppendLine('  </testsuite>')
    [void]$sb.AppendLine('</testsuites>')
    $outPath = if ([System.IO.Path]::IsPathRooted($JUnit)) { $JUnit } else { Join-Path $testsDir $JUnit }
    [System.IO.File]::WriteAllText($outPath, $sb.ToString(), (New-Object System.Text.UTF8Encoding($false)))
    Write-Host ("JUnit report: " + $outPath) -ForegroundColor DarkGray
}

if (-not $isCI) { Write-Host "Press Enter to exit..."; Read-Host }
exit $failCount