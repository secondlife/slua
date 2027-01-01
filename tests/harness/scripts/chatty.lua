LLEvents:on("link_message", function(sender, num, str, id)
    if num == 1 then
        print("nan")
        ll.Sleep(0 / 0)
        ll.Sleep(0.2)
    elseif num == 2 then
        print("", "a")
        print("a\0b", "c")
    elseif num == 3 then
        ll.OwnerSay(string.rep("x", 1023) .. "\u{e9}")
        ll.OwnerSay(string.rep("x", 2000))
    end
end)
