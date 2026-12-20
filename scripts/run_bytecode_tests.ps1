$ErrorActionPreference = "Stop"
if (Get-Variable -Name PSNativeCommandUseErrorActionPreference -ErrorAction SilentlyContinue) {
    $PSNativeCommandUseErrorActionPreference = $false
}

$RepoRoot = Resolve-Path (Join-Path $PSScriptRoot "..")
$Binary = if ($env:BINARY) { $env:BINARY } else { Join-Path $RepoRoot "magnesium.exe" }
$Timeout = if ($env:TIMEOUT) { [int]$env:TIMEOUT } else { 5 }

function Quote-ProcessArgument {
    param([string]$Value)
    if ($Value.IndexOf([char]0) -ge 0) { throw "Process argument contains NUL" }
    if ($Value.IndexOf('"') -ge 0) { throw "Process arguments containing quotes are not supported" }
    $trailingSlashes = 0
    for ($i = $Value.Length - 1; $i -ge 0 -and $Value[$i] -eq [char]92; $i--) {
        $trailingSlashes++
    }
    $prefixLength = $Value.Length - $trailingSlashes
    $escaped = $Value.Substring(0, $prefixLength)
    if ($trailingSlashes -gt 0) {
        $escaped += [string]::new([char]92, $trailingSlashes * 2)
    }
    return '"' + $escaped + '"'
}

function Invoke-CapturedProcess {
    param(
        [string]$FilePath,
        [string[]]$Arguments,
        [int]$TimeoutSeconds
    )

    $startInfo = [System.Diagnostics.ProcessStartInfo]::new()
    $startInfo.FileName = $FilePath
    $startInfo.Arguments = (($Arguments | ForEach-Object {
        Quote-ProcessArgument ([string]$_)
    }) -join " ")
    $startInfo.WorkingDirectory = [string]$RepoRoot
    $startInfo.UseShellExecute = $false
    $startInfo.CreateNoWindow = $true
    $startInfo.RedirectStandardOutput = $true
    $startInfo.RedirectStandardError = $true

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

function Find-Python {
    $candidates = @()
    if ($env:PYTHON) {
        $candidates += @{ Exe = $env:PYTHON; Prefix = @() }
    }
    $candidates += @(
        @{ Exe = "python3"; Prefix = @() },
        @{ Exe = "python"; Prefix = @() },
        @{ Exe = "py"; Prefix = @("-3") }
    )
    foreach ($candidate in $candidates) {
        if (-not (Get-Command $candidate.Exe -ErrorAction SilentlyContinue)) { continue }
        try {
            $probe = Invoke-CapturedProcess -FilePath $candidate.Exe `
                -Arguments @($candidate.Prefix + @("-c", "import sys")) `
                -TimeoutSeconds $Timeout
            if ($probe.Exited -and $probe.ExitCode -eq 0) { return $candidate }
        } catch {
            continue
        }
    }
    throw "Python 3 was not found (tried python3, python, and py -3)"
}

$TmpDir = Join-Path $env:TEMP "mg_bytecode_test_$(Get-Random)"
New-Item -ItemType Directory -Path $TmpDir | Out-Null

try {
    if (-not (Test-Path $Binary -PathType Leaf)) {
        Write-Host "Error: $Binary not found."
        exit 1
    }

    $validSrc = Join-Path $TmpDir "valid.mg"
    $loopSrc = Join-Path $TmpDir "loop.mg"

    @"
let x = 123
print(x)
"@ | Set-Content -LiteralPath $validSrc -Encoding Ascii

    @"
let total = 0
for i in 0..10
    total = total + i
end
for item in [1, 2]
    total = total + item
end
let config = &< value = 7 >
total = total + config<"value">?
for k in 0..4 step 2
    total = total + k
end
let big = total > 100
if big then total = 0 end
if total > 100 then total = 0 end
print(total)
"@ | Set-Content -LiteralPath $loopSrc -Encoding Ascii

    foreach ($source in @($validSrc, $loopSrc)) {
        $build = Invoke-CapturedProcess -FilePath $Binary `
            -Arguments @("build", $source) -TimeoutSeconds $Timeout
        if (-not $build.Exited) { throw "Bytecode build timed out for $source" }
        if ($build.ExitCode -ne 0) {
            throw "Bytecode build failed for ${source}: $($build.Stderr)"
        }
    }

    $validMgc = Join-Path $TmpDir "valid.mgc"
    $loopMgc = Join-Path $TmpDir "loop.mgc"
    $mutDir = Join-Path $TmpDir "mutated"
    $manifest = Join-Path $TmpDir "manifest.txt"
    New-Item -ItemType Directory -Path $mutDir | Out-Null

    $validRun = Invoke-CapturedProcess -FilePath $Binary `
        -Arguments @($validMgc) -TimeoutSeconds $Timeout
    $validOutput = ([string]$validRun.Stdout).
        Replace("`r`n", "`n").Replace("`r", "`n").TrimEnd()
    if (-not $validRun.Exited) {
        throw "Valid bytecode execution timed out"
    }
    if ($validRun.ExitCode -ne 0 -or
            -not [string]::IsNullOrWhiteSpace($validRun.Stderr) -or
            $validOutput -cne "123") {
        throw "Valid bytecode execution failed: exit $($validRun.ExitCode), " +
            "stdout '$validOutput', stderr '$($validRun.Stderr)'"
    }

    # The loop file loads too: its FORLOOPs jump back, which is allowed.
    $loopRun = Invoke-CapturedProcess -FilePath $Binary `
        -Arguments @($loopMgc) -TimeoutSeconds $Timeout
    $loopOutput = ([string]$loopRun.Stdout).
        Replace("`r`n", "`n").Replace("`r", "`n").TrimEnd()
    if (-not $loopRun.Exited) {
        throw "Loop bytecode execution timed out"
    }
    if ($loopRun.ExitCode -ne 0 -or
            -not [string]::IsNullOrWhiteSpace($loopRun.Stderr) -or
            $loopOutput -cne "57") {
        throw "Loop bytecode execution failed: exit $($loopRun.ExitCode), " +
            "stdout '$loopOutput', stderr '$($loopRun.Stderr)'"
    }

    $pyScript = @'
# Writes malformed variants of the valid .mgc files, each corrupting one
# precise field, and lists them as "name<TAB>path" lines in the manifest.
# Opcode numbers come from the MG_OPCODES list in magnesium.h.
import pathlib
import re
import struct
import sys

valid_path = pathlib.Path(sys.argv[1])
loop_path = pathlib.Path(sys.argv[2])
out_dir = pathlib.Path(sys.argv[3])
manifest_path = pathlib.Path(sys.argv[4])
header = pathlib.Path(sys.argv[5]).read_text(encoding="utf-8")

opcode_list = header[header.index("#define MG_OPCODES(X)"):]
opcode_list = opcode_list[:opcode_list.index("typedef enum")]
OPCODES = {name: number for number, name in
           enumerate(re.findall(r"\bX\((\w+)\)", opcode_list))}
OP_COUNT = len(OPCODES)
OP_LOADK = OPCODES["LOADK"]
OP_ITER_NEXT = OPCODES["ITER_NEXT"]
OP_ADDLOCAL_FIELD_PROP = OPCODES["ADDLOCAL_FIELD_PROP"]
OP_MOVE = OPCODES["MOVE"]
# Jumps with a 24-bit offset in bytes 1-3, and jumps with register A in
# byte 1 and a 16-bit offset in bytes 2-3.
OFFSET_JUMPS = {OPCODES[name] for name in ("JMP", "LOOP")}
REGISTER_JUMPS = {OPCODES[name] for name in (
    "FORLOOP", "FORLOOP_INC", "FORLOOP_NUM", "FORLOOP_INC_NUM", "FORPREP_STEP",
    "FORLOOP_STEP", "TESTJMP", "TESTERRJMP")}
OP_TESTJMP = OPCODES["TESTJMP"]
# Fused tests, each followed by a JMP word it takes or skips itself.
FUSED_TESTS = {OPCODES[name] for name in (
    "EQI_TEST", "NEQI_TEST", "LTI_TEST", "LEI_TEST", "GTI_TEST", "GEI_TEST",
    "MODI_EQI_TEST", "MODI_NEQI_TEST", "ADD_GT_TEST", "ADD_GE_TEST", "SUB_GT_TEST",
    "SUB_GE_TEST", "TESTSET")}


def read_i32(buf, offset):
    if offset + 4 > len(buf):
        raise ValueError("truncated i32")
    return struct.unpack_from("<i", buf, offset)[0], offset + 4


def read_u32(buf, offset):
    if offset + 4 > len(buf):
        raise ValueError("truncated u32")
    return struct.unpack_from("<I", buf, offset)[0], offset + 4


def skip_string(buf, offset):
    length, offset = read_i32(buf, offset)
    if length == -1:
        return offset
    if length < 0:
        raise ValueError("bad string length")
    end = offset + length
    if end > len(buf):
        raise ValueError("truncated string")
    return end


def skip_value(buf, offset, meta):
    if offset >= len(buf):
        raise ValueError("truncated value")
    value_type = buf[offset]
    meta["value_offsets"].append(offset)
    offset += 1
    if value_type == 0:
        return offset + 8
    if value_type == 1:
        return offset
    if value_type == 2:
        return offset + 1
    if value_type == 3:
        return skip_string(buf, offset)
    if value_type == 4:
        _, offset = parse_function(buf, offset)
        return offset
    raise ValueError("bad value type")


def parse_function(buf, offset):
    meta = {"reg_count_offset": offset + 8, "value_offsets": [], "loadk_offsets": [],
            "offset_jumps": [], "register_jumps": [], "test_jumps": [], "iter_next_offsets": [],
            "fused_update_offsets": [], "fused_test_offsets": []}
    offset += 12
    offset = skip_string(buf, offset)
    offset = skip_string(buf, offset)
    code_count, offset = read_i32(buf, offset)
    if code_count < 0:
        raise ValueError("bad code count")
    code_offset = offset
    meta["code_offset"] = code_offset
    offset += code_count * 4  # instructions
    offset += code_count * 4  # line numbers
    offset += code_count * 4  # columns
    const_count, offset = read_i32(buf, offset)
    if const_count < 0:
        raise ValueError("bad const count")
    for _ in range(const_count):
        offset = skip_value(buf, offset, meta)
    for i in range(code_count):
        inst_offset = code_offset + i * 4
        inst, _ = read_u32(buf, inst_offset)
        op = inst & 0xFF
        if op == OP_LOADK:
            meta["loadk_offsets"].append(inst_offset)
        if op in OFFSET_JUMPS:
            meta["offset_jumps"].append(inst_offset)
        if op in REGISTER_JUMPS:
            meta["register_jumps"].append(inst_offset)
        if op == OP_TESTJMP:
            meta["test_jumps"].append(inst_offset)
        if op == OP_ITER_NEXT:
            meta["iter_next_offsets"].append(inst_offset)
        if op == OP_ADDLOCAL_FIELD_PROP:
            meta["fused_update_offsets"].append(inst_offset)
        if op in FUSED_TESTS:
            meta["fused_test_offsets"].append(inst_offset)
    return meta, offset


def first(meta, key, what):
    if not meta[key]:
        raise ValueError(f"test fixture has no {what}")
    return meta[key][0]


def write_i32(buf, offset, value):
    struct.pack_into("<i", buf, offset, value)


def invalid_constant(data, meta):
    inst_offset = first(meta, "loadk_offsets", "LOADK")
    data[inst_offset + 2:inst_offset + 4] = b"\xff\xff"


def invalid_jump_target(data, meta):
    inst_offset = first(meta, "offset_jumps", "JMP or LOOP")
    data[inst_offset + 1:inst_offset + 4] = b"\xff\xff\xff"


def invalid_loop_jump_target(data, meta):
    # Keeps register A valid so only the jump offset is wrong.
    inst_offset = first(meta, "register_jumps", "FORLOOP or TESTJMP")
    data[inst_offset + 2:inst_offset + 4] = b"\xff\xff"


def iter_next_without_exit_jump(data, meta):
    # The word after ITER_NEXT must be the JMP that leaves the loop.
    exit_offset = first(meta, "iter_next_offsets", "ITER_NEXT") + 4
    struct.pack_into("<I", data, exit_offset, OP_MOVE)


def fused_update_without_error_test(data, meta):
    # A fused `total += d<"key">?` must be followed by the TESTERRJMP it runs.
    test_offset = first(meta, "fused_update_offsets", "ADDLOCAL_FIELD_PROP") + 4
    struct.pack_into("<I", data, test_offset, OP_MOVE)


def fused_error_path_length(data, meta):
    # The TESTERRJMP after a fused `?` must skip exactly three instructions:
    # the VM skips that distance without reading it. A jump of two still
    # lands on an instruction, so only the length check rejects it.
    test_offset = first(meta, "fused_update_offsets", "ADDLOCAL_FIELD_PROP") + 4
    struct.pack_into("<H", data, test_offset + 2, 2 + 0x8000)


def backward_test_jump(data, meta):
    # A TESTJMP aimed back at itself lands on an instruction, but TESTJMP,
    # TESTERRJMP and FORPREP_STEP do not check for interrupts, so only
    # forward jumps are accepted. A FORLOOP checks, and jumps back.
    inst_offset = first(meta, "test_jumps", "TESTJMP")
    struct.pack_into("<H", data, inst_offset + 2, 0x8000 - 1)


def backward_fused_test_jump(data, meta):
    # The JMP word after a fused test, aimed back at the first instruction.
    # The test takes it without checking for interrupts.
    test_offset = first(meta, "fused_test_offsets", "fused test")
    jump_index = (test_offset + 4 - meta["code_offset"]) // 4
    jump = OPCODES["JMP"] | ((-(jump_index + 1) + 0x7FFFFF) << 8)
    struct.pack_into("<I", data, test_offset + 4, jump)


def iter_next_variable_count(data, meta):
    # ITER_NEXT's C operand says whether the loop names one variable or two.
    data[first(meta, "iter_next_offsets", "ITER_NEXT") + 3] = 2


valid = valid_path.read_bytes()
loop = loop_path.read_bytes()
variants = []


def add(name, source, mutate):
    data = bytearray(source)
    meta, end = parse_function(data, 4)
    meta["end"] = end
    mutate(data, meta)
    out = out_dir / f"{name}.mgc"
    out.write_bytes(data)
    variants.append((name, out))


add("bad_magic", valid, lambda data, meta: data.__setitem__(slice(0, 4), b"\x00\x00\x00\x00"))
add("trailing_bytes", valid, lambda data, meta: data.extend(b"\x00"))
add("truncated_file", valid, lambda data, meta: data.__delitem__(slice(len(data) - 1, len(data))))
add("zero_register_count", valid, lambda data, meta: write_i32(data, meta["reg_count_offset"], 0))
add("too_many_registers", valid, lambda data, meta: write_i32(data, meta["reg_count_offset"], 257))
add("invalid_opcode", valid, lambda data, meta: data.__setitem__(meta["code_offset"], OP_COUNT))
add("invalid_register", valid, lambda data, meta: data.__setitem__(meta["code_offset"] + 1, 255))
add("invalid_value_tag", valid, lambda data, meta: data.__setitem__(meta["value_offsets"][0], 255))
add("invalid_constant_index", valid, invalid_constant)
add("invalid_jump_target", loop, invalid_jump_target)
add("invalid_loop_jump_target", loop, invalid_loop_jump_target)
add("iter_next_without_exit_jump", loop, iter_next_without_exit_jump)
add("iter_next_variable_count", loop, iter_next_variable_count)
add("fused_update_without_error_test", loop, fused_update_without_error_test)
add("fused_error_path_length", loop, fused_error_path_length)
add("backward_test_jump", loop, backward_test_jump)
add("backward_fused_test_jump", loop, backward_fused_test_jump)

with manifest_path.open("w", encoding="utf-8", newline="\n") as manifest:
    for name, path in variants:
        manifest.write(f"{name}\t{path}\n")
'@
    $pyFile = Join-Path $TmpDir "mutate_bytecode.py"
    Set-Content -Path $pyFile -Value $pyScript -Encoding UTF8
    $header = Join-Path $RepoRoot "src/magnesium.h"
    $python = Find-Python
    $pythonRun = Invoke-CapturedProcess -FilePath $python.Exe `
        -Arguments @($python.Prefix + @($pyFile, $validMgc, $loopMgc, $mutDir, $manifest, $header)) `
        -TimeoutSeconds $Timeout
    if (-not $pythonRun.Exited) { throw "Python bytecode mutation timed out" }
    if ($pythonRun.ExitCode -ne 0) {
        throw "Python bytecode mutation failed: $($pythonRun.Stderr)"
    }

    $Passed = 0
    $Failed = 0

    Write-Host "Magnesium Bytecode Hardening Tests"
    Write-Host "----------------------------------------------"

    Get-Content $manifest | ForEach-Object {
        $parts = $_ -split "`t"
        $name = $parts[0]
        $path = $parts[1]

        $run = Invoke-CapturedProcess -FilePath $Binary -Arguments @($path) `
            -TimeoutSeconds $Timeout
        if (-not $run.Exited) {
            Write-Host "  FAIL  $name (timed out after ${Timeout}s)" -ForegroundColor Red
            $Failed++
            return
        }
        $output = [string]$run.Stdout + [string]$run.Stderr
        $exitCode = $run.ExitCode

        if ($exitCode -ge 128) {
            Write-Host "  FAIL  $name (terminated by signal)" -ForegroundColor Red
            $Failed++
        } elseif ($exitCode -eq 0) {
            Write-Host "  FAIL  $name (accepted malformed bytecode)" -ForegroundColor Red
            $Failed++
        } elseif ($output -match "error: Cannot load ") {
            Write-Host "  PASS  $name" -ForegroundColor Green
            $Passed++
        } else {
            Write-Host "  FAIL  $name (unexpected output)" -ForegroundColor Red
            $Failed++
        }
    }

    Write-Host "----------------------------------------------"
    $total = $Passed + $Failed
    Write-Host "Results: $total tests | $Passed passed | $Failed failed"

    if ($Failed -ne 0) { exit 1 }
} finally {
    Remove-Item -Recurse -Force $TmpDir
}
