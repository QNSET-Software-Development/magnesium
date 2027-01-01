# string

String manipulation functions. Strings are immutable - all functions return new strings.

`string.sub`, `string.find`, and `string.byte` use Lua-style one-based positions. `string.at` uses Magnesium's normal zero-based indexing and returns an error object when used as `string.at(text, index)?`.

Strings are sequences of bytes. Lengths and positions count bytes, so a character that takes two bytes in UTF-8, such as an accented letter, counts twice. A position or a count that is not a whole number is an error.

## string.len(s)

Return the length of `s` in bytes.

```magnesium
print(string.len("hello"))  // 5
```

The global `len` also works on strings:

```magnesium
print(len("hello"))  // 5
```

## string.lower(s) / string.upper(s)

Convert to lowercase or uppercase.

```magnesium
print(string.lower("HELLO"))  // hello
print(string.upper("hello"))  // HELLO
```

## string.sub(s, i, j?)

Return a substring. Positions are one-based (Lua convention). `i` is the start, `j` is the inclusive end (defaults to end of string). Negative indices count from the end. A range past the end is cut to the string, and an empty range gives `""`.

```magnesium
print(string.sub("hello", 1, 3))   // hel
print(string.sub("hello", 2))       // ello
print(string.sub("hello", -3))      // llo
```

## string.find(s, needle, start?)

Find the first occurrence of `needle` in `s`, searching from the one-based position `start` (default 1; negative counts from the end). Returns the one-based position of the match, or `null` if there is none. `needle` is plain text, not a pattern.

```magnesium
print(string.find("hello", "ell"))            // 2
print(string.find("hello", "xyz"))            // null
print(string.find("hello hello", "llo", 4))   // 9
```

## string.trim(s)

Remove leading and trailing whitespace.

```magnesium
print(string.trim("  hi  "))  // hi
```

## string.byte(s, i?)

Return the byte value at one-based position `i` (default 1), or `null` past the end.

```magnesium
print(string.byte("A"))      // 65
print(string.byte("ABC", 2)) // 66
```

## string.char(...)

Return a string from one or more byte values.

```magnesium
print(string.char(65, 66, 67))  // ABC
```

## string.split(s, delimiter)

Split `s` by `delimiter` and return an array of parts. Two delimiters in a row give an empty part, and an empty delimiter splits `s` into single bytes.

```magnesium
let parts = string.split("one,two,three", ",")
print(parts[0])  // one
print(parts[1])  // two
print(parts[2])  // three
print(string.split("a,,b", ","))  // ["a", "", "b"]
```

## string.contains(s, needle)

Return `true` if `s` contains `needle`.

```magnesium
print(string.contains("hello", "ell"))  // true
print(string.contains("hello", "xyz"))  // false
```

## string.starts_with(s, prefix) / string.ends_with(s, suffix)

Check whether `s` starts or ends with the given string.

```magnesium
print(string.starts_with("hello", "hel"))  // true
print(string.ends_with("hello", "llo"))    // true
```

## string.repeat(s, n)

Return `s` repeated `n` times. `n` of 0 or less gives `""`.

```magnesium
print(string.repeat("ha", 3))  // hahaha
```

## string.reverse(s)

Return `s` with its bytes in reverse order. A multi-byte UTF-8 character does not survive reversing.

```magnesium
print(string.reverse("abc"))  // cba
```

## string.replace(s, needle, replacement)

Replace all occurrences of `needle` with `replacement`. An empty `needle` leaves `s` unchanged.

```magnesium
print(string.replace("a-b-c", "-", " "))  // a b c
```

## string.at(s, index)

Return the character at zero-based `index` as a one-byte string. Unlike `string.sub`, this uses Magnesium's zero-based indexing. Out of range it returns `null`, and with `?` it fails with an `IndexError`.

```magnesium
print(string.at("hello", 1))  // e

fn safe_at(text, i)
    return string.at(text, i)?
end
```
