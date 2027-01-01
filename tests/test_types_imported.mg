!strict
// Types that an imported file exports. They are written with the name of the
// import, and a struct can name them above it.
struct Place
    at: shapes.Point
    color: shapes.Color?
end
type Spot = shapes.Point
type Spots = [Spot]
import "modules/exports" as shapes
import "modules/shipping"

let made: shapes.Point = shapes.make()
print(made.x + 1, made.length())
let place = Place(made, null)
place.color = shapes.Color.Green
print(place.at.y + 1, place.color)
let spots: Spots = [made, shapes.Point(6, 8)]
print(spots[1].length())
fn sum(size: shipping.Size): number
    return size.width + size.height
end
print(sum(&< width = 1, height = 2 >), sum(shipping.unit_size()))

// The name alone means the same when this file has no such type.
let same: Point = made
let size: Size = shipping.unit_size()
print(same.x + 1, size.width, shipping.measure(size))
let parcel = shipping.send()
print(parcel.from.x + 1, parcel.at.x + 1)

fn inside(): number
    import "modules/exports" as other
    let point: other.Point = other.make()
    return point.y
end
print(inside())
