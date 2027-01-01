// Arithmetic and comparisons with every kind of number, in each form the
// compiler has an instruction for.
let nan = 0 / 0
let inf = 1 / 0
let numbers = [0, -0.0, 1, -1, 7, -7, 2.5, -2.5, 2147483647, -2147483648, 9007199254740991, 1e300, inf, -inf, nan]

fn sign_of_zero(x)
    if x == 0 then return "(" + tostring(1 / x) + ")" end
    return ""
end

print("remainders")
for x in numbers
    let line = tostring(x) + ":"
    for y in [1, 3, -3, 16, 17, 1000003, 0.5, 0, inf]
        let r = x % y
        line += " " + tostring(r) + sign_of_zero(r)
    end
    let a = x % 3
    let b = x % -3
    let c = x % 100
    print(line, a, b, c, x % 3 == 1, x % 3 != 1)
end

print("sums and products")
for x in numbers
    let up = x
    up += 1
    let down = x
    down -= 0.5
    let mixed = 10
    mixed = mixed + x * 3
    let scaled = 10
    scaled = scaled - x / 4
    print(x + x, x - x, x * x, x / x, up, down, mixed, scaled, -x)
end

print("comparisons")
for x in numbers
    let line = tostring(x) + ":"
    for y in [0, 1, 2.5, inf, nan]
        line += " "
        if x < y then line += "<" end
        if x <= y then line += "<=" end
        if x > y then line += ">" end
        if x >= y then line += ">=" end
        if x == y then line += "==" end
        if x != y then line += "!=" end
        if not (x < y) and not (x >= y) then line += "?" end
    end
    print(line, x < 1, x <= 1, x > 1, x >= 1, x == 1, x != 1, x + x > 2, x - x >= 0)
end

print("a number is one key and one index, however it was made")
let list = ["a", "b", "c", "d"]
let by_number = &< >
by_number[3] = "three"
print(list[3], list[6 / 2], list[len("abc")], list[1.5], list[nan], list[-1], list[4])
print(by_number[3.0], by_number[len("abc")], by_number[9 / 3], by_number[nan])
print(len(list) == 4, len(list) + 0.5, len(list) * len(list), len(list) % 3, len("") == 0)

print("loops count in numbers")
let seen = []
for i in 0..3 array.push(seen, i) end
for i in -1..=1 array.push(seen, i) end
for i in 0.5..3 array.push(seen, i) end
for i in 3..0 array.push(seen, "never") end
for i in 2147483646..2147483650 array.push(seen, i) end
for i in 0..10
    if i == 2 then i = 7 end
    array.push(seen, i)
end
print(seen)

print("text")
for x in numbers
    print("" + tostring(x), len(tostring(x)), tostring(x) == "" + tostring(x))
end
for x in [1023, 1024, 1025, 99999, 1000000, -1000000, 0.1, 1 / 3, 1e15, 1e16, 123456.789, 4294967296, 1e-7]
    print(x, tostring(-x))
end
