!strict

type PlayerData = &<
    name: string,
    score: number
>

let player: PlayerData = &<
    name = "Ada"
>

let score: number = "bad"
score()

// Every item of a literal is checked, wherever the literal stands.
fn wrong_field(): PlayerData
    return &< name = "Ada", score = "ten" >
end
fn missing_field(): PlayerData
    return &< name = "Ada" >
end
fn wrong_item(): [number]
    return [1, "two", 3]
end
player = &< name = 5, score = 1 >
let players: [PlayerData] = [player, &< name = "Grace" >]
players[0] = &< name = "Grace", score = true >
let scores: &<string, [number]> = &< Ada = [1, "2"], 3 = [] >

// The names inside a literal or a text are checked as well.
player = &< name = "Ada", score = nobody >
let label: string = _"score: {somebody}"
let total: number = _"{player.score}"

// The fields of a dict in a variable without a written type are not known.
fn from_variable(): PlayerData
    let result = &< name = "Ada", score = 1 >
    return result
end

// The hint is the only argument of an error that a call can leave out.
Err("ConfigError")
Err("ConfigError", "Missing port", "Set port first.", 80)

// A struct that a function declares is checked like any other, and its name
// ends with the function.
fn local_struct()
    struct Local
        x: number
    end
    fn Local.scale(self, by: number): number
        return self.x * by
    end
    let local = Local("one")
    local.y = 2
    local.scale()
end
Local(1)

// After a swap, each variable has the type of the other one.
let count, word = 1, "one"
count, word = word, count
print(count + 1)
word, count = count, "two" * 2

// Types that are declared further down, or that hold themselves, are checked
// like any other.
let folder = Folder([File("big")], [])
folder.files[0].size = "small"
print(folder.folders[0].name)
struct Folder
    files: [File]
    folders: [Folder]
end
struct File
    size: number
end
type Tree = &< text: string, inner: [Tree] >
let tree: Tree = &< text = "a", inner = [&< text = "b", inner = [5] >] >
type Left = &< right: [Right], text: string >
type Right = &< left: [Left], size: number >
type OtherLeft = &< right: [OtherRight], text: string >
type OtherRight = &< left: [OtherLeft], size: string >
let left: Left = &< right = [], text = "left" >
let other: OtherLeft = left
type Endless = [Endless]
let endless: Endless = 1

// A variable without a written type keeps its type while every branch, loop
// and function gives it values of that type.
let total = 0
for i in 0..3
    total += i
    if i == 2 then total = 0 end
end
fn clear() total = 0 end
print(total + "!")

// One that gets another type is known up to the block that sets it.
let mixed = 1
print(mixed + "!")
if total == 0 then mixed = "two" end
print(mixed + "!")

// A written type holds everywhere.
let fixed: number = 1
fn change() fixed = "two" end
