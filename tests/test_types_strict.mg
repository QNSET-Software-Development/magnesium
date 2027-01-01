!strict

type PlayerData = &<
    name: string,
    score: number
>

const MAX_SCORE: number = 100

fn clamp_score(score: number): number
    if score > MAX_SCORE then
        return MAX_SCORE
    end
    return score
end

let player: PlayerData = &<
    name = "Ada",
    score = 10,
    level = 2
>

let scores: &<string, number> = &<
    high = player.score
>

scores<"low"> = clamp_score(5)
print(player.name)
print(scores<"low">)

// A declared field can be set by name or by key.
player["name"] = "Grace"
player.score = 20
print(player["name"])
print(player.score)

// Text with values in it.
let label: string = _"{player.name} has {player.score + 1} points"
print(label)
fn describe(p: PlayerData): string
    return _"<{p.name}: {p.score}>"
end
print(describe(player))

// A literal fits its type wherever a value is given, not only after let.
fn new_player(name: string): PlayerData
    return &< name = name, score = 0 >
end
player = &< name = "Linus", score = 7, extra = true >
print(describe(player), describe(new_player("Ken")))

type Team = &<
    name: string,
    captain: PlayerData,
    members: [PlayerData]
>
let team: Team = &<
    name = "Compilers",
    captain = &< name = "Barbara", score = 9 >,
    members = [&< name = "Dennis", score = 8 >, player]
>
team.captain = &< name = "Edsger", score = 6 >
team.members[0] = &< name = "Niklaus", score = 5 >
print(describe(team.captain), describe(team.members[0]), describe(team.members[1]))

let by_name: &<string, PlayerData> = &< >
by_name["john"] = &< name = "John", score = 4 >
print(describe(by_name.john))

struct Round
    players: [PlayerData]
    points: &<string, number>
end
let round = Round { players = [&< name = "Tony", score = 3 >], points = &< > }
round.points = &< Tony = 3 >
print(describe(round.players[0]), round.points.Tony)
round.players = []
print(len(round.players), len(Round([], &< >).points))

fn first_scores(found: bool): [number]
    if not found then return [] end
    return [1, 2]
end
print(len(first_scores(false)), len(first_scores(true)))
let grid: [[number]] = [[], [1]]
grid = [[2, 3], []]
let low, high: [number] = 0, []
low, high = 1, [low]
print(len(grid[0]), len(grid[1]), low, len(high))

// A variable without a written type takes the type of its new value, also
// when that value is a function with many variables of its own.
let step = 1
step = fn(n: number): number
    let a, b, c, d, e, f, g, h = 1, 1, 1, 1, 1, 1, 1, 1
    let i, j, k, l, m, o, p, q = 1, 1, 1, 1, 1, 1, 1, 1
    let r, s, t, u, v, w, x, y = 1, 1, 1, 1, 1, 1, 1, 1
    let a2, b2, c2, d2, e2, f2, g2, h2 = 1, 1, 1, 1, 1, 1, 1, 1
    let i2, j2, k2, l2, m2, o2, p2, q2 = 1, 1, 1, 1, 1, 1, 1, 1
    let r2, s2, t2, u2, v2, w2, x2, y2 = 1, 1, 1, 1, 1, 1, 1, 1
    return n + a + h + q + y + h2 + q2 + y2
end
print(step(1) + 1)

// The hint of an error is optional, and so is the message of error().
let missing = Err("ConfigError", "Missing port", "Set port first.")
print(missing.hint, Err("ConfigError", "Missing port").message)
let make_error: fn(string, string): any = Error
let make_hint: fn(string, string, string): any = Error
print(make_error("A", "b").kind, make_hint("A", "b", "c").hint)
let log: fn(string): null = print
log("logged")
fn stop() error() end

// Structs and types can be declared inside a function or a block. They hide
// those with the same name outside of it, up to its end.
struct Item
    name: string
end
fn total(): number
    let outer = Item("lamp")
    struct Item
        price: number
        count: number
    end
    fn Item.cost(self: Item): number
        return self.price * self.count + self.shipping(1)
    end
    fn Item.shipping(self, weight: number): number
        return weight * 2
    end
    type Order = &< item: Item, code: string >
    fn cost(order: Order): number
        return order.item.cost()
    end
    let order: Order = &< item = Item(3, 4), code = outer.name >
    order.item = Item { price = 5, count = order.item.count }
    print(order.code)
    return cost(order)
end
print(total())
let item: Item = Item("desk")
print(item.name)
for i in 0..2
    struct Step
        size: number
    end
    if i == 1 then
        fn Step.double(self): number return self.size * 2 end
        print(Step(i).double())
    end
end
fn add_methods()
    fn Item.label(self): string return "<" + self.name + ">" end
end
add_methods()
print(item.label())

// Every value is computed before the first variable is set.
let left, right, rest = 1, "x", [true]
left, right = right, left
print(left + "y", right + 1)
left, right, rest = right, rest, left
print(left + 1, len(right), rest + "z")
left, right = item, left + 1
right, left.name = left.name, "shelf"
print(right + "!", left.name)
left, left.name = Item("a"), "b"
print(left.name)
if true then
    let right, left = left, right
    print(right.name, left + "!")
end

// Types can name themselves and types that are declared further down.
fn total_size(folder: Folder): number
    let sum = 0
    for file in folder.files
        sum += file.size
    end
    for inner in folder.folders
        sum += total_size(inner)
    end
    return sum + folder.files[0].size - folder.first_size()
end
struct Folder
    files: Files
    folders: [Folder]
end
fn Folder.first_size(self: Folder): number
    return self.files[0].size
end
type Files = [File]
struct File
    size: number
end
print(total_size(Folder([File(3)], [Folder([File(4), File(5)], [])])))

type Rows = Cells
type Cells = [Cell]
type Cell = &< text: string, inner: Rows >
let rows: Rows = [&< text = "a", inner = [&< text = "b", inner = [] >] >]
print(rows[0].inner[0].text + "!")
type Tree = &< text: string, inner: [Tree] >
let tree: Tree = rows[0]
print(len(tree.inner[0].inner))

fn local_types(): number
    fn first(list: List): number return list.nodes[0].value end
    let file = File(1)
    struct List
        nodes: [Node]
    end
    struct Node
        value: number
        file: File
    end
    struct File
        name: string
        copies: [File]
    end
    let copy = File("copy", [File("inner", [])])
    let node = Node(file.size, copy)
    print(node.file.copies[0].name + "!")
    return first(List([node]))
end
print(local_types())

// A variable without a written type that a branch, a loop or a function sets
// to a value of another type can hold either from there on.
let best = null
for file in [File(2), File(9), File(5)]
    if best == null or file.size > best.size then best = file end
end
print(best.size + 1)
let answer = 1
if best.size == 1 then
    answer = "one"
elseif answer + 1 == 2 then
    print(answer + 1)
else
    print(answer - 1)
end
print(answer + 1)

let on_event = null
fn send(value: number): number return on_event(value) end
on_event = fn(value: number): number return value * 2 end
print(send(4))
let state = "none"
fn start() state = &< count = 1 > end
start()
print(state.count + 1)
let counter = 0
fn reset() counter = 0 end
counter = "many"
reset()
print(counter + 1)

fn join(values, separator)
    if separator == null then separator = ", " end
    let text = null
    for value in values
        if text == null then text = value else text = text + separator + value end
    end
    return text
end
print(join(["a", "b"], null), join(["a", "b"], "-"))

let first, second, third = 1, 1, 1
for i in 0..4
    if i == 3 then print(first + "!") end
    first = second
    second = third
    third = "last"
end
let waiting = null
while waiting == null or waiting > 0
    if waiting == null then waiting = 2 else waiting = waiting - 1 end
end
print(waiting + 1)
