LLEvents:on("link_message", function(sender, num, str, id)
    print(`link:{sender}:{num}:{str}:{typeof(id)}:{id}`)
end)

LLEvents:on("touch_start", function(detected)
    print(`touches:{#detected}`)
    for _, touch in detected do
        print(`touch:{touch:getName()}:{touch:getTouchFace()}:{typeof(touch:getKey())}`)
    end
end)
