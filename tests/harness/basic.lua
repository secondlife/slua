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
-- All a removed script's handle is good for is saying so
assert(ticker.status == "dead" and ticker.name == "ticker")
assert(not pcall(ticker.post, ticker, "link_message", 0, 0, "", KEY), "an event was posted to a removed script")
assert(not pcall(ticker.stats, ticker), "a removed script still has stats")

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

-- What the harness does for ll.Sleep itself is only a default, an override
-- takes its place in the script spawned with it and in no other
run_for(0.6)
local sleeps = {}
local unsleeper = sim:spawn(SCRIPTS .. "sleeper.lua", {
    name = "unsleeper",
    overrides = {
        Sleep = function(script, seconds)
            table.insert(sleeps, seconds)
        end,
    },
})
settle()
local unslept = sim:time()
assert(unsleeper:post("link_message", 0, 3, "", KEY))
settle()
expect(unsleeper, { "got:3" })
assert(#sleeps == 1 and sleeps[1] == 0.5, "the Sleep override was not called")
assert(unsleeper.status == "idle", "the built-in Sleep ran as well")
assert(sim:time() - unslept < 0.4, "the script slept anyway")
unsleeper:remove()

assert(sleeper:post("link_message", 0, 4, "", KEY))
settle()
expect(sleeper, { "got:4" })
assert(#sleeps == 1, "one script's override reached another script of the same file")
run_for(0.6)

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

-- The manager's ll functions, typed by builtins.txt
local caller
local texts = {}
-- A script keeps the functions it was spawned with, so what an override does
-- can only change through something it reaches
local count_prims = function(script)
    return 3
end
local overrides = {
    GetOwner = function(script)
        return KEY
    end,
    GetNumberOfPrims = function(script)
        return count_prims(script)
    end,
    GetLinkName = function(script, link)
        return `link-{link}`
    end,
    GetObjectName = function(script)
        error("no name here")
    end,
    -- An override can put its caller to sleep
    SetText = function(script, text, color, alpha)
        assert(script == caller and typeof(color) == "vector" and alpha == 1)
        table.insert(texts, text)
        script:sleep(0.3)
    end,
}

assert(not pcall(sim.spawn, sim, SCRIPTS .. "echo.lua", { overrides = { NotAFunction = function() end } }), "an unknown function was overridden")
assert(not pcall(sim.spawn, sim, SCRIPTS .. "echo.lua", { overrides = { GetOwner = KEY } }), "an override that isn't a function was taken")
assert(not pcall(sim.spawn, sim, SCRIPTS .. "echo.lua", { overrides = { function() end } }), "an override with no name was taken")
assert(not pcall(sim.spawn, sim, SCRIPTS .. "echo.lua", { overrides = "GetOwner" }), "overrides that aren't a table were taken")

caller = sim:spawn(SCRIPTS .. "caller.lua", { name = "caller", overrides = overrides })
local caller_lsl = sim:spawn(SCRIPTS .. "caller.lsl", { name = "caller_lsl", overrides = overrides })

-- The scripts have a copy of the table, not the table
overrides.GetOwner = function(script)
    error("the table was changed after the spawn")
end
overrides.GetObjectDesc = function(script)
    return "added after the spawn"
end
overrides.GetLinkName = nil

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
assert(called[#once + 1].time - called[1].time >= 0.25, "the override's sleep was not served")
assert(#texts == 2 and texts[1] == "hi")
expect(caller_lsl, { `owner:{KEY}`, "prims:4", "link_name:link-2" })

-- An override runs with its caller's window open, where nothing may step the
-- scripts. It can spawn one and remove one.
local inside = {}
local doomed = sim:spawn(SCRIPTS .. "echo.lua", { name = "doomed" })
settle()
count_prims = function(script)
    inside.step = pcall(sim.step, sim)
    inside.late = sim:spawn(SCRIPTS .. "echo.lua", { name = "late" })
    doomed:remove()
    inside.doomed = doomed.status
    return 3
end
assert(caller:post("link_message", 0, 2, "", KEY))
settle()
assert(inside.step == false, "sim:step ran from inside an override")
assert(inside.doomed == "dead", `a script removed from an override was {inside.doomed}`)
assert(inside.late.status == "idle")
assert(inside.late:post("link_message", 0, 7, "", KEY))
settle()
expect(inside.late, { `link:0:7::string:{KEY}` })
inside.late:remove()
take(caller)

-- A script removed by its own override gets no further
local quitter = sim:spawn(SCRIPTS .. "caller.lua", {
    name = "quitter",
    overrides = {
        GetOwner = function(script)
            return KEY
        end,
        GetNumberOfPrims = function(script)
            script:remove()
            inside.quitter = script.status
            return 3
        end,
    },
})
settle()
local faults_before_quitting = #faults
assert(quitter:post("link_message", 0, 2, "", KEY))
settle()
assert(inside.quitter == "dead" and quitter.status == "dead")
-- What a removed script said has no script to its name
for _, output in take(nil) do
    assert(output.text ~= "prims:3", "a script carried on after removing itself")
end
assert(#faults == faults_before_quitting, "a script removing itself was a fault")

-- A reset asked for from inside an override waits for the script to be run
-- next, and takes with it what the script was sent in the meantime
count_prims = function(script)
    caller_lsl:reset()
    inside.sent = caller_lsl:post("link_message", 0, 2, "", KEY)
    return 3
end
assert(caller:post("link_message", 0, 2, "", KEY))
settle()
assert(inside.sent == true, "a script waiting to be reset could not be sent an event")
expect(caller_lsl, {})
assert(caller_lsl.status == "idle", `a script reset from an override ended up {caller_lsl.status}`)
take(caller)
count_prims = function(script)
    return 3
end

-- A reset script still has its overrides
caller_lsl:reset()
settle()
assert(caller_lsl:post("link_message", 0, 2, "", KEY))
settle()
expect(caller_lsl, { `owner:{KEY}`, "prims:4", "link_name:link-2" })

-- Every type crosses between a script and the manager
local details_id, details_params
local types = sim:spawn(SCRIPTS .. "types.lua", {
    name = "types",
    overrides = {
        GetObjectDetails = function(script, id, params)
            details_id, details_params = id, params
            return { 7, 1.5, "text", uuid(KEY), vector.create(1, 2, 3), quaternion(0, 0, 0, 1) }
        end,
    },
})
settle()
assert(types:post("link_message", 0, 5, "five", KEY))
settle()
expect(types, { "number:number:string:uuid:vector:quaternion" })
assert(typeof(details_id) == "uuid" and tostring(details_id) == KEY)
assert(#details_params == 2 and details_params[1] == 5 and details_params[2] == "five")

-- An LSL list's integers are still integers in the manager, which has
-- tointeger() to make more of them and tonumber() to read them
local list_types
local list_typing = {
    GetObjectDetails = function(script, id, params)
        list_types = `{typeof(params[1])}:{typeof(params[2])}`
        return { params[1], params[2], tointeger(3), 3 }
    end,
}
assert(tonumber(tointeger(3)) == 3 and tostring(tointeger(-3)) == "-3")
assert(tointeger(tointeger(3)) == tointeger(3), "tointeger changed an integer")
assert(not pcall(tointeger, 1.5), "a fraction became an integer")
assert(not pcall(tointeger, 2 ^ 31), "an integer wider than 32 bits was made")
local list_typer = sim:spawn(SCRIPTS .. "listtypes.lsl", { name = "list_typer", overrides = list_typing })
settle()
assert(list_typer:post("link_message", 0, 1, "", KEY))
settle()
assert(list_types == "integer:number", `the manager got {list_types}`)
expect(list_typer, { `types:{TYPE_INTEGER}:{TYPE_FLOAT}:{TYPE_INTEGER}:{TYPE_FLOAT}` })
list_typer:remove()

-- An SLua script has no integers to give or to be given
local untyped = sim:spawn(SCRIPTS .. "types.lua", { name = "untyped", overrides = list_typing })
settle()
assert(untyped:post("link_message", 0, 5, "five", KEY))
settle()
assert(list_types == "number:string", `the manager got {list_types}`)
expect(untyped, { "number:string:number:number" })

-- An override is the one script's, not that of others made from the file
local bare = sim:spawn(SCRIPTS .. "types.lua", { name = "bare" })
settle()
assert(bare:post("link_message", 0, 5, "five", KEY))
assert(untyped:post("link_message", 0, 5, "five", KEY))
local faults_before = #faults
settle()
expect(untyped, { "number:string:number:number" })
assert(#faults == faults_before + 1 and faults[#faults].script == bare)
assert(string.find(faults[#faults].text, "not implemented", 1, true), faults[#faults].text)
table.remove(faults)
bare:remove()
untyped:remove()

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

-- The manager can put a script to sleep from outside an override too
echo:sleep(0.2)
assert(echo.status == "sleeping")
assert(echo:post("link_message", 0, 2, "", KEY))
local asked = sim:time()
settle()
local late = expect(echo, { `link:0:2::string:{KEY}` })
assert(late[1].time - asked >= 0.15, "the manager's sleep was not served")

-- A stopped script keeps what it had queued but is sent nothing more, and
-- doesn't run until it is started again
assert(echo:post("link_message", 0, 3, "", KEY))
echo:set_running(false)
assert(echo.status == "stopped")
assert(echo:post("link_message", 0, 4, "", KEY) == false, "a stopped script was sent an event")
settle()
expect(echo, {})
echo:set_running(true)
settle()
expect(echo, { `link:0:3::string:{KEY}` })
assert(not pcall(echo.set_running, echo, 1), "set_running took something other than a boolean")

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

-- Detected events sent before an SLua script's main function has run wait
-- for it, as other events do
local early = sim:spawn(SCRIPTS .. "echo.lua", { name = "early" })
assert(early:post("touch_start", { { Name = "Eve", Key = KEY } }))
settle()
expect(early, { "touches:1", "touch:Eve:0:uuid" })
early:remove()

-- A script that resets itself from an override is reset, even if the call
-- goes on to fail
local resetter = sim:spawn(SCRIPTS .. "caller.lua", {
    name = "resetter",
    overrides = {
        GetOwner = function(script)
            script:reset()
            error("reset on the way out")
        end,
    },
})
settle()
local faults_before_reset = #faults
assert(resetter:post("link_message", 0, 2, "", KEY))
settle()
assert(#faults == faults_before_reset, "a script that reset itself was left faulted")
assert(resetter.status == "idle", `a script that reset itself ended up {resetter.status}`)
expect(resetter, {})
resetter:remove()

-- A key that isn't a uuid reaches an override as NULL_KEY, which is what the
-- sim's functions make of one
local bad_id
local badkey = sim:spawn(SCRIPTS .. "listtypes.lsl", {
    name = "badkey",
    overrides = {
        GetObjectDetails = function(script, id, params)
            bad_id = `{typeof(id)}:{id}`
            return {}
        end,
    },
})
settle()
assert(badkey:post("link_message", 0, 1, "", "not-a-key"))
settle()
assert(bad_id == "uuid:00000000-0000-0000-0000-000000000000", `the manager got {bad_id}`)
badkey:remove()

-- The keys the sim supplies are always uuids, so nothing else is taken for one
assert(not pcall(echo.post, echo, "touch_start", { { Key = "not-a-key" } }), "a detected key that isn't a uuid was taken")
assert(not pcall(echo.post, echo, "money", "not-a-key", 5), "an event key that isn't a uuid was taken")
-- A string that reads as a uuid is one, in any case
local upper = sim:spawn(SCRIPTS .. "echo.lua", { name = "upper" })
settle()
assert(upper:post("touch_start", { { Name = "Bob", Key = string.upper(KEY) } }))
settle()
expect(upper, { "touches:1", "touch:Bob:0:uuid" })
upper:remove()

-- SetMemoryLimit is llcompat's alone in SLua, and a reset undoes it
local memlimit = sim:spawn(SCRIPTS .. "memlimit.lua", { name = "memlimit" })
settle()
local limits = { "ll:true", "default:131072", "shrink:1:100000:true", "low:0", "high:0", "limit:100000" }
assert(memlimit:post("link_message", 0, 0, "", KEY))
settle()
expect(memlimit, limits)
memlimit:reset()
settle()
assert(memlimit:post("link_message", 0, 0, "", KEY))
settle()
expect(memlimit, limits)
memlimit:remove()

local chatty = sim:spawn(SCRIPTS .. "chatty.lua", { name = "chatty" })
settle()
local function chat(num)
    assert(chatty:post("link_message", 0, num, "", KEY))
    settle()
    return take(chatty)
end

-- A NaN sleep is no sleep at all, and leaves the next one working
assert(chatty:post("link_message", 0, 1, "", KEY))
assert(chatty:post("link_message", 0, 1, "", KEY))
settle()
local napped = expect(chatty, { "nan", "nan" })
assert(napped[2].time - napped[1].time >= 0.15, "a NaN sleep broke the sleep after it")

-- print() joins as the sim's does: no tab after nothing, each argument cut at its NUL
assert(chatty:post("link_message", 0, 2, "", KEY))
settle()
expect(chatty, { "a", "a\tc" })

-- Output is cut to 1024 bytes, never inside a character
local said = chat(3)
assert(#said == 2)
assert(said[1].text == string.rep("x", 1023), `a split character left {#said[1].text} bytes`)
assert(said[2].text == string.rep("x", 1024), `a long line left {#said[2].text} bytes`)
chatty:remove()

print("harness manager tests passed")
