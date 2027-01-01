# math

Mathematical functions and constants. All trigonometric functions use radians.

Every function expects numbers; any other argument is a runtime error such as `math.sqrt() needs a number, but got a string ("a").` A result outside the real numbers is `nan` rather than an error: `math.sqrt(-1)` and `math.asin(2)` are both `nan`.

## Constants

- `math.pi` - 3.141592653589793
- `math.huge` - positive infinity; `print(math.huge)` shows `inf`

## math.abs(x)

Absolute value.

```magnesium
print(math.abs(-7))   // 7
print(math.abs(3))    // 3
```

## math.floor(x)

Round down to the nearest integer.

```magnesium
print(math.floor(3.7))   // 3
print(math.floor(-1.2))  // -2
```

## math.ceil(x)

Round up to the nearest integer.

```magnesium
print(math.ceil(3.2))   // 4
print(math.ceil(-1.8))  // -1
```

## math.sqrt(x)

Square root.

```magnesium
print(math.sqrt(16))   // 4
print(math.sqrt(2))     // 1.41421...
```

## math.sin(x), math.cos(x), math.tan(x)

Trigonometric functions (radians).

```magnesium
print(math.sin(math.pi / 2))  // 1
print(math.cos(0))             // 1
print(math.tan(math.pi / 4))  // 0.9999999999999999 (floating point)
```

## math.asin(x), math.acos(x), math.atan(x)

Inverse trigonometric functions, in radians. `asin` and `acos` take `x` in `[-1, 1]` and give `nan` outside it.

```magnesium
print(math.asin(1))   // 1.5707963267948966
print(math.acos(1))   // 0
print(math.atan(1))   // 0.7853981633974483
```

## math.atan2(y, x)

The angle of the point `(x, y)` from the positive x axis, in radians, using both signs to pick the quadrant.

```magnesium
print(math.atan2(1, 1))    // 0.7853981633974483
print(math.atan2(1, -1))   // 2.356194490192345
```

## math.pow(x, y)

Raise `x` to the power `y`.

```magnesium
print(math.pow(2, 10))  // 1024
print(math.pow(9, 0.5)) // 3
```

## math.min(...) / math.max(...)

Return the smallest or largest of the arguments. Accepts any number of arguments.

```magnesium
print(math.min(3, 1, 4, 1, 5))  // 1
print(math.max(3, 1, 4, 1, 5))  // 5
```

## math.random(low?, high?)

Return a random number. With no arguments, returns a fraction in `[0, 1)`. With one argument `n`, returns a whole number in `[1, n]`. With two arguments, returns a whole number in `[low, high]`. An empty range, such as `math.random(0)` or `math.random(5, 1)`, is a runtime error, and so is a bound that is not a whole number.

```magnesium
print(math.random())          // 0.0 .. 1.0
print(math.random(6))         // 1 .. 6
print(math.random(10, 20))    // 10 .. 20
```

The generator is xoshiro256** (Blackman and Vigna), seeded through SplitMix64. Each VM has its own generator: a VM started with `vm.spawn` begins its own sequence, and seeding one VM never changes another's numbers. A VM that is never seeded starts as if seeded with `0`, so it gives the same numbers on every run.

## math.randomseed(x)

Seed the random number generator of the running VM. The same seed gives the same sequence on every platform. A whole number in the 64-bit integer range is used by its value; any other number, such as a fraction, `inf` or `nan`, is used by its bits, and `0` and `-0` are the same seed.

```magnesium
math.randomseed(42)          // the same numbers on every run and platform
math.randomseed(os.time())   // different numbers on each run
```

## math.round(x)

Round to the nearest whole number. Halves round away from zero.

```magnesium
print(math.round(3.5))   // 4
print(math.round(3.4))   // 3
print(math.round(-2.7))  // -3
print(math.round(-2.5))  // -3
```

## math.clamp(x, min, max)

Clamp `x` to the range `[min, max]`. `max < min` is a runtime error.

```magnesium
print(math.clamp(15, 0, 10))   // 10
print(math.clamp(-3, 0, 10))    // 0
print(math.clamp(5, 0, 10))     // 5
```
