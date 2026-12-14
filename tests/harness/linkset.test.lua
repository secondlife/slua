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
local linker = object:add(sim:spawn(SCRIPTS .. "linker.lua", { name = "linker" }), 2)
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

-- A script in no linkset can't message anything
local stray = sim:spawn(SCRIPTS .. "linker.lua", { name = "stray" })
settle()
assert(stray:post("on_rez", LINK_SET))
settle()
assert(#faults == 1 and faults[1].script == stray, "a script outside any linkset sent a link message")
assert(string.find(faults[1].text, "stray is not in a linkset", 1, true), `unexpected fault: {faults[1].text}`)

print("harness linkset tests passed")
