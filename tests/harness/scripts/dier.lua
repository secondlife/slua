LLEvents:on("link_message", function(sender, num, str, id)
    pcall(ll.Die)
    print("survived")
end)
