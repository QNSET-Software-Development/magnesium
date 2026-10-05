!strict
// Under !strict the compiler still checks members and writes, with the same
// errors as without it.

enum Color { Red, Green, Blue }

let typo: number = Color.Rde
Color.Red = 7
