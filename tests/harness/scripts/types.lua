LLEvents:on("link_message", function(sender, num, str, id)
    local details = ll.GetObjectDetails(id, { num, str })
    local types = {}
    for _, value in details do
        table.insert(types, typeof(value))
    end
    print(table.concat(types, ":"))
end)
