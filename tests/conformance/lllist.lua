local KEY = uuid("8d4a1e26-3f2b-4c7d-9a15-6e0b3c8f2d41")

local function same(got: { any }, want: { any }): boolean
    if #got ~= #want then
        return false
    end
    for i, value in want do
        if got[i] ~= value then
            return false
        end
    end
    return true
end

-- ll.ListFindList: 1-based, nil when there is no match
assert(ll.ListFindList({ "a", "b", "c" }, { "a" }) == 1)
assert(ll.ListFindList({ "a", "b", "c" }, { "c" }) == 3)
assert(ll.ListFindList({ "a", "b", "c" }, { "d" }) == nil)
assert(ll.ListFindList({ "a", "b", "c", "b", "d" }, { "b", "d" }) == 4)
assert(ll.ListFindList({ "a", "b" }, { "b", "c" }) == nil)
assert(ll.ListFindList({ "a" }, { "a", "b" }) == nil)
-- The first of several matches
assert(ll.ListFindList({ "x", "y", "x" }, { "x" }) == 1)
-- An empty list is at the start of anything, itself included
assert(ll.ListFindList({ "a", "b" }, {}) == 1)
assert(ll.ListFindList({}, {}) == 1)
assert(ll.ListFindList({}, { "a" }) == nil)

-- llcompat keeps LSL's 0-based index and its -1
assert(llcompat.ListFindList({ "a", "b", "c" }, { "a" }) == 0)
assert(llcompat.ListFindList({ "a", "b", "c" }, { "c" }) == 2)
assert(llcompat.ListFindList({ "a", "b", "c" }, { "d" }) == -1)
assert(llcompat.ListFindList({}, {}) == 0)

-- Every type matches its own kind by value
assert(ll.ListFindList({ 1.5, 2.5 }, { 2.5 }) == 2)
assert(ll.ListFindList({ integer(1), integer(2) }, { integer(2) }) == 2)
assert(ll.ListFindList({ "a", vector(1, 2, 3) }, { vector(1, 2, 3) }) == 2)
assert(ll.ListFindList({ "a", vector(1, 2, 3) }, { vector(1, 2, 4) }) == nil)
assert(ll.ListFindList({ "a", quaternion(0, 0, 0, 1) }, { quaternion(0, 0, 0, 1) }) == 2)
assert(ll.ListFindList({ "a", quaternion(0, 0, 0, 1) }, { quaternion(0, 0, 1, 0) }) == nil)
assert(ll.ListFindList({ "a", KEY }, { uuid(tostring(KEY)) }) == 2)

-- And never anything of another type, however alike they look
assert(ll.ListFindList({ integer(2) }, { 2 }) == nil)
assert(ll.ListFindList({ 2 }, { integer(2) }) == nil)
assert(ll.ListFindList({ "2" }, { 2 }) == nil)
assert(ll.ListFindList({ KEY }, { tostring(KEY) }) == nil)
assert(ll.ListFindList({ tostring(KEY) }, { KEY }) == nil)

-- A mixed stride boundary, as scripts use to search on more than one column
assert(ll.ListFindList({ integer(1), "", integer(0), 4.0, integer(0), "", integer(1), 4.0 }, { integer(0), "" }) == 5)

assert(not pcall(ll.ListFindList, "a", {}))
assert(not pcall(ll.ListFindList, {}))

-- ll.ParseString2List drops the empty pieces
assert(same(ll.ParseString2List("a:b:c", { ":" }, {}), { "a", "b", "c" }))
assert(same(ll.ParseString2List(":a::b:", { ":" }, {}), { "a", "b" }))
assert(same(ll.ParseString2List("abc", { ":" }, {}), { "abc" }))
assert(same(ll.ParseString2List("abc", {}, {}), { "abc" }))
assert(same(ll.ParseString2List("", { ":" }, {}), {}))
assert(same(ll.ParseString2List("::", { ":" }, {}), {}))
-- Spacers split the string too, and are kept
assert(same(ll.ParseString2List("a+b-c", { "-" }, { "+" }), { "a", "+", "b", "c" }))
assert(same(ll.ParseString2List("++", {}, { "+" }), { "+", "+" }))
-- A separator wins over a spacer, and an earlier token over a later one
assert(same(ll.ParseString2List("a+b", { "+" }, { "+" }), { "a", "b" }))
assert(same(ll.ParseString2List("a::b", { ":", "::" }, {}), { "a", "b" }))
assert(same(ll.ParseString2List("a<>b", { "<>" }, { "<" }), { "a", "b" }))
assert(same(ll.ParseString2List("a<b", { "<>" }, { "<" }), { "a", "<", "b" }))
-- Tokens that aren't strings, or are empty, are skipped
assert(same(ll.ParseString2List("a1b", { 1, "" }, {}), { "a1b" }))
-- Only the first 8 of each are looked at
assert(same(ll.ParseString2List("a9b8c", { "1", "2", "3", "4", "5", "6", "7", "8", "9" }, {}), { "a9b", "c" }))

-- ll.ParseStringKeepNulls keeps them
assert(same(ll.ParseStringKeepNulls("a:b:c", { ":" }, {}), { "a", "b", "c" }))
assert(same(ll.ParseStringKeepNulls(":a::b:", { ":" }, {}), { "", "a", "", "b", "" }))
assert(same(ll.ParseStringKeepNulls("", { ":" }, {}), { "" }))
assert(same(ll.ParseStringKeepNulls("a+b", {}, { "+" }), { "a", "+", "b" }))
assert(same(ll.ParseStringKeepNulls("+", {}, { "+" }), { "", "+", "" }))

assert(not pcall(ll.ParseString2List, "a", ":", {}))
assert(not pcall(ll.ParseString2List, "a", {}))

-- ll.VecMag, ll.VecDist, ll.VecNorm
assert(ll.VecMag(vector(3, 4, 0)) == 5)
assert(ll.VecMag(vector(0, 0, 0)) == 0)
assert(ll.VecDist(vector(1, 2, 3), vector(1, 6, 3)) == 4)
assert(ll.VecDist(vector(1, 2, 3), vector(1, 2, 3)) == 0)
assert(ll.VecDist(vector(0, 0, 0), vector(3, 4, 0)) == ll.VecDist(vector(3, 4, 0), vector(0, 0, 0)))
assert(ll.VecNorm(vector(0, 0, 9)) == vector(0, 0, 1))
assert(ll.VecNorm(vector(-2, 0, 0)) == vector(-1, 0, 0))
assert(math.abs(ll.VecMag(ll.VecNorm(vector(1, 2, 3))) - 1) < 1e-6)
-- Too short to have a direction
assert(ll.VecNorm(vector(0, 0, 0)) == vector(0, 0, 0))

assert(not pcall(ll.VecMag, 1))
assert(not pcall(ll.VecDist, vector(1, 2, 3)))
assert(not pcall(ll.VecNorm, "<1, 2, 3>"))

return "OK"
