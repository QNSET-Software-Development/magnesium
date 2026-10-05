// Imported by test_import_relative. "shapes/rect" is next to this file,
// in tests/modules/shapes/.
import "shapes/rect" as rect

export fn area(width, height)
    return rect.area(width, height)
end

export const unit = rect.unit
