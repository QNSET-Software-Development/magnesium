// A deferred call cannot use a variable declared after the defer.
fn f()
    defer print(later)
    let later = 1
end
f()
