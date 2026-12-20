// This file is part of the Luau programming language and is licensed under MIT License; see LICENSE.txt for details
// This code is based on Lua 5.x implementation licensed under MIT License; see lua_LICENSE.txt for details
#include "lualib.h"

#include "lcommon.h"
#include "lnumutils.h"
// ServerLua: for luaSL_lsl_type
#include "llsl.h"

LUAU_FASTFLAGVARIABLE(LuauNoOverflows)

#define ALLONES ~0u
#define NBITS int(8 * sizeof(unsigned))

// macro to trim extra bits
#define trim(x) ((x) & ALLONES)

// builds a number with 'n' ones (1 <= n <= NBITS)
#define mask(n) (~((ALLONES << 1) << ((n)-1)))

typedef unsigned b_uint;

// ServerLua: Check that everything passed is an integer type. If so, an integer is returned
//  regardless of VM mode.
static bool all_lsl_int(lua_State *L)
{
    int n = lua_gettop(L);
    if (n == 0)
        return false;

    for (int i = 1; i<= n; i++)
    {
        if (luaSL_lsl_type(L, i) != (uint8_t)LSLIType::LST_INTEGER)
            return false;
    }
    return true;
}

static void push_int_result(lua_State *L, unsigned int result)
{
    if (all_lsl_int(L))
    {
        luaSL_pushinteger(L, result);
    }
    else
    {
        lua_pushunsigned(L, result);
    }
}

// Stupid hack, but helps prevent diff drift from changing the file too much.
#define lua_pushunsigned push_int_result

static b_uint andaux(lua_State* L)
{
    int i, n = lua_gettop(L);
    b_uint r = ~(b_uint)0;
    for (i = 1; i <= n; i++)
        r &= luaL_checkunsigned(L, i);
    return trim(r);
}

static int b_and(lua_State* L)
{
    b_uint r = andaux(L);
    lua_pushunsigned(L, r);
    return 1;
}

static int b_test(lua_State* L)
{
    b_uint r = andaux(L);
    lua_pushboolean(L, r != 0);
    return 1;
}

static int b_or(lua_State* L)
{
    int i, n = lua_gettop(L);
    b_uint r = 0;
    for (i = 1; i <= n; i++)
        r |= luaL_checkunsigned(L, i);
    lua_pushunsigned(L, trim(r));
    return 1;
}

static int b_xor(lua_State* L)
{
    int i, n = lua_gettop(L);
    b_uint r = 0;
    for (i = 1; i <= n; i++)
        r ^= luaL_checkunsigned(L, i);
    lua_pushunsigned(L, trim(r));
    return 1;
}

static int b_not(lua_State* L)
{
    b_uint r = ~luaL_checkunsigned(L, 1);
    lua_pushunsigned(L, trim(r));
    return 1;
}

// ServerLua: negate a shift count without overflowing on INT_MIN, any magnitude past NBITS shifts everything out anyway
static int negshift(int i)
{
    return i < -NBITS ? NBITS : -i;
}

static int b_shift(lua_State* L, b_uint r, int i)
{
    if (i < 0)
    { // shift right?
        i = negshift(i); // ServerLua
        r = trim(r);
        if (i >= NBITS)
            r = 0;
        else
            r >>= i;
    }
    else
    { // shift left
        if (i >= NBITS)
            r = 0;
        else
            r <<= i;
        r = trim(r);
    }
    lua_pushunsigned(L, r);
    return 1;
}

static int b_lshift(lua_State* L)
{
    return b_shift(L, luaL_checkunsigned(L, 1), luaL_checkinteger(L, 2));
}

static int b_rshift(lua_State* L)
{
    return b_shift(L, luaL_checkunsigned(L, 1), negshift(luaL_checkinteger(L, 2))); // ServerLua
}

static int b_arshift(lua_State* L)
{
    b_uint r = luaL_checkunsigned(L, 1);
    int i = luaL_checkinteger(L, 2);
    if (i < 0 || !(r & ((b_uint)1 << (NBITS - 1))))
        return b_shift(L, r, negshift(i)); // ServerLua
    else
    { // arithmetic shift for 'negative' number
        if (i >= NBITS)
            r = ALLONES;
        else
            r = trim((r >> i) | ~(~(b_uint)0 >> i)); // add signal bit
        lua_pushunsigned(L, r);
        return 1;
    }
}

static int b_rot(lua_State* L, int i)
{
    b_uint r = luaL_checkunsigned(L, 1);
    i &= (NBITS - 1); // i = i % NBITS
    r = trim(r);
    if (i != 0) // avoid undefined shift of NBITS when i == 0
        r = (r << i) | (r >> (NBITS - i));
    lua_pushunsigned(L, trim(r));
    return 1;
}

static int b_lrot(lua_State* L)
{
    return b_rot(L, luaL_checkinteger(L, 2));
}

static int b_rrot(lua_State* L)
{
    // ServerLua: negate in unsigned so INT_MIN doesn't overflow, b_rot only uses the low bits
    return b_rot(L, int(0u - unsigned(luaL_checkinteger(L, 2))));
}

/*
** get field and width arguments for field-manipulation functions,
** checking whether they are valid.
** ('luaL_error' called without 'return' to avoid later warnings about
** 'width' being used uninitialized.)
*/
static int fieldargs(lua_State* L, int farg, int* width)
{
    int f = luaL_checkinteger(L, farg);
    int w = luaL_optinteger(L, farg + 1, 1);
    luaL_argcheck(L, 0 <= f, farg, "field cannot be negative");
    luaL_argcheck(L, 0 < w, farg + 1, "width must be positive");

    if (FFlag::LuauNoOverflows)
    {
        // cast to unsigned to avoid a signed integer overflow
        if (unsigned(f) + w > NBITS)
            luaL_error(L, "trying to access non-existent bits");
    }
    else
    {
        if (f + w > NBITS)
            luaL_error(L, "trying to access non-existent bits");
    }

    *width = w;
    return f;
}

static int b_extract(lua_State* L)
{
    int w;
    b_uint r = luaL_checkunsigned(L, 1);
    int f = fieldargs(L, 2, &w);
    r = (r >> f) & mask(w);
    lua_pushunsigned(L, r);
    return 1;
}

static int b_replace(lua_State* L)
{
    int w;
    b_uint r = luaL_checkunsigned(L, 1);
    b_uint v = luaL_checkunsigned(L, 2);
    int f = fieldargs(L, 3, &w);
    int m = mask(w);
    v &= m; // erase bits outside given width
    r = (r & ~(m << f)) | (v << f);
    lua_pushunsigned(L, r);
    return 1;
}

static int b_countlz(lua_State* L)
{
    b_uint v = luaL_checkunsigned(L, 1);

    b_uint r = NBITS;
    for (int i = 0; i < NBITS; ++i)
        if (v & (1u << (NBITS - 1 - i)))
        {
            r = i;
            break;
        }

    lua_pushunsigned(L, r);
    return 1;
}

static int b_countrz(lua_State* L)
{
    b_uint v = luaL_checkunsigned(L, 1);

    b_uint r = NBITS;
    for (int i = 0; i < NBITS; ++i)
        if (v & (1u << i))
        {
            r = i;
            break;
        }

    lua_pushunsigned(L, r);
    return 1;
}

static int b_swap(lua_State* L)
{
    b_uint n = luaL_checkunsigned(L, 1);
    n = (n << 24) | ((n << 8) & 0xff0000) | ((n >> 8) & 0xff00) | (n >> 24);

    lua_pushunsigned(L, n);
    return 1;
}

// ServerLua: convert double to signed 32-bit via fmod (no UB for any input)
static int32_t double_to_s32(double n)
{
    // NaN/Inf: i386 fistp returns INT32_MIN ("integer indefinite")
    if (!isfinite(n))
        return INT32_MIN;
    double truncated;
    modf(n, &truncated);
    // fmod handles arbitrarily large values; result is in (-2^32, 2^32)
    constexpr double kUint32Mod = (double)UINT32_MAX + 1.0;
    constexpr double kInt32Upper = -(double)INT32_MIN;
    double result = fmod(truncated, kUint32Mod);
    // Wrap into signed 32-bit range [-2^31, 2^31)
    if (result >= kInt32Upper)
        result -= kUint32Mod;
    else if (result < -kInt32Upper)
        result += kUint32Mod;
    return (int32_t)result;
}

// ServerLua: normalize to signed 32-bit range using pure floating-point math (no UB)
static int b_s32(lua_State* L)
{
    lua_pushnumber(L, (double)double_to_s32(luaL_checknumber(L, 1)));
    return 1;
}

// ServerLua: signed 32-bit multiply without float64 precision loss
static int b_smul(lua_State* L)
{
    int32_t a = double_to_s32(luaL_checknumber(L, 1));
    int32_t b = double_to_s32(luaL_checknumber(L, 2));
    int32_t result = (int32_t)((int64_t)a * (int64_t)b);
    lua_pushnumber(L, (double)result);
    return 1;
}

static const luaL_Reg bitlib[] = {
    {"arshift", b_arshift},
    {"band", b_and},
    {"bnot", b_not},
    {"bor", b_or},
    {"bxor", b_xor},
    {"btest", b_test},
    {"extract", b_extract},
    {"lrotate", b_lrot},
    {"lshift", b_lshift},
    {"replace", b_replace},
    {"rrotate", b_rrot},
    {"rshift", b_rshift},
    {"s32", b_s32},
    {"smul", b_smul},
    {"countlz", b_countlz},
    {"countrz", b_countrz},
    {"byteswap", b_swap},
    {NULL, NULL},
};

int luaopen_bit32(lua_State* L)
{
    luaL_register(L, LUA_BITLIBNAME, bitlib);

    return 1;
}
