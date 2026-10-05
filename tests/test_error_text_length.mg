// Error messages that name a long key or path are kept whole.
let key = "k"
for i in 0..10
    key = key + key
end
print(len(key))

let settings = &< >
let value, err = dict.require(settings, key)
print(err.kind, len(err.message))

fn lookup(dict, name)
    let found = dict<name>?
    return found
end
let found, lookup_err = lookup(settings, key)
print(lookup_err.kind, len(lookup_err.message))

// The child VM reports the missing file with its full path.
let task = vm.spawn("missing/" + key + ".mg")
let ok, spawn_err = vm.join(task)
print(spawn_err.kind, len(spawn_err.message))
