#pragma once

#include <cstdint>

#include "Luau/LSLBuiltins.h"

// Defined once, in LSLBuiltins.h
using Luau::LSLIType;

enum class YieldableStatus : uint8_t {
    OK = 0,
    BAD_NCALLS = 1,
    BAD_CI = 2,
    NOT_LUA = 3,
    INVALID_PC = 4,
    UNSUPPORTED_INSTR = 5,
    // A resumer up the chain can't break
    BAD_RESUMER = 6,
};

#define UTAG_QUATERNION 25
#define UTAG_UUID 26
#define UTAG_DETECTED_EVENT 28
#define UTAG_LLEVENTS 29
#define UTAG_LLTIMERS 30
#define UTAG_STRBUF 31
#define UTAG_OPAQUE_BUFFER 32
// A yieldable C function's slot buffer, see lyieldable.h
#define UTAG_YIELD_STATE 33
// Test-only, see lua_AresTestObject
#define UTAG_ARES_TEST 34

// Passed as the status to a yieldable's continuation to get its ABI version
// back instead of a resume
#define LUA_YIELDABLE_ABI_QUERY (-1)

// Internal global names for event/timer managers (hidden from user code)
#define LLEVENTS_GLOBAL_NAME "/$ LLEvents"
#define LLTIMERS_GLOBAL_NAME "/$ LLTimers"
// Registry keys for host access to event handling
#define LLEVENTS_HANDLEEVENT_KEY "LLEVENTS_HANDLEEVENT"
#define LLEVENTS_TIMER_WRAPPER_GUARD_KEY "LLEVENTS_TIMER_WRAPPER_GUARD"

struct TString;

// Udatas are 16-byte aligned so don't need to pack this, we use 16 no matter what.
typedef struct lua_LSLUUID {
    // If the UUID is compressible, it can be packed into a more compact form
    uint8_t compressed;
    TString *str;
} lua_LSLUUID;

typedef struct lua_DetectedEvent {
    int32_t index;
    bool valid;
    bool can_change_damage;
} lua_DetectedEvent;

// Ugh. Stupid test-only hack so we can test blocks associated with
// features, but without actually having to register a feature.
typedef struct lua_AresTestObject {
    int32_t base;
    int32_t added;
    // Bytes of a block the reader doesn't know, ahead of added's
    uint8_t newer_block;
    // Bytes appended to added's block that the reader doesn't know
    uint8_t newer_tail;
} lua_AresTestObject;

struct LuaTable;
typedef struct lua_LLEvents {
    // to be used with lua_ref(), be sure to un-pin appropriately on destruction.
    // should be a reference to a table of `event_name_str -> {table of handler closures}`
    int handlers_tab_ref;
    // Having an actual pointer is valuable for quick traversal.
    LuaTable * handlers_tab;
} lua_LLEvents;

typedef struct lua_LLTimers {
    // to be used with lua_ref(), be sure to un-pin appropriately on destruction.
    // should be a reference to an array of timer data tables
    int timers_tab_ref;
    // Having an actual pointer is valuable for quick traversal.
    LuaTable * timers_tab;
    // Reference to LLEvents instance for timer integration
    int llevents_ref;
    // Reference to timer wrapper closure for event system integration
    int timer_wrapper_ref;
} lua_LLTimers;

LUA_API int luaSL_pushuuidlstring(lua_State *L, const char *str, size_t len);
LUA_API int luaSL_pushuuidstring(lua_State *L, const char *str);
// Reads a string as leniently as touuid() does: any case, the 35-character
// format, and "" for NULL_KEY. Pushes nothing and returns 0 if it isn't a UUID.
LUA_API int luaSL_trypushuuidlstring(lua_State *L, const char *str, size_t len);
LUA_API int luaSL_pushuuidbytes(lua_State *L, const uint8_t *bytes);
LUA_API int luaSL_pushquaternion(lua_State *L, double x, double y, double z, double s);
LUA_API int luaSL_pushdetectedevent(lua_State *L, int index, bool valid, bool can_change_damage);
// Pushes every constant from the loaded builtins.txt onto _G
LUA_API void luaSL_set_constant_globals(lua_State *L);
/// A `userthread` callback that hands the parent's thread data to a new thread
LUA_API void luaSL_propagatethreaddata(lua_State *LP, lua_State *L);
LUA_API int luaSL_createeventmanager(lua_State *L);
LUA_API int luaSL_createtimermanager(lua_State *L);
LUA_API const char *luaSL_checkuuid(lua_State *L, int num_arg, bool * compressed);
LUA_API const float *luaSL_checkquaternion(lua_State *L, int num_arg);
#define luaSL_pushfloat(L, d) lua_pushnumber((L), (float)(d))
// Truncates to 32-bit space like setintvalue(), LSL integers are 32-bit.
#define luaSL_pushinteger(L, v) lua_pushinteger64((L), (int32_t)(v))
/// push whatever is the native type for this VM
LUA_API int luaSL_pushnativeinteger(lua_State *L, int val);
LUA_API void luaSL_pushindexlike(lua_State *L, int index);
LUA_API int luaSL_checkindexlike(lua_State *L, int index);
LUA_API void luaSL_pushboollike(lua_State *L, int val);
LUA_API uint8_t luaSL_lsl_type(lua_State *L, int idx);
/// Should only be called in an interrupt handler!
LUA_API YieldableStatus luaSL_may_interrupt(lua_State *L);
/// Returns 1 if the function at idx was defined with : syntax (has implicit self parameter), 0 otherwise
LUA_API int luaSL_ismethodstyle(lua_State *L, int idx);

typedef struct lua_TValue TValue;
typedef struct LuaTable LuaTable;
uint8_t lua_lsl_type(const TValue *tv);
int lsl_cast(lua_State *L);
int lsl_cast_list_elem(lua_State *L);
int lsl_cast_list_elem_poszero(lua_State *L);
/// Push the string form of every element of `h` joined by `sep`.
int lsl_list_to_string(lua_State *L, LuaTable *h, const char *sep, size_t sep_len, bool neg_zero);

void conj_quat(float *quat);
void rot_vec(const float *vec, const float *rot, float *res);
void copy_quat(float *dest, const float *src);
void normalize_quaternion(const float* in, float* out);

// Convert double to int32, returning INT32_MIN for NaN, Inf, or out-of-range values.
// Matches Mono's unspecified overflow behavior.
inline int32_t lsl_float_to_int(double nval)
{
    constexpr double kMaxInt32 = 2147483648.0;
    if (nval >= -kMaxInt32 && nval < kMaxInt32)
    {
        return (int32_t)nval;
    }
    // NaN, Inf, or out-of-range
    return INT32_MIN;
}
