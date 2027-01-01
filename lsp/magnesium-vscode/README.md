# Magnesium Language Server

Language server extension for [Visual Studio Code](https://code.visualstudio.com/) providing rich editing support for the [Magnesium](https://github.com/QNSET-Software-Development/magnesium) programming language.

## Features

- **Diagnostics** - compile errors shown while typing, underlining the exact text, with a hint on how to fix them and a link to a related place (such as where an unclosed bracket opened). A file without errors gets warnings, such as for a variable that nothing uses or a name that a module does not export
- **Autocomplete** - keywords, builtins, stdlib modules, and the names that can be used at the cursor. After a `.`, the fields and methods of a struct, the members of an enum, the exports of a module or the keys of a dict
- **Hover** - descriptive hints for keywords, functions, stdlib members, and the names that a file declares or imports
- **Go to Definition** - jump to where a name is declared, also in an imported file, including parameters, fields, methods, and enum members
- **Find All References** - every place that uses a name, in all files of the open folder; the uses in the open file are highlighted at the cursor
- **Go to Symbol in Workspace** - search the functions, structs, enums and top-level variables of the open folder
- **Quick Fixes** - correct a misspelled name or a word from another language, remove code that never runs or an import that nothing uses, or mark a variable as unused on purpose
- **Signature Help** - parameter info when writing function calls, with the current parameter marked
- **Rename** - rename everything that refers to the same declaration, in every file of the open folder that uses it; a rename that would change what the code means is refused with the reason
- **Outline** - functions, structs, enums, and variables, nested as they are declared
- **Formatting** - auto-indent with consistent 4-space style, for a file or a selection
- **Run Button** - runs the open file in the terminal panel, from the title bar of the editor
- **Snippets** - for functions, structs, enums, conditions, loops, `try` and imports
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
2. Run `code --install-extension magnesium-vscode-3.9.0.vsix`

Versions before 3.9.0 had another ID (`temporary.magnesium-vscode`), so VS Code keeps them as a second extension. `mt install extension` removes it; otherwise uninstall it first, or use the button that the new version shows.

## Configuration

| Setting | Default | Description |
| --- | --- | --- |
| `magnesium.executablePath` | `"magnesium"` | Path to the `magnesium` binary that the language server and the commands use, or a command name found on `PATH`. It can be set only in user settings, not in a workspace's settings, so opening a folder cannot change the program the extension runs |

Semantic highlighting is turned on for Magnesium files (`editor.semanticHighlighting.enabled` in `[magnesium]`), so themes that leave it off by default still color names.

## Commands

- **Magnesium: Run File** - saves the open file and runs it in the terminal panel
- **Magnesium: Run Tests** - runs `magnesium test` in the open folder
- **Magnesium: Start Interactive Mode** - opens a terminal in which each line runs at once
- **Magnesium: Restart Language Server** - restarts the LSP connection

## Requirements

The `magnesium` interpreter must be installed and on `PATH` (or configured via `magnesium.executablePath`). Install it with:

```bash
mt install
```

The extension does not run in Restricted Mode: the language server reads the workspace's files, so VS Code starts it only in trusted folders.
