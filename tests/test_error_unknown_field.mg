// Writing a field the struct does not declare is a runtime error, also
// through a method receiver whose struct the compiler knows.
struct P
    x
end
fn P.set(self)
    self.missing = 1
end
let p = P { x = 1 }
p.set()
