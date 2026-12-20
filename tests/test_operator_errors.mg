// An operator type error reads the same however the compiler built the
// expression: x / 2 runs as a multiply, a > b as b < a, 1 + x as x + 1,
// and some pairs of operations run as one instruction. The message names
// the kind of operation and the values of the wrong types, not the operator.

fn message(f)
    let co = coroutine.create(f)
    let value, err = coroutine.resume(co)
    return err.message
end

let s = "n"
let one = 1
let nothing = null

print("-- arithmetic")
print(message(fn() return s + one end))
print(message(fn() return s + 1 end))
print(message(fn() return 1 + s end))
print(message(fn() return s - 1 end))
print(message(fn() return one - s end))
print(message(fn() return 2 * s end))
print(message(fn() return s / 2 end))
print(message(fn() return s % 2 end))
print(message(fn()
    let x = one * one + s
end))
print(message(fn()
    let x = s + "m" - one
end))
print(message(fn()
    let t = 1
    t = t + s * 2
end))
print(message(fn()
    if s % 2 == 0 then
        print("unreachable")
    end
end))

print("-- two wrong types, either order")
print(message(fn() return nothing + s end))
print(message(fn() return s + nothing end))
print(message(fn() return [1] * nothing end))

print("-- comparison")
print(message(fn() return s < one end))
print(message(fn() return s > one end))
print(message(fn() return s >= 1 end))
print(message(fn()
    if s > 1 then
        print("unreachable")
    end
end))
print(message(fn()
    if s + "m" > 1 then
        print("unreachable")
    end
end))

print("-- unary minus names its operator")
print(message(fn() return -s end))

print("-- an int modulo a literal 0 is nan")
let k = len("hello")
print(k % 0)
print(-k % 0)
if k % 0 == 0 then
    print("equal")
else
    print("not equal")
end
if k % 0 != 0 then
    print("not equal")
end
