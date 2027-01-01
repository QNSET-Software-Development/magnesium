// Calls nest 10,000 deep, in scripts, coroutines and functions given to C code.
fn sum(n)
    if n == 0 then return 0 end
    return n + sum(n - 1)
end
print(sum(9000))

fn captured(n)
    let own = [n]
    let read = fn() return own[0] end
    if n == 0 then return 0 end
    let rest = captured(n - 1)
    return read() - n + rest
end
print(captured(5000))

let co = coroutine.create(fn()
    coroutine.yield(sum(8000))
    coroutine.yield(sum(50))
    return captured(9000)
end)
print(coroutine.resume(co), sum(300), coroutine.resume(co), coroutine.resume(co))
print(array.sort([2, 1, 3], fn(a, b) return a + sum(3000) < b + sum(3000) end))

fn deferred(n)
    defer sum(1)
    if n == 0 then return 0 end
    return deferred(n - 1)
end
print(deferred(4000))

fn endless(n) return 1 + endless(n + 1) end
let value, err = coroutine.resume(coroutine.create(fn() return endless(0) end))
print(value, err.message)
print(sum(9998 - 1))
print(endless(0))
