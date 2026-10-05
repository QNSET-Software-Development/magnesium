// A built-in that fails behaves like a function returning null, err.
let d = &< a = 1 >

let one = dict.require(d, "missing")
print(one)
let value, err = dict.require(d, "missing")
print(value, err.kind)
let found, no_err = dict.require(d, "a")
print(found, no_err)

// In argument position only the first value is passed.
print(array.get([1], 5))
print(string.at("abc", 10))

// A call through a local follows the same rule.
let get = array.get
let via_local = get([1], 9)
print(via_local)

// Err and Error build error values, so their result is kept.
print(type(Err("Kind", "message")), type(Error("Kind", "message")))
let made = Err("Kind", "message")
print(made.kind, made.message)

// '?' and try are unchanged.
fn pick(key)
    let picked = dict.require(d, key)?
    return picked
end
print(pick("a"))
let p, pe = pick("missing")
print(p, pe.kind)
let t, te = try
    array.get([1], 5)?
end
print(t, te.kind)

// A dead coroutine cannot be resumed.
let co = coroutine.create(fn() return 1 end)
coroutine.resume(co)
let again = coroutine.resume(co)
let again_value, again_err = coroutine.resume(co)
print(again, again_value, again_err.kind)
