// Escape sequences in plain and interpolated strings.
print("tab:\tend")
print("line1\nline2")
print("quote: \"q\" backslash: \\")
print(len("a\nb"), len("\\"), len("\0"))
let name = "Ada"
print(_"brace: \{name\} value: {name}")
print(_"escaped \"quote\" and\ttab {name}")
print("continued \
line")
print(string.byte("\r"), string.byte("\0"), string.byte("\n"))
print(string.split("a\tb\tc", "\t")[2])
