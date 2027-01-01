!strict
import "modules/exports" as shapes
import "modules/shipping"

// Types that no imported file exports.
let a: shapes.Pont = shapes.make()
let b: shape.Point = shapes.make()
let c: shipping.Hidden = null
let d: shapes.Point = "text"
let e: Size = &< width = 1 >

// T? takes nothing else than T and null.
let name: string? = 5
fn length(text: string?): number? return text end
type Config = &< host: string, port: number? >
let config: Config = &< port = "80" >

// The kinds of values.
enum Color { Red }
let color: Color = "red"
let items: array = &< >
let settings: dict = []
let action: function = 5
let problem: error = Err("KeyError", "No such key")
print(problem.knd)

// Only null with an error stands for a value that is missing.
fn no_error(): number return null, "text" end
fn no_null(): number return "x", Err("KeyError", "No such key") end
fn alone(): number return null end

// A variable without a value still has its type.
let total: number
total = "five"

struct Point
    x: number
end
fn Point.add(self, n: number): number return self.x + n end
let add = Point(1).add
add(3)
add(Point(1), "3")
print(Point(1)["y"], Point(1)["x"] + "!")
Point(1)["x"] = 2
