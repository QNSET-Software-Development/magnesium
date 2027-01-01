// Imported by test_module_exports and test_error_module_exports.
export struct Point
    x: number
    y: number
end
export fn Point.length(self): number return math.sqrt(self.x * self.x + self.y * self.y) end
export fn area(width: number, height: number): number
    return width * height
end
export enum Color { Red, Green }
export const size = 5
export let first, second = 1, "two"
export let limit: number = 9
fn hidden() return 1 end
export fn make(): Point return Point(3, 4) end
