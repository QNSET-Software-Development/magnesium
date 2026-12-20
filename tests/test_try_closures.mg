// A closure made inside a try keeps its variable after an error jumps to the
// catch, even when the failing call comes before the closure in the loop.

fn check(i)
    if i == 2 then return null, Err("Stop", "done") end
    return i
end

fn collect()
    let readers = []
    try
        let kept = "kept"
        for i in 0..5
            check(i)?
            push(readers, fn() return kept + tostring(i) end)
        end
    catch e
        print(e.kind)
    end
    let a = 1
    let b = 2
    let c = 3
    let d = 4
    print(readers[0](), readers[1](), a, b, c, d)
end
collect()

fn collect_value()
    let readers = []
    let value, err = try
        let kept = "kept"
        for i in 0..5
            check(i)?
            push(readers, fn() return kept + tostring(i) end)
        end
    end
    let a = 1
    let b = 2
    let c = 3
    print(readers[0](), readers[1](), a, b, c, err.kind)
end
collect_value()
