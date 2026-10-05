// A relative import is found next to the importing file first, so this
// works whatever the working directory is. Nested modules do the same.
import "modules/geometry" as geometry
print(geometry.area(3, 4), geometry.unit)

// Paths that only make sense from the working directory still work.
import "tests/modules/shapes/rect" as rect
print(rect.area(2, 5))

// vm.spawn resolves its path the same way.
let handle = vm.spawn("fixtures/isolated_child.mg")
let ok, err = vm.join(handle)
print(ok, err)
