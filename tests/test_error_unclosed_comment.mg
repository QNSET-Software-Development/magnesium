print("a closed comment") //[[ ends here ]] print("and the code goes on")
if true then
    //[[ This one is never closed, so it would hide the rest of the file.
    print("hidden")
end
