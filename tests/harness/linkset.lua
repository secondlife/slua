-- Delivers ll.MessageLinked between the scripts of a linkset, for manager
-- scripts:
--   local Linkset = require("./linkset")
--   local object = Linkset.new()
--   local root = object:add(sim:spawn("root.lua"), 1)
--   local child = object:add(sim:spawn("child.lua"), 2)
-- Requiring this takes over sim:define("MessageLinked").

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

sim:define("MessageLinked", function(sender, target, num, str, id)
    local membership = memberships[sender]
    if membership == nil then
        error(`{sender.name} is not in a linkset`)
    end

    local linkset = membership.linkset
    if linkset.on_message then
        linkset.on_message(sender, target, num, str, id)
    end

    for _, script in linkset.scripts do
        if is_target(target, memberships[script].link, membership.link) then
            -- False for a script with no handler, a full queue or a fault,
            -- none of which the sender gets to hear about
            script:post("link_message", membership.link, num, str, id)
        end
    end
end)

return Linkset
