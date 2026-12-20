// A deferred call uses the names declared before its defer, shares variables
// with the other deferred calls, and cannot change what a function returns.

fn shadowed()
    let x = "outer"
    defer print("shadowed:", x)
    if true then
        let x = "inner"
        return x
    end
end
print("returned:", shadowed())

for i in 0..2
    let x = i
    defer print("loop:", x)
    if i == 1 then
        let x = "later"
        break
    end
end

fn shared()
    let n = 0
    let add = fn() n += 1 end
    defer print("shared:", n)
    defer add()
    defer add()
    return n
end
print("returned:", shared())

fn result_is_kept()
    let x = 1
    defer fn() x = 2 end()
    return x
end
print("returned:", result_is_kept())

fn results_are_kept(list)
    let n = 1
    defer fn() n = 100 array.clear(list) end()
    return n, len(list), n + 1
end
let a, b, c = results_are_kept([1, 2, 3])
print("returned:", a, b, c)
