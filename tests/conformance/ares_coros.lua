local perms = {[coroutine.yield]="yield", [coroutine.wrap]="wrap", [coroutine.resume]="resume", [assert]="assert", [table.create]="table.create", [unpack]="unpack", [error]="error", [coroutine.create]="create", [coroutine.close]="close", [coroutine.finally]="finally"}
local uperms = {yield=coroutine.yield, wrap=coroutine.wrap, resume=coroutine.resume, assert=assert, ["table.create"]=table.create, unpack=unpack, error=error, create=coroutine.create, close=coroutine.close, finally=coroutine.finally}


-- so we can run these tests with eris too
if eris ~= nil then
    ares = eris
    -- don't serialize globals
    perms[_ENV] = "_ENV"
    uperms["_ENV"] = _ENV
end

ares.settings("path", true)

local j = "k"
function setter()
    j = "z"
    return 1
end

function yielder()
    coroutine.yield(j .. "1")
    coroutine.yield(j .. "2")
    coroutine.yield(j .. "3")
end

function assert_yields(co, val)
    local valid, ret = coroutine.resume(co)
    assert(valid)
    assert(ret == val)
end

local persisted = ares.persist(perms, {coroutine.create(yielder), coroutine.create(setter)})
local new_yielder, new_setter = table.unpack(ares.unpersist(uperms, persisted))

assert(coroutine.status(new_yielder) == 'suspended')

j = "x"

-- should still be the same even though we mutated "j"
assert_yields(new_yielder, "k1")
assert(coroutine.status(new_yielder) == 'suspended')

assert_yields(new_setter, 1)

local persisted_mid_execution = ares.persist(perms, new_yielder)
local unpersisted_mid_execution = ares.unpersist(uperms, persisted_mid_execution)

assert_yields(new_yielder, "z2")
-- should not have changed, this is the original!
assert(j == "x")
assert_yields(new_yielder, "z3")
-- coroutine exhausted
assert_yields(new_yielder, nil)

assert(coroutine.status(new_yielder) == 'dead')
assert(coroutine.status(new_setter) == 'dead')

-- dead coroutines should stay dead
local unpersisted_dead = ares.unpersist(uperms, ares.persist(perms, new_yielder))
assert(coroutine.status(unpersisted_dead) == 'dead')
assert(coroutine.resume(unpersisted_dead) == false)

-- a coroutine that died to an error keeps a status other than ok or suspended
local errored = coroutine.create(function() error("boom") end)
assert(coroutine.resume(errored) == false)
assert(coroutine.status(errored) == 'dead')

local unpersisted_errored = ares.unpersist(uperms, ares.persist(perms, errored))
assert(coroutine.status(unpersisted_errored) == 'dead')
assert(coroutine.resume(unpersisted_errored) == false)

-- this coroutine should be able to pick up where it left off
assert(coroutine.status(unpersisted_mid_execution) == 'suspended')
assert_yields(unpersisted_mid_execution, "z2")

-- Currently problematic because of the fact that these closures are ONLY dynamically created.
-- It's difficult to get a reference to an existing one without wrapping a function!
local persisted_wrapped = ares.persist(perms, coroutine.wrap(yielder))
local unpersisted_wrapped = ares.unpersist(uperms, persisted_wrapped)
assert(unpersisted_wrapped() == "x1")
assert(unpersisted_wrapped() == "x2")


local function openupval_test()
    -- two closures that close over a mutable local to force
    -- use of an open upvalue
    local baz = {bar="quux"}
    local function foo()
        coroutine.yield(baz.bar)
        baz = {bar="foo"}
        coroutine.yield(baz.bar)
    end

    local function quux()
        coroutine.yield(baz.bar)
        baz = {bar="bazzer"}
        coroutine.yield(baz.bar)
    end
    foo()
    quux()
end

local co_open = coroutine.create(openupval_test)
local i
local expected = {"quux", "foo", "foo", "bazzer"}
for i=1,4 do
    -- round-trip the coroutine
    co_open = ares.unpersist(uperms, ares.persist(perms, co_open))
    -- make sure we yielded what we expected
    assert(select(2, coroutine.resume(co_open)) == expected[i])
end

-- just exhausted the coroutine
assert(select(2, coroutine.resume(co_open)) == nil)
-- nothing left to yield, the coroutine is exhausted
assert(coroutine.resume(co_open) == false)

function coro_with_upval_captures()
    local one = {}
    local two = {}
    local function foz()
        local function bar()
            local three = {}
            one.two = two
            two.three = three
            three.one = one
            three.two = two
            local function foo()
                coroutine.yield()
                return {one, two, three}
            end
            local function quux()
                return {one, two, three}
            end

            return foo(), quux()
        end
        return bar()
    end
    return foz
end

local success, tabs, rtabs

co_open = coroutine.create(coro_with_upval_captures())
coroutine.resume(co_open)

success, tabs, rtabs = coroutine.resume(ares.unpersist(uperms, ares.persist(perms, co_open)))
assert(tabs[1] == rtabs[1])
assert(tabs[2] == rtabs[2])
assert(tabs[3] == rtabs[3])
assert(tabs[3].one == rtabs[3].one)
assert(tabs[2].three == rtabs[2].three)

-- open upvalue patching: closure on the stack (not executing) at yield time
-- Regression test: p_thread's open upvalue section must use the same reftable key
-- as p_closure so u_thread can patch closure upvalue references to be open.
-- Without the fix, the inner closure's upvalues remain closed after unpersist,
-- so writes from the closure go to a copy instead of the outer function's local.
do
    local co = coroutine.create(function()
        local captured = nil
        local function writer()
            captured = "written"
        end
        -- Push writer onto the stack and yield before calling it.
        -- This means writer (with its open upvalue for `captured`) is a raw
        -- value on the coroutine's stack at persist time.
        local f = writer
        coroutine.yield()
        -- After round-trip, call writer. Its upvalue must be open (pointing to
        -- our stack slot for `captured`), not closed (pointing to a copy).
        f()
        return captured
    end)

    coroutine.resume(co)
    co = ares.unpersist(uperms, ares.persist(perms, co))
    local ok, result = coroutine.resume(co)
    assert(ok)
    assert(result == "written", "expected 'written', got " .. tostring(result))
end

-- same test but with two closures sharing the open upvalue
do
    local co = coroutine.create(function()
        local shared = 0
        local function inc() shared = shared + 1 end
        local function get() return shared end
        local fi, fg = inc, get
        coroutine.yield()
        fi()
        fi()
        return fg()
    end)

    coroutine.resume(co)
    co = ares.unpersist(uperms, ares.persist(perms, co))
    local ok, result = coroutine.resume(co)
    assert(ok)
    assert(result == 2, "expected 2, got " .. tostring(result))
end

-- a coroutine whose stack capacity grew large but is now nearly empty must round-trip.
do
    -- a GC pass would shrink the big-empty stack and mask the bug.
    collectgarbage("stop")
    local co = coroutine.create(function()
        -- Make a table and chew up tons of slot spaces, then leave them bare
        local tab = table.create(5000, true)
        tab = { unpack(tab, 2, 5000) }
        local n = #tab
        -- So that tab can't be optimized away if `#tab` can be constant-folded
        print(tab)
        -- Nil it out so that it won't be serialized and make the blob larger
        tab = nil
        coroutine.yield()
        return n
    end)
    coroutine.resume(co)

    co = ares.unpersist(uperms, ares.persist(perms, co))
    local ok, result = coroutine.resume(co)
    assert(ok)
    assert(result == 4999, `expected 4999, got {result}`)
    -- We can have GC now :)
    collectgarbage("restart")
end

-- pending coroutine.finally() callbacks travel with their coroutine
do
    local function make(body)
        local log = {}
        local co = coroutine.create(body)
        coroutine.finally(co, function(status, a, b)
            log[#log + 1] = `first:{status}:{a}:{b}`
        end)
        coroutine.finally(co, function(status, a, b)
            log[#log + 1] = `second:{status}:{a}:{b}`
        end)
        coroutine.resume(co)
        return unpack(ares.unpersist(uperms, ares.persist(perms, {co, log})))
    end

    local function assert_log(log, first, second)
        assert(#log == 2, `expected 2 finalizer runs, got {#log}`)
        assert(log[1] == first, `expected {first}, got {log[1]}`)
        assert(log[2] == second, `expected {second}, got {log[2]}`)
    end

    local co, log = make(function()
        coroutine.yield()
        return 1, 2
    end)
    local ok, a, b = coroutine.resume(co)
    assert(ok and a == 1 and b == 2)
    assert_log(log, "second:finished:1:2", "first:finished:1:2")

    co, log = make(function()
        coroutine.yield()
        error("boom", 0)
    end)
    local ok, err = coroutine.resume(co)
    assert(not ok and err == "boom")
    assert_log(log, "second:error:boom:nil", "first:error:boom:nil")

    co, log = make(function()
        coroutine.yield()
    end)
    assert(coroutine.close(co))
    assert_log(log, "second:cancelled:nil:nil", "first:cancelled:nil:nil")
end

-- a finalizer that yields suspends whoever resumed or closed its coroutine,
-- with the rest of the finalizers still owed
do
    local function make(finish)
        local log = {}
        local outer = coroutine.create(function()
            local inner = coroutine.create(function()
                coroutine.yield()
                return 1, 2
            end)
            coroutine.finally(inner, function(status, a, b)
                log[#log + 1] = `last:{status}:{a}:{b}`
            end)
            coroutine.finally(inner, function(status, a, b)
                coroutine.yield("in finalizer")
                log[#log + 1] = `yielded:{status}:{a}:{b}`
            end)
            coroutine.resume(inner)
            return finish(inner)
        end)
        local ok, where = coroutine.resume(outer)
        assert(ok and where == "in finalizer")
        return unpack(ares.unpersist(uperms, ares.persist(perms, {outer, log})))
    end

    local outer, log = make(function(inner)
        return coroutine.resume(inner)
    end)
    local ok, inner_ok, a, b = coroutine.resume(outer)
    assert(ok and inner_ok and a == 1 and b == 2)
    assert(#log == 2 and log[1] == "yielded:finished:1:2" and log[2] == "last:finished:1:2")

    outer, log = make(function(inner)
        return coroutine.close(inner)
    end)
    local ok, closed = coroutine.resume(outer)
    assert(ok and closed)
    assert(#log == 2 and log[1] == "yielded:cancelled:nil:nil" and log[2] == "last:cancelled:nil:nil")
end

-- A coroutine suspended deep in recursion stays resumable after a round trip
do
    local function recurse(depth)
        if depth == 0 then
            coroutine.yield()
            return 0
        end
        return 1 + recurse(depth - 1)
    end
    local co = coroutine.create(recurse)
    assert(coroutine.resume(co, 4000))
    local new_co = ares.unpersist(uperms, ares.persist(perms, co))
    local ok, depth = coroutine.resume(new_co)
    assert(ok and depth == 4000)
end

-- A coroutine.wrap() function keeps its name across a round trip
do
    local wrapped = coroutine.wrap(function() end)
    local new_wrapped = ares.unpersist(uperms, ares.persist(perms, wrapped))
    assert(debug.info(new_wrapped, "n") == debug.info(wrapped, "n"))
end

print('OK')
return 'OK'
