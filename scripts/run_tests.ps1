$ErrorActionPreference = "Stop"

$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$Binary = Join-Path $RepoRoot "magnesium.exe"
$TestDir = Join-Path $RepoRoot "tests"
$ExpectedDir = Join-Path $RepoRoot "tests\expected"
$Timeout = if ($env:TIMEOUT) { [int]$env:TIMEOUT } else { 10 }

$Verbose = $false
$Filter = ""

foreach ($arg in $args) {
    switch ($arg) {
        "-v" { $Verbose = $true }
        default { $Filter = $arg }
    }
}

if (-not (Test-Path $Binary -PathType Leaf)) {
    Write-Host "Error: $Binary not found." -ForegroundColor Red
    Write-Host "Run 'make' first."
    exit 1
}

$Passed = 0
$Failed = 0
$Skipped = 0
$Errors = @()

function Invoke-TestProcess {
    param(
        [string]$FilePath,
        [string[]]$Argument,
        [string]$WorkingDirectory,
        [int]$TimeoutSeconds,
        [string]$InputText = ""
    )

    $startInfo = [System.Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $FilePath
    $startInfo.Arguments = (($Argument | ForEach-Object {
        '"' + $_.Replace('"', '\"') + '"'
    }) -join ' ')
    $startInfo.WorkingDirectory = $WorkingDirectory
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true
    $startInfo.RedirectStandardInput = $true

    # Normalize case-insensitive Windows environment names. Some parent
    # processes expose both Path and PATH, which Start-Process rejects.
    $normalizedEnvironment = @{}
    foreach ($entry in [Environment]::GetEnvironmentVariables().GetEnumerator()) {
        $normalizedEnvironment[$entry.Key.ToString().ToUpperInvariant()] = [string]$entry.Value
    }
    $processEnvironment = $startInfo.Environment
    if ($null -eq $processEnvironment) {
        $processEnvironment = $startInfo.EnvironmentVariables
    }
    if ($null -ne $processEnvironment) {
        $processEnvironment.Clear()
        foreach ($key in $normalizedEnvironment.Keys) {
            $processEnvironment[$key] = $normalizedEnvironment[$key]
        }
    }

    $process = [System.Diagnostics.Process]::new()
    $process.StartInfo = $startInfo
    if (-not $process.Start()) {
        $process.Dispose()
        throw "Failed to start $FilePath"
    }
    $stdoutTask = $process.StandardOutput.ReadToEndAsync()
    $stderrTask = $process.StandardError.ReadToEndAsync()
    $process.StandardInput.Write($InputText)
    $process.StandardInput.Close()
    $exited = $process.WaitForExit($TimeoutSeconds * 1000)
    if (-not $exited) {
        try { $process.Kill($true) } catch { try { $process.Kill() } catch { } }
        $process.WaitForExit()
    }
    $stdout = [string]$stdoutTask.Result
    $stderr = [string]$stderrTask.Result
    $exitCode = if ($exited) { $process.ExitCode } else { -1 }
    $process.Dispose()
    return [pscustomobject]@{
        Exited = $exited
        ExitCode = $exitCode
        Stdout = $stdout
        Stderr = $stderr
    }
}

Write-Host "Magnesium Test Runner"
Write-Host "----------------------------------------------"

$testFiles = Get-ChildItem -Path $TestDir -Filter "test_*.mg" | Sort-Object Name

foreach ($testFile in $testFiles) {
    $testName = $testFile.BaseName

    if ($Filter -and $testName -notlike "*$Filter*") { continue }

    $expectedFile = Join-Path $ExpectedDir "$testName.expected"
    if (-not (Test-Path $expectedFile -PathType Leaf)) {
        Write-Host "  SKIP  $testName (no expected output file)" -ForegroundColor Yellow
        $Skipped++
        continue
    }

    $expected = Get-Content $expectedFile -Raw

    $relativeTestFile = "tests\$($testFile.Name)"
    $run = Invoke-TestProcess -FilePath $Binary -Argument $relativeTestFile `
        -WorkingDirectory $RepoRoot -TimeoutSeconds $Timeout
    if (-not $run.Exited) {
        Write-Host "  FAIL  $testName (timed out after ${Timeout}s)" -ForegroundColor Red
        $Failed++
        $Errors += "  - $testName : timeout"
        continue
    }

    $actual = ([string]$run.Stdout + [string]$run.Stderr).
        Replace("`r`n", "`n").Replace("`r", "`n").TrimEnd()
    $expected = ([string]$expected).
        Replace("`r`n", "`n").Replace("`r", "`n").TrimEnd()

    if ($run.ExitCode -ge 128) {
        Write-Host "  FAIL  $testName (terminated abnormally)" -ForegroundColor Red
        $Failed++
        $Errors += "  - $testName : abnormal exit"
        continue
    }

    if ($actual -eq $expected) {
        Write-Host "  PASS  $testName" -ForegroundColor Green
        $Passed++
    } else {
        Write-Host "  FAIL  $testName" -ForegroundColor Red
        $Failed++
        $Errors += "  - $testName : output mismatch"
        if ($Verbose) {
            Write-Host ""
            Write-Host "    Expected:" -ForegroundColor Cyan
            $expected -split "`n" | ForEach-Object { Write-Host "    | $_" }
            Write-Host "    Actual:" -ForegroundColor Cyan
            $actual -split "`n" | ForEach-Object { Write-Host "    | $_" }
            Write-Host ""
        }
    }
}

$cliNulTest = "test_cli_embedded_nul"
if (-not $Filter -or $cliNulTest -like "*$Filter*") {
    $tempRoot = [System.IO.Path]::GetFullPath(
        [System.IO.Path]::GetTempPath())
    $nulFile = [System.IO.Path]::GetTempFileName()
    try {
        $prefixBytes = [System.Text.Encoding]::UTF8.GetBytes(
            'print("before")')
        $suffixBytes = [System.Text.Encoding]::UTF8.GetBytes(
            'print("after")')
        $bytes = [byte[]]($prefixBytes + [byte]0 + $suffixBytes)
        [System.IO.File]::WriteAllBytes($nulFile, $bytes)
        $run = Invoke-TestProcess -FilePath $Binary -Argument $nulFile `
            -WorkingDirectory $RepoRoot -TimeoutSeconds $Timeout
        $nulStdout = ([string]$run.Stdout).Trim()
        $nulStderr = [string]$run.Stderr
        if ($run.Exited -and $run.ExitCode -eq 65 -and
                [string]::IsNullOrWhiteSpace($nulStdout) -and
                $nulStderr -match "contains a NUL byte" -and
                $nulStderr -notmatch "before|after") {
            Write-Host "  PASS  $cliNulTest" -ForegroundColor Green
            $Passed++
        } else {
            Write-Host "  FAIL  $cliNulTest" -ForegroundColor Red
            $Failed++
            $Errors += "  - $cliNulTest : expected exit 65 and embedded-NUL diagnostic"
            if ($Verbose) {
                Write-Host "    Exit code: $($run.ExitCode)"
                Write-Host "    Stdout: $nulStdout"
                Write-Host "    Stderr: $nulStderr"
            }
        }
    } finally {
        $resolvedNulFile = [System.IO.Path]::GetFullPath($nulFile)
        if ($resolvedNulFile.StartsWith(
                $tempRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
            Remove-Item -LiteralPath $resolvedNulFile -Force `
                -ErrorAction SilentlyContinue
        } else {
            Write-Warning "Refusing to remove unexpected temporary path: $resolvedNulFile"
        }
    }
}

# --timeout stops a script that never finishes with a deadline error.
$cliTimeoutTest = "test_cli_timeout"
if (-not $Filter -or $cliTimeoutTest -like "*$Filter*") {
    $run = Invoke-TestProcess -FilePath $Binary `
        -Argument @("--timeout", "100", "tests/fixtures/infinite_child.mg") `
        -WorkingDirectory $RepoRoot -TimeoutSeconds $Timeout
    $timeoutStderr = [string]$run.Stderr
    if ($run.Exited -and $run.ExitCode -eq 70 -and
            $timeoutStderr -match "Execution deadline exceeded") {
        Write-Host "  PASS  $cliTimeoutTest" -ForegroundColor Green
        $Passed++
    } else {
        Write-Host "  FAIL  $cliTimeoutTest" -ForegroundColor Red
        $Failed++
        $Errors += "  - $cliTimeoutTest : expected exit 70 and a deadline error"
        if ($Verbose) {
            Write-Host "    Exit code: $($run.ExitCode)"
            Write-Host "    Stderr: $timeoutStderr"
        }
    }
}

# --timeout also stops a script that is waiting in vm.join for a child that
# never finishes.
$cliTimeoutJoinTest = "test_cli_timeout_join"
if (-not $Filter -or $cliTimeoutJoinTest -like "*$Filter*") {
    $run = Invoke-TestProcess -FilePath $Binary `
        -Argument @("--timeout", "100", "tests/fixtures/join_infinite_child.mg") `
        -WorkingDirectory $RepoRoot -TimeoutSeconds $Timeout
    $joinStdout = [string]$run.Stdout
    $joinStderr = [string]$run.Stderr
    if ($run.Exited -and $run.ExitCode -eq 70 -and
            $joinStderr -match "Execution deadline exceeded" -and
            $joinStdout -notmatch "not reached") {
        Write-Host "  PASS  $cliTimeoutJoinTest" -ForegroundColor Green
        $Passed++
    } else {
        Write-Host "  FAIL  $cliTimeoutJoinTest" -ForegroundColor Red
        $Failed++
        $Errors += "  - $cliTimeoutJoinTest : expected exit 70 and a deadline error while joining"
        if ($Verbose) {
            Write-Host "    Exit code: $($run.ExitCode)"
            Write-Host "    Stderr: $joinStderr"
        }
    }
}

# --memory-limit stops a script that keeps what it allocates with a
# MemoryError, and lets one that only churns through garbage finish.
$cliMemoryTest = "test_cli_memory_limit"
if (-not $Filter -or $cliMemoryTest -like "*$Filter*") {
    $run = Invoke-TestProcess -FilePath $Binary `
        -Argument @("--memory-limit", "16", "tests/fixtures/memory_hog.mg") `
        -WorkingDirectory $RepoRoot -TimeoutSeconds $Timeout
    $memoryStderr = [string]$run.Stderr
    if ($run.Exited -and $run.ExitCode -eq 70 -and
            $memoryStderr -match "Memory limit of 16777216 bytes exceeded") {
        Write-Host "  PASS  $cliMemoryTest" -ForegroundColor Green
        $Passed++
    } else {
        Write-Host "  FAIL  $cliMemoryTest" -ForegroundColor Red
        $Failed++
        $Errors += "  - $cliMemoryTest : expected exit 70 and a memory limit error"
        if ($Verbose) {
            Write-Host "    Exit code: $($run.ExitCode)"
            Write-Host "    Stderr: $memoryStderr"
        }
    }
}

$cliChurnTest = "test_cli_memory_limit_churn"
if (-not $Filter -or $cliChurnTest -like "*$Filter*") {
    $run = Invoke-TestProcess -FilePath $Binary `
        -Argument @("--memory-limit", "16", "tests/fixtures/memory_churn.mg") `
        -WorkingDirectory $RepoRoot -TimeoutSeconds $Timeout
    $churnStdout = ([string]$run.Stdout).Trim()
    if ($run.Exited -and $run.ExitCode -eq 0 -and $churnStdout -eq "1488890") {
        Write-Host "  PASS  $cliChurnTest" -ForegroundColor Green
        $Passed++
    } else {
        Write-Host "  FAIL  $cliChurnTest" -ForegroundColor Red
        $Failed++
        $Errors += "  - $cliChurnTest : expected exit 0 and 1488890"
        if ($Verbose) {
            Write-Host "    Exit code: $($run.ExitCode)"
            Write-Host "    Stdout: $churnStdout"
            Write-Host "    Stderr: $([string]$run.Stderr)"
        }
    }
}

# The commands that work on scripts instead of running one, on files of their own.
function Test-Command {
    param(
        [string]$Name,
        [string[]]$Argument,
        [int]$ExitCode,
        [string]$Output,
        [string]$InputText = ""
    )
    if ($Filter -and $Name -notlike "*$Filter*") { return }
    $run = Invoke-TestProcess -FilePath $Binary -Argument $Argument `
        -WorkingDirectory $commandDir -TimeoutSeconds $Timeout -InputText $InputText
    $actual = ([string]$run.Stdout + [string]$run.Stderr).Replace("`r`n", "`n").TrimEnd()
    $expected = $Output.Replace("`r`n", "`n").TrimEnd()
    if ($run.Exited -and $run.ExitCode -eq $ExitCode -and $actual -eq $expected) {
        Write-Host "  PASS  $Name" -ForegroundColor Green
        $script:Passed++
    } else {
        Write-Host "  FAIL  $Name" -ForegroundColor Red
        $script:Failed++
        $script:Errors += "  - $Name : expected exit $ExitCode and another output"
        if ($Verbose) {
            Write-Host "    Exit code: $($run.ExitCode)"
            $actual -split "`n" | ForEach-Object { Write-Host "    | $_" }
        }
    }
}

$commandDir = Join-Path ([System.IO.Path]::GetTempPath()) "magnesium-test-$([guid]::NewGuid())"
New-Item -ItemType Directory -Path (Join-Path $commandDir "more/expected") -Force | Out-Null
try {
    $files = @{
        "test_ok.mg" = "assert(true)`n"
        "more/test_wrong.mg" = "if true then`nprint(1)`nend`n"
        "more/expected/test_wrong.expected" = "2`n"
    }
    foreach ($file in $files.GetEnumerator()) {
        [System.IO.File]::WriteAllText((Join-Path $commandDir $file.Key), $file.Value)
    }
    $wrong = "FAIL  more/test_wrong.mg: printed something else`n    Line 1 differs.`n" +
        "      expected: 2`n      printed:  1`n1 passed, 1 failed"
    Test-Command "test_cli_test" @("test") 1 $wrong
    Test-Command "test_cli_test_one" @("test", "-v", "test_ok.mg") 0 "ok    test_ok.mg`n1 passed"
    Test-Command "test_cli_fmt_check" @("fmt", "--check", ".") 1 "Not formatted: more/test_wrong.mg"
    Test-Command "test_cli_fmt" @("fmt", ".") 0 "Formatted more/test_wrong.mg"
    Test-Command "test_cli_fmt_done" @("fmt", "--check", ".") 0 ""
    Test-Command "test_cli_fmt_stdin" @("fmt", "-") 0 "loop`n    f()`nend" "loop`nf()`nend`n"
    Test-Command "test_cli_repl" @("repl") 0 "42`n`"ab`"" "let x = 2`nfn f(n)`n  return n * x`nend`nf(21)`n`"ab`"`nexit`n1`n"
} finally {
    Remove-Item -LiteralPath $commandDir -Recurse -Force -ErrorAction SilentlyContinue
}

$total = $Passed + $Failed + $Skipped
Write-Host "----------------------------------------------"
Write-Host "Results: $total tests | $Passed passed | $Failed failed | $Skipped skipped"

if ($Failed -gt 0) {
    Write-Host ""
    Write-Host "Failures:" -ForegroundColor Red
    $Errors | ForEach-Object { Write-Host $_ }
    exit 1
}
