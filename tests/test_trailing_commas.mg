!strict

// A list in brackets may end with a comma.

type Size = &<
    width: number,
    height: number,
>
type Combine = fn(number, number,): number
enum Color { Red, Green, Blue, }

struct Point
    x
    y
end

fn add(a, b,)
    return a + b
end

let numbers = [
    1,
    2,
    3,
]
let settings = &<
    width = 640,
    height = 480,
>
let p = Point { x = 1, y = 2, }
let twice = fn(n,) return n * 2 end
let combine: Combine = add

print(len(numbers), settings.height, p.y, add(1, 2,), twice(4,), combine(5, 6), Color.Blue)
