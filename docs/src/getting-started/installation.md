# Installation

This chapter gets a local Magnesium binary running. The examples assume you are in the repository root.

## Requirements

You need:

| Tool | Why it is needed |
| --- | --- |
| `git` | To clone or update the repository. |
| `make` | To run the build and test recipes. |
| A C compiler | `gcc` or `clang` on Linux/macOS; **LLVM-MinGW (clang)** on Windows. MSVC is not supported: the VM's dispatch loop uses labels-as-values (computed `goto`), a GNU C extension, and the fallback without it is an unsupported work in progress that is also slower. Install LLVM-MinGW with `winget install MartinStorsjo.LLVM-MinGW.UCRT`. |
| `Node.js` and `npm` | Optional, only for the VS Code extension. |

## One-Line Installer

The fastest way to install Magnesium and the VS Code extension:

**Linux/macOS:**

```bash
bash <(curl -sL https://raw.githubusercontent.com/EmeraldStudiosG/magnesium-showcase/main/install.sh)
```

**Windows (PowerShell):**

```powershell
irm https://raw.githubusercontent.com/EmeraldStudiosG/magnesium-showcase/main/install.ps1 | iex
```

This installs the interpreter, shared library, C header, the `mt` toolchain manager, and the VS Code extension (if VS Code and npm are present).

Both installers build from the `main` branch; set `MAGNESIUM_BRANCH` to use another. The Linux/macOS installer installs into `MAGNESIUM_PREFIX` (default `~/.magnesium`). The Windows installer installs into `MAGNESIUM_DIR` (default `%USERPROFILE%\.magnesium`), copies `magnesium.exe` into `MAGNESIUM_BIN_DIR` (default `%USERPROFILE%\.local\bin`), and adds that directory to your user `PATH`. On Windows the extension is built when the `code` command is found, and building it needs npm.

## Build From Source

Clone the repository, enter it, and build:

```bash
git clone https://github.com/EmeraldStudiosG/magnesium-showcase.git
cd magnesium-showcase
make
```

That produces a `magnesium` executable (`magnesium.exe` on Windows) and an `mt` toolchain binary in the repository root. They are not on your `PATH` yet, so run them with their path:

```bash
./magnesium --version
```

## Install to a Prefix

```bash
make install PREFIX=$HOME/.magnesium
```

This installs:

| File | Description |
| --- | --- |
| `bin/magnesium` | Interpreter |
| `bin/mt` | Toolchain manager |
| `lib/libmagnesium.so` | Shared library (`libmagnesium.dylib` on macOS, `libmagnesium.dll` on Windows) |
| `include/magnesium.h` | C header |
| `lib/pkgconfig/magnesium.pc` | pkg-config file, for `pkg-config --cflags --libs magnesium` |

Add the bin directory to your PATH:

```bash
export PATH="$HOME/.magnesium/bin:$PATH"
```

## The `mt` Toolchain Manager

`mt` installs Magnesium core and bindings from the GitHub repository.

### Install Core

```bash
mt install
```

This clones, builds, and installs the interpreter, shared library, headers, `mt` itself, and the VS Code extension (if VS Code and npm are present).

### Install Bindings

```bash
mt install rust
mt install cpp
mt install csharp
```

Each command downloads the binding source from the repository and installs it to `share/magnesium/bindings/<lang>/` under the install prefix.

After installing a binding, `mt` prints usage instructions for that language. See [Embedding and FFI](../reference/embedding.md) for details.

### Install VS Code Extension

```bash
mt install extension
```

Builds and installs the VS Code extension. Install the core first; this also runs automatically during `mt install` if VS Code and npm are detected.

### List Installed Components

```bash
mt list
```

Shows core, each binding, and extension install status.

### Uninstall

```bash
mt uninstall
```

Removes the entire install prefix.

### Custom Prefix

```bash
mt --prefix=/opt/magnesium install
```

The default prefix is `~/.magnesium/`. Set `MAGNESIUM_PREFIX` or pass `--prefix=<path>` to override.

### Other Commands

| Command | What it does |
| --- | --- |
| `mt version` | Print the `mt` version |
| `mt prefix` | Print the install prefix |
| `mt help` | List the commands |

## Run a File

Create `hello.mg`:

```magnesium
print("Hello from Magnesium")
```

Run it:

```bash
magnesium hello.mg
```

## Check Without Running

Use `--check` when you want to compile a file and catch syntax or compile errors without executing top-level code:

```bash
magnesium --check hello.mg
```

On success, Magnesium prints `Syntax OK`. For a `.mgc` file, `--check` loads and verifies the bytecode and prints `Bytecode OK`.

## Build Bytecode

Magnesium can compile a `.mg` file to `.mgc` bytecode:

```bash
magnesium build hello.mg
```

This writes `hello.mgc`. You can run that file directly:

```bash
magnesium hello.mgc
```

Bytecode is versioned. When the VM bytecode format changes, old `.mgc` files must be rebuilt.

## Time a Script

Use `--time` for quick local measurement:

```bash
magnesium --time hello.mg
```

For real performance work, use the benchmark runner, `scripts/run_bench.sh` (or `scripts/run_bench.ps1` on Windows), because it runs the benchmark set consistently and rebuilds compiled artifacts.

## Command-Line Reference

```text
magnesium [options] <script.mg> | <script.mgc> | -
magnesium build <script.mg>
```

| Option | Meaning |
| --- | --- |
| `-v`, `--version` | Print the version |
| `-c`, `--check` | Compile (or verify a `.mgc`) without running |
| `-t`, `--time` | Print the execution time after the script |
| `--timeout <ms>` | Stop the script with a `DeadlineError` after `<ms>` milliseconds |
| `--memory-limit <MB>` | Stop the script with a `MemoryError` when it needs more than `<MB>` megabytes |
| `--lsp` | Start the language server on stdin/stdout |
| `build <script>` | Compile to `<script>.mgc` |
| `-` | Read the script from standard input |

The exit code tells scripts and CI what happened:

| Exit code | Meaning |
| --- | --- |
| `0` | The script finished |
| `1` | Bad command-line arguments, or a file could not be built or loaded |
| `65` | Compile error (including `!strict` type errors) |
| `70` | Runtime error |
| `74` | The script file or standard input could not be read |

Next: [Quick Start](quick-start.md).
