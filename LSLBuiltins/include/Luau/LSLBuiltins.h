#pragma once

// ServerLua: builtins.txt as data, the constants the compiler folds and the
// events the runtime dispatches by. Depends on neither the VM nor the
// compiler; the constant folder hook lives in luacode.h and the globals
// pusher in llsl.h.

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace Luau
{

// The one definition of LSL's types, shared by Tailslide, the VM and the
// builtins.txt data here. Must match lscript's numbering!
enum LSLIType : uint8_t
{
    LST_NULL = 0,
    LST_INTEGER = 1,
    LST_FLOATINGPOINT = 2,
    LST_STRING = 3,
    LST_KEY = 4,
    LST_VECTOR = 5,
    LST_QUATERNION = 6,
    LST_LIST = 7,
    // special value so processing can continue without throwing bogus errors
    LST_ERROR = 8,
    LST_MAX = 9,
};

// The type's name as builtins.txt spells it ("void", "rotation"). Null for
// LST_ERROR and anything else the file has no word for.
const char* lslTypeName(LSLIType type);
// LST_ERROR for a name builtins.txt doesn't use
LSLIType lslTypeFromName(const char* name);

struct SLConstant
{
    LSLIType type = LST_ERROR;
    size_t stringLength = 0;

    union
    {
        int32_t valueInteger;
        double valueNumber;
        float valueVector[3];
        float valueQuat[4];
        // Length stored in stringLength
        const char* valueString = nullptr;
    };
};

// Every `const` in the loaded builtins.txt, by name
const std::unordered_map<std::string, SLConstant>& luauSL_constants();
// Null for a name the file doesn't define
const SLConstant* luauSL_find_constant(const char* name);

// One declared parameter of an event or function in builtins.txt
struct SLParam
{
    LSLIType type = LST_ERROR;
    std::string name;
};

// A `type llName( type arg, ... )` line of builtins.txt
struct SLFunctionSignature
{
    // As the file spells it, `ll` prefix included
    std::string name;
    LSLIType returnType = LST_NULL;
    std::vector<SLParam> params;
};

// Every function in the loaded builtins.txt, by name. Pointers into it stay
// valid until the next luauSL_init_global_builtins().
const std::unordered_map<std::string, SLFunctionSignature>& luauSL_functions();
// Null for a name the file doesn't define
const SLFunctionSignature* luauSL_find_function(const char* name);
// The `X` of a `type llDetectedX( integer index )`, the functions that read
// one field of a detected entry. Null for any other function.
const char* luauSL_detected_field(const SLFunctionSignature& signature);

// Events are numbered by their position in builtins.txt, which is also the
// server's enum order and the bit order of the asset header's handler masks.
// These are the ones every builtins.txt is expected to carry, in this order;
// anything appended to the file after them is reachable by index only.
#define LUAU_LSL_EVENTS(X) \
    X(StateEntry, "state_entry") \
    X(StateExit, "state_exit") \
    X(TouchStart, "touch_start") \
    X(Touch, "touch") \
    X(TouchEnd, "touch_end") \
    X(CollisionStart, "collision_start") \
    X(Collision, "collision") \
    X(CollisionEnd, "collision_end") \
    X(LandCollisionStart, "land_collision_start") \
    X(LandCollision, "land_collision") \
    X(LandCollisionEnd, "land_collision_end") \
    X(Timer, "timer") \
    X(Listen, "listen") \
    X(OnRez, "on_rez") \
    X(Sensor, "sensor") \
    X(NoSensor, "no_sensor") \
    X(Control, "control") \
    X(Money, "money") \
    X(Email, "email") \
    X(AtTarget, "at_target") \
    X(NotAtTarget, "not_at_target") \
    X(AtRotTarget, "at_rot_target") \
    X(NotAtRotTarget, "not_at_rot_target") \
    X(RunTimePermissions, "run_time_permissions") \
    X(Changed, "changed") \
    X(Attach, "attach") \
    X(Dataserver, "dataserver") \
    X(LinkMessage, "link_message") \
    X(MovingStart, "moving_start") \
    X(MovingEnd, "moving_end") \
    X(ObjectRez, "object_rez") \
    X(RemoteData, "remote_data") \
    X(HttpResponse, "http_response") \
    X(HttpRequest, "http_request") \
    X(ExperiencePermissions, "experience_permissions") \
    X(TransactionResult, "transaction_result") \
    X(PathUpdate, "path_update") \
    X(ExperiencePermissionsDenied, "experience_permissions_denied") \
    X(LinksetData, "linkset_data") \
    X(GameControl, "game_control") \
    X(OnDeath, "on_death") \
    X(OnDamage, "on_damage") \
    X(FinalDamage, "final_damage")

// The event's number, starting at 1. Plain ints rather than an enum class:
// a builtins.txt may carry events past these, so every API takes an int and
// these are just the names for the ones known at compile time.
namespace LSLEvent
{
enum : int
{
    None = 0,
#define LUAU_LSL_EVENT_ENUM(name, str) name,
    LUAU_LSL_EVENTS(LUAU_LSL_EVENT_ENUM)
#undef LUAU_LSL_EVENT_ENUM
    // One past the last event the names cover
    KnownCount,
};
} // namespace LSLEvent

// The event's bit in a handler mask, zero for an index a mask can't hold
inline uint64_t lslEventBit(int index)
{
    return index >= 1 && index <= 64 ? (uint64_t)1 << (index - 1) : 0;
}

// The same bits by name, for the events the enum knows
namespace LSLEventBit
{
#define LUAU_LSL_EVENT_BIT(name, str) constexpr uint64_t name = (uint64_t)1 << (LSLEvent::name - 1);
LUAU_LSL_EVENTS(LUAU_LSL_EVENT_BIT)
#undef LUAU_LSL_EVENT_BIT
} // namespace LSLEventBit

// Replaces the registry with a builtins.txt's events, in file order. Returns
// false and changes nothing unless the enum's events are all present at their
// positions.
bool setLSLEventNames(const std::vector<std::string>& names);
// In file order, so names[i] is event i + 1. Holds the enum's events until a
// builtins.txt is loaded.
const std::vector<std::string>& getLSLEventNames();
// Zero for a name the registry doesn't know
int lslEventIndex(const char* name);
// Null for an index the registry doesn't know
const char* lslEventName(int index);
// The event's declared parameters. Null for an index the registry doesn't
// know, or one whose name didn't come from a builtins.txt.
const std::vector<SLParam>* lslEventParams(int index);
// Whether the event reports a batch of detected entries, which is to say it
// is declared `event name( integer num_detected )`. False for an index
// lslEventParams() has nothing for.
bool lslEventIsMulti(int index);

} // namespace Luau

// Called once at startup, not thread-safe. Loads the constants and the event
// registry, from the embedded builtins.txt when `builtins_file` is null.
void luauSL_init_global_builtins(const char* builtins_file);
// False until the above has run. An SL VM can't be set up before then.
bool luauSL_builtins_loaded();

// The embedded builtins.txt, NUL-terminated. What a null `builtins_file` loads.
const char* luauSL_default_builtins_text();
