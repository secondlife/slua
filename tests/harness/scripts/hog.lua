LLEvents:on("link_message", function(sender, num, str, id)
    local hoard = {}
    while true do
        table.insert(hoard, `{string.rep("x", 1024)}{#hoard}`)
    end
end)
