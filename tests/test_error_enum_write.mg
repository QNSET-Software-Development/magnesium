// Writing to an enum is a compile error, whatever the form of the write.
enum Color { Red, Green, Blue }

let name = "Red"
Color.Red = 7
Color["Green"] = 8
Color<"Blue"> = 9
Color[name] = 10
Color.Red += 1
Color<"Green"> -= 1

fn repaint()
    Color.Blue = 0
end
