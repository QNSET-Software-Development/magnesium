# coroutine

Coroutines are cooperative and run inside the same VM. They are not native threads and do not isolate globals or heap objects. `yield` and final `return` can pass multiple values back to `resume`.

## coroutine.create(fn)

Create a coroutine from a function. Returns a coroutine handle, or `null` and a `TypeError` if `fn` is not a function. The function does not start until the first `resume`.

```magnesium
let co = coroutine.create(fn()
    coroutine.yield("step1", 10)
    return "done", 20
end)
```

## coroutine.resume(co)

Run the coroutine until it yields or returns. Returns all values passed to `yield` or `return` inside the coroutine. `resume` takes no other arguments; passing more is a runtime error.

```magnesium
let label, amount = coroutine.resume(co)
print(label)   // step1
print(amount)  // 10

let done, code = coroutine.resume(co)
print(done)    // done
print(code)    // 20
```

When the coroutine cannot run, `resume` returns `null` and an error:

- resuming a finished coroutine gives a `StateError` ("This coroutine has finished.");
- a coroutine can resume another one, up to 100 inside each other; one more gives a `StateError`;
- if the coroutine's code fails with a runtime error, `resume` returns that error, with its kind (such as `RuntimeError`, or `MemoryError` when the host's memory limit stopped it), and the coroutine is dead.

```magnesium
let value, err = coroutine.resume(co)
if err != null then
    print(err.report)
end
```

## coroutine.yield(values...)

Yield back to the caller of `resume`. Can pass multiple values.

```magnesium
fn producer()
    for i in 1..=3
        coroutine.yield(i)
    end
end

let co = coroutine.create(producer)
print(coroutine.resume(co))  // 1
print(coroutine.resume(co))  // 2
print(coroutine.resume(co))  // 3
```

## coroutine.status(co)

Return the coroutine state:

| Status | Meaning |
| --- | --- |
| `"new"` | created, never resumed |
| `"running"` | running now (a coroutine asking about itself) |
| `"suspended"` | stopped at a `yield` |
| `"dead"` | returned or failed |

```magnesium
let co = coroutine.create(fn()
    coroutine.yield()
end)
print(coroutine.status(co))  // new
coroutine.resume(co)
print(coroutine.status(co))  // suspended
coroutine.resume(co)
print(coroutine.status(co))  // dead
```
