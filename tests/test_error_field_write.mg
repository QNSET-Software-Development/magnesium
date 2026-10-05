// Only structs and dicts have fields. Reading a field of anything else
// gives null, but writing one is an error.
let items = [1, 2]
print(items.size, "text".size, null)
let config = &<>
config.size = 2
print(config.size)
items.size = 2
print("not reached")
