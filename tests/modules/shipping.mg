// Imported by test_types_imported and test_error_types_named. Its types name
// those of another file.
import "exports"
export struct Parcel
    from: exports.Point
    at: Point
end
export type Size = &< width: number, height: number >
type Hidden = [number]
export fn send(): Parcel return Parcel(exports.make(), exports.make()) end
export fn unit_size(): Size return &< width = 1, height = 1 > end
export fn measure(size: Size): number return size.width * size.height end
