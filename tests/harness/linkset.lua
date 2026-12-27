-- Delivers ll.MessageLinked between the scripts of a linkset, and lets them
-- stop, start and reset the others in their prim by name (ll.SetScriptState,
-- ll.GetScriptState, ll.ResetOtherScript), for manager scripts:
--   local Linkset = require("./linkset")
--   local object = Linkset.new()
--   local root = object:add(sim:spawn("root.lua", { overrides = Linkset.overrides }), 1)
--   local child = object:add(sim:spawn("child.lua", { overrides = Linkset.overrides }), 2)
-- A script spawned without Linkset.overrides, or with a MessageLinked of its
-- own, can be added and will be sent messages, but can't send any. A stopped
-- script is sent nothing, and one removed from the sim drops out of its
-- linkset by itself.

local Linkset = {}
Linkset.__index = Linkset

-- Script handle -> { linkset = Linkset, link = number }
local memberships = {}

function Linkset.new()
    local self = setmetatable({}, Linkset)
    -- In the order they were added, which is the order messages are delivered in
    self.scripts = {}
    -- Optional function(sender, link, num, str, id), called with each
    -- message before it is delivered
    self.on_message = nil
    return self
end

-- Puts `script` in the prim with link number `link`, the root prim if not
-- given. Returns the script.
function Linkset:add(script, link)
    assert(memberships[script] == nil, `{script.name} is already in a linkset`)
    memberships[script] = { linkset = self, link = link or LINK_ROOT }
    table.insert(self.scripts, script)
    return script
end

function Linkset:remove(script)
    local membership = memberships[script]
    assert(membership ~= nil and membership.linkset == self, `{script.name} is not in this linkset`)
    memberships[script] = nil
    table.remove(self.scripts, table.find(self.scripts, script))
end

-- The link number `script` was added with
function Linkset:link_of(script)
    local membership = memberships[script]
    assert(membership ~= nil and membership.linkset == self, `{script.name} is not in this linkset`)
    return membership.link
end

local function is_target(target, link, sender_link)
    if target == LINK_SET then
        return true
    elseif target == LINK_ALL_OTHERS then
        return link ~= sender_link
    elseif target == LINK_ALL_CHILDREN then
        return link > LINK_ROOT
    elseif target == LINK_THIS then
        return link == sender_link
    end
    return link == target
end

local function message_linked(sender, target, num, str, id)
    local membership = memberships[sender]
    if membership == nil then
        error(`{sender.name} is not in a linkset`)
    end

    local linkset = membership.linkset
    if linkset.on_message then
        linkset.on_message(sender, target, num, str, id)
    end

    -- Scripts removed from the sim without being taken out of the linkset
    local dead = {}
    for _, script in linkset.scripts do
        if script.status == "dead" then
            table.insert(dead, script)
        elseif is_target(target, memberships[script].link, membership.link) then
            -- False for a script with no handler, a full queue or a fault,
            -- none of which the sender gets to hear about
            script:post("link_message", membership.link, num, str, id)
        end
    end
    for _, script in dead do
        linkset:remove(script)
    end
end

-- The live script called `name` in the caller's prim, which is as far as a
-- script's reach over other scripts goes
local function sibling(caller, name)
    local membership = memberships[caller]
    if membership == nil then
        error(`{caller.name} is not in a linkset`)
    end
    for _, script in membership.linkset.scripts do
        if script.name == name and script.status ~= "dead" and memberships[script].link == membership.link then
            return script
        end
    end
    error(`{caller.name} has no script called {name} in its prim`)
end

local function set_script_state(caller, name, running)
    -- An integer from LSL, a boolean from SLua
    sibling(caller, name):set_running(running ~= 0 and running ~= false)
end

local function get_script_state(caller, name)
    return if sibling(caller, name).status == "stopped" then 0 else 1
end

-- The reset happens when the script is next run, not before this returns. As
-- in the sim, a stopped script is left alone.
local function reset_other_script(caller, name)
    local script = sibling(caller, name)
    if script.status ~= "stopped" then
        script:reset()
    end
end

-- What a script has to be spawned with to send link messages and to stop,
-- start and reset the other scripts in its prim. To give it other overrides
-- as well, copy these into a table with them.
Linkset.overrides = {
    MessageLinked = message_linked,
    SetScriptState = set_script_state,
    GetScriptState = get_script_state,
    ResetOtherScript = reset_other_script,
}

return Linkset
