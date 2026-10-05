// A static access to a member an enum does not have is a compile error in
// every form, wherever it appears.
enum Color { Red, Green, Blue }

print(Color.Rde)
print(Color<"Purple">)
print(Color["Yellow"])
let maybe = Color.Pink?

fn pick(which)
    if which == 1 then
        return Color.Red
    elseif which == 2 then
        return Color.Grene
    end
    return Color.Bleu()
end

let value, err = try
    Color.Teal
end
