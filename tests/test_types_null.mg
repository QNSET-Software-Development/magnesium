!strict
// T? is T or null.
let name: string? = null
print(name)
name = "Ada"
print(name + "!")
name = null
print(name)

// Without a value, a variable is null until it gets one.
let total: number
let label: string, size: number?
total = 5
label = "box"
print(total + 1, label, size)

struct Node
    value: number
    next: Node?
end
let chain: Node? = Node(1, Node(2, null))
print(chain.next.value)
let sum = 0
while chain != null
    sum += chain.value
    chain = chain.next
end
print(sum)

// A field that can be null can be missing.
type Config = &<
    host: string,
    port: number?,
    tags: [string]?
>
fn show(config: Config): string
    let port = config.port
    if port == null then port = 80 end
    return config.host + ":" + tostring(port)
end
print(show(&< host = "a" >), show(&< host = "b", port = 8080, tags = ["x"] >))

fn find(items: [number?], wanted: number?): number?
    for i, item in items
        if item == wanted then return i end
    end
    return null
end
print(find([1, null, 3], 3), find([1, null], null), find([], 1))
let table: &<string, number?> = &< a = null, b = 2 >
print(table.a, table.b + 1)
type Callback = fn(number?): string?
let callback: Callback? = null
print(callback)
callback = fn(n: number?): string?
    if n == null then return null end
    return "got " + tostring(n)
end
print(callback(null), callback(3))
