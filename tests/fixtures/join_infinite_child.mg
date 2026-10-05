// Waits in vm.join for a child that never finishes. The waiting script's own
// deadline (--timeout) must still stop it, and the child with it.
let child = vm.spawn("infinite_child.mg")
let value, err = vm.join(child)
print("not reached", value, err)
