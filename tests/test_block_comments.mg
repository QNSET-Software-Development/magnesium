// Block comments span lines and end at the first ]].
//[[
    This comment
    spans three lines.
]]
print("after block")
//[[ a comment with //[[ inside ]]
print("the first ]] ends it")
let e = Err("Line", "after comments")
print(e.line)
print("text with ]] inside a string")
