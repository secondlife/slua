-- ServerLua: yieldability tests for pattern matching and table.sort
-- All pattern matching functions and table.sort are DEFINE_YIELDABLE and can be used in coroutines.

-- yield between find/match calls
do
  local co = coroutine.create(function()
    local i, j = string.find("hello world", "(%w+)")
    coroutine.yield(i, j)
    local m = string.match("hello world", "(%w+)", 7)
    coroutine.yield(m)
    return "done"
  end)
  local ok, i, j = coroutine.resume(co)
  assert(ok and i == 1 and j == 5)
  local ok2, m = coroutine.resume(co)
  assert(ok2 and m == "world")
  local ok3, r = coroutine.resume(co)
  assert(ok3 and r == "done")
end

-- a gmatch iterator that errors can be called again, and hits the same error
do
  local it = string.gmatch("hello world", "(%a)%2")
  for _ = 1, 2 do
    local ok, msg = pcall(it)
    assert(not ok and string.find(msg, "invalid capture index"))
  end
end

-- an error raised mid-match doesn't cost the iterator its place either
do
  local it = string.gmatch("one two", "%a+")
  assert(it() == "one")
  error_on_check(1)
  local ok, msg = pcall(it)
  assert(not ok and string.find(msg, "simulated time limit"))
  assert(it() == "two")
  assert(it() == nil)
end

-- yield from inside gmatch for-in loop
do
  local co = coroutine.create(function()
    local results = {}
    for w in string.gmatch("one two three", "%w+") do
      table.insert(results, w)
      coroutine.yield(w)
    end
    return table.concat(results, ",")
  end)
  local ok1, v1 = coroutine.resume(co)
  assert(ok1 and v1 == "one")
  local ok2, v2 = coroutine.resume(co)
  assert(ok2 and v2 == "two")
  local ok3, v3 = coroutine.resume(co)
  assert(ok3 and v3 == "three")
  local ok4, final = coroutine.resume(co)
  assert(ok4 and final == "one,two,three")
end

-- complex patterns in coroutines: frontiers, balanced match, multi-capture gmatch
do
  local co = coroutine.create(function()
    local r1 = string.gsub("aaa aa a aaa a", "%f[%w]a", "x")
    coroutine.yield(r1)
    local r2 = string.match("((hello)(world))", "%b()")
    coroutine.yield(r2)
    local t = {}
    for k, v in string.gmatch("from=world, to=Lua", "(%w+)=(%w+)") do
      table.insert(t, k .. ":" .. v)
      coroutine.yield(k)
    end
    return table.concat(t, ",")
  end)
  local ok1, v1 = coroutine.resume(co)
  assert(ok1 and v1 == "xaa xa x xaa x")
  local ok2, v2 = coroutine.resume(co)
  assert(ok2 and v2 == "((hello)(world))")
  local ok3, v3 = coroutine.resume(co)
  assert(ok3 and v3 == "from")
  local ok4, v4 = coroutine.resume(co)
  assert(ok4 and v4 == "to")
  local ok5, final = coroutine.resume(co)
  assert(ok5 and final == "from:world,to:Lua")
end

-- yield from gsub replacement callback
do
  local co = coroutine.create(function()
    local s = string.gsub("a b c", "%w+", function(w)
      coroutine.yield("saw:" .. w)
      return string.upper(w)
    end)
    return s
  end)
  local ok1, v1 = coroutine.resume(co)
  assert(ok1 and v1 == "saw:a")
  local ok2, v2 = coroutine.resume(co)
  assert(ok2 and v2 == "saw:b")
  local ok3, v3 = coroutine.resume(co)
  assert(ok3 and v3 == "saw:c")
  local ok4, result = coroutine.resume(co)
  assert(ok4 and result == "A B C")
end

-- values passed to resume reach a coroutine.yield inside a gsub callback
do
  local co = coroutine.create(function()
    return string.gsub("a b", "%w", function(w)
      return coroutine.yield(w)
    end)
  end)
  local ok1, v1 = coroutine.resume(co)
  assert(ok1 and v1 == "a")
  local ok2, v2 = coroutine.resume(co, "X")
  assert(ok2 and v2 == "b")
  local ok3, result = coroutine.resume(co, "Y")
  assert(ok3 and result == "X Y")
end

-- Ares round-trip: serialize gsub coroutine with empty then partial buffer
do
  local co = coroutine.wrap(function()
    return string.gsub("aa bb cc dd", "%w+", function(w)
      coroutine.yield(w)
      return string.upper(w)
    end)
  end)

  -- First yield: buffer is empty (callback hasn't returned yet)
  assert(co() == "aa")
  co = ares.unpersist(ares.persist(co))
  collectgarbage()

  -- Second yield: buffer now has "AA " after first replacement
  assert(co() == "bb")
  co = ares.unpersist(ares.persist(co))
  collectgarbage()

  -- Resume from restored coroutine
  assert(co() == "cc")
  assert(co() == "dd")
  local result, n = co()
  assert(result == "AA BB CC DD" and n == 4)
end

-- unfinished captures: find/match should error
assert(not pcall(string.find, "hello", "("))
assert(not pcall(string.match, "hello", "("))

-- unfinished captures in gsub: string replacement without %N should succeed
assert(string.gsub("hello", "(", "") == "hello")
assert(string.gsub("*10|1", "(", "") == "*10|1")
-- %0 uses match pointers directly (not captures), so it also succeeds
assert(string.gsub("hello", "(", "%0") == "hello")

-- unfinished captures in gsub should error when actually accessed
assert(not pcall(string.gsub, "hello", "(", "%1"))
assert(not pcall(string.gsub, "hello", "(", function(c) return c end))
assert(not pcall(string.gsub, "hello", "(", {}))

-- mixed captures: finished + unfinished
assert(string.gsub("abc", "(a)(", "%1") == "abc")
assert(not pcall(string.gsub, "abc", "(a)(", "%2"))

-- max captures (32) with find/match/gmatch to exercise stack headroom
do
  local pat = string.rep("(.)", 32)
  local src = string.rep("a", 32)
  local i, j = string.find(src, pat)
  assert(i == 1 and j == 32)
  local c1 = string.match(src, pat)
  assert(c1 == "a")
  local caps = {}
  for c in string.gmatch(src, pat) do
    table.insert(caps, c)
  end
  assert(#caps == 1 and caps[1] == "a")
end

-- max captures (32) with function replacement to exercise stack growth
do
  local pat = string.rep("(.)", 32)
  local src = string.rep("a", 32)
  local ncalls = 0
  local r = string.gsub(src, pat, function(...)
    ncalls = ncalls + 1
    assert(select("#", ...) == 32)
    return string.upper(table.concat({...}))
  end)
  assert(r == string.rep("A", 32) and ncalls == 1)
end

-- max captures (32) with string replacement referencing captures
do
  local pat = string.rep("(.)", 32)
  local src = string.rep("a", 32)
  -- Replace with first and last capture
  local r = string.gsub(src, pat, "%1_%9")
  assert(r == "a_a")
  -- Replace with all 9 addressable captures (%1-%9)
  local r2 = string.gsub(src, pat, "%1%2%3%4%5%6%7%8%9")
  assert(r2 == "aaaaaaaaa")
end

-- max captures (32) with table replacement
do
  local pat = string.rep("(.)", 32)
  local src = string.rep("a", 32)
  local r = string.gsub(src, pat, {a = "X"})
  assert(r == "X")
end

-- lazy quantifier backtrack failure: exercises IMATCH_MIN_EXPAND exhaustion
-- when the lazy expansion hits a char that doesn't match the class
do
  local i, j, cap = string.find("1ab", "(%d-)b")
  assert(i == 3 and j == 3 and cap == "")
end

-- too many captures: 33 exceeds LUA_MAXCAPTURES (32)
assert(not pcall(string.find, "a", string.rep("()", 33)))

-- pattern too complex: 201 quantifiers exceed LUAI_MAXCCALLS (200) backtrack frames
assert(not pcall(string.find, string.rep("a", 300), string.rep("a?", 201)))

-- Yielding from __lt during default-comparator table.sort should error cleanly,
-- not corrupt the CI stack. The nCcalls guard in SORT_CMP blocks the yield.
assert(not pcall(function()
  local mt = { __lt = function(a, b)
    coroutine.yield()
    return a[1] < b[1]
  end }
  local t = { setmetatable({2}, mt), setmetatable({1}, mt) }
  table.sort(t)
end))

-- Same for __eq during table.find.
assert(not pcall(function()
  local mt = { __eq = function(a, b)
    coroutine.yield()
    return a[1] == b[1]
  end }
  local t = { setmetatable({1}, mt), setmetatable({2}, mt) }
  table.find(t, setmetatable({2}, mt))
end))

-- Same for __index on a gsub replacement table.
assert(not pcall(function()
  local repl = setmetatable({}, { __index = function(t, k)
    coroutine.yield()
    return "x"
  end })
  string.gsub("abc", "%w", repl)
end))

-- Enable interrupt-driven yields from YIELD_CHECK for remaining tests.
-- The interrupt handler (installed by C++ test fixture) calls lua_yield
-- on every YIELD_CHECK hit, and we Ares round-trip on each yield.
enable_check_interrupt()

local function consume_impl(check, expect_yields, f, ...)
  clear_check_count()
  local co = coroutine.create(f)
  local yields = 0
  local ok, a, b, c = coroutine.resume(co, ...)
  assert(ok, a)
  while coroutine.status(co) ~= "dead" do
    yields += 1
    if not is_codegen then
      co = ares.unpersist(ares.persist(co))
      collectgarbage()
    end
    -- Yieldables have to drop values passed to resume
    ok, a, b, c = coroutine.resume(co, "junk", "junk")
    assert(ok, a)
  end
  if expect_yields then
    assert(yields > 0, "no yields occurred")
  end
  if check then
    assert(yields == get_check_count(),
      "yield count mismatch: " .. yields .. " actual vs " .. get_check_count() .. " interrupts")
  end
  return a, b, c, yields
end

local function consume(f, ...)
  return consume_impl(true, true, f, ...)
end

local function consume_nocheck(f, ...)
  return consume_impl(false, false, f, ...)
end

-- deep backtracking with interrupt-driven yields
do
  -- a*a*a*a*b on "aaaaaaa" fails after combinatorial backtracking;
  -- every backtrack step hits YIELD_CHECK in iterative_match_helper.
  local r = consume(function()
    return string.find("aaaaaaa", "a*a*a*a*b")
  end)
  assert(r == nil)

  -- same but with a successful match at the end
  local i, j = consume(function()
    return string.find("aaaab", "a*a*a*b")
  end)
  assert(i == 1 and j == 5)
end

-- gmatch iterators across suspensions and errors.
-- Two things are kept: the position after the last match returned, which lives
-- in the iterator and survives everything, and the state of the match in
-- progress (captures, backtracking), which only survives a suspension.
do
  -- Runs `it` once in a coroutine through any interrupt-driven suspensions.
  -- No Ares round trip, so the caller's iterator is the one that ran.
  local function drive(it)
    local co = coroutine.create(function() return it() end)
    local suspensions = -1
    local ok, res
    repeat
      suspensions += 1
      ok, res = coroutine.resume(co)
    until coroutine.status(co) == "dead"
    return ok, res, suspensions
  end

  -- Suspended mid-match: the captures come back on resume, so a back-reference
  -- still sees what was captured before the suspension.
  local r = consume(function()
    local t = {}
    for c in string.gmatch("aa bb cd ee", "(%a)%1") do
      t[#t + 1] = c
    end
    return table.concat(t)
  end)
  assert(r == "abe")

  -- Errors on its first check: the next call starts again from the position
  -- after "aa" and captures afresh, it doesn't go back to the start.
  local it = string.gmatch("aa bb cc", "(%a)%1")
  local ok, res = drive(it)
  assert(ok and res == "a")
  error_on_check(1)
  ok, res = drive(it)
  assert(not ok and string.find(res, "simulated time limit"))
  ok, res = drive(it)
  assert(ok and res == "b")
  ok, res = drive(it)
  assert(ok and res == "c")
  ok, res = drive(it)
  assert(ok and res == nil)

  -- Suspended twice, then errors: whatever was saved for those suspensions
  -- went with the failed call. The next call still starts after the first
  -- "ab" and works through the run of a's on its own.
  it = string.gmatch("ab aaaaaaa ab", "a*a*a*a*b")
  ok, res = drive(it)
  assert(ok and res == "ab")
  error_on_check(3)
  local suspensions
  ok, res, suspensions = drive(it)
  assert(not ok and string.find(res, "simulated time limit"))
  assert(suspensions == 2)
  ok, res, suspensions = drive(it)
  assert(ok and res == "ab")
  assert(suspensions > 2)
  ok, res = drive(it)
  assert(ok and res == nil)

  -- An error that comes from the pattern itself comes back every time
  it = string.gmatch("hello world", "(%a)%2")
  for _ = 1, 2 do
    ok, res = drive(it)
    assert(not ok and string.find(res, "invalid capture index"))
  end
end

-- plain find with long pattern: yield mid-search and ares round-trip.
-- Scans 5000 non-matching positions (memchr hit + O(5K) memcmp each)
-- before finding the match, exercising yield/resume throughout.
do
  local s = string.rep("a", 10000) .. "b"
  local p = string.rep("a", 5000) .. "b"
  local i, j = consume(function()
    return string.find(s, p, 1, true)
  end)
  assert(i == 5001 and j == 10001, `plain find match failed: i={i} j={j}`)
end

-- split past the plain work gate, long separator: checks at every candidate
do
  local s = string.rep("a", 10000) .. "b" .. "tail"
  local sep = string.rep("a", 5000) .. "b"
  local t = consume(function()
    return string.split(s, sep)
  end)
  assert(#t == 2 and t[1] == string.rep("a", 5000) and t[2] == "tail", "long separator split failed")
end

-- split, short separator: budgeted checks, result table grows across yields.
-- The "=" runs in each piece are candidates that don't match.
do
  local sep = string.rep("=", 99) .. "|"
  local pieces = {}
  for i = 1, 200 do
    pieces[i] = `{string.rep("=", 50)}{i}`
  end
  local t = consume(function()
    return string.split(table.concat(pieces, sep), sep)
  end)
  assert(#t == #pieces, `expected {#pieces} pieces, got {#t}`)
  for i, piece in pieces do
    assert(t[i] == piece, `piece {i} mismatch`)
  end
end

-- split, leading/trailing and back-to-back separators
do
  local sep = string.rep("a", 600) .. "b"
  local mid = string.rep("x", 2000)
  local t = consume(function()
    return string.split(sep .. mid .. sep, sep)
  end)
  assert(#t == 3 and t[1] == "" and t[2] == mid and t[3] == "", "leading/trailing split failed")

  t = consume(function()
    return string.split(string.rep("a", 3000), string.rep("a", 600))
  end)
  assert(#t == 6, `expected 6 pieces, got {#t}`)
  for _, piece in t do
    assert(piece == "", "expected empty pieces")
  end
end

-- zero-length match advancement with interrupts
do
  local r = consume(function()
    return string.gsub("ab", ".-", "x")
  end)
  assert(r == "xaxbx")

  -- The same for empty pattern
  local r2 = consume(function()
    return string.gsub("ab", "", "x")
  end)
  assert(r2 == "xaxbx")
end

-- gsub replacement function returning nil/false (keep-original path)
do
  local r = consume(function()
    return string.gsub("abc", "%w", function() return nil end)
  end)
  assert(r == "abc")

  local r2 = consume(function()
    return string.gsub("abc", "%w", function() return false end)
  end)
  assert(r2 == "abc")
end

-- many sequential matches with interrupt-driven yields
do
  local src = string.rep("a", 100)
  local r, n = consume(function()
    return string.gsub(src, "a", "b")
  end)
  assert(r == string.rep("b", 100) and n == 100)
end

-- gsub with max_s boundary values
do
  -- max_s = 0: no replacements (no yields expected)
  local r, n = consume_nocheck(function()
    return string.gsub("aaa", "a", "b", 0)
  end)
  assert(r == "aaa" and n == 0)

  -- max_s = 1: single replacement
  local r2, n2 = consume(function()
    return string.gsub("aaa", "a", "b", 1)
  end)
  assert(r2 == "baa" and n2 == 1)
end

-- position captures with interrupts (zero-length matches) via for-in
-- skipped under codegen: JITed code can't handle yielding from for-in iterators
if not is_codegen then
  local positions = consume(function()
    local pos = {}
    for p in string.gmatch("abc", "()") do
      table.insert(pos, p)
    end
    return pos
  end)
  assert(#positions == 4)
  assert(positions[1] == 1 and positions[2] == 2 and positions[3] == 3 and positions[4] == 4)
end

-- find/match with interrupts: anchored pattern
do
  local i, j = consume(function()
    return string.find("hello world", "^hello")
  end)
  assert(i == 1 and j == 5)

  local r = consume(function()
    return string.find("hello world", "^world")
  end)
  assert(r == nil)
end

-- gsub with anchored pattern and interrupts
do
  local r, n = consume(function()
    return string.gsub("aaa", "^a", "b")
  end)
  assert(r == "baa" and n == 1)
end

-- Run fn() under timing interrupt and assert max gap between yields is bounded.
local function assert_interrupt_bounded(label, max_delta, fn)
  collectgarbage()
  collectgarbage()
  enable_timing_interrupt()
  fn()
  local delta = get_max_interrupt_delta()
  if not skip_timing_tests then
    assert(delta < max_delta, `max delta between yields too large ({label}): {delta}s`)
  end
end

local N = 100000

do
  local s = string.rep("a", N)
  assert_interrupt_bounded("greedy", 0.0001, function()
    local i, j = string.find(s, "^.*$")
    assert(i == 1 and j == N, `greedy match failed: i={i} j={j}`)
  end)
end

do
  local half = N // 2
  local s = string.rep("(", half) .. string.rep(")", half)
  assert_interrupt_bounded("balance", 0.0001, function()
    local i, j = string.find(s, "%b()")
    assert(i == 1 and j == N, `balance match failed: i={i} j={j}`)
  end)
end

do
  local pat = string.rep("a", N) .. "(b)"
  local s = string.rep("a", N) .. "b"
  assert_interrupt_bounded("forward", 0.0001, function()
    local i, j, c = string.find(s, pat)
    assert(i == 1 and j == N + 1 and c == "b", `forward match failed: i={i} j={j} c={c}`)
  end)
end

-- Adversarial plain find: O(N*M) memcmp with no match.
-- memchr hits at every position, memcmp scans ~N/2 bytes each time.
do
  local half = N // 2
  local s = string.rep("a", N)
  local p = string.rep("a", half) .. "b"
  assert_interrupt_bounded("plain find (adversarial)", 0.0001, function()
    local i = string.find(s, p, 1, true)
    assert(i == nil, "should not match")
  end)
end

-- Short pattern, long subject: the unyieldable fast path has to be gated on
-- the work it would do, not just the pattern length. Both the plain flag and
-- the no-specials detection reach it.
do
  local s = string.rep("a", N)
  local p = string.rep("a", 511) .. "b"
  assert_interrupt_bounded("plain find (short pattern)", 0.0001, function()
    assert(string.find(s, p, 1, true) == nil, "should not match")
  end)
  assert_interrupt_bounded("nospecials find (short pattern)", 0.0001, function()
    assert(string.find(s, p) == nil, "should not match")
  end)
end

-- split runs the same literal search, gated the same way
do
  local s = string.rep("a", N)
  for _, sep in { string.rep("a", N // 2) .. "b", string.rep("a", 511) .. "b" } do
    assert_interrupt_bounded(`split ({#sep} char separator)`, 0.0001, function()
      local t = string.split(s, sep)
      assert(#t == 1 and t[1] == s, "should not split")
    end)
  end
end

do
  local pat = "(" .. string.rep("a", 254) .. "b)"
  local s = string.rep("a", N)
  assert_interrupt_bounded("outer loop", 0.0001, function()
    local r = string.find(s, pat)
    assert(r == nil, "should not match")
  end)
end

-- Long bracket class under a greedy quantifier: the matching char is last, so
-- every step scans the whole class. The budget has to count that.
do
  local n = 5000
  local class = "[" .. string.rep("b", n) .. "a]*"
  local s = string.rep("a", n)
  assert_interrupt_bounded("bracket class", 0.0001, function()
    local i, j = string.find(s, class)
    assert(i == 1 and j == n, `bracket class match failed: i={i} j={j}`)
  end)
end

-- ==========================================================================
-- table.sort yieldability tests
-- ==========================================================================

-- basic sort with yielding comparator
do
  local t = consume_nocheck(function()
    local t = {3, 1, 2}
    table.sort(t, function(a, b)
      coroutine.yield()
      return a < b
    end)
    return t
  end)
  assert(t[1] == 1 and t[2] == 2 and t[3] == 3)
end

-- sort edge cases with yielding comparator: 0, 1, 2, 3 elements
do
  for _, input in {{}, {1}, {2, 1}, {3, 1, 2}} do
    local t = consume_nocheck(function()
      local t = table.clone(input)
      table.sort(t, function(a, b)
        coroutine.yield()
        return a < b
      end)
      return t
    end)
    for i = 2, #t do
      assert(t[i - 1] <= t[i], "sort edge case failed")
    end
  end
end

-- sort with yielding comparator and ares round-trip
do
  local t = consume_nocheck(function()
    local t = {5, 3, 4, 1, 2}
    table.sort(t, function(a, b)
      coroutine.yield()
      return a < b
    end)
    return t
  end)
  assert(t[1] == 1 and t[2] == 2 and t[3] == 3 and t[4] == 4 and t[5] == 5)
end

-- interrupt-driven yields with custom comparator
do
  local t = consume(function()
    local t = {}
    for i = 1, 100 do t[i] = 101 - i end
    table.sort(t, function(a, b) return a < b end)
    return t
  end)
  for i = 1, 100 do
    assert(t[i] == i, `sort with comparator failed at index {i}: got {t[i]}`)
  end
end

-- interrupt-driven yields with default comparator
do
  local t = consume(function()
    local t = {}
    for i = 1, 100 do t[i] = 101 - i end
    table.sort(t)
    return t
  end)
  for i = 1, 100 do
    assert(t[i] == i, `default sort failed at index {i}: got {t[i]}`)
  end
end

-- large input with yielding comparator
do
  local t = consume_nocheck(function()
    local t = {}
    for i = 1, 200 do t[i] = 201 - i end
    table.sort(t, function(a, b)
      coroutine.yield()
      return a < b
    end)
    return t
  end)
  for i = 1, 200 do
    assert(t[i] == i, `large sort failed at index {i}: got {t[i]}`)
  end
end

-- quicksort killer that triggers heapsort fallback (see sort.luau)
-- yields in comparator ensure YIELD_DISPATCH branches in sort_siftheap are taken
do
  local t = consume_nocheck(function()
    -- discover quicksort killer sequence (non-yielding)
    local keys = {}
    local candidate = 0
    local next = 0
    local t = table.create(100, 0)
    for k in t do t[k] = k end
    table.sort(t, function(x, y)
      coroutine.yield()
      if keys[x] == nil and keys[y] == nil then
        if x == candidate then keys[x] = next else keys[y] = next end
        next += 1
      end
      if keys[x] == nil then candidate = x; return true end
      if keys[y] == nil then candidate = y; return false end
      return keys[x] < keys[y]
    end)
    -- build the killer array
    local arr = table.create(#t)
    for k, v in t do arr[v] = k end
    -- re-sort with yielding comparator to exercise heapsort with yields
    table.sort(arr, function(a, b)
      coroutine.yield()
      return a < b
    end)
    return arr
  end)
  for i = 1, 100 do
    assert(t[i] == i, `heapsort fallback sort failed at index {i}: got {t[i]}`)
  end
end

-- sort (default comparator) yields frequently
do
  local t = {}
  for i = 1, 10000 do t[i] = 10001 - i end
  assert_interrupt_bounded("sort default", 0.0001, function()
    table.sort(t)
  end)
end

-- sort (function comparator) yields frequently
do
  local t = {}
  for i = 1, 10000 do t[i] = 10001 - i end
  assert_interrupt_bounded("sort comparator", 0.0001, function()
    table.sort(t, function(a, b) return a < b end)
  end)
end

-- Default comparator on long strings sharing a prefix: each compare is a long
-- memcmp, so the budget between checks has to stay small.
do
  local n = 8000
  local a = string.rep("a", n) .. "a"
  local b = string.rep("a", n) .. "b"
  local t = {}
  for i = 1, 1000 do
    t[i] = if i % 2 == 0 then a else b
  end
  assert_interrupt_bounded("sort long strings", 0.0001, function()
    table.sort(t)
  end)
  assert(t[1] == a and t[1000] == b, "sort long strings order")
end

-- Default comparator over __lt tables: every compare is a Lua call, and one
-- the sort can't yield from, so a check has to precede each of them.
do
  local mt = { __lt = function(a, b)
    for _ = 1, 200 do end
    return a.v < b.v
  end }
  local t = {}
  for i = 1, 300 do
    t[i] = setmetatable({ v = (i * 7919) % 300 }, mt)
  end
  assert_interrupt_bounded("sort __lt", 0.0001, function()
    table.sort(t)
  end)
  for i = 2, 300 do
    assert(t[i - 1].v <= t[i].v, "sort __lt order")
  end
end

-- ==========================================================================
-- table.find yieldability tests
-- ==========================================================================

-- Yield checks only fire for table/userdata search values (equalobj short-circuits
-- on ttype mismatch for primitives, so __eq is unreachable and no yield needed).
local find_mt = { __eq = function(a, b) return a[1] == b[1] end }
local function fwrap(x) return setmetatable({x}, find_mt) end

-- interrupt-driven yield: found, not-found, init parameter
local find_t = {}
for i = 1, 500 do find_t[i] = fwrap(i) end
assert(consume(function() return table.find(find_t, fwrap(250)) end) == 250)
assert(consume(function() return table.find(find_t, fwrap(999)) end) == nil)
assert(consume(function() return table.find(find_t, fwrap(400), 100) end) == 400)

-- table.find yields frequently
local find_timing_t = {}
for i = 1, N do find_timing_t[i] = fwrap(i) end
assert_interrupt_bounded("table.find", 0.0001, function()
  table.find(find_timing_t, fwrap(N + 1))
end)

return('OK')
