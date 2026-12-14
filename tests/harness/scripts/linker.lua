LLEvents:on("on_rez", function(target)
    ll.MessageLinked(target, 7, "hello", "not-a-key")
    ll.MessageLinked(target, 8, "hello", "8d4a1e26-3f2b-4c7d-9a15-6e0b3c8f2d41")
end)

LLEvents:on("link_message", function(sender, num, str, id)
    print(`self:{num}`)
end)
