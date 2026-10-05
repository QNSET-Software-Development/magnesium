// A failing `?` in top-level code has no caller to hand the error to, so it
// reports the error and stops the script. Inside a function it returns
// null and the error, and inside try it jumps to catch.
fn lookup(d, key)
    return dict.require(d, key)?
end

let config = &< port = 8080 >
let missing, err = lookup(config, "host")
print(missing, err.kind)

try
    let host = dict.require(config, "host")?
    print("not reached", host)
catch problem
    print("caught", problem.kind)
end

print(dict.require(config, "port")?)
let host = dict.require(config, "host")?
print("not reached", host)
