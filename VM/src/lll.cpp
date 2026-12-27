#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "lgc.h"
#include "lualib.h"
#include "ltable.h"
#include "lapi.h"
#include "llsl.h"
#include "lstrbuf.h"
#include "mono_strings.h"
#include "lgcgraph.h"

// Don't fuse multiply and add in this file, even if the optimization rules would
// normally allow it. It will result in material differences to results.
// Not supported in GCC, see https://gcc.gnu.org/bugzilla/show_bug.cgi?id=20785
// There, we rely on CMake to get this right.
#ifndef __GNUC__
#   pragma STDC FP_CONTRACT OFF
#endif

// Normalizes an index from Lua stack to 0-based array index
// Handles 1-based vs 0-based mode and negative indices
static int _checkobjectindex(lua_State *L, int len, int stack_idx, bool compat_mode)
{
    int idx = luaL_checkinteger(L, stack_idx);

    if (!compat_mode)
    {
        if (idx == 0)
        {
            luaL_error(L, "passed 0 when a 1-based index was expected");
        }
        else if (idx > 0)
        {
            // positive indices need to be shifted down to be 0-based.
            // negative indices are handled later.
            idx -= 1;
        }
    }

    if(idx < 0)
    {
        return len + idx;
    }
    return idx;
}

// Helper struct for range extraction (normal and wraparound cases)
struct RangeExtractionInfo {
    bool whole_object;      // Return entire object unchanged
    bool empty;             // Return empty object
    int start1, len1;       // First segment (always used if not whole/empty)
    int start2, len2;       // Second segment (used only for wraparound)
};

// Calculates range extraction info for list/string operations
// Handles both normal (start <= end) and wraparound (start > end) cases
// Out-of-bounds indices are clamped to valid range (LSL behavior)
static RangeExtractionInfo _calc_extraction_range(
    lua_State *L,
    int obj_len,           // Length of list/string
    int start_stack_idx,   // Stack position of start index
    int end_stack_idx,     // Stack position of end index
    bool compat_mode       // LSL vs SLua mode
)
{
    RangeExtractionInfo result = {false, false, 0, 0, 0, 0};

    // Empty input always returns empty
    if (obj_len == 0)
    {
        result.empty = true;
        return result;
    }

    // Normalize indices (handles 1-based/0-based conversion and negative indices)
    int start_idx = _checkobjectindex(L, obj_len, start_stack_idx, compat_mode);
    int end_idx = _checkobjectindex(L, obj_len, end_stack_idx, compat_mode);

    if (start_idx <= end_idx)
    {
        // Normal case: start <= end
        // Both out of bounds check
        if (start_idx >= obj_len || end_idx < 0)
        {
            result.empty = true;
            return result;
        }

        // Clamp to valid range (LSL behavior)
        if (end_idx >= obj_len) end_idx = obj_len - 1;
        start_idx = std::max(0, start_idx);
        end_idx = std::max(0, end_idx);

        result.start1 = start_idx;
        result.len1 = end_idx - start_idx + 1;
        result.len1 = std::max(0, result.len1);
        result.start2 = 0;
        result.len2 = 0;
    }
    else
    {
        // Wraparound case: start > end
        // Select items where (i <= end || i >= start)
        // This gives us: [0, end] + [start, obj_len-1]

        // Check if we want the whole object. The difference can exceed INT_MAX
        // once a negative end index has been rebased on the length.
        if (end_idx >= obj_len
            || start_idx <= 0
            || (int64_t)start_idx - end_idx <= 1)
        {
            result.whole_object = true;
            return result;
        }

        // Two segments
        // First segment: [0, end_idx]
        if (end_idx >= 0)
        {
            result.start1 = 0;
            result.len1 = end_idx + 1;
        }
        else
        {
            result.start1 = 0;
            result.len1 = 0;
        }

        // Second segment: [start_idx, obj_len-1]
        if (start_idx < obj_len)
        {
            result.start2 = start_idx;
            result.len2 = obj_len - start_idx;
        }
        else
        {
            result.start2 = 0;
            result.len2 = 0;
        }

        // If both segments are empty, return empty
        if (result.len1 == 0 && result.len2 == 0)
        {
            result.empty = true;
        }
    }

    return result;
}

static int ll_sin(lua_State *L)
{
    luaSL_pushfloat(L, sin(luaL_checknumber(L, 1)));
    return 1;
}

static int ll_getlistlength(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto *h = hvalue(luaA_toobject(L, 1));
    luaSL_pushnativeinteger(L, luaH_getn(h));
    return 1;
}

static int _list_accessor_helper(lua_State *L, LSLIType type)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto *h = hvalue(luaA_toobject(L, 1));
    int len = luaH_getn(h);
    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));
    int idx = _checkobjectindex(L, len, 2, compat_mode);
    if (idx < len && idx >= 0)
    {
        lua_pushcfunction(L, lsl_cast_list_elem, "lsl_cast_list_elem");
        luaA_pushvalue(L, &h->array[idx]);
        luaSL_pushinteger(L, type);
        lua_call(L, 2, 1);
        // If cast failed, get rid of the value and return the default.
        if (lua_type(L, -1) != LUA_TNIL)
            return 1;
        lua_pop(L, 1);
    }
    return 0;
}

static int ll_list2string(lua_State *L)
{
    if (!_list_accessor_helper(L, LSLIType::LST_STRING))
        lua_pushstring(L, "");
    return 1;
}

static int ll_list2integer(lua_State *L)
{
    if (!_list_accessor_helper(L, LSLIType::LST_INTEGER))
    {
        luaSL_pushnativeinteger(L, 0);
    }

    if (!LUAU_IS_LSL_VM(L))
    {
        // LSL integer -> number
        luaSL_pushnativeinteger(L, lua_tointeger(L, -1));
        lua_replace(L, -2);
    }
    return 1;
}

static int ll_list2float(lua_State *L)
{
    if (!_list_accessor_helper(L, LSLIType::LST_FLOATINGPOINT))
        lua_pushnumber(L, 0.0);
    return 1;
}

static constexpr uint8_t NULL_KEY_BYTES[16] = {0};

// Push the error key for the particular VM type we're using.
// Blank string for LSL, null UUID for Lua.
static void push_error_key(lua_State *L)
{
    if (LUAU_IS_LSL_VM(L))
        luaSL_pushuuidstring(L, "");
    else
        luaSL_pushuuidbytes(L, NULL_KEY_BYTES);
}

static int ll_list2key(lua_State *L)
{
    if (!_list_accessor_helper(L, LSLIType::LST_KEY))
    {
        push_error_key(L);
        return 1;
    }
    // In SLua mode, reject uncompressed (invalid) UUIDs and return NULL_KEY
    if (!LUAU_IS_LSL_VM(L))
    {
        if (lua_isnil(L, -1))
        {
            lua_pop(L, 1);
            push_error_key(L);
        }
        else
        {
            bool compressed;
            luaSL_checkuuid(L, -1, &compressed);
            if (!compressed)
                push_error_key(L);
        }
    }
    return 1;
}

static int ll_list2vector(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto *h = hvalue(luaA_toobject(L, 1));
    int len = luaH_getn(h);

    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));

    int idx = _checkobjectindex(L, len, 2, compat_mode);
    if (idx < len && idx >= 0)
    {
        // This accessor does NOT auto-cast!
        auto *tv = &h->array[idx];
        if (lua_lsl_type(tv) == (uint8_t)LSLIType::LST_VECTOR)
        {
            luaA_pushvalue(L, tv);
            return 1;
        }
    }
    lua_pushvector(L, 0.0, 0.0, 0.0);
    return 1;
}

static int ll_list2rot(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto *h = hvalue(luaA_toobject(L, 1));
    int len = luaH_getn(h);

    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));

    int idx = _checkobjectindex(L, len, 2, compat_mode);
    if (idx < len && idx >= 0)
    {
        // This accessor does NOT auto-cast!
        auto *tv = &h->array[idx];
        if (lua_lsl_type(tv) == (uint8_t)LSLIType::LST_QUATERNION)
        {
            luaA_pushvalue(L, tv);
            return 1;
        }
    }
    luaSL_pushquaternion(L, 0.0, 0.0, 0.0, 1.0);
    return 1;
}

static int ll_getlistentrytype(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    auto *h = hvalue(luaA_toobject(L, 1));
    int len = luaH_getn(h);

    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));

    int idx = _checkobjectindex(L, len, 2, compat_mode);
    if (idx < len && idx >= 0)
    {
        luaSL_pushnativeinteger(L, lua_lsl_type(&h->array[idx]));
        return 1;
    }
    luaSL_pushnativeinteger(L, 0);
    return 1;
}

static int ll_list2list(lua_State *L)
{
    luaL_checkstack(L, 5, "list conversion");

    luaL_checktype(L, 1, LUA_TTABLE);
    auto *h = hvalue(luaA_toobject(L, 1));
    int len = luaH_getn(h);

    if (len == 0)
    {
        // Any slice of an empty list is an empty list.
        lua_newtable(L);
        return 1;
    }

    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));

    // Calculate extraction range (handles normal and wraparound cases)
    auto range = _calc_extraction_range(L, len, 2, 3, compat_mode);

    // Handle special cases
    if (range.empty)
    {
        lua_newtable(L);
        return 1;
    }

    if (range.whole_object)
    {
        // Cloning is important in case lists are ever mutable
        TValue new_tv;
        sethvalue(L, &new_tv, luaH_clone(L, h));
        luaA_pushvalue(L, &new_tv);
        return 1;
    }

    // Build wanted_indices from range info
    int wanted_len = 0;
    std::vector<std::pair<int, int>> wanted_indices;
    wanted_indices.reserve(2);

    if (range.len1 > 0)
    {
        wanted_indices.push_back({range.start1, range.len1});
        wanted_len += range.len1;
    }

    if (range.len2 > 0)
    {
        wanted_indices.push_back({range.start2, range.len2});
        wanted_len += range.len2;
    }

    lua_createtable(L, wanted_len, 0);
    auto *new_h = hvalue(luaA_toobject(L, -1));

    int i = 0;
    for (const auto &index_pair : wanted_indices)
    {
        for (int j=0; j<index_pair.second; ++j)
        {
            setobj(L, &new_h->array[i], &h->array[index_pair.first + j]);
            LUAU_ASSERT(i < wanted_len);
            ++i;
        }
    }
    LUAU_ASSERT(luaH_getn(new_h) == wanted_len);

    return 1;
}

static int ll_dumplist2string(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TSTRING);
    lua_settop(L, 2);

    size_t sep_size = 0;
    const char *sep = lua_tolstring(L, 2, &sep_size);

    // Unlike (string)list_val, this doesn't keep negative zero.
    return lsl_list_to_string(L, hvalue(luaA_toobject(L, 1)), sep, sep_size, false);
}

static int ll_deletesublist(lua_State *L)
{
    luaL_checkstack(L, 4, "list slice");

    luaL_checktype(L, 1, LUA_TTABLE);
    auto *h = hvalue(luaA_toobject(L, 1));
    int len = luaH_getn(h);

    if (len == 0)
    {
        // Any slice of an empty list is an empty list.
        lua_newtable(L);
        return 1;
    }

    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));

    // Calculate deletion range (inverse of extraction)
    auto range = _calc_extraction_range(L, len, 2, 3, compat_mode);

    // For delete: empty range means nothing to delete, return whole list
    if (range.empty)
    {
        // Cloning is important in case lists are ever mutable
        TValue new_tv;
        sethvalue(L, &new_tv, luaH_clone(L, h));
        luaA_pushvalue(L, &new_tv);
        return 1;
    }

    // For delete: whole_object means delete everything, return empty list
    if (range.whole_object)
    {
        lua_newtable(L);
        return 1;
    }

    // Normal case: delete single range [start1, start1+len1)
    if (range.len2 == 0)
    {
        int count = range.len1;
        int wanted_len = len - count;
        lua_createtable(L, wanted_len, 0);
        auto *new_h = hvalue(luaA_toobject(L, -1));

        int j = 0;
        for (int i=0; i<len; ++i)
        {
            // Skip the range we want to delete
            if (i >= range.start1 && i < range.start1 + count)
            {
                continue;
            }
            setobj(L, &new_h->array[j], &h->array[i]);
            ++j;
        }
        return 1;
    }
    else
    {
        // Wraparound case: delete [0, len1) and [start2, start2+len2)
        // This means KEEP the middle section: [len1, start2)
        // Delegate to list2list to extract the kept section
        // Always use compat_mode=true since we're providing already-normalized 0-based indices
        lua_pushboolean(L, true);
        lua_pushcclosurek(L, ll_list2list, "List2List", 1, nullptr);
        lua_pushvalue(L, 1);
        // The kept section is from (end+1) to (start-1) in 0-based indices
        // range.len1 = end_idx + 1, so start of kept section is range.len1
        // range.start2 is start of second wraparound segment, so end of kept section is range.start2 - 1
        luaSL_pushinteger(L, range.len1);
        luaSL_pushinteger(L, range.start2 - 1);
        lua_call(L, 3, 1);
        return 1;
    }
}

static int ll_listinsertlist(lua_State *L)
{
    luaL_checkstack(L, 4, "list insert");

    luaL_checktype(L, 1, LUA_TTABLE);
    auto * dest_h = hvalue(luaA_toobject(L, 1));
    int dest_len = luaH_getn(dest_h);
    luaL_checktype(L, 2, LUA_TTABLE);
    auto *src_h = hvalue(luaA_toobject(L, 2));
    int src_len = luaH_getn(src_h);

    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));

    int target = _checkobjectindex(L, dest_len, 3, compat_mode);

    LuaTable *cloned_h = nullptr;
    TValue new_tv;

    if (dest_len == 0)
    {
        // dest array is empty, push a copy of src
        cloned_h = luaH_clone(L, src_h);
    }
    else if (src_len == 0)
    {
        // src array is empty, push a copy of dest
        cloned_h = luaH_clone(L, dest_h);
    }

    if (cloned_h != nullptr)
    {
        sethvalue(L, &new_tv, cloned_h);
        luaA_pushvalue(L, &new_tv);
        return 1;
    }

    target = std::min(dest_len, std::max(0, target));

    int wanted_len = dest_len + src_len;
    lua_createtable(L, wanted_len, 0);
    auto *new_h = hvalue(luaA_toobject(L, -1));

    if (target == dest_len)
    {
        // Put the new array right after the old one
        memcpy(&new_h->array[0], &dest_h->array[0], sizeof(TValue) * dest_len);
        memcpy(&new_h->array[dest_len], &src_h->array[0], sizeof(TValue) * src_len);
    }
    else
    {
        // Okay we actually have to insert in the middle
        for(int i=0, new_idx=0; new_idx<wanted_len; ++i, ++new_idx)
        {
            if (i == target)
            {
                for (int j=0; j<src_len; ++j, ++new_idx)
                {
                    setobj(L, &new_h->array[new_idx], &src_h->array[j]);
                }
            }
            setobj(L, &new_h->array[new_idx], &dest_h->array[i]);
        }
    }
    return 1;
}

static int ll_listreplacelist(lua_State *L)
{
    luaL_checkstack(L, 5, "list replace");

    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TTABLE);
    int orig_len = lua_objlen(L, 1);
    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));
    // Let llDeleteSubList handle the tricky part.
    lua_pushboolean(L, compat_mode);
    lua_pushcclosurek(L, ll_deletesublist, "DeleteSubList", 1, nullptr);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 3);
    lua_pushvalue(L, 4);
    lua_call(L, 3, 1);
    // Replace the dest list with our mutated list
    lua_replace(L, 1);

    auto * dest_h = hvalue(luaA_toobject(L, 1));
    int dest_len = luaH_getn(dest_h);

    auto *src_h = hvalue(luaA_toobject(L, 2));
    int src_len = luaH_getn(src_h);

    int target = _checkobjectindex(L, orig_len, 3, compat_mode);

    LuaTable *cloned_h = nullptr;
    TValue new_tv;
    if (src_len == 0 || target < 0)
    {
        // Inserting an empty list or to an invalid index is a no-op.
        // Just return dest
        // Cloning is important in case we expose this to Lua, which has mutable tables.
        cloned_h = luaH_clone(L, dest_h);
    }
    else if (dest_len == 0)
    {
        // Inserting a list into an empty list should just return src
        cloned_h = luaH_clone(L, src_h);
    }

    if (cloned_h)
    {
        sethvalue(L, &new_tv, cloned_h);
        luaA_pushvalue(L, &new_tv);
        return 1;
    }

    target = std::min(target, dest_len);
    // llListInsertList can handle this.
    lua_pushboolean(L, true);
    lua_pushcclosurek(L, ll_listinsertlist, "ListInsertList", 1, nullptr);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    luaSL_pushinteger(L, target);
    lua_call(L, 3, 1);
    return 1;
}

// These are a combination of logic from `LslLibrary.cs`, Mono's `Math.cs` and Mono's `sysmath.c`.
static int ll_abs(lua_State *L)
{
    int val = luaL_checkinteger(L, 1);
    // Deal with weird abs() implementations
    // Overflow will just make this `INT32_MIN` again
    if (val == INT32_MIN)
    {
        luaSL_pushnativeinteger(L, INT32_MIN);
        return 1;
    }
    luaSL_pushnativeinteger(L, val < 0 ? -val : val);
    return 1;
}

static int ll_fabs(lua_State *L)
{
    float val = (float)luaL_checknumber(L, 1);
    // This matches Mono 2.x logic, I suppose this means we could pass through
    // -0.0 without inverting the sign.
    luaSL_pushfloat(L, val < 0.0f ? -val : val);
    return 1;
}

static int ll_floor(lua_State *L)
{
    auto val = floor((float)luaL_checknumber(L, 1));
    luaSL_pushnativeinteger(L, lsl_float_to_int(val));
    return 1;
}

static int ll_ceil(lua_State *L)
{
    double val = (float)luaL_checknumber(L, 1);
    double res = floor(val);
    if (val != res)
        ++res;

    luaSL_pushnativeinteger(L, lsl_float_to_int(res));
    return 1;
}

static int ll_cos(lua_State *L)
{
    luaSL_pushfloat(L, cos(luaL_checknumber(L, 1)));
    return 1;
}

static int ll_tan(lua_State *L)
{
    luaSL_pushfloat(L, tan(luaL_checknumber(L, 1)));
    return 1;
}

static int ll_atan2(lua_State *L)
{
    double result;
    double y = (float)luaL_checknumber(L, 1);
    double x = (float)luaL_checknumber(L, 2);

    if ((y == HUGE_VAL && x == HUGE_VAL) ||
        (y == HUGE_VAL && x == -HUGE_VAL) ||
        (y == -HUGE_VAL && x == HUGE_VAL) ||
        (y == -HUGE_VAL && x == -HUGE_VAL))
    {
        result = NAN;
    }
    else
    {
        result = atan2(y, x);
        if (result == -0.0)
            result = 0.0;
    }

    luaSL_pushfloat(L, result);
    return 1;
}

static int ll_sqrt(lua_State *L)
{
    double result;
    double x = (float)luaL_checknumber(L, 1);

    if (x < 0.0)
    {
        result = NAN;
    }
    else
    {
        result = sqrt(x);
    }

    luaSL_pushfloat(L, result);
    return 1;
}

// largest integer value that can be stored in a double (53-bit max)
static constexpr double LARGEST_INT_DOUBLE = (1ULL << 53) - 1;


static int ll_pow(lua_State *L)
{
    double result;
    double x = (float)luaL_checknumber(L, 1);
    double y = (float)luaL_checknumber(L, 2);

    if (std::isnan(x) || std::isnan(y))
    {
        luaSL_pushfloat(L, NAN);
        return 1;
    }

    if ((x == 1 || x == -1) && (y == HUGE_VAL || y == -HUGE_VAL))
    {
        luaSL_pushfloat(L, NAN);
        return 1;
    }

    /* Ensure we return the same results as Mono 2.x for certain limit values */
    if (x < -LARGEST_INT_DOUBLE) {
        if (y > LARGEST_INT_DOUBLE)
        {
            luaSL_pushfloat(L, HUGE_VAL);
            return 1;
        }
        if (y < -LARGEST_INT_DOUBLE)
        {
            luaSL_pushfloat(L, 0);
            return 1;
        }
    }

    result = pow (x, y);

    /* Ensure we return the same results as Mono 2.x for certain limit values */
    if (std::isnan(result) &&
        (x == -1.0) &&
        ((y > LARGEST_INT_DOUBLE) || (y < -LARGEST_INT_DOUBLE)))
    {
        luaSL_pushfloat(L, 1);
        return 1;
    }

    luaSL_pushfloat(L, (result == -0.0)? 0.0: result);
    return 1;
}

static int ll_log(lua_State *L)
{
    double result;
    double x = (float)luaL_checknumber(L, 1);

    if (x > 0.0f)
    {
        result = log(x);
    }
    else
    {
        result = 0.0;
    }

    luaSL_pushfloat(L, result);
    return 1;
}

static int ll_log10(lua_State *L)
{
    double result;
    double x = (float)luaL_checknumber(L, 1);

    if (x > 0.0f)
    {
        result = log10(x);
    }
    else
    {
        result = 0.0;
    }

    luaSL_pushfloat(L, result);
    return 1;
}

static int ll_acos(lua_State *L)
{
    double result;
    double x = (float)luaL_checknumber(L, 1);
    if (x < -1 || x > 1)
        result = NAN;
    else
        result = acos(x);
    luaSL_pushfloat(L, result);
    return 1;
}

static int ll_asin(lua_State *L)
{
    double result;
    double x = (float)luaL_checknumber(L, 1);
    if (x < -1 || x > 1)
        result = NAN;
    else
        result = asin(x);
    luaSL_pushfloat(L, result);
    return 1;
}

static int ll_to_lower(lua_State *L)
{
    const char *str;
    size_t str_len;
    str = luaL_checklstring(L, 1, &str_len);
    std::string out = to_lower_mono(str, str_len);
    lua_pushlstring(L, out.c_str(), out.length());
    return 1;
}

static int ll_to_upper(lua_State *L)
{
    const char *str;
    size_t str_len;
    str = luaL_checklstring(L, 1, &str_len);
    std::string out = to_upper_mono(str, str_len);
    lua_pushlstring(L, out.c_str(), out.length());
    return 1;
}

static int ll_get_time(lua_State *L)
{
    auto *runtime_state = LUAU_GET_SL_VM_STATE(L);
    double time = runtime_state->clockProvider ? runtime_state->clockProvider(L) : lua_clock();
    if (runtime_state->slIdentifier == LUA_LSL_IDENTIFIER)
    {
        // Cast away all the precision and shove it back in a double if LSL :)
        time = (float)time;
    }
    lua_pushnumber(L, time);
    return 1;
}

// Everything from here to the ll_* rotation wrappers is transcribed from indra's
// llmath (v3math.h, m3math.cpp, llquaternion.cpp).
// Float vs double intermediates are deliberate.

static constexpr float INDRA_FP_MAG_THRESHOLD = 0.0000001f;
static constexpr float INDRA_F_APPROXIMATELY_ZERO = 0.00001f;
static constexpr float INDRA_F_PI = 3.1415926535897932384626433832795f;

// Assumed to resolve to the double overloads in indra
static inline double indra_cos(float x)
{
    return cos((double)x);
}

static inline double indra_sin(float x)
{
    return sin((double)x);
}

static inline double indra_acos(float x)
{
    return acos((double)x);
}

// x86-64 float -> int64 conversion result for NaN and out-of-range values
static inline int64_t indra_float_to_s64(float val)
{
    if (val >= -9223372036854775808.0f && val < 9223372036854775808.0f)
        return (int64_t)val;
    return INT64_MIN;
}

static float vec3_dot(const float* a, const float* b)
{
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

static void vec3_cross(const float* a, const float* b, float* out)
{
    out[0] = a[1] * b[2] - b[1] * a[2];
    out[1] = a[2] * b[0] - b[2] * a[0];
    out[2] = a[0] * b[1] - b[0] * a[1];
}

// LLVector3::normalize
static float vec3_normalize(float* v)
{
    float mag = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);

    if (mag > INDRA_FP_MAG_THRESHOLD)
    {
        float oomag = 1.f / mag;
        v[0] *= oomag;
        v[1] *= oomag;
        v[2] *= oomag;
    }
    else
    {
        v[0] = 0.f;
        v[1] = 0.f;
        v[2] = 0.f;
        mag = 0;
    }
    return mag;
}

// LLQuaternion::getMatrix3
static void quat_to_matrix3(const float* q, float mat[3][3])
{
    float xx = q[0] * q[0];
    float xy = q[0] * q[1];
    float xz = q[0] * q[2];
    float xw = q[0] * q[3];

    float yy = q[1] * q[1];
    float yz = q[1] * q[2];
    float yw = q[1] * q[3];

    float zz = q[2] * q[2];
    float zw = q[2] * q[3];

    mat[0][0] = 1.f - 2.f * (yy + zz);
    mat[0][1] = 2.f * (xy + zw);
    mat[0][2] = 2.f * (xz - yw);

    mat[1][0] = 2.f * (xy - zw);
    mat[1][1] = 1.f - 2.f * (xx + zz);
    mat[1][2] = 2.f * (yz + xw);

    mat[2][0] = 2.f * (xz + yw);
    mat[2][1] = 2.f * (yz - xw);
    mat[2][2] = 1.f - 2.f * (xx + yy);
}

// LLMatrix3::quaternion
static void matrix3_to_quat(const float mat[3][3], float* out)
{
    double tr = mat[0][0] + mat[1][1] + mat[2][2];

    if (tr > 0.f)
    {
        double s = sqrt(tr + 1.0);
        out[3] = float(s / 2.0);
        s = 0.5 / s;
        out[0] = float((mat[1][2] - mat[2][1]) * s);
        out[1] = float((mat[2][0] - mat[0][2]) * s);
        out[2] = float((mat[0][1] - mat[1][0]) * s);
    }
    else
    {
        static const int nxt[3] = {1, 2, 0};
        double q[4];

        int i = 0;
        if (mat[1][1] > mat[0][0])
            i = 1;
        if (mat[2][2] > mat[i][i])
            i = 2;

        int j = nxt[i];
        int k = nxt[j];

        double s = sqrt((double)((mat[i][i] - (mat[j][j] + mat[k][k])) + 1.f));

        q[i] = s * 0.5;

        if (s != 0.0)
            s = 0.5 / s;

        q[3] = (mat[j][k] - mat[k][j]) * s;
        q[j] = (mat[i][j] + mat[j][i]) * s;
        q[k] = (mat[i][k] + mat[k][i]) * s;

        // Only this branch normalizes, via LLQuaternion::set()
        const float unnormalized[4] = {float(q[0]), float(q[1]), float(q[2]), float(q[3])};
        normalize_quaternion(unnormalized, out);
    }
}

// LLMatrix3::orthogonalize
static void matrix3_orthogonalize(float mat[3][3])
{
    float x_axis[3] = {mat[0][0], mat[0][1], mat[0][2]};
    float y_axis[3] = {mat[1][0], mat[1][1], mat[1][2]};
    float z_axis[3];

    vec3_normalize(x_axis);
    float x_dot_y = vec3_dot(x_axis, y_axis);
    y_axis[0] -= x_axis[0] * x_dot_y;
    y_axis[1] -= x_axis[1] * x_dot_y;
    y_axis[2] -= x_axis[2] * x_dot_y;
    vec3_normalize(y_axis);
    vec3_cross(x_axis, y_axis, z_axis);

    for (int i = 0; i < 3; ++i)
    {
        mat[0][i] = x_axis[i];
        mat[1][i] = y_axis[i];
        mat[2][i] = z_axis[i];
    }
}

static double find_smallest_degree(double degree)
{
    degree = degree - lsl_float_to_int(degree / 360.f) * 360.f;
    if (degree > 180.0)
    {
        degree -= 360.0;
    }
    else if (degree <= -180.0)
    {
        degree += 360.0;
    }
    return degree;
}

// snap_to_sig_figs with EULER_ANGLE_SIGNIFICANT_DIGITS
static float snap_to_euler_sig_figs(float degrees)
{
    const float scale = 10000000.f;

    float sign = (degrees > 0.f) ? 1.f : -1.f;
    float snapped = float(indra_float_to_s64(degrees * scale + sign * 0.5f));
    snapped /= scale;

    return snapped;
}

static float quantize_radians_in_degree_space(float radians)
{
    const double F64_PI = 3.141592653589793238462643383279502884197;
    const double RADIANS_TO_DEGREES = 180.0 / F64_PI;
    const double DEGREES_TO_RADIANS = F64_PI / 180.0;

    double degrees = find_smallest_degree(double(radians) * RADIANS_TO_DEGREES);
    return float(DEGREES_TO_RADIANS * snap_to_euler_sig_figs((float)degrees));
}

// LLMatrix3::getEulerAngles
static void matrix3_to_euler(const float mat[3][3], float* out)
{
    double angle_x, angle_y, angle_z;
    double cx, cy, cz;
    double sx, sz;

    // llclamp
    double m20 = double(mat[2][0]);
    if (m20 < -1.0)
        m20 = -1.0;
    else if (m20 > 1.0)
        m20 = 1.0;

    angle_y = asin(m20);
    cy = cos(angle_y);

    if (fabs(cy) > 0.005)
    {
        // no gimbal lock
        cx = mat[2][2] / cy;
        sx = -mat[2][1] / cy;

        angle_x = atan2(sx, cx);

        cz = mat[0][0] / cy;
        sz = -mat[1][0] / cy;

        angle_z = atan2(sz, cz);
    }
    else
    {
        // gimbal lock
        angle_x = 0;

        cz = mat[1][1];
        sz = mat[0][1];

        angle_z = atan2(sz, cz);
    }

    out[0] = quantize_radians_in_degree_space((float)angle_x);
    out[1] = quantize_radians_in_degree_space((float)angle_y);
    out[2] = quantize_radians_in_degree_space((float)angle_z);
}

// LLMatrix3::setRot(roll, pitch, yaw)
static void euler_to_matrix3(float roll, float pitch, float yaw, float mat[3][3])
{
    roll = quantize_radians_in_degree_space(roll);
    pitch = quantize_radians_in_degree_space(pitch);
    yaw = quantize_radians_in_degree_space(yaw);

    double cx = indra_cos(roll);
    double sx = indra_sin(roll);
    double cy = indra_cos(pitch);
    double sy = indra_sin(pitch);
    double cz = indra_cos(yaw);
    double sz = indra_sin(yaw);

    double cxsy = cx * sy;
    double sxsy = sx * sy;

    double m[3][3];
    m[0][0] = cy * cz;
    m[1][0] = -cy * sz;
    m[2][0] = sy;
    m[0][1] = sxsy * cz + cx * sz;
    m[1][1] = -sxsy * sz + cx * cz;
    m[2][1] = -sx * cy;
    m[0][2] = -cxsy * cz + sx * sz;
    m[1][2] = cxsy * sz + sx * cz;
    m[2][2] = cx * cy;

    // Force rows and columns that are nearly a unit axis to be exactly one (DEV-5169)
    const double ONE_IN_TEN_BILLION = 1.0e-10;
    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
        {
            double err = fabs(1.0 - fabs(m[i][j]));
            if (err < ONE_IN_TEN_BILLION)
            {
                if (m[i][j] < 0.0)
                {
                    m[i][j] = -1.0;
                }
                else
                {
                    m[i][j] = 1.0;
                }

                for (int k = 0; k < 3; ++k)
                {
                    if (k != i)
                    {
                        m[k][j] = 0.0;
                    }
                    if (k != j)
                    {
                        m[i][k] = 0.0;
                    }
                }
            }
        }
    }

    for (int i = 0; i < 3; ++i)
    {
        for (int j = 0; j < 3; ++j)
        {
            mat[i][j] = float(m[i][j]);
        }
    }
}

// LLQuaternion::setAngleAxis(angle, vec)
static void angle_axis_to_quat(float angle, const float* vec, float* out)
{
    float v[3] = {vec[0], vec[1], vec[2]};
    vec3_normalize(v);

    angle *= 0.5f;
    float c = cosf(angle);
    float s = sinf(angle);

    const float unnormalized[4] = {v[0] * s, v[1] * s, v[2] * s, c};
    normalize_quaternion(unnormalized, out);
}

// LLQuaternion::getAngleAxis
static void quat_to_angle_axis(const float* q, float* angle, float* vec)
{
    float cos_a = q[3];
    if (cos_a > 1.0f)
        cos_a = 1.0f;
    if (cos_a < -1.0f)
        cos_a = -1.0f;

    float sin_a = sqrtf(1.0f - cos_a * cos_a);
    if (sin_a < 0.0005f)
    {
        *angle = 0.f;
        vec[0] = 0.f;
        vec[1] = 0.f;
        vec[2] = 0.f;
    }
    else
    {
        float one_over_sin_a = 1.f / sin_a;
        float temp_angle = 2.0f * (float)indra_acos(cos_a);
        if (temp_angle > INDRA_F_PI)
        {
            // Take the other portion of the full rotation and flip the axis
            temp_angle = 2.f * INDRA_F_PI - temp_angle;
            one_over_sin_a = -one_over_sin_a;
        }
        *angle = temp_angle;
        vec[0] = q[0] * one_over_sin_a;
        vec[1] = q[1] * one_over_sin_a;
        vec[2] = q[2] * one_over_sin_a;
    }
}

// LLQuaternion::shortestArc
static void shortest_arc(const float* a, const float* b, float* out)
{
    float vec_a[3] = {a[0], a[1], a[2]};
    float vec_b[3] = {b[0], b[1], b[2]};

    out[0] = 0.f;
    out[1] = 0.f;
    out[2] = 0.f;
    out[3] = 1.f;

    float vec_a_mag = vec3_normalize(vec_a);
    float vec_b_mag = vec3_normalize(vec_b);
    if (vec_a_mag < INDRA_F_APPROXIMATELY_ZERO || vec_b_mag < INDRA_F_APPROXIMATELY_ZERO)
        return;

    float axis[3];
    vec3_cross(vec_a, vec_b, axis);
    float cos_theta = vec3_dot(vec_a, vec_b);

    if (cos_theta > 1.0 - INDRA_F_APPROXIMATELY_ZERO)
    {
        // parallel, leave as identity
    }
    else if (cos_theta < -1.0 + INDRA_F_APPROXIMATELY_ZERO)
    {
        // anti-parallel, rotate 180 degrees around some orthogonal axis
        float proj_scale = vec_a[0] / vec3_dot(vec_a, vec_a);
        float ortho_axis[3] = {1.f, 0.f, 0.f};
        ortho_axis[0] -= vec_a[0] * proj_scale;
        ortho_axis[1] -= vec_a[1] * proj_scale;
        ortho_axis[2] -= vec_a[2] * proj_scale;

        float ortho_length = vec3_normalize(ortho_axis);
        if (ortho_length < INDRA_F_APPROXIMATELY_ZERO)
        {
            // a is parallel to the x-axis, use the z-axis instead
            ortho_axis[0] = 0.f;
            ortho_axis[1] = 0.f;
            ortho_axis[2] = 1.f;
        }

        out[0] = ortho_axis[0];
        out[1] = ortho_axis[1];
        out[2] = ortho_axis[2];
        out[3] = 0.f;
    }
    else
    {
        float theta = (float)indra_acos(cos_theta);
        angle_axis_to_quat(theta, axis, out);
    }
}

static int ll_rot2euler(lua_State *L)
{
    float rot[4];
    normalize_quaternion(luaSL_checkquaternion(L, 1), rot);

    float mat[3][3];
    quat_to_matrix3(rot, mat);
    matrix3_orthogonalize(mat);

    float euler[3];
    matrix3_to_euler(mat, euler);
    lua_pushvector(L, euler[0], euler[1], euler[2]);
    return 1;
}

static int ll_euler2rot(lua_State *L)
{
    const float *euler = luaL_checkvector(L, 1);

    float mat[3][3];
    euler_to_matrix3(euler[0], euler[1], euler[2], mat);
    matrix3_orthogonalize(mat);

    float unnormalized[4];
    matrix3_to_quat(mat, unnormalized);
    float rot[4];
    normalize_quaternion(unnormalized, rot);
    luaSL_pushquaternion(L, rot[0], rot[1], rot[2], rot[3]);
    return 1;
}

static int ll_axes2rot(lua_State *L)
{
    const float *fwd = luaL_checkvector(L, 1);
    const float *left = luaL_checkvector(L, 2);
    const float *up = luaL_checkvector(L, 3);

    const float mat[3][3] = {
        {fwd[0], fwd[1], fwd[2]},
        {left[0], left[1], left[2]},
        {up[0], up[1], up[2]},
    };

    float rot[4];
    matrix3_to_quat(mat, rot);
    luaSL_pushquaternion(L, rot[0], rot[1], rot[2], rot[3]);
    return 1;
}

static int ll_axisangle2rot(lua_State *L)
{
    const float *axis = luaL_checkvector(L, 1);
    float angle = (float)luaL_checknumber(L, 2);

    float rot[4];
    angle_axis_to_quat(angle, axis, rot);
    luaSL_pushquaternion(L, rot[0], rot[1], rot[2], rot[3]);
    return 1;
}

static int ll_rot2axis(lua_State *L)
{
    float rot[4];
    normalize_quaternion(luaSL_checkquaternion(L, 1), rot);

    float angle;
    float axis[3];
    quat_to_angle_axis(rot, &angle, axis);
    lua_pushvector(L, axis[0], axis[1], axis[2]);
    return 1;
}

static int ll_rot2angle(lua_State *L)
{
    float rot[4];
    normalize_quaternion(luaSL_checkquaternion(L, 1), rot);

    float angle;
    float axis[3];
    quat_to_angle_axis(rot, &angle, axis);
    luaSL_pushfloat(L, angle);
    return 1;
}

static int ll_anglebetween(lua_State *L)
{
    float b[4];
    float a[4];
    normalize_quaternion(luaSL_checkquaternion(L, 1), b);
    normalize_quaternion(luaSL_checkquaternion(L, 2), a);
    b[0] *= -1.f;
    b[1] *= -1.f;
    b[2] *= -1.f;

    // rot_1 * conjugate(rot_0), LLQuaternion operator*(a, b)
    const float rot[4] = {
        b[3] * a[0] + b[0] * a[3] + b[1] * a[2] - b[2] * a[1],
        b[3] * a[1] + b[1] * a[3] + b[2] * a[0] - b[0] * a[2],
        b[3] * a[2] + b[2] * a[3] + b[0] * a[1] - b[1] * a[0],
        b[3] * a[3] - b[0] * a[0] - b[1] * a[1] - b[2] * a[2],
    };

    float angle;
    float axis[3];
    quat_to_angle_axis(rot, &angle, axis);
    luaSL_pushfloat(L, angle);
    return 1;
}

static int ll_rotbetween(lua_State *L)
{
    const float *start_vec = luaL_checkvector(L, 1);
    const float *end_vec = luaL_checkvector(L, 2);

    float rot[4];
    shortest_arc(start_vec, end_vec, rot);
    luaSL_pushquaternion(L, rot[0], rot[1], rot[2], rot[3]);
    return 1;
}

static const luaL_Reg lllib[] = {
    {"Fabs", ll_fabs},
    {"Sin", ll_sin},
    {"GetListLength", ll_getlistlength},
    {"DumpList2String", ll_dumplist2string},
    {"Log", ll_log},
    {"Log10", ll_log10},
    {"Atan2", ll_atan2},
    {"Acos", ll_acos},
    {"Asin", ll_asin},
    {"Tan", ll_tan},
    {"Cos", ll_cos},
    {"Pow", ll_pow},
    {"Floor", ll_floor},
    {"Ceil", ll_ceil},
    {"Sqrt", ll_sqrt},
    {"Abs", ll_abs},
    {"ToLower", ll_to_lower},
    {"ToUpper", ll_to_upper},
    {"GetTime", ll_get_time},
    {NULL, NULL},
};

// Functions that have index semantics need to be registered differently,
// as they need an upvalue dictating them how to behave.
static const luaL_Reg llcompateligiblelib[] = {
    {"List2String", ll_list2string},
    {"List2Integer", ll_list2integer},
    {"List2Float", ll_list2float},
    {"List2Key", ll_list2key},
    {"List2Vector", ll_list2vector},
    {"List2Rot", ll_list2rot},
    {"GetListEntryType", ll_getlistentrytype},
    {"List2List", ll_list2list},
    {"DeleteSubList", ll_deletesublist},
    {"ListInsertList", ll_listinsertlist},
    {"ListReplaceList", ll_listreplacelist},
    {NULL, NULL},
};

// These are functions that may be used in tests or in the REPL,
// but are not to be used in user-provided scripts
static int ll_stringlength(lua_State *L)
{
    const char *str_val = luaL_checkstring(L, 1);
    // Need to truncate at first null like LSL
    size_t str_len = strlen(str_val);
    // LSL string length is really the number of codepoints.
    // Not an ideal way of doing it, but whatever, this is just for the repl.
    luaSL_pushnativeinteger(L, (int)utf8str_to_codepoints(str_val, str_len).length());
    return 1;
}

static int ll_getsubstring(lua_State* L)
{
    // UTF-8 aware substring extraction with 1-based indexing (SLua mode)
    // or 0-based indexing (LSL compat mode). Supports negative indices and wraparound.
    // For demo/test purposes only, as it doesn't truncate at null like the real one.
    size_t str_len;
    const char *str_val = luaL_checkstring(L, 1);
    // Need to truncate at first null like LSL does
    str_len = strlen(str_val);
    bool compat_mode = lua_toboolean(L, lua_upvalueindex(1));

    // Convert UTF-8 string to codepoints
    CodepointString codepoints = utf8str_to_codepoints(str_val, str_len);
    int num_codes = (int)codepoints.length();

    // Calculate extraction range (handles normal and wraparound cases)
    auto range = _calc_extraction_range(L, num_codes, 2, 3, compat_mode);

    // Handle special cases
    if (range.empty)
    {
        lua_pushstring(L, "");
        return 1;
    }

    if (range.whole_object)
    {
        lua_pushvalue(L, 1);
        return 1;
    }

    // Extract substring(s)
    std::string result;

    if (range.len2 == 0)
    {
        // Normal case: single segment
        CodepointString substr = codepoints.substr(range.start1, range.len1);
        result = codepoints_to_utf8str(substr, substr.length());
    }
    else
    {
        // Wraparound case: concatenate two segments
        CodepointString substr = codepoints.substr(range.start1, range.len1) + codepoints.substr(range.start2, range.len2);

        result = codepoints_to_utf8str(substr, substr.length());
    }

    lua_pushlstring(L, result.c_str(), result.length());
    return 1;
}

static int ll_ownersay(lua_State* L)
{
    // basically a string-only print
    const char *s = luaL_checkstring(L, 1);
    fwrite(s, 1, strlen(s), stdout);
    fwrite("\n", 1, 1, stdout);
    return 0;
}

static int ll_sleep(lua_State *)
{
    // Do nothing!
    return 0;
}

// Test stub: does not include bytecode size the way the real server-side
// implementation does, so only meaningful for diffing values within a test.
static int ll_getusedmemory(lua_State* L)
{
    luaSL_pushnativeinteger(L, (int)lua_userthreadgc(L, nullptr));
    return 1;
}

static int ll_getfreememory(lua_State *L)
{
    luaSL_pushnativeinteger(L, 0x7FFffFF);
    return 1;
}

static int ll_detectedtouchface(lua_State *L)
{
    // Just return whatever we passed in if it was an int.
    luaSL_pushnativeinteger(L, luaSL_checkindexlike(L, 1));
    return 1;
}

// Obviously this is not a good CSPRNG, but it's only for testing.
static int ll_generatekey(lua_State *L)
{
    uint32_t pcg32_random(uint64_t* state);
    uint8_t uuid_bytes[16] = {0};
    for(size_t i=0; i<16; i += 4)
    {
        auto rand_val = pcg32_random(&L->global->rngstate);
        memcpy(&uuid_bytes[i], &rand_val, 4);
    }
    luaSL_pushuuidbytes(L, (const uint8_t*)&uuid_bytes);
    return 1;
}

static int ll_die(lua_State *L)
{
    LUAU_ASSERT(false);
    // Assign to nullptr if we fail to assert
    volatile int* foo = nullptr;
    *foo = 0;

    return -1;
}

static int ll_vecmag(lua_State *L)
{
    const float *vec = luaL_checkvector(L, 1);
    luaSL_pushfloat(L, sqrtf(vec3_dot(vec, vec)));
    return 1;
}

static int ll_vecnorm(lua_State *L)
{
    const float *vec = luaL_checkvector(L, 1);
    float normalized[3] = {vec[0], vec[1], vec[2]};
    vec3_normalize(normalized);
    lua_pushvector(L, normalized[0], normalized[1], normalized[2]);
    return 1;
}

static int ll_vecdist(lua_State *L)
{
    const float *a = luaL_checkvector(L, 1);
    const float *b = luaL_checkvector(L, 2);
    float diff[3] = {a[0] - b[0], a[1] - b[1], a[2] - b[2]};
    luaSL_pushfloat(L, sqrtf(vec3_dot(diff, diff)));
    return 1;
}

// LLScriptLibData's operator==: elements of different types are never equal,
// not even an integer and a float of the same value.
static bool _list_elems_equal(lua_State *L, const TValue *a, const TValue *b)
{
    uint8_t type = lua_lsl_type(a);
    if (type != lua_lsl_type(b))
        return false;

    luaA_pushvalue(L, a);
    luaA_pushvalue(L, b);
    bool equal = false;
    switch ((LSLIType)type)
    {
    case LSLIType::LST_INTEGER:
        equal = lua_tointeger64(L, -2, nullptr) == lua_tointeger64(L, -1, nullptr);
        break;
    case LSLIType::LST_FLOATINGPOINT:
        equal = lua_tonumber(L, -2) == lua_tonumber(L, -1);
        break;
    case LSLIType::LST_STRING:
        // strcmp() rather than a length-aware compare, LSL strings end at the first null
        equal = strcmp(lua_tostring(L, -2), lua_tostring(L, -1)) == 0;
        break;
    case LSLIType::LST_KEY:
    {
        // The stored form may be compressed, the string form never is.
        // Each call pushes its string, so `b` is at -2 by the second one.
        const char *a_str = luaL_tolstring(L, -2, nullptr);
        const char *b_str = luaL_tolstring(L, -2, nullptr);
        equal = strcmp(a_str, b_str) == 0;
        lua_pop(L, 2);
        break;
    }
    case LSLIType::LST_VECTOR:
    {
        const float *a_vec = lua_tovector(L, -2);
        const float *b_vec = lua_tovector(L, -1);
        equal = a_vec[0] == b_vec[0] && a_vec[1] == b_vec[1] && a_vec[2] == b_vec[2];
        break;
    }
    case LSLIType::LST_QUATERNION:
    {
        const float *a_quat = luaSL_checkquaternion(L, -2);
        const float *b_quat = luaSL_checkquaternion(L, -1);
        equal = a_quat[0] == b_quat[0] && a_quat[1] == b_quat[1] && a_quat[2] == b_quat[2] && a_quat[3] == b_quat[3];
        break;
    }
    default:
        break;
    }
    lua_pop(L, 2);
    return equal;
}

static int ll_listfindlist(lua_State *L)
{
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TTABLE);
    luaL_checkstack(L, 4, "list search");

    auto *src = hvalue(luaA_toobject(L, 1));
    auto *test = hvalue(luaA_toobject(L, 2));
    int src_len = luaH_getn(src);
    int test_len = luaH_getn(test);

    int found = -1;
    // An empty test list is found at the start of anything, an empty list included
    for (int i = 0; i <= src_len - test_len && found == -1; ++i)
    {
        bool matched = true;
        for (int j = 0; j < test_len && matched; ++j)
            matched = _list_elems_equal(L, &src->array[i + j], &test->array[j]);
        if (matched)
            found = i;
    }

    luaSL_pushindexlike(L, found);
    return 1;
}

// Separators and spacers past this many are ignored
static constexpr size_t MAX_PARSE_SPACERS = 8;

// The first MAX_PARSE_SPACERS non-empty strings of the list at `idx`.
// Anything that isn't a string is skipped, keys included.
static std::vector<std::string> _collect_parse_tokens(lua_State *L, int idx)
{
    std::vector<std::string> tokens;
    int len = lua_objlen(L, idx);
    for (int i = 1; i <= len && tokens.size() < MAX_PARSE_SPACERS; ++i)
    {
        lua_rawgeti(L, idx, i);
        if (lua_type(L, -1) == LUA_TSTRING)
        {
            // Up to the first null, as LSL would see it
            const char *token = lua_tostring(L, -1);
            if (token[0] != '\0')
                tokens.emplace_back(token);
        }
        lua_pop(L, 1);
    }
    return tokens;
}

// The first of `tokens` that the text at `runner` starts with, or null
static const std::string *_match_parse_token(const std::vector<std::string> &tokens, const char *runner, const char *end)
{
    for (const std::string &token : tokens)
    {
        if (token.size() <= (size_t)(end - runner) && strncmp(runner, token.data(), token.size()) == 0)
            return &token;
    }
    return nullptr;
}

static void _append_parsed(lua_State *L, int &count, const char *str, size_t len)
{
    lua_pushlstring(L, str, len);
    lua_rawseti(L, -2, ++count);
}

// ParseString2List and ParseStringKeepNulls only differ in whether an empty
// piece is kept
static int _parse_string_helper(lua_State *L, bool keep_nulls)
{
    const char *src = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);
    luaL_checktype(L, 3, LUA_TTABLE);
    luaL_checkstack(L, 3, "string parse");

    std::vector<std::string> separators = _collect_parse_tokens(L, 2);
    std::vector<std::string> spacers = _collect_parse_tokens(L, 3);

    const char *end = src + strlen(src);
    const char *runner = src;
    // Where the piece of text being scanned started
    const char *trailer = src;

    lua_newtable(L);
    int count = 0;

    while (runner < end)
    {
        // Separators win over spacers, and the earlier of either over the later
        const std::string *separator = _match_parse_token(separators, runner, end);
        const std::string *spacer = separator ? nullptr : _match_parse_token(spacers, runner, end);
        const std::string *token = separator ? separator : spacer;
        if (token == nullptr)
        {
            ++runner;
            continue;
        }

        if (runner > trailer || keep_nulls)
            _append_parsed(L, count, trailer, runner - trailer);
        // A spacer is kept as an entry of its own
        if (spacer != nullptr)
            _append_parsed(L, count, spacer->data(), spacer->size());
        runner += token->size();
        trailer = runner;
    }

    if (end > trailer || keep_nulls)
        _append_parsed(L, count, trailer, end - trailer);
    return 1;
}

static int ll_parsestring2list(lua_State *L)
{
    return _parse_string_helper(L, false);
}

static int ll_parsestringkeepnulls(lua_State *L)
{
    return _parse_string_helper(L, true);
}

// Test functions that need compat mode handling for index semantics
static const luaL_Reg lltestcompateligiblelib[] = {
    {"GetSubString", ll_getsubstring},
    {"ListFindList", ll_listfindlist},
    {NULL, NULL},
};

static const luaL_Reg lltestlib[] = {
    {"OwnerSay", ll_ownersay},
    // We have to use LL's internal implementation because there are unicode
    // semantics we need to consider here.
    {"StringLength", ll_stringlength},
    {"Sleep", ll_sleep},
    {"GetUsedMemory", ll_getusedmemory},
    {"GetFreeMemory", ll_getfreememory},
    // Strictly just for testing that the `ll.Detected*()` wrappers work at all.
    {"DetectedTouchFace", ll_detectedtouchface},
    {"GenerateKey", ll_generatekey},
    {"Die", ll_die},
    // The simulator keeps its own implementations of these
    {"Rot2Euler", ll_rot2euler},
    {"Euler2Rot", ll_euler2rot},
    {"Axes2Rot", ll_axes2rot},
    {"AxisAngle2Rot", ll_axisangle2rot},
    {"Rot2Axis", ll_rot2axis},
    {"Rot2Angle", ll_rot2angle},
    {"AngleBetween", ll_anglebetween},
    {"RotBetween", ll_rotbetween},
    {"VecMag", ll_vecmag},
    {"VecNorm", ll_vecnorm},
    {"VecDist", ll_vecdist},
    {"ParseString2List", ll_parsestring2list},
    {"ParseStringKeepNulls", ll_parsestringkeepnulls},
    {NULL, NULL},
};

int luaopen_ll(lua_State* L, int testing_funcs)
{
    if (LUAU_IS_LSL_VM(L))
    {
        luaL_register(L, LUA_LLLIBNAME, lllib);
        // pepper in the functions that have "compat" modes, with compat mode on
        luaL_register_noclobber_compat(L, LUA_LLLIBNAME, llcompateligiblelib, true);
        lua_pop(L, 1);
        if (testing_funcs)
        {
            // Pepper in some extra functions if we're testing
            luaL_register_noclobber(L, LUA_LLLIBNAME, lltestlib);
            lua_pop(L, 1);
            luaL_register_noclobber_compat(L, LUA_LLLIBNAME, lltestcompateligiblelib, true);
            lua_pop(L, 1);
        }
    }
    else
    {
        luaL_register(L, LUA_LLLIBNAME, lllib);
        // pepper in the functions that have "compat" modes, with compat mode off
        luaL_register_noclobber_compat(L, LUA_LLLIBNAME, llcompateligiblelib, false);
        lua_pop(L, 1);
        // llcompat is basically ll, but with all compat mode functions
        luaL_register(L, LUA_LLCOMPATLIBNAME, lllib);
        lua_pop(L, 1);
        luaL_register_noclobber_compat(L, LUA_LLCOMPATLIBNAME, llcompateligiblelib, true);
        lua_pop(L, 1);
        if (testing_funcs)
        {
            // Pepper in some extra functions if we're testing
            luaL_register_noclobber(L, LUA_LLLIBNAME, lltestlib);
            lua_pop(L, 1);
            luaL_register_noclobber_compat(L, LUA_LLLIBNAME, lltestcompateligiblelib, false);
            lua_pop(L, 1);
            luaL_register_noclobber(L, LUA_LLCOMPATLIBNAME, lltestlib);
            lua_pop(L, 1);
            luaL_register_noclobber_compat(L, LUA_LLCOMPATLIBNAME, lltestcompateligiblelib, true);
            lua_pop(L, 1);
        }
    }
    return 1;
}
