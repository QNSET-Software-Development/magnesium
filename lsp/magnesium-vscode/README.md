# Magnesium Language Server

Language server extension for [Visual Studio Code](https://code.visualstudio.com/) providing rich editing support for the [Magnesium](https://github.com/QNSET-Software-Development/magnesium) programming language.

## Features

- **Diagnostics** - compile errors shown while typing, underlining the exact text, with a hint on how to fix them and a link to a related place (such as where an unclosed bracket opened)
- **Autocomplete** - keywords, builtins, stdlib modules, and document symbols
- **Hover** - descriptive hints for keywords, functions, and stdlib members
- **Go to Definition** - jump to local symbol declarations
- **Signature Help** - parameter info when writing function calls
- **Rename** - rename symbols across the document
- **Formatting** - auto-indent with consistent 4-space style
- **Syntax Highlighting** - a TextMate grammar for keywords, strings and numbers, and semantic tokens from the language server for names (functions, parameters, structs, enums, modules and fields). Both use the standard scopes and token types every color theme styles, so highlighting works in light and dark themes alike
- **Magnesium Dark Theme** - an optional dark color theme; pick it in **Preferences: Color Theme**
- **Status Bar** - shows whether the file compiles; the tooltip gives the error count. When the language server is not running, the item says why, and clicking it restarts the server

## Installation

### Via `mt` (recommended)

```bash
mt install extension
```

### Manual

1. Download the latest `.vsix` from [releases](https://github.com/QNSET-Software-Development/magnesium/releases)
2. Run `code --install-extension magnesium-vscode-3.8.0.vsix`

## Configuration

| Setting | Default | Description |
| --- | --- | --- |
| `magnesium.executablePath` | `"magnesium"` | Path to the `magnesium` binary used by the language server, or a command name found on `PATH`. It can be set only in user settings, not in a workspace's settings, so opening a folder cannot change the program the extension runs |

Semantic highlighting is turned on for Magnesium files (`editor.semanticHighlighting.enabled` in `[magnesium]`), so themes that leave it off by default still color names.

## Commands

- **Magnesium: Restart Language Server** - restarts the LSP connection

## Requirements

The `magnesium` interpreter must be installed and on `PATH` (or configured via `magnesium.executablePath`). Install it with:

```bash
mt install
```

The extension does not run in Restricted Mode: the language server reads the workspace's files, so VS Code starts it only in trusted folders.
