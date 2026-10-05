!strict
// Enums work under !strict: an enum is a dict from member names to numbers.

enum Color { Red, Green, Blue }

let red: number = Color.Red
let green: number = Color<"Green">
let name: string = "Blue"
let blue = Color[name]
print(red, green, blue)

fn shade(palette: &<string, number>, key: string): number
    return palette[key]
end
print(shade(Color, "Green"))

fn level(): number
    enum Level { Low, High }
    return Level.High + Color.Blue
end
print(level())

for key, value in Color
    print(key, value)
end
