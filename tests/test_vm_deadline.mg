// vm.spawn(path, timeout_ms) stops a child that runs past its deadline.
let slow = vm.spawn("fixtures/infinite_child.mg", 50)
let slow_ok, slow_err = vm.join(slow, 10000)
print(slow_ok, slow_err.kind)
print(vm.status(slow))

// A child that finishes in time is unaffected.
let quick = vm.spawn("fixtures/isolated_child.mg", 10000)
let quick_ok, quick_err = vm.join(quick)
print(quick_ok, quick_err)

// null means no timeout; a negative timeout is a RangeError.
let unlimited = vm.spawn("fixtures/isolated_child.mg", null)
print(vm.join(unlimited))
let bad, bad_err = vm.spawn("fixtures/isolated_child.mg", -1)
print(bad, bad_err.kind)
