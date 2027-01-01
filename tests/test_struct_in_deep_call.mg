// Declaring a struct can grow the stack of the function that runs. Some of these
// calls declare one exactly where the stack is full.
fn deep0(n)
    if n > 0 then return deep0(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

fn deep1(n)
    let v0 = 0
    if n > 0 then return deep1(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

fn deep2(n)
    let v0 = 0
    let v1 = 1
    if n > 0 then return deep2(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

fn deep3(n)
    let v0 = 0
    let v1 = 1
    let v2 = 2
    if n > 0 then return deep3(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

fn deep4(n)
    let v0 = 0
    let v1 = 1
    let v2 = 2
    let v3 = 3
    if n > 0 then return deep4(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

fn deep5(n)
    let v0 = 0
    let v1 = 1
    let v2 = 2
    let v3 = 3
    let v4 = 4
    if n > 0 then return deep5(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

fn deep6(n)
    let v0 = 0
    let v1 = 1
    let v2 = 2
    let v3 = 3
    let v4 = 4
    let v5 = 5
    if n > 0 then return deep6(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

fn deep7(n)
    let v0 = 0
    let v1 = 1
    let v2 = 2
    let v3 = 3
    let v4 = 4
    let v5 = 5
    let v6 = 6
    if n > 0 then return deep7(n - 1) end
    struct Local
        a
        b
    end
    let made = Local(n, 2)
    return made.b
end

let wrong = 0
for n in 0..231
    if deep0(n) != 2 then wrong += 1 end
    if deep1(n) != 2 then wrong += 1 end
    if deep2(n) != 2 then wrong += 1 end
    if deep3(n) != 2 then wrong += 1 end
    if deep4(n) != 2 then wrong += 1 end
    if deep5(n) != 2 then wrong += 1 end
    if deep6(n) != 2 then wrong += 1 end
    if deep7(n) != 2 then wrong += 1 end
end
print("wrong:", wrong)
