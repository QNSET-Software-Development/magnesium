// Coroutines can resume each other up to a fixed depth. One more gives an
// error that the script can handle, and the VM goes on working.

fn dive(levels)
    if levels == 0 then return "bottom" end
    let co = coroutine.create(fn()
        let value, err = dive(levels - 1)
        if err then return err end
        return value
    end)
    let value, err = coroutine.resume(co)
    if err then return null, err end
    return value
end

print(dive(10))
print(dive(100))
let result = dive(101)
print(type(result), result.kind)
print(result.message)
print(result.hint)

// Values come back unchanged through several levels.
let outer = coroutine.create(fn()
    let inner = coroutine.create(fn()
        coroutine.yield(1, 2, 3)
        return 4, 5
    end)
    let a, b, c = coroutine.resume(inner)
    coroutine.yield(a + b + c, "first")
    let d, e = coroutine.resume(inner)
    return d * e, "second"
end)
let sum, label = coroutine.resume(outer)
print(sum, label)
sum, label = coroutine.resume(outer)
print(sum, label, coroutine.status(outer))
