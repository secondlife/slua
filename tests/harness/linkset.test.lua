-- Manager-mode test of require() and the linkset module. Run from the
-- repository root:
--   slua-harness --manager=tests/harness/linkset.test.lua
-- Exits non-zero on the first failed assertion.

local Linkset = require("./linkset")
assert(require("./linkset") == Linkset, "a second require did not return the cached module")

local SCRIPTS = "tests/harness/scripts/"
local KEY = "8d4a1e26-3f2b-4c7d-9a15-6e0b3c8f2d41"

local outputs = {}
local faults = {}

local function settle()
    local idle, events = sim:run_until_idle(5)
    for _, event in events do
        if event.type == "output" then
            table.insert(outputs, event)
        elseif event.type == "fault" then
            table.insert(faults, event)
        end
    end
    assert(idle, "scripts did not go idle")
end

-- Removes and returns what `script` has said so far, joined up
local function take(script)
    local texts = {}
    local kept = {}
    for _, output in outputs do
        if output.script == script then
            table.insert(texts, output.text)
        else
            table.insert(kept, output)
        end
    end
    table.clear(outputs)
    table.move(kept, 1, #kept, 1, outputs)
    return table.concat(texts, " | ")
end

-- Only the manager gets require()
local norequire = sim:spawn(SCRIPTS .. "norequire.lua", { name = "norequire" })
settle()
assert(take(norequire) == "require:nil", "a sandboxed script has require()")
norequire:remove()

-- The sender shares the second prim with one script of each flavor
local object = Linkset.new()
local root = object:add(sim:spawn(SCRIPTS .. "echo.lua", { name = "root" }))
-- Only the script that sends needs the module's ll.MessageLinked
local linker = object:add(sim:spawn(SCRIPTS .. "linker.lua", { name = "linker", overrides = Linkset.overrides }), 2)
local near = object:add(sim:spawn(SCRIPTS .. "echo.lua", { name = "near" }), 2)
local keyed = object:add(sim:spawn(SCRIPTS .. "keyed.lsl", { name = "keyed" }), 2)
local far = object:add(sim:spawn(SCRIPTS .. "echo.lua", { name = "far" }), 3)
assert(object:link_of(root) == LINK_ROOT and object:link_of(far) == 3)
assert(not pcall(object.add, object, far, 4), "a script was added twice")
settle()

local members = { root, linker, near, keyed, far }

local seen = {}
object.on_message = function(sender, target, num, str, id)
    assert(sender == linker and str == "hello")
    table.insert(seen, `{num}:{typeof(id)}:{id}`)
end

-- What each flavor makes of the two messages a linker sends from link 2:
-- the id is a string to SLua and a key to LSL, whatever it looks like
local HEARD = {
    [root] = `link:2:7:hello:string:not-a-key | link:2:8:hello:string:{KEY}`,
    [linker] = "self:7 | self:8",
    [near] = `link:2:7:hello:string:not-a-key | link:2:8:hello:string:{KEY}`,
    [keyed] = `keyed:2:1:not-a-key | keyed:2:1:{KEY}`,
    [far] = `link:2:7:hello:string:not-a-key | link:2:8:hello:string:{KEY}`,
}

-- Has the linker message `target` and checks that exactly `listeners` heard it
local function check(target, listeners)
    assert(linker:post("on_rez", target))
    settle()
    for _, script in members do
        local want = if table.find(listeners, script) then HEARD[script] else ""
        local got = take(script)
        assert(got == want, `target {target}, {script.name}: expected [{want}], got [{got}]`)
    end
end

check(LINK_SET, { root, linker, near, keyed, far })
check(LINK_ALL_OTHERS, { root, far })
check(LINK_ALL_CHILDREN, { linker, near, keyed, far })
check(LINK_THIS, { linker, near, keyed })
check(LINK_ROOT, { root })
check(3, { far })
check(9, {})

-- The manager never sees the id as a uuid either
assert(#seen == 14, `expected 14 messages, saw {#seen}`)
assert(seen[1] == "7:string:not-a-key", `the manager got [{seen[1]}]`)
assert(seen[2] == `8:string:{KEY}`, `the manager got [{seen[2]}]`)

-- A removed script hears nothing more
object:remove(near)
check(LINK_THIS, { linker, keyed })
assert(not pcall(object.link_of, object, near), "a removed script still has a link number")

-- A script removed from the sim leaves the linkset at the next message,
-- without the sender hearing of it
far:remove()
check(LINK_SET, { root, linker, keyed })
assert(#faults == 0, "messaging a linkset with a removed script in it faulted the sender")
assert(not pcall(object.link_of, object, far), "a script removed from the sim is still in the linkset")

-- A script can stop, start and reset the others in its prim by name
local rig = Linkset.new()
local boss = rig:add(sim:spawn(SCRIPTS .. "boss.lsl", { name = "boss", overrides = Linkset.overrides }), 2)
local worker = rig:add(sim:spawn(SCRIPTS .. "stateful.lsl", { name = "worker" }), 2)
local elsewhere = rig:add(sim:spawn(SCRIPTS .. "echo.lua", { name = "elsewhere" }), 3)
settle()
assert(take(worker) == "entry:default")
assert(take(boss) == "boss:entry")

local function order(num, name)
    assert(boss:post("link_message", 0, num, name, KEY))
    settle()
end

order(20, "worker")
assert(worker.status == "stopped", `a stopped script is {worker.status}`)
order(23, "worker")
assert(take(boss) == "state:0")
assert(worker:post("link_message", 2, 5, "", KEY) == false, "a stopped script was sent an event")

order(21, "worker")
order(23, "worker")
assert(take(boss) == "state:1")
assert(worker:post("link_message", 2, 1, "", KEY))
settle()
assert(take(worker) == "default:1 | exit:default | entry:other")

-- A reset puts it back in its default state
order(22, "worker")
assert(take(worker) == "entry:default", "the other script was not reset")
assert(worker.status == "idle")

-- A stopped script isn't reset, then or once it is started again
order(20, "worker")
order(22, "worker")
order(21, "worker")
assert(take(worker) == "", "a stopped script was reset")

-- A script can stop itself, and then only the manager can start it again
order(20, "boss")
assert(boss.status == "stopped")
boss:set_running(true)

-- It can reset itself as well
order(22, "boss")
assert(take(boss) == "boss:entry", "a script did not reset itself")

-- An LSL sender's id is a string to the manager as well, uuid or not
local lsl_seen
rig.on_message = function(sender, target, num, str, id)
    lsl_seen = `{typeof(id)}:{id}`
end
order(24, "hello")
assert(lsl_seen == "string:not-a-key", `the manager got [{lsl_seen}]`)
assert(take(elsewhere) == "link:2:7:hello:string:not-a-key")
take(worker)
rig.on_message = nil

-- An SLua script's booleans reach an override as booleans
Linkset.overrides.SetScriptState(boss, "worker", false)
assert(worker.status == "stopped", "false did not stop a script")
Linkset.overrides.SetScriptState(boss, "worker", true)
assert(worker.status ~= "stopped", "true did not start a script")

-- A script's reach ends at its own prim
order(20, "elsewhere")
assert(elsewhere.status == "idle", "a script in another prim was stopped")
assert(#faults == 1 and faults[1].script == boss, "stopping a script in another prim did not fault")
assert(string.find(faults[1].text, "no script called elsewhere", 1, true), `unexpected fault: {faults[1].text}`)
table.clear(faults)

-- A script in no linkset can't message anything
local stray = sim:spawn(SCRIPTS .. "linker.lua", { name = "stray", overrides = Linkset.overrides })
settle()
assert(stray:post("on_rez", LINK_SET))
settle()
assert(#faults == 1 and faults[1].script == stray, "a script outside any linkset sent a link message")
assert(string.find(faults[1].text, "stray is not in a linkset", 1, true), `unexpected fault: {faults[1].text}`)

print("harness linkset tests passed")
