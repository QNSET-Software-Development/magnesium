# Changelog

## v1.3.2 - 2027-01-01

1.3.2 makes programs faster, most of all those that make many small dicts, arrays or strings, and lowers their memory use. Strings can be compared and sorted, and calls can nest 10,000 deep. Several mistakes that used to pass silently are now errors, and `!strict` files no longer reject much code that is correct. `magnesium` can format scripts, run tests and run what is typed line by line. The language server follows the scopes of the language and the files that a script imports, finds every use of a name, warns about likely mistakes and offers fixes. The bytecode format is now 1.19, so `.mgc` files built by 1.3.1 must be rebuilt.

### Compatibility

- `.mgc` files built by 1.3.1 are rejected, with a message that names both formats, and must be rebuilt: the bytecode format is now 1.19 (magic `0x4D470113`).
- Native code must be recompiled. The header of every object shrank from 24 to 8 bytes (`Obj.next` and `Obj.alloc_size` are gone), `ObjString`, `ObjDict` and `CallFrame` have a new layout, and several fields of `VM` and `SavedVMContext` changed. The text of a string, the items of an array and the entries of a dict can now lie inside the object itself, so native code must never free or resize them.
- Giving a struct more values than it has fields, as in `Point(1, 2, 3)` for a struct with two, is a runtime error. The extra values used to be dropped.
- `len`, `push`, `array.push` and `task.run` stop with an error when they get the wrong kind of value, as in `push(5, 1)`. They used to ignore it, and `len(5)` gave `null`. `array.len`, `string.len` and `dict.len` did one or the other, depending on how many results the call was assigned to.
- The same name twice in a parameter list, an enum, a struct or a struct literal is a compile error. The last one used to win.
- An index that is not a whole number is out of range: `a[1.5]` is `null`, `a[1.5]?` and `array.get(a, 1.5)` fail with an `IndexError`, and `a[1.5] = x` is a runtime error. Such an index used to round towards 0. In the same way, positions and counts given to the library, as in `string.sub(s, 1, 2.5)`, and the bounds of `math.random` have to be whole numbers.
- A range that starts or ends past 9007199254740991 (2^53 - 1) is a runtime error, since adding 1 there does not always give the next number. `0..math.huge` still counts until the loop is left. A `step` too small to change numbers as large as the range's is an error too.
- Adding a key to a dict inside a `for` loop over that dict is a runtime error. Changing values and deleting keys is fine. To add keys, loop over `dict.keys(d)`.
- In a `!strict` file, using a name that an imported file does not export or that a library module does not have is a compile error, and so is passing wrong arguments to an imported function. Imports used to count as `any` there. A file that assigns such a name itself, as in `geo.extra = 1`, can use it. When only another file does that, use `geo[name]` with the name in a variable.
- `-0` prints as `0`. The value itself still has its sign: `1 / -0.0` is `-inf`.
- The message for comparing wrong types is now "This comparison needs two numbers or two strings, but got ...".
- `magnesium fmt`, `test`, `repl` and `help` are commands. A script with such a name runs with its path, as in `magnesium ./test`. Without arguments, `magnesium` starts the interactive mode on a terminal instead of printing its usage.
- On Windows, paths are UTF-8 in both directions, so `fs.cwd()` and `os.getenv()` return UTF-8. A path that is not valid UTF-8 is still read in the system code page.
- A runtime error in more than 31 nested calls shows the last 20 and the first 10 of them.

### Language

- `<`, `<=`, `>` and `>=` compare two strings, byte by byte. Comparing a string with a number is still an error.
- `array.sort(arr, before?)` sorts an array in place. It sorts numbers or strings, or anything else with a function that says which of two items goes first. Equal items keep their order.
- Calls can nest 10,000 deep on every platform, instead of 255.
- `T?` is a type for `T` or `null`, as in `next: Node?`. In a data shape, a field of such a type can be missing.
- `geo.Point` is a type that the imported file `geo` exports. `Point` alone means the same when the file itself has no such type.
- The name of an enum is a type, and so are `array`, `dict`, `function` and `error`.

### Command line

- `magnesium` without a script, or `magnesium repl`, runs what is typed line by line and shows the value of each expression. Entries can use everything that earlier ones declared: variables, functions, structs, enums and imports. Ctrl+C stops an entry that is running.
- `magnesium fmt` indents scripts, or every script in a folder. `--check` only names the files that are not formatted, for CI.
- `magnesium test` runs the `test_*.mg` files of a folder. A test passes when it ends without an error, or when it prints the text of its `.expected` file.
- `magnesium --help` lists every command and option.

### Fixes

- `magnesium --check` and the language server reported an error at every `export` of a file, since it cannot run by itself, and nothing else about the file. They now check it as the module it is.
- In a `!strict` file, text with a value in it, as in `_"n: {n}"`, was rejected with "Undefined variable '__builtin_tostring'".
- In a `!strict` file, `[]`, `&< >` and dict literals for a data shape were often rejected although they fit, as in `return []` from a function that returns `[number]`. The items of a literal are now checked one by one wherever its type is known, and the error points at the item that is wrong.
- In a `!strict` file, a struct, a `type` or an `extern` declared inside a function or another block was not known there, so creating the struct gave "Undefined variable". Neither was a method that such a block adds to a struct.
- In a `!strict` file, a struct or a `type` that names itself, or one declared further down, did not know the fields of that type, so using them gave an error such as "File has no field 'size'". Types can now name each other in any order.
- In a `!strict` file, a variable without a written type was taken to hold the value of the last assignment above, even when that assignment stands in a branch, a loop or a function. Correct code was rejected, such as `let best = null` followed by a loop that sets `best` to a number. The variable now counts as `any` from that branch, loop or function on, when the new value has another type.
- In a `!strict` file, `a, b = b, a` mixed up the types of the variables when they differ, and so did `let a, b = b, a` in an inner block. Correct code after it was then rejected.
- In a `!strict` file, `Err("Kind", "message", "hint")` was rejected because of its hint, `error()` because it has no message, and `print` where a function type such as `fn(string): null` is written.
- In a `!strict` file, `return null, Err(...)` was rejected in a function with a return type, although that is how a function fails.
- In a `!strict` file, the items of a variable that starts as `[]` or `&< >` could not be used, and a list or dict without a written type only took items of the types it started with. Correct code was rejected, such as `let user = &< age = 5 >` followed by `user.name = "Ada"`. Such items now count as `any`.
- In a `!strict` file, a value that can be one of two types, such as an item of `[1, get()]`, was taken to have the first type when the other one is not known.
- In a `!strict` file, a struct or `type` from an imported file could not be used as a written type: its fields were not known.
- In a `!strict` file, reading `p["x"]` from a struct was rejected, and so were `let n: number` without a value, calling a method that was stored in a variable, and giving a method or a function inside another function a new value.
- A `!strict` script of less than 1 KB with updates nested inside each other, as in `x[fn() x[...] += 1 end] += 1`, could keep the type checker busy for minutes. That was a risk for hosts that compile scripts they do not trust, since no time limit applies before a script runs.
- `for i in 0.1..2` started at `0.09999999999999998`. A range now starts at exactly the number given.
- Formatting moved all code after a function type inside another type, as in `&<string, fn(): null>`, one level to the right.
- In Windows PowerShell 5.1, the installer stopped before installing the VS Code extension when npm printed a notice.
- About 10,000 nested lookups, as in `d<d<d<...`, overflowed the C stack and ended the process, in a sandbox too. They now give the usual error for code nested too deep.
- The time to compile grew with the square of the length of a line, and of the number of brackets that were never closed. A table of 32,000 small dicts on one line took over 12 seconds and now takes 0.2.
- A script that ended inside a string, right after a backslash, was read past its end.
- `for i in 9007199254740992..9007199254740996` never ended.
- A `for` loop over a dict could end early and miss keys when its body deleted some and added others.
- `math.random(1, 1 / 0)` gave `inf`, and `math.random(0 / 0)` gave `nan`.
- A struct declared inside a function could write to freed memory when the calls before it had just filled the stack. The function then went on with a wrong value.
- `--timeout`, a host's deadline and `vm.cancel` did not stop tasks that queue each other with `task.run`, or other short functions that native code calls one after another. Such calls now count as ticks, like any other call.
- A damaged `.mgc` file whose script claimed to capture variables crashed the VM. It is now refused, like any other damaged file.
- `export let a, b = 1, 2` exported only `a`.
- `export fn Point.scale(self, by)` compiled, but importing the file failed with "Undefined variable 'scale'". A method comes with its struct, so `export` before it now changes nothing.
- On Windows, a file whose name has characters outside the system code page could not be opened, imported, or created under its right name.
- On Windows, importing one module as `"once"` and as `"ONCE"` loaded it twice.

### Performance

Compared with 1.3.1, the 16 benchmarks take 14% fewer CPU cycles on average on Windows and 10% fewer on Linux, without the time to launch. Two are slightly slower: `closure_loop` takes 3% more on Windows and `fallible_lookup` 3% more on Linux. Nine programs that are not benchmarks, among them a graph search, an LRU cache and a quicksort, take 7 to 77% fewer on Windows, 38% on average.

- Dicts with up to 8 entries need no hash table and keep the entries they are made with in one block of memory. Making a dict with one entry and reading it is over 5 times as fast.
- An array literal of up to 32 items is one block of memory. A list of 1.5 million one-item arrays is built in less than half the time and takes 78 MB instead of 209 MB.
- Strings take 40 bytes instead of 64, and joining two short ones copies them instead of keeping both. A dict with 300,000 text keys takes 31 MB instead of 57 MB.
- Turning a number into text is about 6 times as fast, with the same result.
- Arithmetic and comparisons on numbers no longer check the types of their operands first.
- Reading and setting a global takes the same short time however many globals there are.
- Making a closure is cheaper: a program that makes many of them takes 61% fewer cycles.
- Calls, coroutine switches, and loops whose body ends with an `if` do less work.
- The garbage collector frees short-lived objects sooner, looks only at the changed items of large arrays and dicts, gives unused memory back to the system, and interrupts a program less often while it builds a large structure.

### Benchmarks

The 16 benchmarks did not change. How many times faster than Lua 5.4 and CPython 1.3.2 is, from source / from bytecode, with the time to launch the program included. Windows has CPython 3.12 and Linux 3.14:

| Benchmark | Lua, Windows | CPython, Windows | Lua, Linux | CPython, Linux |
| --- | --- | --- | --- | --- |
| `arith_loop` | 1.61 / 1.60 | 7.72 / 7.85 | 1.76 / 1.82 | 7.44 / 7.74 |
| `array_loop` | 1.60 / 1.61 | 4.68 / 4.65 | 2.07 / 2.10 | 5.18 / 5.28 |
| `binary_trees` | 2.99 / 3.19 | 11.39 / 9.63 | 2.94 / 3.12 | 8.67 / 8.50 |
| `call_loop` | 1.44 / 1.44 | 5.45 / 5.50 | 1.41 / 1.53 | 4.14 / 4.18 |
| `closure_loop` | 1.36 / 1.43 | 3.72 / 3.91 | 1.74 / 1.76 | 3.49 / 3.47 |
| `control_flow` | 1.13 / 1.14 | 4.23 / 4.29 | 1.35 / 1.32 | 4.28 / 4.15 |
| `coroutine_switch` | 7.96 / 8.56 | 2.05 / 2.18 | 2.01 / 1.93 | 1.92 / 1.80 |
| `dict_bench` | 2.68 / 2.74 | 2.13 / 2.18 | 3.01 / 3.15 | 1.85 / 2.54 |
| `fallible_lookup` | 1.34 / 1.42 | 4.00 / 5.03 | 1.75 / 1.72 | 5.58 / 5.51 |
| `fib35` | 2.06 / 2.00 | 4.02 / 3.94 | 2.17 / 2.13 | 3.59 / 3.58 |
| `gc_alloc` | 1.60 / 1.62 | 2.69 / 2.75 | 2.39 / 2.39 | 2.68 / 2.74 |
| `mandelbrot` | 1.35 / 1.27 | 7.56 / 5.03 | 1.59 / 1.79 | 5.85 / 6.63 |
| `native_len` | 2.59 / 2.76 | 4.44 / 6.44 | 4.18 / 4.24 | 5.50 / 5.47 |
| `object_fields` | 1.41 / 1.41 | 3.00 / 2.99 | 1.83 / 1.78 | 2.42 / 2.37 |
| `sieve` | 1.47 / 1.71 | 3.34 / 2.60 | 1.83 / 1.83 | 2.83 / 2.76 |
| `string_concat` | 3.64 / 3.68 | 2.15 / 2.16 | 3.93 / 3.70 | 2.44 / 2.24 |

On average, from source, Magnesium is 1.95 times as fast as Lua on Windows and 2.12 times on Linux, and 4.03 and 3.83 times as fast as CPython. It wins all 128 comparisons. The closest is `control_flow` against Lua on Windows, at 1.13 from source and 1.14 from bytecode.

The table compares the fastest of 30 runs, from two rounds of 15. Earlier versions gave medians, but other programs were running this time, and they can only make a run slower. With medians Magnesium also wins all 128 comparisons, and the averages are 2.06 and 2.15 against Lua and 4.30 and 3.63 against CPython.

Starting the program is part of these times: 25 to 45 ms for Magnesium, a few milliseconds less for Lua and 55 to 100 ms for CPython on Windows, and 5, 5 and 14 ms on Linux. Timed without it, Magnesium is faster in all 16 benchmarks on both systems. Its smallest lead is then the one over CPython in `string_concat` on Linux, about 1.2 times.

### Language server

- Rename, go to definition, hover, completion, signature help and the outline follow the scopes of the language, and keep working while code is half typed. They used to compare the text of single lines.
- Rename changes only the names that refer to the same declaration. It used to change every equal word in the file, including other variables, comments and the text of strings. It handles variables, parameters, functions, structs, enums, type aliases, import aliases, fields, methods and enum members, also inside interpolated strings.
- Renaming something that a file exports, or a member of its structs and enums, changes every file in the open folder that uses it.
- A rename that would change what the code means is refused, with the reason: the new name is taken or hides one that is in use, the host provides the name, or a use of it cannot be told for certain, as in `geo[key]`.
- For a name from an imported file, such as `geo.area`, hover, go to definition, signature help and completion show what that file declares, including changes that are not saved yet. Go to definition on the path of an import opens the file.
- Errors in a document are updated when a file that it imports changes in the editor.
- Completion after a `.` offers the fields and methods of a struct, the members of an enum, the exports of a module, the keys of a dict and what a caught error has. Inside `Point { }` it offers the fields that are not set yet, after `@` the globals and after `:` the types, also those of imported files. Elsewhere it offers the names that can be used at the cursor.
- Find all references lists every place in the open folder that uses a name, also for library functions, and the uses in the open file are highlighted at the cursor.
- Quick fixes correct a misspelled name or a word from another language, such as `function` or `else if`, remove an unused import or code that never runs, and mark an unused variable as intended.
- The symbol search of the editor finds functions, structs, enums and top-level variables in the open folder.
- A selection can be formatted by itself, and an editor can ask whether a name can be renamed before it asks for the new one.
- Go to definition and hover also know parameters, loop variables, caught errors, every name of `let a, b`, methods, fields and enum members.
- Signature help covers every built-in and library function instead of 25, marks the parameter being written, and works over several lines.
- The outline nests fields, enum members and the declarations inside functions.
- A request is read correctly whatever the order of its parts. Renaming something to `character` or `uri` could fail in an editor that sends the new name first.
- A cancelled request is answered once. The server used to send an error as a second answer.

### Warnings

A file without errors can now have warnings, in the editor and from `magnesium --check`, which still succeeds. `!nocheck` turns them off. They are about:

- a name that a module or the library does not have, with the closest one it has,
- a call that passes more or fewer values than the function takes, or more than the struct has fields,
- a variable, function or import that nothing uses, unless its name starts with `_`,
- code after `return`, `break` or `continue`.

### VS Code extension 3.9.0

- A run button in the title bar of the editor, and the commands **Run File**, **Run Tests** and **Start Interactive Mode**. They start `magnesium` in the terminal panel.
- Snippets for functions, methods, structs, enums, conditions, loops, `try` and imports.
- The publisher is `qnset`, so the extension has a new ID, and VS Code keeps an older version as a second extension. `mt install extension` removes it, and otherwise the new version offers to.
- CI compiles and packages the extension.

### Versions

- The interpreter, `mt`, the language server, `magnesium.pc` and the Rust, C++ and C# bindings are version 1.3.2. The VS Code extension is version 3.9.0.

### Validation

- On Windows with LLVM-MinGW clang 22, on Windows with clang and Microsoft's libraries, and on Linux with GCC 15.2: the source and CLI suite 171 of 171, the malformed-bytecode suite 17 of 17 and the native C API tests passed. The source suite and native tests also passed with AddressSanitizer and UndefinedBehaviorSanitizer.
- Rust: 205 tests passed. C++: 67 of 67. C#: 67 of 67.
- 47,000 damaged `.mgc` files in the loader and 15,000 damaged source files in the language server caused no memory error.
- 1,000 random renames in projects of several files left every program printing the same as before.
- Version 3.9.0 of the extension runs in VS Code 1.151.

## v1.3.1 - 2026-12-20

1.3.1 fixes bugs in 1.3.0 and adds no new syntax. The most serious one gave wrong values when a function returned several variables in another order than it declared them, and another let a lookup in a small dict run forever. It also fixes crashes on import circles, deeply nested code, coroutines inside coroutines and `?` in a deferred call, lets a function hold any number of loops, keeps dicts used as queues small, no longer lets a closure use the freed memory of a coroutine, and removes four cases where the time grew with the square of the size. Ordinary programs run about 18 to 23% faster (see Performance), and the benchmarks are fairer to Lua and CPython (see Benchmarks). The bytecode format is now 1.18, so `.mgc` files built by 1.3.0 must be rebuilt.

### Compatibility

- `.mgc` files built by 1.3.0 are rejected, with a message that names both formats, and must be rebuilt: the bytecode format is now 1.18 (magic `0x4D470112`). It has seven new instructions, and 1.3.0 compiled its bugs in `return` and deferred calls into the files, which would go on giving wrong values.
- A function that returned several variables in another order than it declared them, as in `return a, c, b`, gave wrong values. Code that worked around it must be updated (see Fixes).
- A deferred call sees only the names declared before its `defer`. `defer print(y)` followed by `let y = 1` used to compile and is now an `Undefined variable` error.
- Code nested more than 200 levels deep is a compile error. 1.3.0 had no limit and crashed, at a depth that depended on the code and the platform.
- Coroutines that resume each other more than 100 levels deep get a `StateError` from `coroutine.resume`. In 1.3.0 this crashed at about 54 levels on Windows.
- A `//[[` comment without its `]]` is a compile error. It used to hide the rest of the file without a message.
- `ObjString` in `magnesium.h` has a new `is_interned` field, and its `hash` is `0` until something needs it. The struct's size is unchanged, and the Rust mirror follows. Native code that reads `hash` directly must call `string_hash(string)`, and code that compares strings by their address must call `values_equal`, since equal texts made while running can be different objects. The `VM` struct has new fields, so native code that reads or writes VM fields directly must be recompiled. So must code that uses the fields of `ObjCoroutine`, `ObjDict` or `ObjNative`, which changed too.
- The calls and loop iterations of a coroutine count as ticks (`vm_ticks`, `vm_set_hook`). 1.3.0 lost most of them each time the coroutine yielded, so a script with coroutines uses more of a tick budget now.

### Fixes

- `return` with several values could give the wrong ones. It wrote each value where the next one belonged before reading it, so when the values were variables in another order than their declarations, a later one was read after it was overwritten: with `a = 1`, `b = 2` and `c = 3`, `return a, c, b` gave `1 3 3`, and `return b, a, c` from `fn f(a, b, c)` gave `2 1 1`. A deferred call that read one of those variables got the wrong value too.
- A `?` in a deferred call, as in `defer fs.remove(path)?`, crashed the compiler inside a function or a `try`. It now works. When it fails, the other deferred calls still run, and then the error goes where a `?` beside the `defer` would send it: to the `catch`, or back to the caller. If the block was already being left because of an error, that first error is kept.
- A deferred call used a variable declared after it when the two had the same name. `defer print(x)` printed an inner `x` that was in scope at the `return` or `break`.
- After a `return`, a deferred call did not see what a closure in another deferred call had changed, and a deferred closure could change the value being returned. The returned values are now fixed before any deferred call runs.
- Looking for a missing key in a small dict could run forever, past any deadline or cancellation, when keys had been added and deleted until no slot of the dict was unused.
- A file that imports itself, or files that import each other in a circle, crashed the compiler. This is now a compile error that names the files in the circle. Imports nested more than 200 files deep are an error too.
- Deeply nested code crashed the compiler and the language server: about 40 functions inside each other, 230 loops, or 1,600 parentheses. So did very long chains, such as 1,750 times `+ x` or 8,100 `elseif` branches. Nesting now has a limit with its own message, a chain that is too long is reported, and an `if` can have any number of `elseif` branches.
- Coroutines resumed inside each other overflowed the C stack.
- A closure that uses a variable of a suspended coroutine read and wrote freed memory once nothing else referred to the coroutine. It now keeps the coroutine alive. A value that such a closure stored in the variable could also be freed while it was still in use. Any script could do this, also in a sandbox, so hosts that run scripts they do not trust should update.
- Adding to the front of a string that was built with about 22,000 or more `+=`, as in `"x" + text`, crashed.
- A function could run out of registers because of statements that had already ended. Each `for` loop, deferred call and `if` with an inlined call in its condition kept one or more until the function ended, so about 120 loops in one function gave `This function uses more than 256 registers.` Every statement now gives its registers back. A module can also export about 250 names instead of 127.
- A file that starts with a UTF-8 byte order mark, which some Windows editors write, did not compile.
- A dict that keys keep entering and leaving, such as a queue, grew for as long as it was used, and so did the VM's table of strings. Both now keep the size their contents need: four million keys in and out take 5 MB instead of 59 MB, and four million short-lived strings 15 MB instead of 89 MB.
- `x + 1e308` and other arithmetic with a number literal too large for an `int` relied on undefined behavior in the compiler.

### Performance

Compared with the same code before these changes, eleven ordinary programs that are not among the benchmarks run 23% faster on Windows and 18% faster on Linux on average, without the time to launch. They include a chess puzzle, a game of life, a tokenizer, a sort, a matrix product and bank accounts, and five of them were written after the work, to check the result. Before, three of the eleven were slower than in Lua 5.4 on Windows and six on Linux. Now none is, but on Linux one is level with Lua and three are only 3 to 7% ahead. The benchmark programs run about 10% faster.

- A condition compiles straight to jumps. `and`, `or` and `not` no longer build a value that is then tested, and each part jumps as soon as it settles the condition: `if not a and not b` is two instructions instead of six, and when `a` is true only the first one runs.
- Comparing two variables in a condition and jumping, as in `while i < j`, is one instruction, like comparing with a small number already was (`EQ_TEST`, `NEQ_TEST`, `LT_TEST`, `LE_TEST` and `TRUEJMP`).
- The VM no longer looks ahead in the bytecode for pairs of instructions it could run together. Those checks cost more than they saved in most programs. Only the compiler decides which instructions to combine now.
- `obj.field = obj.field + value`, also with `-`, `+=` and `-=`, is combined by the compiler for every object (`UPDATEFIELD` and `UPDATEFIELD_IDX`).
- Calling a function and returning one value or none do less bookkeeping, also when some other function's variables are captured by a closure.
- `for item in list` reads the next item directly.
- Text made while running, by `tostring` of a number, formatting, `string.repeat`, `string.replace`, `input` and `fs.read`, is no longer entered in the table that keeps one copy of each text. Looking it up there, adding it and removing it again cost more than making it. Filling a dict with 250,000 such keys and reading them back takes 21% less time. Short text is also kept in the same block of memory as its string, which saves an allocation for each.
- `let x = list[i]` and `let x = obj.field` write the variable without a copy in between.
- `coroutine.resume` and `coroutine.yield` change from one stack to the other in the running dispatch loop, instead of starting a second loop for each resume. One resume and yield take about a third less time than in 1.3.0.
- A new coroutine takes memory only for the registers and calls it uses. Creating and finishing one is 7 times faster on Windows and 4 times on Linux, and 10,000 suspended ones take 11 MB instead of 218 MB.
- A dict remembers the last two keys that were read or set instead of one. Using two of its fields in turn, as in `math.floor(math.sqrt(x))`, finds both without a search.
- Arithmetic and comparisons check for ordinary numbers before whole-number results such as `len()`, since most values are ordinary numbers.
- Reading a string that was built with `+=` one character at a time, with `text[i]`, `string.at` or `string.byte`, took time proportional to the square of its length. So did comparing two such strings. Both are now linear. A loop that adds to a string and also reads its start or middle on every pass is much faster too: 20,000 passes take 5 ms instead of 520.
- Storing new objects in many long-lived ones, such as updating a field of every entity each frame, took time proportional to the square of their number. Each store now takes the same time however many there are.
- A minor collection no longer walks the whole table of strings, so its cost depends on the young objects and not on how many strings the program holds.

### Benchmarks

The 16 benchmarks were reviewed for fairness. Several gave Magnesium an advantage that had nothing to do with its speed, so 26 of the 48 files changed. The changes and their reasons:

- `call_loop` is described as 10 million function calls, but the Magnesium compiler inlined the function, so its version made none. The function now has a variable of its own in all three languages, which keeps it from being inlined.
- `fib35`, `binary_trees`, `sieve` and `mandelbrot` used a global function in Lua, which looks the name up in a table on every call. They now use `local function`, as Lua code normally does. `fib35` runs 18% faster in Lua that way. Its Magnesium version now tests `n < 2` like the other two, instead of `n <= 1`.
- The 12 benchmarks whose CPython version ran its loop at the top level of the file now run it inside a function. CPython reads local variables faster than global ones, which made the six that were measured separately 31% to 44% faster.
- `dict_bench` used the numbers from 0 to 249,999 as text keys. Magnesium keeps the text of whole numbers below 262,144, so its second loop did not have to make the keys again. The keys now start at 1,000,000.
- `array_loop` and `gc_alloc` count from 1 in Lua, which saves it an addition on every step.
- `binary_trees` uses `__slots__` in CPython, as `object_fields` already did.
- `string_concat` now reads the text it builds. Magnesium joins the pieces of a string when it is first read, and the benchmark never did.

How many times faster than Lua 5.4 and CPython Magnesium was before and after the changes, both measured with the same build on Windows, before the speed changes above (medians of 15 runs, with the time to launch the program included):

| Benchmark | Lua, source | Lua, bytecode | CPython, source | CPython, bytecode |
| --- | --- | --- | --- | --- |
| `arith_loop` | 1.31 -> 1.17 | 1.42 -> 1.37 | 7.99 -> 5.31 | 8.42 -> 5.39 |
| `array_loop` | 1.39 -> 1.33 | 1.55 -> 1.72 | 5.84 -> 3.67 | 5.25 -> 4.53 |
| `binary_trees` | 2.16 -> 2.17 | 2.31 -> 2.34 | 5.77 -> 5.38 | 5.72 -> 5.36 |
| `call_loop` | 1.58 -> 1.08 | 1.61 -> 1.11 | 7.66 -> 3.82 | 7.43 -> 3.83 |
| `closure_loop` | 1.29 -> 1.28 | 1.36 -> 1.32 | 4.39 -> 3.25 | 4.41 -> 3.07 |
| `control_flow` | 1.06 -> 1.16 | 1.18 -> 1.16 | 5.32 -> 3.82 | 5.25 -> 3.86 |
| `coroutine_switch` | 4.51 -> 4.35 | 4.51 -> 4.43 | 2.04 -> 1.85 | 2.13 -> 1.87 |
| `dict_bench` | 1.56 -> 1.34 | 1.55 -> 1.32 | 1.78 -> 1.38 | 1.80 -> 1.24 |
| `fallible_lookup` | 1.23 -> 1.22 | 1.46 -> 1.15 | 5.05 -> 3.30 | 5.28 -> 3.35 |
| `fib35` | 2.00 -> 1.58 | 2.01 -> 1.59 | 3.13 -> 3.05 | 3.17 -> 3.06 |
| `gc_alloc` | 1.63 -> 1.39 | 1.69 -> 1.54 | 3.64 -> 2.31 | 3.64 -> 2.44 |
| `mandelbrot` | 1.01 -> 1.02 | 1.13 -> 1.18 | 4.14 -> 3.93 | 3.90 -> 4.37 |
| `native_len` | 1.91 -> 1.98 | 2.16 -> 2.08 | 5.76 -> 3.48 | 6.11 -> 3.34 |
| `object_fields` | 1.08 -> 1.24 | 1.23 -> 1.23 | 2.45 -> 2.49 | 2.42 -> 2.40 |
| `sieve` | 1.07 -> 1.24 | 1.11 -> 1.13 | 2.13 -> 2.47 | 2.25 -> 2.34 |
| `string_concat` | 2.93 -> 2.95 | 3.20 -> 3.42 | 1.92 -> 1.77 | 2.56 -> 2.56 |

Most leads are smaller. The largest changes are `call_loop` and `fib35` against Lua, and the loops against CPython. Small differences are noise: `fallible_lookup` from bytecode moved from 1.46 to 1.15 against Lua although neither version of it changed.

How many times faster than Lua 5.4 and CPython the finished 1.3.1 is, with the speed changes, from source / from bytecode (medians of 15 runs, with the time to launch the program included). Windows has CPython 3.12 and Linux 3.14:

| Benchmark | Lua, Windows | CPython, Windows | Lua, Linux | CPython, Linux |
| --- | --- | --- | --- | --- |
| `arith_loop` | 1.38 / 1.30 | 5.08 / 4.82 | 1.44 / 1.53 | 5.34 / 5.32 |
| `array_loop` | 1.34 / 1.32 | 3.08 / 3.01 | 1.89 / 1.86 | 4.40 / 4.11 |
| `binary_trees` | 2.14 / 1.97 | 4.92 / 4.52 | 2.28 / 2.47 | 5.01 / 5.27 |
| `call_loop` | 1.20 / 1.24 | 4.11 / 4.25 | 1.39 / 1.40 | 3.69 / 3.62 |
| `closure_loop` | 1.33 / 1.37 | 3.05 / 3.14 | 1.59 / 1.64 | 3.07 / 3.07 |
| `control_flow` | 1.17 / 1.19 | 3.44 / 3.14 | 1.21 / 1.16 | 3.09 / 3.18 |
| `coroutine_switch` | 4.31 / 4.17 | 1.71 / 1.72 | 1.57 / 1.58 | 1.45 / 1.26 |
| `dict_bench` | 1.53 / 1.67 | 1.46 / 1.52 | 1.65 / 1.71 | 1.12 / 1.15 |
| `fallible_lookup` | 1.31 / 1.20 | 3.12 / 3.52 | 1.54 / 1.55 | 3.97 / 4.32 |
| `fib35` | 1.75 / 1.83 | 3.10 / 3.49 | 1.77 / 1.81 | 2.93 / 2.93 |
| `gc_alloc` | 1.36 / 1.39 | 2.21 / 2.13 | 1.79 / 1.88 | 2.04 / 2.10 |
| `mandelbrot` | 1.30 / 1.10 | 4.15 / 3.60 | 1.33 / 1.37 | 4.49 / 4.14 |
| `native_len` | 1.93 / 1.93 | 2.92 / 3.06 | 2.68 / 2.91 | 3.26 / 3.56 |
| `object_fields` | 1.30 / 1.24 | 2.13 / 2.51 | 1.71 / 1.78 | 2.18 / 2.26 |
| `sieve` | 1.21 / 1.28 | 2.33 / 2.45 | 1.39 / 1.50 | 2.11 / 2.08 |
| `string_concat` | 2.77 / 2.87 | 2.13 / 1.91 | 3.36 / 4.04 | 2.37 / 2.59 |

On average, from source, Magnesium is 1.59 times as fast as Lua on Windows and 1.72 times on Linux, and 2.88 and 2.90 times as fast as CPython. It wins all 128 comparisons.

Starting the program is part of these times: about 55 ms for Magnesium and Lua and 95 ms for CPython on Windows, and about 11 and 22 ms on Linux. Timed without it, Magnesium is faster in all 16 benchmarks too. The closest is `coroutine_switch` against CPython on Linux, at 1.05 to 1.1 times.

### Versions

- The interpreter, `mt`, the language server, `magnesium.pc` and the Rust, C++ and C# bindings are version 1.3.1. The VS Code extension did not change and stays at 3.8.0.

### Documentation

- The README describes how the benchmarks are kept fair, what the time to start a program does to the results and why the benchmarks changed, the current opcode count, the fixed limits, where a coroutine's saved context lives and how the remembered set works, and `llms.html` lists what changed since 1.3.0.
- The syntax reference lists the new limits, and the chapters on functions, modules and coroutines describe what a deferred call sees, `?` in a `defer`, import circles and the depth limit.
- The book's front page says it describes Magnesium 1.3 instead of 1.2, and its list of chapters names `while`.
- The book's syntax highlighter knows `while`, `step` after a range, the `bit` module, and hexadecimal, exponent and `_`-separated numbers.
- The variables chapter shows the new number forms and how to swap two variables.

### Continuous integration

- The workflows use current versions of GitHub's actions, which run on Node.js 24.
- The docs workflow deploys the book only from the public repository. In a copy without a Pages site, the deploy step always failed.

### Validation

- On Windows with LLVM-MinGW clang 22: the source and CLI suite 147 of 147, the malformed-bytecode suite 17 of 17 and the native C API tests (61 test functions) passed, and so did the same suites built with UndefinedBehaviorSanitizer, and the source suite and native tests built with AddressSanitizer.
- Rust on `x86_64-pc-windows-gnu`: 205 tests passed (7 host API, 58 integration, 114 `.mg`, 26 raw FFI), and `rust_call` ran; clippy and rustfmt report nothing. C++: 67 of 67. C#: 67 of 67.
- The native test for bytecode nested too deeply wrote a file of an old format, which the loader refused for that reason. It now writes the current format, and checks that a file with one level less loads.
- The release benchmark gate passed on Windows and on Linux (Ubuntu with GCC 15.2, Lua 5.4.8 and CPython 3.14) with 15 runs per workload: Magnesium beat Lua 5.4 and CPython in all 64 comparisons on each. The closest margins on Windows were against Lua for `mandelbrot` (1.10x from bytecode, 1.30x from source) and `control_flow` (1.17x from source), and on Linux against CPython for `dict_bench` (1.12x from source, 1.15x from bytecode). Two earlier results led to changes above: `dict_bench` from bytecode lost to CPython on Linux (0.97x) before text made from numbers was left out of the string table, and without the time to start the program `coroutine_switch` lost to CPython (0.75x on Linux) before the dispatch loop switched coroutines itself.
- On Linux, `make test` passed.

## v1.3.0 - 2026-12-20

1.3.0 adds `while` loops, range steps, assignments to several targets, exponent, hexadecimal and `_`-separated number literals, trailing commas, dict keys of any value and a `bit` module. Errors now mark the exact code they are about, name the values involved and suggest a fix, on the command line, in the language server and through the embedding API, and every message is reworded to say the problem in one sentence and the fix in a hint. It fixes compiler bugs that could end a loop early, let a loop skip its deadline checks, read an argument too late and gave closures made in a loop the wrong variables, makes `nan == nan` false, makes calls and loops faster, and makes `math.random` give the same numbers on every platform. Hosts get new controls: calling script functions and resuming coroutines, a module resolver, hooks with a deterministic count of work, loading bytecode from memory, version queries and peak memory. The language server's formatter is fixed, Magnesium is colored in every editor theme, the VS Code extension is hardened, and the repository links point to the new home of the project. The bytecode format is now 1.17, so `.mgc` files built by 1.2.0 must be rebuilt.

### Compatibility

- `math.random` gives different numbers than in 1.2.0 for the same seed, now the same ones on every platform (see Fixes).
- The `VM` struct has new fields. Native code that reads or writes VM fields directly, such as `vm->suppress_error_output`, must be recompiled. The functions of the C API keep their signatures. `Chunk` has a new `columns` field and `ASTNode` new `start` and `length` fields, and the Rust mirrors follow.
- Errors read differently (see Errors). Compile errors print as `error: <message>` with the file, line and column, the line of code with the error marked and a hint, instead of `[line 3] Error at 'x': ...`; runtime errors print as `error[RuntimeError]: <message>` the same way, followed by the calls that led there. Most messages are reworded, for example `Arithmetic expected numbers, got string.` is now `Arithmetic needs numbers, but got a string ("x").` and `Expected 1 argument but got 0.` is now `one() takes 1 argument, but this call passes 0.` A host or test that compares error text must be updated.
- The messages of error values are reworded too, so a script that compares `err.message` must be updated: a missing key gives `The dict has no key 'port'.` instead of `Key not found: port`, an index past the end `Index 9 is out of range for an array of 3 items.` instead of `Index out of range: 9`, a missing struct field `Point has no field 'z'.` instead of `Field not found: z`, and a standard function given the wrong kind of argument `fs.read() needs a path string, but got a number (5).` instead of `fs.read expected a string path`. The error kinds are unchanged.
- `vm_last_error_trace` lists one call per line as `  at area (shapes.mg:12:9)`, innermost first, instead of `[line 12] in area()`.
- A standard library function's name includes its module, so `print(math.sqrt)` shows `<native math.sqrt>` and an error names `bit.band()` instead of `band`.
- `magnesium build` no longer prints `Compilation failed.` after the errors.
- The command line's own errors start with `error:` like the others, as in `error: Cannot open "game.mg".` instead of `Could not open file "game.mg".`, and `error: No script given.` instead of `Error: No script provided.` A script that reads them must be updated.
- When the command line cannot load a `.mgc` file, the message gives the reason: `error: Cannot load game.mgc: The bytecode is truncated, damaged or fails verification.` A `vm.spawn` of a `.mgc` file that does not load gives the reason too.
- The `IS_ERROR` macro in `magnesium.h` is renamed `IS_ERROR_OBJ`. Native code that uses it must change the name. See Fixes.
- `.mgc` files built by 1.2.0 are rejected, with a message that names both formats, and must be rebuilt: the bytecode format is now 1.17 (magic `0x4D470111`). 1.2.0 compiled two of the bugs fixed below into its bytecode, and the verifier now rejects the jumps that let a loop skip its interrupt checks.
- A call now evaluates its arguments left to right and passes each one's value at that point. A program whose later argument changes a variable passed earlier in the same call now passes the earlier value (see Fixes).
- `while` is a keyword. A variable or function named `while` must be renamed.
- `nan == nan` is now `false`, and `nan != nan` is `true`; `array.contains` and `array.index_of` no longer find `nan` (see Fixes).
- In `!strict` files, assignments are now type-checked, so code that stores a value of the wrong type in an annotated variable, field or collection, which compiled before, now stops with a type error (see Fixes).
- A number directly followed by a letter, as in `12abc`, is now reported as one malformed number instead of a number and a name.
- Dict keys are no longer only strings. `d[1] = x`, `dict.set(d, 1, x)` and the other `dict` functions used to stop with "Dictionary key must be a string", and `d<1>?` failed with a `TypeError`; they now use `1` as a key, and a missing one is a `KeyError`. Only `null` and `nan` are refused as keys.
- `DictEntry.key` in `magnesium.h` is now a `Value`, not an `ObjString *`, and a deleted entry's key is `DICT_DELETED_KEY` instead of `TOMBSTONE_KEY`. The struct's size is unchanged, and the Rust mirror follows. Native code that reads dict entries directly must be updated; `dict_get`, `dict_set` and `dict_delete` keep their string-key signatures.
- `step` after a range, on the same line, now starts a step. A one-line loop whose body starts with a call to a function named `step`, as in `for i in 0..3 step(i) end`, must put the body on its own line. `step` stays an ordinary name everywhere else.
- A closure made in a block now keeps that block's variables, and each loop iteration has its own (see Fixes). A program whose closures, made in a loop, read the variables of a later iteration now reads those of the iteration that made them.

### Language

- `while <condition> ... end` runs its body while the condition holds. `break` and `continue` work as in other loops, and `continue` checks the condition again.
- An assignment can have several targets: `a, b = b, a` swaps two values, and `value, err = f()` takes both results of a call. Every value is computed before any target is assigned, and the targets are assigned from left to right. Targets can be variables, globals, fields and indexes. `let` takes the same lists, as in `let x, y = 1, 2`. The number of values must match the targets unless there is a single value, and a mismatch is a compile error that names both counts.
- Number literals can have an exponent (`1e6`, `2.5e-3`), be hexadecimal (`0xFF`), and use `_` between digits (`1_000_000`, `0xFF_FF`). A hexadecimal literal above 2^53, which a number cannot hold exactly, and a decimal literal too large for a number are compile errors.
- Every list in brackets may end with a comma: array and dict literals, struct literals, call arguments, parameters, enum variants, and the lists in types.
- `dict.key?` fails with a `KeyError` when the key is missing, like `dict["key"]?`, and `p.field?` fails with a `FieldError` when a struct has no such field. Before, `?` after a field name was a compile error.
- A dict key can be any value except `null` and `nan`, and two keys are the same key exactly when `==` says they are equal: numbers by value (`1` and `1.0` are one key, and so are `0` and `-0`), strings by contents, and arrays, dicts, structs and functions by identity. `1`, `"1"` and `true` are three keys. A dict literal can name number, negative number, `true` and `false` keys, as in `&< 1 = "one", true = "yes" >`, and a dict prints its keys that way. Iteration, `dict.keys` and every `dict` function give keys back with their own type. Storing a `null` or `nan` key is a runtime error that says why. String keys are as fast as before: `dict_bench` takes the same time as in 1.2.0.
- In `!strict`, a dict literal's key type comes from its keys, so `&< 1 = "a" >` is a `&<number, string>`, and an index of the wrong key type is a type error.
- A range loop can count by a step: `for i in 0..10 step 2` gives 0, 2, 4, 6 and 8, `for i in 10..=0 step -5` gives 10, 5 and 0, and the step can be any number expression. A range that goes the other way from its step runs no times, and a step of `0` or `nan` is a runtime error. With a fractional step each value is the start plus a whole number of steps, so rounding does not add up: `0..=1 step 0.1` runs 11 times and ends at exactly `1`, and `0..1 step 0.1` runs 10 times. `step` is a keyword only on the line of the range.
- A new standard module, `bit`, has bitwise operations on the unsigned 32-bit pattern of whole numbers: `bit.band`, `bit.bor` and `bit.bxor` (one or more numbers), `bit.bnot`, `bit.lshift`, `bit.rshift` and `bit.arshift`. A number is taken modulo 2^32, so `-1` is `0xFFFFFFFF`, and results are never negative. A fraction, `nan`, `inf` or non-number is a runtime error that names the function and the value. A program that already has its own global named `bit` keeps it, since a script's definition replaces the built-in one.

### Errors

- Every compile error now marks the exact text it is about, by line and column, and the command line prints the line of code with the text underlined, a short label and a hint on how to fix it. Where a second place explains the error, it is shown too: an unclosed bracket points back at where it opened, an assignment to a constant at the constant's declaration, an unknown enum member at the enum. On a terminal the errors are colored; `NO_COLOR` turns that off.
- A misspelled name suggests the closest one in scope (`Undefined variable 'totl'.` with the hint `The closest name is 'total'.`), and so do unknown enum members, struct fields and methods. Words from other languages get a message or a hint of their own. A function that starts with `function`, `def`, `func` or `fun`, and an `elif` or `elsif` branch, are named at the word (`Use 'fn', not 'function'.`) and the rest of the file is still checked; `var`, `local`, `nil`, `None`, `this` and others get a hint. All of them stay ordinary names elsewhere.
- A block that is never closed is reported at the line that opened it, and when an `end` indented like an outer block closed the wrong block, at the block that is missing its `end`. A missing `then`, `]` or `)` at the end of a line is reported there, `else if` asks for `elseif`, a keyword used as a name says it is a keyword, a stray `end`, `else` or `catch` says what it lacks, and `x++`, `if x = 5` and a `while ... then` each get a hint. Unknown characters are named, with a hint for `#`, `'`, `|`, `^`, `~` and the like.
- Runtime errors mark the operator, call or name that failed, name the values involved (`but got a string ("x") and null`), and give a hint where one helps, such as when a missing dict key made a value null. A call with the wrong number of arguments names the function. The stack trace gives each call's file, line and column.
- `!strict` type errors mark the value that has the wrong type and read as sentences: `This value is a string, but the variable is declared as a number.` Types print the way they are written, such as `fn(number): string` or `&<string, number>`, and a data shape alias by its name, as a struct is.
- A field that a struct or a data shape does not declare gets the same error however the code reads or sets it (`player.level`, `player["level"]`, `player.level?`, an assignment or a struct literal): `PlayerData has no field 'level'.`, with the closest field, or else the list of fields, as the hint. The hints that list fields or enum members end a long list with how many names they leave out (`... and 31 more.`).
- An import of a module with errors reports the module's own errors, with the module's file, and an error at the import that links to the first of them.
- Every message, from the parser, the compiler, the type checker, the VM, the standard library and the command line, says the problem in one short sentence and puts the fix in the hint, in plain words: `This gives 3 values to 2 variables.` with `Remove the extra value, or add a variable for it.`, instead of `2 targets but 3 values. Give each target one value, or use one call that returns several values, as in 'let v, err = f()'.` An example appears only where it shows the syntax, and uses the program's own names where it can, as in `Give it one, as in 'const LIMIT = 10'.`
- Error values, from a failed lookup with `?` and from the standard library functions that return errors, read the same way and carry hints: `Index 9 is out of range for an array of 3 items.` with `Indexes go from 0 to 2.`, `The dict has no key 'port'.` with `Check with dict.has() first, or use dict.get() with a default.`, and `string.at() needs a string, but got a number (5).`
- Deadline, cancellation and memory-limit errors print with their kinds (`DeadlineError`, `CancelledError`, `MemoryError`).

### Fixes

- A numeric `for` loop could end early. When the loop body ended with an `if` (or the last branch of an `elseif`) whose last statement was `n += <number>`, and the condition was a call, a `not`, a boolean variable, `and` or `or`, or a dict lookup, the first time the condition was false ended the whole loop instead of going on to the next iteration, with no error. For example `for i in 0..10 if big(i) then count += 1 end end` counted 0 instead of 4 when `big(0)` was false. The compiler combined a final `n += <number>` with the loop's jump back to the start, even when another branch jumped to that point. Range loops no longer have that jump (see Performance), and `while` and `loop` combine the two only when nothing else jumps there.
- A `for` loop could run past its deadline, its cancellation and its memory limit check, and without counting ticks for hooks. When the body ended with an `if` whose test compares with a small whole number, as in `if i < 0`, `if i % 2 == 0` or `if a + b > 3`, an iteration where the test failed jumped straight back to the start of the loop, past the check that the jump back normally makes. `--timeout 200` did not stop `for i in 0..2000000000 if i < 0 then n += 2 end end`, which ran for seven seconds, and a tick budget never ran out. 1.2.0 had the same bug. Those jumps now go through the loop's own test or jump back, which check, and the bytecode verifier rejects a backward jump from a fused test or from `TESTJMP`, `TESTERRJMP` or `FORPREP_STEP`, since none of them checks for interrupts.
- A call read a variable passed as an argument only after evaluating the arguments after it, so `print(x, change_x())` printed the value `change_x` gave `x`, and `box.show(w, replace_box())` called the method on the new `box`. Calls the compiler inlines, such as a one-line `fn pair(a, b) return a * 10 + b end`, did the same. Arguments, the receiver and the callee are now evaluated and passed left to right, as written, which is also what Lua does.
- `math.random` used the C library's `rand()`, so it returned only 32,768 different values on Windows, gave other numbers for the same seed on each platform, and shared one state across every VM and thread in the process, so a VM's `math.randomseed` could change another VM's numbers. It is now xoshiro256** (Blackman and Vigna), seeded through SplitMix64, with its own state in each VM: a seed gives the same sequence on every platform, `math.random()` has 53 random bits, and a `vm.spawn` child starts its own sequence. A VM that is never seeded starts as if seeded with 0, so it gives the same numbers on every run, as before; seed with `os.time()` for different ones. `math.randomseed` also no longer converts a negative, fractional or huge seed in a way the C standard leaves undefined: a whole number in the 64-bit range is used by its value, any other number by its bits.
- On Windows, `<windows.h>` defines its own `IS_ERROR`, a test of a status code. In a host that included `<windows.h>` after `magnesium.h`, `IS_ERROR(v)` silently used the Windows test, and whether a value counted as an error depended on its memory address. The include order could also break the host's own uses of the Windows macro. Magnesium's macro is now `IS_ERROR_OBJ`, so both headers work in either order.
- `nan == nan` was `true`, unlike IEEE 754 and every common language, because `==` treated two values with identical bits as equal before comparing numbers, and every NaN the VM makes has the same bits. `nan` now equals nothing, itself included, in `==`, `!=`, `array.contains` and `array.index_of`.
- `!strict` checked the type of a variable's initial value but not of later assignments: `let count: number = 1` followed by `count = "two"` compiled without an error. The checker now checks every assignment, including fields, indexes, the fields of a data shape set by name or by key, and multiple targets.
- A closure did not keep a variable declared in a block, such as a loop body or an `if` branch. The compiler closed captured variables when a function returned but never when a block ended, because its check for the block's variables was off by one level. At the top level of a file the closure then read whatever later code put in the variable's register, so closures made in `for i in 0..3 let j = i push(fs, fn() return j end) end` returned the `print` function after a later `print` call; inside a function, every closure made in a loop saw the last iteration's values. 1.2.0 had the same bug. Each block now closes its captured variables when it ends, so every loop iteration, of every kind of loop, has its own variables.
- Setting a range loop's variable to something other than a number, as in `for i in 0..3 i = "x" end`, made the loop run until its deadline, since the count was no longer a number. It is now a runtime error that says the variable must stay a number.
- A variable inside a function could not reuse the name of a constant outside it: after `const limit = 10`, `let limit = 1` in a function followed by `limit = 2` was a compile error, `Cannot assign to constant.` The nearest declaration now decides.
- A struct with something other than a name where a field belongs, as in a stray `5`, made the compiler loop forever. It is now an error at that token.

### Performance

- The compiler writes a call's arguments, receiver and callee straight into the registers the call uses, instead of into temporary registers that it then copied. `fib(n - 1)` takes one instruction less, and `pos.move(1, 2)` two.
- A `loop` or `while` whose body ends with `n += <number>` combines that update with the jump back to the start, and a plain jump to the end of a `loop` body goes straight back to the start.
- A range loop tests at the bottom: one `FORLOOP` instruction after the body counts, checks the end and jumps back, so each iteration runs one instruction for the loop instead of a jump back and a test. `continue` and the ends of `if` branches go to that test.
- Constants that a loop reads, such as the `false` in `flags[j] = false` or the `1000000` in `while i < 1000000`, are loaded once before the loop instead of on every iteration.
- A function that ends without `return`, or with a bare `return`, returns `null` with one instruction instead of two.
- Calls and returns no longer clear the stack slots a call used; the garbage collector clears dead slots above the stack top when it runs instead.
- `let row = []` and `let d = &< >` create the collection in the variable's register instead of creating it elsewhere and copying it.
- The code that builds error messages runs outside the VM's dispatch loop, so the new messages cost nothing when no error happens.

Measured on Windows with the interpreter's own timer, which counts whole milliseconds, against 1.2.0 built with the same compiler flags (medians of two sessions of about 20 runs each, alternating the two builds):

- Calls take 10 to 17% less time (`call_loop`, `fib35`), and closure calls 7 to 9% (`closure_loop`).
- Loops take 5 to 22% less time: `sieve` about 19%, `gc_alloc` 13%, `native_len` 12%, `arith_loop` 10%, `array_loop` 8% and `mandelbrot` 6%.
- `object_fields` takes 4 to 8% less time, and `binary_trees`, `dict_bench` and `coroutine_switch` the same.
- `control_flow` is 1 to 2 ms slower, 24 to 25 ms instead of 22 to 24. `fallible_lookup` and `string_concat` finish too quickly for this timer to compare.

### Embedding API

- `vm_call` calls a Magnesium function, or a native function, with arguments and returns all of its results, under the VM's deadline, cancellation and memory limit. It works between runs and from inside a native function while a script runs, where the call gets its own stack and host calls nest up to `MG_MAX_HOST_CALL_DEPTH` (32) deep.
- `vm_resume` resumes a coroutine made with `coroutine.create` until it yields, returns or fails, so a host can drive one a step at a time.
- `dict_get_value`, `dict_set_value` and `dict_delete_value` take dict keys of any value, and `dict_key_is_valid` tells whether a value can be a key. `dict_set_value` stores nothing for a `null` or NaN key.
- `vm_set_module_resolver` lets the host supply modules, for example from a package in memory. Imports ask the resolver first, in sandbox mode too, and it hands over a module's source and canonical name with `vm_provide_module`; the canonical name is the module's key in the module cache. `vm_forget_module` drops one module, or all of them, from the cache, so the next import runs it again.
- `vm_set_hook` calls a host function every N ticks, where a tick is a function call or a loop iteration, with the running function, file, line and call depth. Ticks depend only on the script, its input and the runtime version, so a budget in ticks stops a script at the same point on every machine; `vm_ticks` returns the count. The hook stops a script by returning false, with the error it raised with the new `vm_raise_error(vm, kind, message)`. Hooks run at calls and loop iterations, not on every line, and without a hook the count costs nothing extra: the VM already stops at those points to check deadlines and cancellation.
- `vm_load_bytecode_from_memory` loads a `.mgc` image from a buffer, with the same checks and verifier as a file. Both loaders now say why they rejected an image, in `vm_last_error` with the kind `BytecodeError`: not a bytecode file, another bytecode format (naming both formats), or a truncated, damaged or unverifiable image.
- `mg_version`, `mg_version_number` and `mg_bytecode_format` report the version and bytecode format of the runtime a program runs with, and `MG_VERSION_NUMBER` the version of the header it was compiled against.
- `vm_peak_bytes_allocated` and `vm_reset_peak_bytes_allocated` report the most memory a VM has had allocated at once. The peak is taken when a collection starts, the only time the count goes down, so it costs nothing per allocation.
- `vm_compile_error_count` and `vm_compile_error` give every error of the last failed compile as an `MgCompileError`: file, line, column and length, the message, a label, a hint and a related place. A failed compile also sets the last error, with the kind `CompileError`, and prints the errors unless the VM keeps errors quiet. `vm_last_error_column` and `vm_last_error_hint` give the column and hint of the last error, compile or runtime.
- The VM keeps a column and length for each instruction, and `.mgc` files store them, so errors from bytecode point at the same text.

### Bindings

- The Rust, C++ and C# bindings expose all of the above. Rust: `Vm::call` and `Vm::resume` (and the same on `NativeContext` inside callbacks), `set_module_resolver`, `forget_module`, `forget_all_modules`, `set_hook` with `HookResult`, `ticks`, `load_bytecode_from_memory`, `peak_bytes_allocated`, and `magnesium::version`. C++: the same names on `mg::Vm`, with a hook that returns a bool and can call `raise_error`, plus `mg::version`. C#: `Call`, `Resume`, `SetModuleResolver`, `ForgetModule`, `SetHook`, `Ticks`, `RaiseError`, `LoadBytecodeFromMemory`, `PeakBytesAllocated` and `Vm.Version`, and `SaveBytecode` and `LoadBytecode`, which the C# binding lacked. A C# `Call` with 256 or more arguments returns the new `HostErrorKind.InputTooLong`, as Rust's `HostError::InputTooLong` already did for oversized input.
- A call made from inside a native callback that fails returns its error to the callback and clears it from the VM, so the callback decides whether to hand the script a recoverable error or stop it. A resolver that panics or throws fails the import, and a hook that does stops the script with a `HookError`; neither unwinds into C.
- The Rust `MgDict` has `get_value`, `set_value`, `delete_value` and `is_valid_key` for keys of any value, and the C++ `mg::MgDict` has `get_value`, `set_value`, `del_value` and `is_valid_key`. The string-key methods are unchanged.
- The Rust `magnesium-sys` crate builds with clang-cl for `x86_64-pc-windows-msvc`. Its build script rejected every MSVC-like compiler, clang-cl included; it now rejects only `cl.exe`. The C++ CMake build, which already accepted clang-cl, now also builds with `-ffp-contract=off` there.
- The syntax tree and token types in the Rust `magnesium-sys` crate cover the new syntax: `MgTokenType::While`, `NodeType::ValueList`, `MultiAssign` and `Register` with their structs, the condition of a `while` in `ASTLoop`, the step in `ASTForRange`, and `field_syntax` in `ASTIndex`. The crate's tests now compare the values of every mirrored enum, and the size of every member of the syntax tree's union, with the C header. A token, node or other kind added in C but not in the crate's check stops the crate from building.
- The embedding guide documents depending on the Rust crates through a git tag of the repository.
- Compile errors with their places: Rust `Vm::compile_errors` (with `CompileError` and `RelatedPlace`), `last_error_column`, `last_error_hint` and `MgChunk::column`; C++ `compile_errors()`, `last_error_column()` and `last_error_hint()` on `mg::Vm`; C# `CompileErrors`, `LastErrorColumn` and `LastErrorHint`. In Rust and C++, the `MgError` that a failed run returns also carries the error's hint in `hint()`.

### Repository links

- Replaced the old repository `EmeraldStudiosG/magnesium-showcase` with `QNSET-Software-Development/magnesium`, where Magnesium is now maintained, in the README build instructions, `install.sh`, `install.ps1`, the `mt` toolchain manager, the installation guide (including the one-line installer commands) and the VS Code extension README. The installers and `mt install`, `mt install extension` and the binding installs now clone from the new repository.

### Language server

- Formatting no longer shifts the rest of a file. The formatter used to indent every line after one that started with `fn`, `if`, `for`, `enum` and the like, even when the block closed on the same line, so `fn area(self) return self.w * self.h end`, `if x then y end` and `enum Color { Red, Green }` indented everything below them. It now counts the blocks a line opens and closes: `fn`, `if`, `for`, `loop`, `struct` and `try` up to their `end`, and `(`, `[` and `{` up to their closing bracket. Blocks opened on one line indent the next lines once, so `call(fn(x)` indents its body once and `end)` closes both.
- A `fn` in a type, as in `cb: fn(number): number` or `type Mapper = fn(number): number`, is not a function body, and the formatter no longer indents after it.
- Keywords inside strings and comments no longer change the indentation. A line that starts inside a multi-line string or a `//[[ ... ]]` block comment is kept exactly as written, so formatting never changes a string's text. Before, it re-indented such lines, which changed the string.
- A dict or shape written over several lines, from `&<` at the end of a line to a line that starts with `>`, has its fields indented. Before, the formatter moved them to the left margin.
- Every test, example and benchmark file was formatted with the new formatter, except four tests of syntax errors that leave their blocks unbalanced. Formatting them a second time changes nothing, and the test suite passes on the formatted files.
- `serverInfo` reports version 1.3.0.
- The hover text for `math.random` and `math.randomseed` describes the new generator.
- Diagnostics come from the compiler's structured errors instead of its printed text, so they underline the exact text instead of a whole line, include the hint, and link a related place such as an unclosed bracket's opening. An error in an imported module shows at the import.
- Semantic tokens are built from the real lexer and cover names only, with the standard token types and modifiers every color theme styles: namespace, type, struct, enum, enumMember, function, method, parameter, variable and property, with declaration, readonly and defaultLibrary. Parameters are known inside their function, `Color.Red` is an enum member and `math.sqrt` a library function. Keywords, strings, numbers and comments are left to the grammar. Before, a hand-written scanner colored every word, with types of its own that most themes did not style, and missed strings, interpolation and block comments.
- Completion, hover and signature help know `while`, `step` and the `bit` module, and the formatter indents the body of a `while` loop.
- An unknown request gets the error "method not found" (-32601) instead of no answer, a request id that is a string is echoed back as a string instead of as `0`, and `exit` without a `shutdown` first ends the server with exit code 1, as the protocol says.
- The language server is tested in the native test suite, through a new in-process entry point: diagnostics, semantic tokens, formatting, completion, hover and the protocol rules above.
- The server's own warnings read like the compiler's: `Cannot call 'name': it holds a string.`, `'items' holds an array, but this comparison needs numbers.` and `'len' hides the built-in function len().` Before, they said "known to hold a array" and "shadows a builtin; later 'len(...)' calls this local value".

### VS Code extension 3.8.0

- `magnesium.executablePath` can be set only in user settings. Before, a folder's `.vscode/settings.json` could set it, so opening a folder could make the extension run any program. The manifest also states that the extension does not run in Restricted Mode, in folders that VS Code does not trust.
- When the `magnesium` executable cannot be found, the extension says so, with buttons to open the setting or retry, and does not start the language client. Before, the extension failed to activate, and the only message was the language client's generic connection error.
- The status bar item follows the language server. It shows when the server is starting, and when the server has stopped or crashed it says so and restarts the server when clicked. Before, it kept showing "Magnesium LSP active" after the server stopped.
- Restarting the language server no longer leaks. Each restart used to keep the old client in the extension's disposables and create a file watcher that was never disposed; the language server never used the watcher's events, so it is gone. Restarts that overlap, such as a settings change during a restart, now run one after the other.
- Method declarations such as `fn Point.move(self)` highlight the struct name as a type and the method name as a function. The grammar used to match the plain function rule first, which colored `Point` as a function and `.move` as a property.
- `package-lock.json` matches the manifest's version again.
- Highlighting works in every color theme. The grammar uses standard scopes, the language server's semantic tokens use the standard token types, and semantic highlighting is on for Magnesium files even in themes that leave it off. The `magnesium.autoSwitchTheme` setting, which switched to Magnesium Dark because other themes did not color Magnesium well, is gone; Magnesium Dark stays as an optional theme, with colors for the semantic tokens.
- The grammar knows hexadecimal numbers, `_` in numbers and exponents, `while`, `step` after a range, and the `bit` module.
- A plain name is tagged `variable.other.readwrite`, the scope themes show in the normal text color, instead of `variable.name`, which themes such as the default 2026 Dark color orange, so every name in a file stood out. In Magnesium Dark, `..` and the compound assignments such as `+=` have the color of the other operators instead of the colors of strings and functions, and an `@global` has the color of constants instead of that of strings.
- Enter indents after a `while` line and after an inline `fn(` literal, and no longer after `enum` or `defer`, which have no `end`.

### Versions

- The interpreter, `mt`, the language server, `magnesium.pc` and the Rust, C++ and C# bindings are version 1.3.0. The VS Code extension, which has its own version numbers, is 3.8.0.

### Documentation

- The syntax reference describes `while`, range steps, assignments to several targets, the new number literals, trailing commas, `d.name?` and dict keys of any value. The loops chapter teaches `while` and `step`, the collections chapter and the `dict` reference describe keys of any value, and the standard library reference has a page for the `bit` module. `llms.html`, the one-page summary, covers the same additions, and has new sections on the changes since 1.2.0, reserved words, error kinds and error output, embedding, and common mistakes.
- The book and `llms.html` look up dict keys with `d[key]` and `d.name`. The syntax reference and the collections chapter still describe the angle-bracket form `d<key>`, which works as before.
- The embedding guide has a new section, "Driving Scripts from the Host", for the new embedding API, describes the compile-error API (`vm_compile_error_count`, `vm_compile_error`, `MgCompileError`), `vm_last_error_column`, `vm_last_error_hint` and the new trace format, and explains building the Rust crates on Windows for either target.
- The `math` reference describes the random number generator and its seeds.
- The functions chapter states that arguments are evaluated left to right.
- The error examples in the first chapter, the modules and error-handling chapters, the types reference and the `fs`, `coroutine`, `math` and global function references show the new messages. The VM internals page gives the current opcode count.
- The README describes the new host controls, the detailed errors and the API that reads them, the language server's structured diagnostics and semantic tokens, the extension without its theme switch, building the runtime with clang-cl for the MSVC target, the verifier's rule for backward jumps, when the inliner copies arguments, the new malformed-bytecode tests, and the current opcode count. Its examples look up dict keys with `d[key]`.
- `examples/showcase.mg` shows the new number literals, `while`, range steps, assignments to several targets, number keys, `?` on a missing key and the `bit` module, and looks up dict keys with `d[key]` and `d.name`. Its header no longer says v1.1.
- The README no longer mentions an end-to-end LSP smoke test. That test, `scripts/lsp_smoke.py`, was removed in 1.2.0.

### Validation

- On Windows with LLVM-MinGW clang 22: the source and CLI suite 129 of 129, the malformed-bytecode suite 17 of 17 (two new cases: a `TESTJMP` that jumps backward and a fused test whose jump goes backward; the suite also loads and runs a range loop's bytecode), and the native C API tests (51 test functions, the language server's among them) passed, and so did the same suites built with UndefinedBehaviorSanitizer and with AddressSanitizer.
- Rust 1.96 on `x86_64-pc-windows-gnu`: 204 tests passed (7 host API, 57 integration, 114 `.mg`, 26 raw FFI), and `rust_call` ran; clippy and rustfmt report nothing. C++: 66 of 66. C#: 67 of 67, on the installed .NET 10 runtime.
- The language server answered a session over stdio as the protocol says: diagnostics with exact ranges and related places, semantic tokens, string request ids echoed, -32601 for an unknown method, and exit code 0 after `shutdown`. Formatting every test, example and benchmark file again changes nothing, apart from the four tests of syntax errors that leave their blocks unbalanced.
- The release benchmark gate passed on Windows with 15 runs per workload: Magnesium beat Lua 5.4 and CPython in all 16 workloads in source and bytecode modes (medians after one warmup). The closest margins were against Lua for sieve (1.06x from source, 1.11x from bytecode), and against CPython for dict_bench (1.71x). With the default five runs, on a machine with other programs open, two of the 64 comparisons missed against Lua: mandelbrot from source (0.98x) and control_flow from bytecode (0.95x). More than half of the time measured for these two is launching the process, not running the script.
- The VS Code extension compiles with TypeScript 6 in strict mode, and version 3.8.0 installs in VS Code 1.147.

## v1.2.0 - 2026-10-02

1.2.0 prepares Magnesium for production use. It fixes the problems found in a review of the implementation, the documentation and the tools, and it adds host controls for running untrusted scripts: deadlines, cancellation, a memory limit and a sandbox. Bytecode files from 1.1.x must be rebuilt, and native code that uses the VM's struct layouts must be recompiled.

### Compatibility

For scripts:

- String escapes are decoded: `\n`, `\t`, `\r`, `\0`, `\\` and `\"` in every string, plus `\{` and `\}` inside `_"..."` strings. Inside a string, a backslash at the end of a line joins the next line. An unknown escape is a compile error, and so is a backslash in an import path (use `/`). In 1.1.x strings kept their backslashes as written, so `"a\nb"` was four characters long.
- `expr<key>` is a dict lookup only when the key is one operand followed by `>`. An operand is a name, string, number, `true`, `false`, `null` or `@global`, optionally followed by `.field`, `[index]`, `(arguments)` or a nested `<key>`, or any expression in parentheses. Otherwise `<` is less-than. This fixes scripts where a comparison earlier in the file made a later lookup fail to compile. Lookups with a single-operand key mean what they did. A key expression without parentheses, such as `d<"a" + b>`, is a compile error that suggests `d<("a" + b)>`, and a mixed chain such as `a < b > c` is a compile error that suggests `a < b and b > c`.
- A built-in or host function that fails gives a single binding `null`, as a failing script function does. Two bindings get `null, err`, and `?` and `try` work as before. `Err` and `Error` still return the error they build. In 1.1.x a single binding got the error value, which is truthy, so `if ok then` treated a failure as success. A polling loop such as `if vm.try_join(h) then break end` now keeps waiting when the child fails: write `let done, err = vm.try_join(h)` and stop on `done or err`.
- Enums are read-only, and their variants are checked when the script compiles. A variant named by a constant (`Color.Red`, `Color<"Red">`, `Color["Red"]`) compiles to its number, so a variant the enum does not have, such as `Color.Rde`, is a compile error; in 1.1.x it gave `null`. Assigning to an enum (`Color.Red = 7`, `Color[name] = 7`, `Color.Red += 1`) is a compile error. A write the compiler cannot see, through another variable or through `dict.set`, `dict.delete`, `dict.clear` or `dict.merge`, is a runtime error; in 1.1.x all of these changed the enum. A key known only at run time (`Color<name>`) still looks the variant up and gives `null` when it is missing, and enums still print, iterate and work with the `dict` functions that read.
- `for i, item in arr` gives the 0-based index and the item. In 1.1.x it gave the item and `null`.
- A `?` that fails in top-level code prints the error report and exits with code 70, like an uncaught runtime error. In 1.1.x it ended the script quietly with exit code 0.
- `for ... in` over a value that is not an array or a dict is a runtime error. In 1.1.x the loop ran zero times.
- Writing a field on a value that has no fields (an array, string, number, bool or `null`) is a runtime error, and so is an index write on anything but an array or a dict, or with the wrong key type (an array index must be a number, a dict key a string). In 1.1.x these writes were silently ignored. Reading a field of such a value still gives `null`.
- A range outside a `for` header, such as `let r = 1..3`, is a compile error. In 1.1.x it compiled to a meaningless value.
- More than 65,536 constants in one function, and an `if`, loop or `?` check that would jump over more than 32,767 instructions, are compile errors. In 1.1.x both compiled to wrong code. Moving part of the code into a function avoids either limit.
- `print`, `tostring` and string interpolation share one formatter, and collections print their contents: `[1, "a", null]`, `&< a = 1, b = "x" >` in insertion order, `Point { x = 1, y = 2 }`. Strings inside a collection are quoted and escaped, and a collection that contains itself shows `[...]` where it repeats. A struct prints as `<struct Point>`, a function as `<fn name>`, an anonymous function as `<fn>` (it printed `<script>`), and a native function as `<native name>`. An error prints its `err.report`, whose location line now names the function, as in `at main.mg:8 in load_config`. NaN prints as `nan` everywhere (1.1.x printed `-nan(ind)` on Windows and `-nan` with glibc).
- `tonumber` reads numbers the way `tostring` writes them: an optional sign, digits with an optional fraction and exponent, or `inf` and `nan` in any case, with spaces around them allowed. Hexadecimal text such as `"0x10"`, `"infinity"`, `"nan(1)"` and the other forms the C library also accepted now give `null`.
- Error reports, runtime error traces and `vm_last_error_function` name an anonymous function `<fn>`, as its value prints, instead of `script`, which now always means top-level code. A trace frame reads `[line 5] in <fn>()`. Top-level code compiled with `vm_compile_named` and no name is named `<script>`, as with `vm_compile`.
- An operator used on the wrong types gives the same message however the compiler built the expression. The message names the kind of operation and the types that were wrong, as in `Arithmetic expected numbers, got string.` and `Comparison expected numbers, got null and string.`, and an arithmetic error that involves a string adds `To join text, use + with two strings.` In 1.1.x the text depended on the instruction: `s + 1` and `s + n` gave different messages, `s / 2` named `*`, `s > n` named `<` and listed the types in reverse order, and some combined operations said only `Operands must be numbers.` Unary minus still says `Unary '-' expected a number, got string.` A host or test that matches the old text needs updating.
- Imports are searched next to the importing file first, then in the host's module paths, then in the working directory, and `.h` header imports and `vm.spawn(path)` use the same order. In 1.1.x only the working directory was searched, so a module next to the importing file now wins over one at the same relative path under the working directory. The error for a missing module lists the search order.
- The language server compiles a document under its file path, so imports in the editor resolve as they do when the file runs.

For hosts and tools:

- `.mgc` files built by 1.1.x are rejected and must be rebuilt: the bytecode magic is now `0x4D470110`, and the instruction set changed (see VM and bytecode).
- The `VM`, `SavedVMContext`, `ObjCoroutine` and `ObjVMTask` layouts changed. The runtime defer stack is gone, the VM keeps its error text on the heap with no length limit, and tasks carry module paths, a timeout, a memory limit and heap-allocated error text. Native code that uses these layouts must be recompiled. The Rust `magnesium-sys` mirrors match.
- Opcode numbers changed: 15 opcodes were removed and 3 added. The Rust `OpCode` mirror follows.
- `ObjDict` has a new `read_only` field, set on an enum's dict. It sits in what was padding, so the struct's size and its other fields' offsets are unchanged, and the Rust mirror has it. `dict_set` and `dict_delete` leave a read-only dict unchanged and return false.
- `disassemble_instruction` returns the offset of the next instruction, since an instruction can take more than one word.
- Errors raised through the Rust and C++ bindings carry the VM's error kind, such as `DeadlineError`, `CancelledError` or `MemoryError`, instead of always `RuntimeError`.

### Fixes

- Number literals, `print`, `tostring`, string interpolation and `tonumber` always use `.` as the decimal separator. When a host had switched the C locale to one that writes `3,14`, a literal such as `3.14` compiled as `3`, numbers printed with a comma, and `tonumber("2.5")` returned `null`.
- A script waiting in `vm.join` now stops at its own deadline (`vm_set_deadline`, `--timeout`) or cancellation, and the child it was waiting for is cancelled. Before, the wait blocked until the child finished, so a child that never finished kept the script, and the host, waiting past the deadline.
- A `try` block whose last statement was an assignment dropped the assignment.
- A `for ... in` loop whose body compiled to more than 255 instructions never ended, or failed with an unrelated runtime error.
- A function with more than 256 constants could not declare structs, use new field or method names, or set dict keys by name.
- `-0.0` keeps its sign through constant folding and the constant table, so `1 / -0.0` is `-inf`.
- `n % 0` with a literal `0` gave `n` instead of `nan` when `n` was a whole number returned by a function such as `len` or `math.floor`, and `if n % 0 == 0` stopped with a type error for such an `n`.
- On ARM64, such as Apple Silicon Macs, the C compiler could fuse a multiply and an add into one instruction that rounds once, so `a * b - c` could give a different result than on x86, or than the same expression inside `try`. Every build now compiles with `-ffp-contract=off`.
- A dict loop that names only the key wrote one slot past its function's registers when the key was the function's last register. That could corrupt memory at the end of the VM stack, and `magnesium build` refused the function.
- A failing `total += d<"key">?` skipped its function's pending `defer`s.
- Error text was cut off at fixed lengths: long messages, file and function names, traces and the errors of child VMs. "Key not found" also left out a key built with `+`.
- Standard output is flushed before a runtime error is printed, so piped output keeps its order.
- `tostring` kept the string of every integer it had converted alive until the VM was deleted, about 14 MB after 200,000 conversions.
- A garbage collection while a `.mgc` file's constants were loading could read uninitialized memory.
- Arity errors say "1 argument" instead of "1 arguments".
- Enums could not be used under `!strict`: the type checker did not know them, so even a correct `Color.Red` failed with "Unknown symbol". An enum now checks as a dict from variant names to numbers.

### Host controls and embedding API

- The VM checks for cancellation, an expired deadline and the memory limit every 1,024 calls and loop iterations, using one countdown shared by calls and loops. A native call that blocks, such as `input()`, is not interrupted.
- `vm_set_deadline(vm, ms)` stops a script with a `DeadlineError` once the time is up. The deadline stays set across runs until `vm_clear_deadline`. `vm.spawn(path, timeout_ms)`, with its new optional second argument, gives the child script a deadline, and `magnesium --timeout <ms>` sets one from the command line (exit code 70). `DeadlineError` is distinct from `CancelledError` and from the `TimeoutError` of a `vm.join` wait that ran out. `vm_last_error_kind` returns the kind of the last error.
- `vm_request_cancel`, `vm_clear_cancel` and `vm_cancel_requested` let a host stop a running script from another thread, for example a Stop button. The script stops with a `CancelledError` at the same checks as a deadline (every 1,024 calls and loop iterations, and while waiting in `vm.join`), and its `vm.spawn` children are cancelled too. The request stays until `vm_clear_cancel`. The Rust, C++ and C# bindings add `cancel_handle()` / `GetCancelHandle()`, a handle that can be used from any thread and does nothing once the VM is gone, plus `request_cancel`, `clear_cancel` and `cancel_requested`.
- `vm_set_memory_limit(vm, bytes)` stops a script whose live memory passes the limit with a `MemoryError`. Garbage never counts: the VM collects before it decides. Growth whose size the script chooses, such as `string.repeat`, `string.replace`, `array.extend`, writing far past the end of an array or doubling a string in a loop, is refused before it happens. `vm.spawn` children inherit the limit, `vm_clear_memory_limit` removes it, and `magnesium --memory-limit <MB>` sets it from the command line.
- `mg_set_fatal_error_handler(handler)` lets the host log or save its state before the process exits on a fatal error, such as the system running out of memory. Every exit in the runtime goes through it, and the compiler, parser and type checker no longer crash when an allocation fails.
- `vm_set_sandbox(vm, true)` is for untrusted scripts. The `fs` module, `io`'s file functions, `os.getenv`, `process.getenv`, `process.cwd`, `vm.spawn` and FFI binding return a `PermissionError`, `.h` header imports are refused, and imports resolve only through the host's module paths, with no absolute paths or `..`. Console input and output, clocks, coroutines and tasks stay available. `vm_is_sandboxed` reports the setting. A sandbox does not limit time or memory, so combine it with a deadline and a memory limit.
- `vm_add_module_path` and `vm_clear_module_paths` manage the host directories that imports search.
- `mg_error_value(vm, kind, message, hint)` makes an error value for a native function to return, so a host function can fail the way the built-ins do: the script gets `null, err`, `?` passes it on and `try` catches it. The error records the script's file, line and function. The Rust, C++ and C# bindings add `ctx.error(kind, message, hint)` (`ctx.Error` in C#) to native callbacks; before, a failing host callback could only stop the script.
- The bindings expose the rest as well. Rust `Vm`: `set_deadline`, `clear_deadline`, `try_add_module_path`, `add_module_path`, `clear_module_paths`, `set_sandbox`, `is_sandboxed`, `set_memory_limit` and `clear_memory_limit`, plus `magnesium::set_fatal_error_handler`. C++ `mg::Vm`: the same methods without `try_add_module_path`, plus `mg::set_fatal_error_handler`. C# `Vm`: `SetDeadline`, `ClearDeadline`, `AddModulePath`, `ClearModulePaths`, the `Sandboxed` property, `SetMemoryLimit`, `ClearMemoryLimit` and the static `SetFatalErrorHandler`, plus `InterpretError.RuntimeErrorKind`.

### Compiler

- Inside `fn Point.method(self, ...)`, and for locals initialized with a struct literal (`Point { ... }` or `Point(...)`), field reads and writes use the field's slot directly. Each such instruction names the field in a guard word. When the value turns out to be another struct, a dict or anything else, the access falls back to the lookup by name, so a wrong guess never gives a wrong result. Type annotations are still not used, so they never change the bytecode. The 1.1.x README described this, but the compiler never emitted it.
- `d<"key">?` and `total += d<"key">?` stay single fused instructions, and a failure now takes the normal error path, so it behaves like the unfused forms: `catch` sees it, a function returns `null, err`, and top-level code reports it. Where leaving would run a `defer` or close a captured variable, they compile unfused.
- `total += d<"key">?` and `total = total + d<"key">?` inside `try` now compile to the fused lookup-and-update instruction, as they already did outside `try`. An update whose `?` comes after another term still does not, so a failing lookup never leaves a half-updated variable for `catch`.
- An enum variant named by a constant compiles to its number instead of a lookup in the enum's dict, so it costs nothing at run time and combines with other code like a number literal: `total += Color.Blue` is one add-immediate instruction.
- The compiler finds a repeated constant through a hash index instead of comparing it with every earlier constant of the function, so compile time grows linearly with the number of constants. Checking a script of 60,000 distinct strings took 0.6 s and now takes under 0.1 s; the language server, which recompiles on each edit, gains the same. The bytecode is unchanged, and `chunk_add_constant` works as before.

### VM and bytecode

- The dispatch table covers all 256 opcode bytes, so dispatching needs no bounds check, and every handler gets its own indirect jump.
- Removed 15 opcodes the compiler no longer emitted or never did: `TEST`, `CONCAT`, `SETARRAY`, `DEFER`, `ARRAY_MARK_FALSE_STRIDE`, the benchmark-shaped loop instructions `FORADDLOCAL_FIELD_PROP`, `FORADDGLOBAL_FIELD_PROP`, `FOR_MODI_ACCUM` and `FOR_FIELD2_ACCUM` with their `_INC` forms, and `MULLOCAL_ADD` and `MULLOCAL_SUB`, whose code in the compiler (for `x += a * b`) sat behind an earlier return and never ran. The runtime defer stack, which only `DEFER` used, is gone.
- Added `GETFIELD_W` and `SETFIELD_W`, which take the field name from a 16-bit operand, and `SEALDICT`, which makes an enum's dict read-only once its variants are set, for 109 opcodes in all. One list, `MG_OPCODES`, generates the opcode enum, the name table and the dispatch table.
- Changed instruction formats, all checked by the bytecode verifier:
  - `GETFIELD_IDX` and `SETFIELD_IDX` carry a guard word that names the field;
  - `ITER_NEXT` is two words, the second a 24-bit jump out of the loop, and its C operand says whether the loop names two variables;
  - `NEWSTRUCT` field names are 16-bit constant indexes;
  - `GETFIELD_PROP`, `ADDLOCAL_FIELD_PROP` and `SUBLOCAL_FIELD_PROP` are followed by a `TESTERRJMP` that jumps over exactly 3 instructions (`MG_FUSED_ERROR_PATH_WORDS`).
- `.mgc` files are little-endian on every host.
- The disassembler prints multi-word instructions in full, using the verifier's instruction lengths.

### Language server

- Hover and completion text was checked against the implementation and corrected, among others the `for` and `enum` examples, which did not parse, `defer`, `try`, `len`, `Err`, `string.find`, the 1-based `array.insert` and `array.remove`, and the coroutine and `vm` statuses.
- `math.pi` and `math.huge` have completion and hover items, `error`'s message is shown as optional, and both forms of `array.insert` are listed.
- `serverInfo` reports the version from `magnesium.h`.

### Bindings

- Rust: the `CallFrame` mirror lacked a field, so every field after `frames` in the `SavedVMContext` and `ObjCoroutine` mirrors was 2 KB off. New tests compare the size of every mirrored struct and every opcode name with the C header.
- C++: the integration tests compiled every `assert` out in Release builds, so they caught only crashes. They now check their results.
- Rust: two tests that shared a finalizer flag failed now and then when run in parallel, and the `.mg` test harness now joins standard output and standard error the way the official runner does.

### Build, tools, and CI

- MSVC's `cl.exe` remains unsupported, and the Makefile, the C++ CMake build and the Rust build script now reject it with the same reason. The switch-dispatch fallback in `vm.c` is marked as unsupported work in progress. The supported compilers are GCC and Clang, including LLVM-MinGW on Windows.
- `ws2_32` is no longer linked on Windows.
- Changing a header rebuilds everything that includes it, in the Makefile and in the Rust build script.
- The CLI, the language server, `mt` and the `magnesium.pc` that `make install` writes all take the version number from `magnesium.h`.
- A new CI job runs the Rust, C++ and C# binding tests and the Rust `rust_call` example.
- The malformed-bytecode tests read opcode numbers from `magnesium.h`. There are 15 cases (10 in 1.1.1), and the jump cases now really test jumps.
- `scripts/lsp_smoke.py` was removed.
- New command-line tests cover `--timeout`, including a script waiting in `vm.join`, and `--memory-limit`.
- `install.ps1` no longer falls back to a stale `magnesium.dll`.
- `.gitignore` covers compiled bytecode, `node_modules`, Python caches, `.vsix` packages and build outputs.

### Documentation and editor

- Every page of the book was checked against the implementation. Rewritten: the syntax reference (escapes, operators including the sign of `%` and division by zero, the lookup rule, loops, limits), the embedding guide (limits for untrusted scripts, cancellation, native errors, module paths, fatal errors, header imports), the VM internals, error handling, coroutines and `vm`. Tutorial examples that printed something other than what they showed, or used undefined functions, were fixed.
- The README describes only what the implementation does, and `llms.html` is updated for 1.2.0.
- VS Code extension 3.7.0: switching the color theme is opt-in through `magnesium.autoSwitchTheme` (off by default), and number highlighting no longer accepts exponents, which the language does not have.
- The book's syntax highlighter knows `extern`, `type` and string escapes.
- `examples/syntax_test.mg` reported "OK" for a child script that had failed.

### Performance

Measured in-process against 1.1.1 built with the same compiler flags, on Windows:

- Calls are 12 to 15% faster (fib35, call_loop), because every handler now has its own dispatch jump.
- Struct field access is 7% faster on object_fields and 29% faster with many struct types that share field names, from the slot-indexed field access.
- Loops of `total += d<"key">?` are 3.5 to 23% faster, and a plain `d<"key">?` lookup 7% faster.
- Two benchmarks measured slightly slower: control_flow by about 1.5%, and native_len, which calls a native function in a loop, by about 3%.

### Correction to the 1.1.0 notes

- 1.1.0 said division and modulo by zero were kept "as runtime errors". They are not errors: `x / 0` gives `inf` or `-inf`, and `0 / 0` and `x % 0` give `nan`, in 1.1.x as in 1.2.0. What 1.1.0 changed is that the compiler no longer folds them to zero.

### Validation

- On Windows (LLVM-MinGW clang 22): source and CLI suites 98 of 98 and the malformed-bytecode suite 15 of 15, each with both the PowerShell and the POSIX runner; the native C API tests (42 test functions) passed.
- AddressSanitizer and UndefinedBehaviorSanitizer builds passed the source suite and the native C API tests without reports. The switch-dispatch build passed the source suite.
- Rust: 161 tests passed (56 integration, 83 `.mg`, 22 raw FFI). C++: 58 of 58. C#: 59 of 59.
- The release benchmark gate passed on Windows: Magnesium beat Lua 5.4 and CPython in all 16 workloads in source and bytecode modes (medians of five runs after one warmup). The closest margins were against Lua for fallible_lookup in bytecode mode (1.03x) and sieve in source mode (1.05x), and against CPython for dict_bench (1.68x).

## v1.1.1 - 2026-07-30

### Repository links

- Replaced the old repository name `magnesium-dev` with the new name `magnesium-showcase` in `install.sh`, `install.ps1`, build instructions, the `mt` toolchain manager, documentation links, and Visual Studio Code extension links.

## v1.1.0 - 2026-07-29

### Compatibility

- Changed the public `CallFrame`, `ObjDict`, `ObjNative`, `ObjFFI`, and `VM` layouts. Native clients that use these layouts must rebuild.
- Changed `array_set(ObjArray *, int, Value)` to `array_set(VM *, ObjArray *, int, Value)` so writes can run the GC barrier.
- Changed the low-level public `new_native` and `new_ffi` name arguments from `const char *` to GC-managed `ObjString *` values.
- Changed the Windows shared library name to `libmagnesium.dll`. Windows dynamic consumers must define `MG_USE_SHARED`.
- Changed `vm_set_global_value` to return true for any successful write, including replacement of an existing global.
- Changed `and` and `or` type inference to join operand types instead of always returning `bool`.
- Changed numeric output to use the shortest round-trippable form and to print integral doubles without scientific notation.
- Tightened type checking for shapes, dict keys, struct fields, exports, and range loop variables.
- Kept the bytecode magic, opcode numbers, and opcode count unchanged. Legacy batch opcodes still decode, but the compiler no longer emits them.

### Frontend and compiler

- Fixed physical line tracking for escaped newlines and interpolated strings.
- Parsed interpolation expressions with the normal parser, including nested braces, quoted strings, and escaped braces.
- Separated lexical identifier resolution from explicit `@global` resolution.
- Included built-ins, modules, extern declarations, and exports in global collection and type propagation.
- Added function declaration expression types and function body checking.
- Checked shape compatibility by required field name and type; checked dict literals field by field when passed as shapes.
- Reported unknown structs, unknown fields, incompatible exports, invalid dict keys, and unsupported two-variable range loops.
- Fixed chained comparison parsing and single-evaluation semantics for compound field and index assignments.
- Fixed shared AST ownership that could double-free compound assignment nodes.
- Fixed multi-value register reservation and null filling for missing, non-call, and fallible results.
- Kept division and modulo by zero as runtime errors instead of folding them to zero.
- Replaced compiler aborts and operand truncation with diagnostics for register, local, upvalue, constant, argument, return, and struct field limits.
- Disabled the fused fallible field-update form when its field constant does not fit the instruction operand.
- Fixed temporary register restoration, per-iteration cleanup, defer execution, and captured upvalue closing on non-local exits.
- Rooted active compiler functions, global names, imported functions, and object constants across collection.
- Added write barriers when promoted functions receive names, source names, or object constants.
- Removed compiler source-shape recognition for the legacy batch opcodes.

### VM, GC, objects, and standard library

- Reduced the initial stack from 65536 values to 1024 values and retained dynamic growth.
- Fixed frame slots and open upvalue pointers after stack relocation.
- Restored caller stack bounds, cleared dead return windows, and closed transient upvalues on every VM exit path.
- Added `vm_root_value`, `vm_root_set`, `vm_root_get`, and `vm_unroot_value`; minor and major GC trace these host roots.
- Copied host callback arguments into stable GC-visible snapshots for each callback.
- Stored native and FFI names as GC-managed strings instead of borrowed pointers.
- Fixed major/minor collection ordering and stopped minor GC from traversing unrelated old-to-old edges.
- Added missing tracing and barriers for native objects, coroutine snapshots, arrays, upvalues, dict keys, compiler objects, and deserialized values.
- Cleared weak caches and unmarked interned strings before reclamation.
- Made the integer-to-string cache lazy and retained dictionary-owned keys in the monomorphic cache.
- Stored monomorphic dictionary hit values directly, updated them on replacement, and invalidated them on deletion, clearing, and resize.
- Added allocation and length overflow checks to stacks, arrays, strings, paths, tasks, defers, coroutines, and structs.
- Rejected NaN, infinity, fractions, and out-of-range values where integer indices or counts are required.
- Fixed `INT32_MIN % -1`, floating-point modulo, and non-finite or overflowing range counts.
- Fixed full-string and `ERANGE` checks in numeric conversion.
- Fixed bounds handling in string and array operations, including array self-extension.
- Preserved embedded NUL bytes in `fs.read`; fixed directory detection in `fs.exists` and overflow checks in path joining.
- Fixed coroutine snapshots, stack accounting, terminal upvalues, yielded state, task cancellation, and timeout propagation.
- Cancelled and joined child tasks before VM teardown and prevented duplicate child error output.
- Preserved structured error kind, message, file, line, function, trace, and hint data through rope-safe access.
- Made runtime and string introspection null-safe; `vm_string_length` now reports logical rope length.

### Bytecode

- Added graph preflight before opening or truncating a bytecode destination.
- Rejected malformed pointers, counts, capacities, register metadata, unsupported constants, cyclic functions, and cyclic ropes during save.
- Added depth, count, string, rope, instruction, constant, and aggregate allocation limits.
- Preserved an existing destination when save preflight fails.
- Checked bytecode read and write counts, input bounds, and the save-path close result.
- Rejected truncated input, trailing data, unknown tags, and zero-count allocation edge cases.
- Validated instruction boundaries before control flow.
- Rejected standalone auxiliary words, truncated multi-word instructions, bad opcodes, bad operands, invalid captures, invalid fallthrough, and jumps into metadata.
- Rooted and barriered loaded functions, strings, constants, closures, and metadata across allocation.

### Language server

- Read exact `Content-Length` payloads and replaced fixed response buffers with dynamic buffers.
- Added bounds checks for truncated escapes, Unicode escapes, and surrogate pairs.
- Fixed JSON escaping and unescaping for URI, source text, diagnostics, and responses.
- Converted positions between UTF-8 byte offsets and LSP UTF-16 code units.
- Fixed Unicode positions for hover, definition, rename, completion, diagnostics, and semantic tokens.
- Fixed `didOpen`, `didChange`, and `didClose` document ownership and cleanup.
- Fixed long diagnostics, large formatting responses, malformed request handling, and large-document behavior.
- Expanded smoke coverage for malformed JSON, escaped input, Unicode positions, formatting, completion, hover, definition, rename, symbols, and document lifecycle.

### Embedding and bindings

- Added `MG_API`, `MG_BUILD_SHARED`, and `MG_USE_SHARED` handling for the exported C surface.
- Added host-root, error-value, native-userdata, stack, allocation, and rope-safe string accessors.
- Added native C API coverage for roots, barriers, callback arguments, userdata, globals, errors, strings, stack growth, coroutines, tasks, bytecode, files, and teardown.
- C++ now shares VM lifetime state across values, errors, callbacks, and roots; errors own their text and location snapshots.
- C++ roots are move-safe and become inert after VM release; typed native handles retain closure state until finalization.
- Rust raw layouts and declarations now match the C ABI; safe wrappers retain VM ownership and reject cross-VM values.
- Rust native callbacks use retained closure userdata, contain panics, and preserve error and return ownership.
- Rust vendored/system builds and Windows library naming were fixed; both Rust crates are now `publish = false`.
- C# now has explicit package version `1.1.0`, host roots, global access, native registration, error snapshots, rope-safe strings, and allocation metrics.
- C# now retains delegates and callback contexts until finalization and contains managed exceptions at reverse P/Invoke boundaries.

### Build, toolchain, CI, and tests

- Corrected platform flags and names for Windows DLLs, Darwin dylibs, POSIX PIC, `mt.exe`, test executables, and `ws2_32` linkage.
- Added sanitized native API binaries and ran sanitizer modes sequentially to avoid output collisions.
- Fixed Windows Make test and sanitizer recipes to use PowerShell runners, Windows paths, and platform-supported sanitizer options.
- Updated install targets to build and install the interpreter, shared library, toolchain, header, and pkg-config file with platform-correct names.
- Updated `install.sh` to require `make`, select one C compiler, and pass it to build and install.
- Fixed `mt` argument, prefix, quoting, path, package, binding, extension, install, and uninstall handling on Windows and POSIX.
- Fixed the Windows `mt remove_tree` long-path heap overflow by measuring the quoted command before allocation.
- Added refusal checks for empty, dot, navigation, root, drive-root, and current-directory uninstall targets.
- Added Linux and Windows CI jobs for core builds, source tests, native API tests, bytecode tests, and release benchmark gates.
- Expanded the Windows source, bytecode, and benchmark runners with timeouts, abnormal-exit checks, and output validation.
- Added cancellation regression coverage for range entry, fused loop backedges, and conditional negative-jump backedges.
- Fixed PowerShell process environment normalization so benchmark launches return one `ProcessStartInfo` object.
- Added generated embedded-NUL source coverage.
- Removed LuaJIT from the benchmark image, added Perl timeout support, and added a `luac` smoke check.
- Synchronized the VS Code extension lockfile with its `3.6.2` manifest.
- Added LF rules for shell scripts, Makefiles, and Dockerfiles.

### Performance and benchmark integrity

- Added guarded runtime fusion for comparison plus `TESTJMP` and local add/subtract plus `LOOP`.
- Split dictionary cache hits from cold probe paths and loaded monomorphic hit values without a second entry lookup.
- Outlined uncommon propagated field-update lookup, type, concatenation, and error paths.
- Moved numeric range cancellation polling to range entry and loop backedges while retaining bounded cancellation latency.
- Direct-threaded existing numeric range and loop instructions for general local add and subtract updates.
- Direct-threaded successful range-loop continuations to existing immediate comparison handlers.
- Checked negative `JMP` backedges for cancellation and direct-threaded them to existing range-loop and immediate comparison handlers.
- Direct-threaded adjacent existing immediate and three-input arithmetic handlers.
- Executed guarded adjacent `MUL`, `MULI`, `MULADD`, `SUBADD`, comparison, and loop sequences without changing emitted bytecode; type and layout mismatches use the original handlers.
- Added an inline reciprocal remainder path for small nonzero immediate integer divisors with signed remainder semantics and a general fallback.
- Used remaining-word checks before arithmetic lookahead and required the expected `JMP` word before consuming comparison sequences.
- Fused adjacent instance `GETFIELD`, numeric `ADD`, and matching `SETFIELD` instructions after a field-cache hit, with the original handlers retained as the fallback.
- Added direct numeric array `GETINDEX` and `SETINDEX` paths with generic fallbacks.
- Corrected integer accumulator and mixed-number handling in existing local arithmetic fast paths.
- Added dispatch-table size and opcode bounds checks; made the Clang computed-goto condition explicit.
- Kept loop cancellation checks on fused paths.
- Reduced startup work through the smaller initial stack and lazy integer-to-string cache.
- Removed compiler emission of the exact-shape batch opcode families without adding replacement opcodes.
- Kept all 48 benchmark source files content-equivalent to `HEAD`; no benchmark name, path, or workload detection was added.
- Benchmark runners now use isolated source copies, validate every warmup and timed result, reject stderr/nonzero/timeout, and compare five-run medians.
- The release gate requires Magnesium to beat Lua 5.4 and CPython for all 16 workloads in source and bytecode modes.

### Validation

- Windows and POSIX source/CLI suites: 60 of 60 passed.
- Windows and POSIX malformed-bytecode suites: 10 of 10 passed.
- Native C API, ASan, and UBSan suites passed.
- Rust: 118 tests passed; `rustfmt` and `clippy` passed.
- C++: 50 of 50 passed on Windows and POSIX.
- C#: 51 of 51 passed.
- Windows and POSIX LSP smoke suites passed.
- Windows and POSIX release benchmark gates passed all 16 workloads in source and bytecode modes.

## v1.0.0

Initial release.
