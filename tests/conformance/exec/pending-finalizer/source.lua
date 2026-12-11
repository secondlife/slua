local log = {}

co = coroutine.create(function(x)
    local y = coroutine.yield(x + 1)
    return y * 2
end)
coroutine.finally(co, function(status, value)
    log[#log + 1] = `first:{status}:{value}`
end)
coroutine.finally(co, function(status, value)
    log[#log + 1] = `second:{status}:{value}`
end)
coroutine.resume(co, 1)

local function report(name, ok)
    print(name .. (if ok then " ok" else " bad"))
end

function LLEvents.moving_start()
    -- The finalizers were still owed when the fixture was taken, so finishing
    -- the coroutine has to run them, last registered first
    local resumed, value = coroutine.resume(co, 21)
    report("coroutine", resumed and value == 42)
    report("finalizers", #log == 2 and log[1] == "second:finished:42" and log[2] == "first:finished:42")
end
