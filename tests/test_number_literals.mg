// Number literals: decimals with an optional fraction and exponent,
// hexadecimal after 0x, and '_' between digits.

print("exponents:", 1e3, 2.5e-3, 1E2, 6.02e23, 1e-400)
print("hex:", 0xFF, 0x10, 0XAB, 0xff_ff, 0x0)
print("separators:", 1_000_000, 3.141_592, 1e1_0)
print("largest exact hex:", 0x20_0000_0000_0000)
print("sum:", 0x10 + 1_000 + 1e2)

let total = 0
for i in 0x1..=0x3
    total += i
end
print("hex range:", total)

for i in 0..2
    print("range still works:", i)
end
