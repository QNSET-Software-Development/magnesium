// What a coroutine gives and gets at each switch, whatever the call looks like.

fn shown(value)
    if type(value) == "error" then return "error " + value.kind end
    return value
end
fn say(label, co)
    let a, b, c = coroutine.resume(co)
    print(label, shown(a), shown(b), c, coroutine.status(co))
end

let values = coroutine.create(fn()
    coroutine.yield()
    coroutine.yield(null)
    coroutine.yield(1, 2, 3, 4)
    coroutine.yield(Err("Kind", "a value, not a failure"))
    let given = coroutine.yield("last")
    print("yield gives", given)
    return 5, 6
end)
for i in 0..7 say("values", values) end

// One value wanted, and none.
let single = coroutine.create(fn() coroutine.yield() coroutine.yield(5, 6) return 7, 8 end)
print(coroutine.resume(single), coroutine.resume(single))
coroutine.resume(single)
coroutine.resume(single)
print(coroutine.status(single))

// In an expression, in a method, and under other names.
let count = coroutine.create(fn() for i in 1..=9 coroutine.yield(i) end end)
print(coroutine.resume(count) + coroutine.resume(count) * coroutine.resume(count),
    [coroutine.resume(count), coroutine.resume(count)])
struct Source co end
fn Source.next(self) return coroutine.resume(self.co) end
let source = Source { co = count }
let resume = coroutine.resume
let @resume = coroutine.resume
let lib = &< go = coroutine.resume >
print(source.next(), resume(count), @resume(count), lib.go(count))
let named = coroutine.create(fn()
    let give = coroutine.yield
    give("a")
    lib.give("b", "c")
end)
lib.give = coroutine.yield
say("named", named)
say("named", named)

// Errors inside a coroutine.
let failing = coroutine.create(fn()
    coroutine.yield(1)
    let nothing = null
    return nothing + 1
end)
print(coroutine.resume(failing))
let value, err = coroutine.resume(failing)
print(value, err.kind, err.message)
say("failed", failing)
print(coroutine.resume(coroutine.create(fn() error("not asked for") end)))
fn propagate() return coroutine.resume(coroutine.create(fn() error("passed on") end))? end
value, err = propagate()
print(value, err.message)
try
    coroutine.resume(coroutine.create(fn() error("caught") end))?
catch e
    print("catch", e.message)
end

// An error two coroutines deep ends only the inner one.
let outer = coroutine.create(fn()
    let inner = coroutine.create(fn() coroutine.yield("in") error("inner") end)
    coroutine.yield(coroutine.resume(inner))
    let v, e = coroutine.resume(inner)
    coroutine.yield(e.message, coroutine.status(inner))
    return "still here"
end)
for i in 0..3 say("outer", outer) end

// A coroutine can resume neither itself nor the one that resumed it.
let @self = null
@self = coroutine.create(fn()
    let v, e = coroutine.resume(@self)
    print(v, e.message, coroutine.status(@self))
    let other = coroutine.create(fn()
        let v2, e2 = coroutine.resume(@self)
        coroutine.yield(e2.message)
    end)
    return coroutine.resume(other)
end)
say("self", @self)

// Calls, variables, deferred calls and try blocks live on across switches.
fn down(n)
    if n == 0 then coroutine.yield("bottom") return 0 end
    let depth = down(n - 1) + 1
    if n % 20 == 0 then coroutine.yield(depth) end
    return depth
end
let calls = coroutine.create(fn() return down(60) end)
for i in 0..5 say("calls", calls) end

let total = 0
let sharing = coroutine.create(fn()
    let own = 10
    let add = fn(k) own += k total += k return own end
    coroutine.yield(add)
    coroutine.yield(own)
    own = 100
    return "end"
end)
let add = coroutine.resume(sharing)
print(add(1), add(2), total)
print(coroutine.resume(sharing), coroutine.resume(sharing), add(5), total)

let cleanup = coroutine.create(fn()
    defer print("first deferred")
    try
        coroutine.yield(1)
        fs.read("no/such/file")?
    catch e
        coroutine.yield(e.kind)
    end
    defer print("second deferred")
    coroutine.yield(3)
    return 4
end)
for i in 0..4 say("cleanup", cleanup) end

// Two pairs of fields used in turn, changed in between.
let d = &< a = 1, b = 2, c = 3 >
let seen = 0
for i in 0..4
    seen = seen * 10 + d.a
    seen = seen * 10 + d.b
    d.a = d.b + 1
    d.b += 1
    if i == 2 then dict.delete(d, "a") d.a = d.c end
end
print(seen, d.a, d.b, d.c, d.missing)
