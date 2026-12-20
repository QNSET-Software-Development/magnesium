// A '?' works in a deferred call. When it fails, the other deferred calls
// still run, and the error goes where a '?' beside the defer would send it.

fn fail(name)
    print("  call", name)
    return null, Err(name, "failed")
end

fn work(name)
    print("  call", name)
    return name
end

fn show(label, value, err)
    print(label, value, err and err.kind)
end

fn succeeds()
    defer work("cleanup")?
    return 1
end
let value, err = succeeds()
show("succeeds:", value, err)

fn fails_on_return()
    defer work("last")
    defer fail("second")?
    defer fail("first")?
    return 1
end
value, err = fails_on_return()
show("fails on return:", value, err)

fn fails_at_the_end()
    defer fail("cleanup")?
    print("  body")
end
value, err = fails_at_the_end()
show("fails at the end:", value, err)

fn body_error_wins()
    defer fail("cleanup")?
    fail("body")?
    return 1
end
value, err = body_error_wins()
show("body error wins:", value, err)

fn goes_to_catch()
    defer work("outside")
    try
        defer fail("inside")?
        return "not reached"
    catch e
        print("  caught", e.kind)
    end
    return "after"
end
value, err = goes_to_catch()
show("goes to catch:", value, err)

fn leaves_the_try()
    defer fail("outside")?
    try
        defer fail("inside")?
    catch e
        print("  caught", e.kind)
        return "from catch"
    end
end
value, err = leaves_the_try()
show("leaves the try:", value, err)

fn in_a_loop()
    for i in 0..3
        defer fail("turn " + tostring(i))?
        if i == 1 then continue end
        print("  body", i)
    end
    return "not reached"
end
value, err = in_a_loop()
show("in a loop:", value, err)

value, err = try
    defer fail("value")?
    5
end
show("try as a value:", value, err)

fn lookup(d)
    defer print("  field", d.name?)
    return "done"
end
value, err = lookup(&< name = "Ada" >)
show("lookup:", value, err)
value, err = lookup(&< >)
show("lookup:", value, err)

try
    defer fail("top level")?
catch e
    print("caught", e.kind)
end
defer fail("the script stops here")?
print("end of script")
