# bit

Bitwise operations on the unsigned 32-bit pattern of whole numbers, for flags, masks, colors and hashes.

Each function takes whole numbers and works on their lowest 32 bits: a number is taken modulo 2^32, so `-1` is `0xFFFFFFFF` and `0x1_0000_0001` is `1`. Results are whole numbers from `0` to `4294967295` (`0xFFFFFFFF`), never negative. A fraction, `nan`, `inf` or a value that is not a number is a runtime error such as `bit.band() needs whole numbers, but got a number (1.5).`

Hexadecimal literals such as `0xFF` and `0xFFFF_0000` make masks easy to read.

## bit.band(a, b, ...)

Bitwise and of one or more numbers.

```magnesium
print(bit.band(0xFF, 0x0F))          // 15
print(bit.band(0xFFFF0000, 0xFF00))  // 0
```

## bit.bor(a, b, ...)

Bitwise or of one or more numbers.

```magnesium
let READ = 1
let WRITE = 2
let flags = bit.bor(READ, WRITE)     // 3
```

## bit.bxor(a, b, ...)

Bitwise exclusive or of one or more numbers.

```magnesium
print(bit.bxor(0xF0, 0xFF))  // 15
```

## bit.bnot(x)

Every bit of `x` flipped.

```magnesium
print(bit.bnot(0))           // 4294967295
print(bit.bnot(0xFFFFFFFF))  // 0
```

## bit.lshift(x, n)

`x` shifted left by `n` bits. Bits shifted past bit 31 are lost, and a shift of 32 or more gives `0`. A negative `n` shifts right instead.

```magnesium
print(bit.lshift(1, 4))    // 16
print(bit.lshift(1, 31))   // 2147483648
```

## bit.rshift(x, n)

`x` shifted right by `n` bits, with zeros coming in at the top. A shift of 32 or more gives `0`, and a negative `n` shifts left instead.

```magnesium
print(bit.rshift(0x80000000, 31))  // 1
```

## bit.arshift(x, n)

`x` shifted right by `n` bits, copying its top bit into the bits that come in, as for a signed 32-bit number. A shift of 32 or more gives `0` or `0xFFFFFFFF`, by the top bit, and a negative `n` shifts left instead.

```magnesium
print(bit.arshift(0x80000000, 1))  // 3221225472, which is 0xC0000000
print(bit.arshift(-16, 2))         // 4294967292, which is -4 as 32 bits
```

## Example: packing a color

```magnesium
let r, g, b = 0x12, 0x34, 0x56
let rgb = bit.bor(bit.lshift(r, 16), bit.lshift(g, 8), b)
print(rgb)                                   // 1193046, which is 0x123456
print(bit.band(bit.rshift(rgb, 8), 0xFF))    // 52, which is 0x34
```
