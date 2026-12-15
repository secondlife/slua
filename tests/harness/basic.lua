-- Manager-mode smoke test. Run from the repository root:
--   slua-harness --manager=tests/harness/basic.lua
-- Exits non-zero on the first failed assertion.

local SCRIPTS = "tests/harness/scripts/"
local KEY = "8d4a1e26-3f2b-4c7d-9a15-6e0b3c8f2d41"

local outputs = {}
local faults = {}
local logs = {}
local by_type = { output = outputs, fault = faults, log = logs }

-- Files the events a stepping call returned
local function collect(events)
    for _, event in events do
        table.insert(by_type[event.type], event)
    end
end

local function run_for(seconds)
    collect(sim:run_for(seconds))
end

local function settle()
    local idle, events = sim:run_until_idle(5)
    collect(events)
    assert(idle, "scripts did not go idle")
end

-- Removes and returns everything `script` has said so far
local function take(script)
    local taken = {}
    local kept = {}
    for _, output in outputs do
        table.insert(if output.script == script then taken else kept, output)
    end
    table.clear(outputs)
    table.move(kept, 1, #kept, 1, outputs)
    return taken
end

local function expect(script, expected)
    local taken = take(script)
    local texts = {}
    for _, output in taken do
        table.insert(texts, output.text)
    end
    local got = table.concat(texts, " | ")
    local want = table.concat(expected, " | ")
    assert(got == want, `{script.name}: expected [{want}], got [{got}]`)
    return taken
end

-- Passive events, coerced by the event's signature
local echo = sim:spawn(SCRIPTS .. "echo.lua", { name = "echo" })
local echo_lsl = sim:spawn(SCRIPTS .. "echo.lsl", { name = "echo_lsl" })
assert(echo.name == "echo")
settle()
assert(echo.status == "idle")

assert(echo:post("link_message", 0, 7, "open", KEY))
assert(echo_lsl:post("link_message", 0, 7, "open", KEY))
settle()
expect(echo, { `link:0:7:open:string:{KEY}` })
expect(echo_lsl, { `link:0:7:open:{KEY}` })

assert(not pcall(echo.post, echo, "link_message", 1), "arity is checked")
assert(not pcall(echo.post, echo, "not_an_event"), "event names are checked")
assert(not pcall(echo.post, echo, "link_message", "x", 1, "a", KEY), "types are checked")
assert(echo:post("money", KEY, 5) == false, "an unhandled event is not queued")

-- Detected events coalesce until the script gets to run
assert(echo:post("touch_start", { { Name = "Bob", TouchFace = 2, Key = KEY } }))
assert(echo:post("touch_start", { { Name = "Alice", Key = KEY } }))
assert(echo_lsl:post("touch_start", { { Name = "Bob", TouchFace = 2, Key = KEY } }))
assert(echo_lsl:post("touch_start", { { Name = "Alice", Key = KEY } }))
assert(not pcall(echo.post, echo, "touch_start", { { bogus = 1 } }), "record fields are checked")
settle()
expect(echo, { "touches:2", "touch:Bob:2:uuid", "touch:Alice:0:uuid" })
expect(echo_lsl, { "touch:2:Bob:2" })

-- Script timers run on the wall clock
local ticker = sim:spawn(SCRIPTS .. "ticker.lua", { name = "ticker" })
run_for(1)
local ticks = #take(ticker)
assert(ticks >= 5 and ticks <= 11, `expected about 10 ticks, got {ticks}`)
ticker:remove()
assert(not pcall(function()
    return ticker.status
end), "a removed script's handle is dead")

-- A script that never yields is preempted, and its neighbours still run
local busy = sim:spawn(SCRIPTS .. "busy.lua", { name = "busy" })
run_for(0.05)
assert(echo:post("link_message", 1, 2, "still here", KEY))
run_for(0.05)
expect(echo, { `link:1:2:still here:string:{KEY}` })
assert(busy:stats().preemptions > 0, "busy script was never preempted")
assert(busy.status ~= "idle")
busy:remove()

-- ll.Sleep holds the script off for real
local sleeper = sim:spawn(SCRIPTS .. "sleeper.lua", { name = "sleeper" })
settle()
assert(sleeper:post("link_message", 0, 1, "", KEY))
assert(sleeper:post("link_message", 0, 2, "", KEY))
settle()
local slept = expect(sleeper, { "got:1", "got:2" })
-- The sleep counts from the start of the run that asked for it, a hair before
-- the first print
assert(slept[2].time - slept[1].time >= 0.45, "second event arrived before the sleep was served")

-- What the harness does for ll.Sleep itself is only a default, a define
-- takes its place in the scripts spawned after it
run_for(0.6)
local sleeps = {}
sim:define("Sleep", function(script, seconds)
    table.insert(sleeps, seconds)
end)
local unsleeper = sim:spawn(SCRIPTS .. "sleeper.lua", { name = "unsleeper" })
settle()
local unslept = sim:time()
assert(unsleeper:post("link_message", 0, 3, "", KEY))
settle()
expect(unsleeper, { "got:3" })
assert(#sleeps == 1 and sleeps[1] == 0.5, "the defined Sleep was not called")
assert(unsleeper.status == "idle", "the built-in Sleep ran as well")
assert(sim:time() - unslept < 0.4, "the script slept anyway")
sim:define("Sleep", nil)
unsleeper:remove()

-- Faults reach the manager once, and a reset clears them
local faulty = sim:spawn(SCRIPTS .. "faulty.lua", { name = "faulty" })
settle()
assert(faulty:post("link_message", 0, 0, "", KEY))
settle()
assert(#faults == 1 and faults[1].script == faulty and faults[1].kind == "runtime")
assert(faulty.status == "faulted")
assert((faulty:fault()) == "runtime")
assert(faulty:post("link_message", 0, 0, "", KEY) == false, "a faulted script takes no events")
faulty:reset()
settle()
assert(faulty.status == "idle" and faulty:fault() == nil)
assert(#faults == 1, "a fault was reported twice")

-- What the engine logs comes back with the events, not on stderr
local logged = false
for _, log in logs do
    if log.source == "faulty" and log.level == "info" and string.find(log.text, "Script error", 1, true) then
        logged = true
    end
end
assert(logged, "the engine's log line for the fault did not reach the manager")

-- ll.Die faults the script, and no pcall catches it
local dier = sim:spawn(SCRIPTS .. "dier.lua", { name = "dier" })
settle()
assert(dier:post("link_message", 0, 0, "", KEY))
settle()
assert(#faults == 2 and faults[2].script == dier and faults[2].text == "script died")
assert(#take(dier) == 0, "the script outlived ll.Die")
assert(dier.status == "faulted")
dier:remove()
table.remove(faults)

-- Manager-defined ll functions, typed by builtins.txt
sim:define("GetOwner", function(script)
    return KEY
end)
sim:define("GetNumberOfPrims", function(script)
    return 3
end)
sim:define("GetLinkName", function(script, link)
    return `link-{link}`
end)
sim:define("GetObjectName", function(script)
    error("no name here")
end)
assert(not pcall(sim.define, sim, "NotAFunction", function() end), "unknown functions are refused")

-- A define can put its caller to sleep
local caller
local texts = {}
sim:define("SetText", function(script, text, color, alpha)
    assert(script == caller and typeof(color) == "vector" and alpha == 1)
    table.insert(texts, text)
    script:sleep(0.3)
end)

caller = sim:spawn(SCRIPTS .. "caller.lua", { name = "caller" })
local caller_lsl = sim:spawn(SCRIPTS .. "caller.lsl", { name = "caller_lsl" })

settle()
assert(caller:post("link_message", 0, 2, "", KEY))
assert(caller:post("link_message", 0, 2, "", KEY))
assert(caller_lsl:post("link_message", 0, 2, "", KEY))
settle()
local once = {
    `owner:uuid:{KEY}`,
    "prims:3",
    "link_name:link-2",
    "undefined:false",
    "manager_error:false:true",
    "bad_arg:false",
}
local twice = table.clone(once)
table.move(once, 1, #once, #twice + 1, twice)
local called = expect(caller, twice)
assert(called[#once + 1].time - called[1].time >= 0.25, "the define's sleep was not served")
assert(#texts == 2 and texts[1] == "hi")
expect(caller_lsl, { `owner:{KEY}`, "prims:4", "link_name:link-2" })

-- A define runs with its caller's window open, where nothing may step the
-- scripts or change which ones there are
local inside = {}
sim:define("GetNumberOfPrims", function(script)
    inside.step = pcall(sim.step, sim)
    inside.spawn = pcall(sim.spawn, sim, SCRIPTS .. "echo.lua")
    inside.reset = pcall(script.reset, script)
    inside.remove = pcall(script.remove, script)
    return 3
end)
assert(caller:post("link_message", 0, 2, "", KEY))
settle()
assert(inside.step == false, "sim:step ran from inside a define")
assert(inside.spawn == false, "sim:spawn ran from inside a define")
assert(inside.reset == false, "script:reset ran from inside a define")
assert(inside.remove == false, "script:remove ran from inside a define")
take(caller)

-- Every type crosses between a script and the manager
local details_id, details_params
sim:define("GetObjectDetails", function(script, id, params)
    details_id, details_params = id, params
    return { 7, 1.5, "text", uuid(KEY), vector.create(1, 2, 3), quaternion(0, 0, 0, 1) }
end)
local types = sim:spawn(SCRIPTS .. "types.lua", { name = "types" })
settle()
assert(types:post("link_message", 0, 5, "five", KEY))
settle()
expect(types, { "number:number:string:uuid:vector:quaternion" })
assert(typeof(details_id) == "uuid" and tostring(details_id) == KEY)
assert(#details_params == 2 and details_params[1] == 5 and details_params[2] == "five")

-- The event queue holds 64, and a detected event 8 records
for i = 1, 64 do
    assert(echo:post("link_message", 0, i, "", KEY))
end
assert(echo:post("link_message", 0, 65, "", KEY) == false, "a 65th event was queued")
assert(echo:stats().dropped_events == 1)
settle()
assert(#take(echo) == 64)

local crowd = {}
for i = 1, 9 do
    table.insert(crowd, { Name = `toucher{i}` })
end
assert(echo:post("touch_start", crowd) == false, "a ninth detected record fit")
settle()
assert(take(echo)[1].text == "touches:8")

-- Running out of memory is its own kind of fault
local hog = sim:spawn(SCRIPTS .. "hog.lua", { name = "hog", memory_limit = 128 * 1024 })
settle()
assert(type(hog:used_memory()) == "number")
assert(hog:post("link_message", 0, 0, "", KEY))
settle()
assert((hog:fault()) == "out_of_memory", `hog's fault was {hog:fault()}`)
hog:remove()

-- sim:run_until_idle gives up when its time is up
local spinner = sim:spawn(SCRIPTS .. "busy.lua", { name = "spinner" })
local spinner_idle, spinner_events = sim:run_until_idle(0.05)
collect(spinner_events)
assert(spinner_idle == false, "a script that never stops went idle")
spinner:remove()

-- Files that are missing or don't compile are refused
assert(not pcall(sim.spawn, sim, SCRIPTS .. "missing.lua"), "a missing file spawned")
assert(not pcall(sim.spawn, sim, SCRIPTS .. "broken.lua"), "a script that doesn't compile spawned")

-- sim:step visits each script once and says whether any of them ran
local before_steps = sim:time()
local ran, step_events = sim:step()
collect(step_events)
assert(ran == false, "an idle sim ran something")
assert(echo:post("link_message", 0, 1, "", KEY))
ran, step_events = sim:step()
collect(step_events)
assert(ran == true, "a step with an event waiting ran nothing")
settle()
expect(echo, { `link:0:1::string:{KEY}` })
assert(sim:time() >= before_steps)

-- The manager can put a script to sleep from outside a define too
echo:sleep(0.2)
assert(echo.status == "sleeping")
assert(echo:post("link_message", 0, 2, "", KEY))
local asked = sim:time()
settle()
local late = expect(echo, { `link:0:2::string:{KEY}` })
assert(late[1].time - asked >= 0.15, "the manager's sleep was not served")

-- An LSL state change runs state_exit and state_entry, and drops what was
-- queued for the old state
local stateful = sim:spawn(SCRIPTS .. "stateful.lsl", { name = "stateful" })
settle()
expect(stateful, { "entry:default" })
for i = 1, 3 do
    assert(stateful:post("link_message", 0, i, "", KEY))
end
settle()
expect(stateful, { "default:1", "exit:default", "entry:other" })
assert(stateful:post("link_message", 0, 4, "", KEY))
settle()
expect(stateful, { "other:4" })

-- A posted state_entry runs twice, as it would in the sim: once for the
-- pending bit and once for the queued event
assert(stateful:post("state_entry"))
settle()
expect(stateful, { "entry:other", "entry:other" })

-- The sim only looks at the state_exit bit during a state change, so a
-- posted state_exit runs from the queue alone
local exiter = sim:spawn(SCRIPTS .. "stateful.lsl", { name = "exiter" })
settle()
expect(exiter, { "entry:default" })
assert(exiter:post("state_exit"))
settle()
expect(exiter, { "exit:default" })

print("harness manager tests passed")
