LLEvents:on("link_message", function(sender, num, str, id)
    print(`got:{num}`)
    ll.Sleep(0.5)
end)
