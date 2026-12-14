#include "HarnessSim.h"

#include "lua.h"
#include "lualib.h"
#include "luacode.h"
#include "llsl.h"

#include "Luau/Common.h"
#include "Luau/Compiler.h"
#include "Luau/FileUtils.h"
#include "Luau/LSLBuiltins.h"
#include "Luau/ReplRequirer.h"
#include "Luau/Variant.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

using namespace Luau::Executor;
using Luau::SLFunctionSignature;
using Luau::SLParam;

namespace
{

// Same limits as the sim (MAX_EVENTS_IN_QUEUE, LSLL_MAX_DETECTS)
constexpr size_t kMaxQueuedEvents = 64;
constexpr size_t kMaxDetected = 8;
// Below this there is no point opening a window (indra's F_APPROXIMATELY_ZERO)
constexpr double kMinQuanta = 1e-5;

constexpr const char* kScriptHandleType = "HarnessScript";
// Userdata tags for the manager VM's handles, from the top of the range to
// stay clear of the UTAG_* the VM hands out from the bottom
constexpr int kScriptHandleTag = LUA_UTAG_LIMIT - 1;
constexpr int kSimHandleTag = LUA_UTAG_LIMIT - 2;
constexpr const char* kSimHandleType = "HarnessSim";
constexpr const char* kNullKey = "00000000-0000-0000-0000-000000000000";

// The only thing that crosses between the manager VM and a script VM
struct HarnessValue
{
    struct Key
    {
        std::string v;
    };

    struct Vector
    {
        float x, y, z;
    };

    struct Rotation
    {
        float x, y, z, s;
    };

    using List = std::vector<HarnessValue>;

    std::variant<std::monostate, bool, int32_t, double, std::string, Key, Vector, Rotation, List> v;
};

const char* value_type_name(const HarnessValue& value)
{
    return std::visit(
        Luau::overloaded{
            [](std::monostate) { return "nil"; },
            [](bool) { return "boolean"; },
            [](int32_t) { return "integer"; },
            [](double) { return "number"; },
            [](const std::string&) { return "string"; },
            [](const HarnessValue::Key&) { return "key"; },
            [](const HarnessValue::Vector&) { return "vector"; },
            [](const HarnessValue::Rotation&) { return "rotation"; },
            [](const HarnessValue::List&) { return "list"; },
        },
        value.v
    );
}

// Never raises, so it is safe on a VM the caller isn't running under
bool read_value(lua_State* L, int idx, HarnessValue& out, std::string& error, bool in_list = false)
{
    idx = lua_absindex(L, idx);
    switch (lua_type(L, idx))
    {
    case LUA_TNIL:
        out.v = std::monostate{};
        return true;
    case LUA_TBOOLEAN:
        out.v = lua_toboolean(L, idx) != 0;
        return true;
    case LUA_TINTEGER:
        out.v = (int32_t)lua_tointeger64(L, idx, nullptr);
        return true;
    case LUA_TNUMBER:
        out.v = lua_tonumber(L, idx);
        return true;
    case LUA_TSTRING:
    {
        size_t len = 0;
        const char* str = lua_tolstring(L, idx, &len);
        out.v = std::string(str, len);
        return true;
    }
    case LUA_TVECTOR:
    {
        const float* vec = lua_tovector(L, idx);
        out.v = HarnessValue::Vector{vec[0], vec[1], vec[2]};
        return true;
    }
    case LUA_TUSERDATA:
    {
        int tag = lua_userdatatag(L, idx);
        if (tag == UTAG_QUATERNION)
        {
            const float* quat = luaSL_checkquaternion(L, idx);
            out.v = HarnessValue::Rotation{quat[0], quat[1], quat[2], quat[3]};
            return true;
        }
        if (tag == UTAG_UUID)
        {
            // The stored form may be compressed, the string form never is
            size_t len = 0;
            const char* str = luaL_tolstring(L, idx, &len);
            out.v = HarnessValue::Key{std::string(str, len)};
            lua_pop(L, 1);
            return true;
        }
        break;
    }
    case LUA_TTABLE:
    {
        if (in_list)
        {
            error = "lists cannot nest";
            return false;
        }
        HarnessValue::List list(lua_objlen(L, idx));
        for (size_t i = 0; i < list.size(); ++i)
        {
            lua_rawgeti(L, idx, (int)i + 1);
            bool ok = read_value(L, -1, list[i], error, true);
            lua_pop(L, 1);
            if (!ok)
                return false;
        }
        out.v = std::move(list);
        return true;
    }
    default:
        break;
    }

    error = std::string("a ") + luaL_typename(L, idx) + " cannot cross between the manager and a script";
    return false;
}

void push_value(lua_State* L, const HarnessValue& value)
{
    luaL_checkstack(L, 3, "harness value");
    std::visit(
        Luau::overloaded{
            [&](std::monostate) { lua_pushnil(L); },
            [&](bool b) { lua_pushboolean(L, b); },
            [&](int32_t i) { luaSL_pushnativeinteger(L, i); },
            [&](double d) { lua_pushnumber(L, d); },
            [&](const std::string& str) { lua_pushlstring(L, str.data(), str.size()); },
            [&](const HarnessValue::Key& key) { luaSL_pushuuidlstring(L, key.v.data(), key.v.size()); },
            [&](const HarnessValue::Vector& vec) { lua_pushvector(L, vec.x, vec.y, vec.z); },
            [&](const HarnessValue::Rotation& rot) { luaSL_pushquaternion(L, rot.x, rot.y, rot.z, rot.s); },
            [&](const HarnessValue::List& list) {
                lua_createtable(L, (int)list.size(), 0);
                for (size_t i = 0; i < list.size(); ++i)
                {
                    push_value(L, list[i]);
                    lua_rawseti(L, -2, (int)i + 1);
                }
            },
        },
        value.v
    );
}

// Rewrites `value` into the alternative push_value() needs for a declared
// type. With `bool_is_integer` off a boolean offered as an integer is kept,
// which is what SLua's ll functions hand back for truth values.
bool coerce_value(HarnessValue& value, LSLIType type, bool bool_is_integer, std::string& error)
{
    switch (type)
    {
    case Luau::LST_NULL:
        value.v = std::monostate{};
        return true;
    case Luau::LST_INTEGER:
        if (std::holds_alternative<int32_t>(value.v))
            return true;
        if (const bool* b = std::get_if<bool>(&value.v))
        {
            if (bool_is_integer)
                value.v = (int32_t)*b;
            return true;
        }
        if (const double* d = std::get_if<double>(&value.v))
        {
            if (*d != floor(*d) || *d < -2147483648.0 || *d > 2147483647.0)
            {
                error = "number is not a 32-bit integer";
                return false;
            }
            value.v = (int32_t)*d;
            return true;
        }
        break;
    case Luau::LST_FLOATINGPOINT:
        if (const int32_t* i = std::get_if<int32_t>(&value.v))
        {
            value.v = (double)*i;
            return true;
        }
        if (const double* d = std::get_if<double>(&value.v))
        {
            value.v = (double)(float)*d;
            return true;
        }
        break;
    case Luau::LST_STRING:
        if (std::holds_alternative<std::string>(value.v))
            return true;
        if (HarnessValue::Key* key = std::get_if<HarnessValue::Key>(&value.v))
        {
            std::string str = std::move(key->v);
            value.v = std::move(str);
            return true;
        }
        break;
    case Luau::LST_KEY:
        if (std::holds_alternative<HarnessValue::Key>(value.v))
            return true;
        if (std::string* str = std::get_if<std::string>(&value.v))
        {
            HarnessValue::Key key{std::move(*str)};
            value.v = std::move(key);
            return true;
        }
        break;
    case Luau::LST_VECTOR:
        if (std::holds_alternative<HarnessValue::Vector>(value.v))
            return true;
        break;
    case Luau::LST_QUATERNION:
        if (std::holds_alternative<HarnessValue::Rotation>(value.v))
            return true;
        break;
    case Luau::LST_LIST:
        if (std::holds_alternative<HarnessValue::List>(value.v))
            return true;
        break;
    default:
        break;
    }

    const char* type_name = Luau::lslTypeName(type);
    error = std::string("expected ") + (type_name ? type_name : "?") + ", got " + value_type_name(value);
    return false;
}

HarnessValue default_value(LSLIType type)
{
    switch (type)
    {
    case Luau::LST_INTEGER:
        return {(int32_t)0};
    case Luau::LST_FLOATINGPOINT:
        return {0.0};
    case Luau::LST_STRING:
        return {std::string()};
    case Luau::LST_KEY:
        return {HarnessValue::Key{kNullKey}};
    case Luau::LST_VECTOR:
        return {HarnessValue::Vector{0.0f, 0.0f, 0.0f}};
    case Luau::LST_QUATERNION:
        return {HarnessValue::Rotation{0.0f, 0.0f, 0.0f, 1.0f}};
    case Luau::LST_LIST:
        return {HarnessValue::List{}};
    default:
        return {};
    }
}

// A detected record is keyed by what follows this in the ll function that
// reads the field: `TouchFace` is what ll.DetectedTouchFace() returns.
constexpr const char* kDetectedPrefix = "llDetected";

using DetectedRecord = std::unordered_map<std::string, HarnessValue>;

// LLScriptDetectedList: posts accumulate in `working` and move to `cb` when
// the event is raised, where they stay put for the handler to read
struct DetectedList
{
    std::vector<DetectedRecord> working;
    std::vector<DetectedRecord> cb;
};

struct QueuedEvent
{
    int event = Luau::LSLEvent::None;
    std::vector<HarnessValue> args;
};

struct ScriptStats
{
    uint64_t slices = 0;
    uint64_t preemptions = 0;
    uint64_t dropped_events = 0;
    double sleep = 0.0;
};

struct LogEntry
{
    LogLevel level = LogLevel::Info;
    double time = 0.0;
    std::string source;
    std::string message;
};

const char* log_level_name(LogLevel level)
{
    switch (level)
    {
    case LogLevel::Debug:
        return "debug";
    case LogLevel::Info:
        return "info";
    case LogLevel::Warn:
        return "warn";
    case LogLevel::Error:
        return "error";
    }
    return "unknown";
}

const char* fault_kind_name(FaultKind kind)
{
    switch (kind)
    {
    case FaultKind::None:
        return "none";
    case FaultKind::Runtime:
        return "runtime";
    case FaultKind::OutOfMemory:
        return "out_of_memory";
    case FaultKind::Timeout:
        return "timeout";
    case FaultKind::UnexpectedYield:
        return "unexpected_yield";
    default:
        return "unknown";
    }
}

class Sim;

// Plays LLScriptData: the host state around one executor
class HarnessScript final : public Script
{
public:
    HarnessScript(const std::shared_ptr<IImage>& image, const ScriptConfig& config)
        : Script(image, config)
        , mName(config.scriptId ? config.scriptId : "")
    {
    }

    static HarnessScript* of(lua_State* L)
    {
        return static_cast<HarnessScript*>(Script::fromLuaState(L));
    }

    // The sim that provisioned this script
    Sim& sim() const;

    // One scheduler visit, LLScriptData::runInternal(). True if a window opened.
    bool run(double quanta);

    bool postEvent(int event, std::vector<HarnessValue> args);
    bool postDetected(int event, std::vector<DetectedRecord> records);
    void setTimerEvent(double interval);
    void addSleep(double seconds);
    void clearHostState();

    // Whether a visit would find anything to raise or dispatch. Never true of
    // a faulted script, and says nothing of a sleep or an armed timer.
    bool hasPending() const;
    // When run() next has something to do, infinity if it never will unprompted
    double nextWake(double now) const;
    const char* statusName() const;

    std::string mName;
    ScriptStats mStats;
    int mHandleRef = LUA_NOREF;
    bool mFaultReported = false;
    // CB list of the detected event whose handler is in flight
    const std::vector<DetectedRecord>* mActiveDetected = nullptr;

private:
    bool stepOnce();
    void raiseActiveEvents(double now);
    // Whether `event` is queued or being handled
    bool isEventPending(int event) const;
    // Whether a run window opened now would have something to dispatch
    bool hasDispatchable() const;

    static void pushQueuedArgs(lua_State* handler, void* ctx);

    std::deque<QueuedEvent> mQueue;
    std::unordered_map<int, DetectedList> mDetected;

    double mSleepStart = 0.0;
    double mTimerInterval = 0.0;
    double mTimerStart = 0.0;
    double mTimerCorrection = 0.0;
    double mFrameTimeCorrection = 0.0;
};

// What the manager VM's userdata hold. Each one leads back to its sim, so
// nothing has to find it through a global.
struct SimHandle
{
    Sim* sim;
};

struct ScriptHandle
{
    HarnessScript* script;
};

struct SimOptions
{
    double quanta = 0.0;
    int optimization_level = 1;
    // No manager VM, one script driven from C++: sleeps are banked rather
    // than waited out and output goes straight to stdout
    bool standalone = false;
};

// The provisioner is a base so that anything provisioned from it, script or
// environment, leads back here
class Sim final : public Provisioner<HarnessScript>
{
public:
    Sim(const HostCallbacks& callbacks, const SimOptions& options);
    ~Sim();

    static Sim& of(IProvisioner& provisioner)
    {
        return static_cast<Sim&>(provisioner);
    }

    int runManager(const char* path);
    // Runs the script at `path` until it goes idle, then `window_bench`
    // windows of its moving_start handler if that is non-zero
    int runStandalone(const char* path, size_t window_bench);

    void populateEnvironment(IEnvironment& environment, lua_State* L);
    int callDefine(lua_State* L, HarnessScript& script, const SLFunctionSignature& signature, bool compat);
    void output(HarnessScript& script, const char* text);
    void reportFault(HarnessScript& script);

    const bool mStandalone;
    // The script whose run window is open, if any
    HarnessScript* mWindowScript = nullptr;

private:
    static int sim_spawn(lua_State* L);
    static int sim_define(lua_State* L);
    static int sim_step(lua_State* L);
    static int sim_run_for(lua_State* L);
    static int sim_run_until_idle(lua_State* L);
    static int sim_time(lua_State* L);

    static int script_index(lua_State* L);
    static int script_post(lua_State* L);
    static int script_sleep(lua_State* L);
    static int script_fault(lua_State* L);
    static int script_used_memory(lua_State* L);
    static int script_reset(lua_State* L);
    static int script_remove(lua_State* L);
    static int script_stats(lua_State* L);

    void setupManager();
    std::shared_ptr<IImage> getImage(const std::string& path, std::string& error);
    // Null with `error` holding the whole message. `config.scriptId` is
    // replaced by `name`.
    std::shared_ptr<HarnessScript> spawn(const std::string& path, const std::string& name, ScriptConfig config, std::string& error);
    // Pushes the script's handle on the manager VM's main thread
    void pushHandle(HarnessScript& script);
    // Pushes what the scripts said and which of them faulted since the last
    // call, oldest first, as the array every stepping call returns last
    int pushEvents(lua_State* L);

    // What one sim:step() does: visits every script once in spawn order.
    // True if any script ran.
    bool runStep();
    // When a run of steps stops: whichever of these comes first
    struct StepLimits
    {
        size_t steps = std::numeric_limits<size_t>::max();
        double seconds = std::numeric_limits<double>::infinity();
        bool until_idle = false;
        // Sleep to the next due time after a step that ran nothing
        bool wait = true;
    };
    struct StepResult
    {
        bool ran = false;
        bool idle = false;
    };
    // The one stepping loop
    StepResult runSteps(const StepLimits& limits);
    void runUntilIdle();
    int benchWindows(HarnessScript& script, size_t count);
    // Raises in `L` when called from a sim:define function, which runs with
    // a script's window open
    void requireOutsideWindow(lua_State* L, const char* what);
    double nextDue(double now) const;
    bool allIdle() const;

    // Indexed by is_lsl
    std::shared_ptr<IEnvironment> mEnvironments[2];

    struct CachedImage
    {
        std::string asset;
        std::shared_ptr<IImage> image;
    };
    std::unordered_map<std::string, CachedImage> mImages;
    std::vector<std::shared_ptr<HarnessScript>> mScripts;

    double mQuanta = 0.0;
    int mOptimizationLevel = 1;

    lua_State* mManager = nullptr;
    lua_SLRuntimeState mManagerRuntime;

    int mDefinesRef = LUA_NOREF;

    struct Event
    {
        enum class Type
        {
            Output,
            Fault,
            Log,
        };
        Type type = Type::Output;
        // Scripts can't be removed mid-step, so this outlives the event.
        // None for a log line, which only has the engine's name for its source.
        int handle_ref = LUA_NOREF;
        double time = 0.0;
        // What was printed, the fault's message, or the log line
        std::string text;
        // The fault's kind or the log level
        std::string label;
        std::string source;
    };
    std::vector<Event> mEvents;

    // Under a manager the engine's log lines wait here for the next stepping
    // call to hand over. Locked because the watchdog thread logs too.
    static void log_cb(LogLevel level, const char* source, const char* message);
    std::vector<LogEntry> takeLogEntries();
    LogCallback mPreviousLogCallback = nullptr;
    std::mutex mLogMutex;
    std::vector<LogEntry> mLogEntries;
};

// ---------------------------------------------------------------------------
// HarnessScript
// ---------------------------------------------------------------------------

Sim& HarnessScript::sim() const
{
    return Sim::of(getProvisioner());
}

bool HarnessScript::isEventPending(int event) const
{
    if (getCurrentHandler() & Luau::lslEventBit(event))
        return true;
    for (const QueuedEvent& queued : mQueue)
    {
        if (queued.event == event)
            return true;
    }
    return false;
}

bool HarnessScript::hasDispatchable() const
{
    constexpr uint64_t state_events = Luau::LSLEventBit::StateEntry | Luau::LSLEventBit::StateExit;
    return isHandlerActive() || !mQueue.empty() || isStateChangePending() || (getCurrentEvents() & state_events) != 0;
}

bool HarnessScript::hasPending() const
{
    if (getFaultKind() != FaultKind::None)
        return false;
    if (hasDispatchable())
        return true;
    // Detected entries the next visit will raise an event for
    for (const auto& entry : mDetected)
    {
        if (!entry.second.working.empty())
            return true;
    }
    return false;
}

double HarnessScript::nextWake(double now) const
{
    if (getFaultKind() != FaultKind::None)
        return std::numeric_limits<double>::infinity();

    double ready = now;
    if (getSleep() > 0.0f)
        ready = std::max(now, mSleepStart + (double)getSleep());

    if (hasPending())
        return ready;
    if (mTimerInterval > 0.0 && (getEventHandlers() & Luau::LSLEventBit::Timer))
        return std::max(ready, mTimerStart + mTimerInterval - mTimerCorrection);
    return std::numeric_limits<double>::infinity();
}

const char* HarnessScript::statusName() const
{
    if (getFaultKind() != FaultKind::None)
        return "faulted";
    if (getSleep() > 0.0f)
        return "sleeping";
    return hasPending() ? "running" : "idle";
}

// LLScriptData::addEvent()
bool HarnessScript::postEvent(int event, std::vector<HarnessValue> args)
{
    if (getFaultKind() != FaultKind::None)
        return false;
    const uint64_t bit = Luau::lslEventBit(event);
    if (eventHandlersKnown() && !(getEventHandlers() & bit))
        return false;
    if (mQueue.size() >= kMaxQueuedEvents)
    {
        ++mStats.dropped_events;
        return false;
    }

    mQueue.push_back(QueuedEvent{event, std::move(args)});
    setCurrentEvents(getCurrentEvents() | bit);
    return true;
}

bool HarnessScript::postDetected(int event, std::vector<DetectedRecord> records)
{
    if (getFaultKind() != FaultKind::None)
        return false;

    DetectedList& list = mDetected[event];
    bool all_fit = true;
    for (DetectedRecord& record : records)
    {
        if (list.working.size() >= kMaxDetected)
        {
            all_fit = false;
            break;
        }
        list.working.push_back(std::move(record));
    }
    return all_fit;
}

void HarnessScript::setTimerEvent(double interval)
{
    mTimerInterval = interval > 0.0 ? interval : 0.0;
    mTimerStart = lua_clock();
    mTimerCorrection = 0.0;
}

void HarnessScript::addSleep(double seconds)
{
    if (seconds <= 0.0)
        return;
    // Sleeps are served from the start of the run that asked for them, and
    // nothing has run to set that if the manager is asking from outside
    if (getSleep() <= 0.0f && sim().mWindowScript != this)
        mSleepStart = lua_clock();
    setSleep(getSleep() + (float)seconds);
}

void HarnessScript::clearHostState()
{
    mQueue.clear();
    mDetected.clear();
    mActiveDetected = nullptr;
    mTimerInterval = 0.0;
    mTimerCorrection = 0.0;
    mFrameTimeCorrection = 0.0;
    mFaultReported = false;
    setSleep(0.0f);
}

// The coalesced events of runInternal(): raised here rather than when
// posted, and never while one is already queued or being handled
void HarnessScript::raiseActiveEvents(double now)
{
    const uint64_t handlers = getEventHandlers();

    // handleTimer()
    if (mTimerInterval > 0.0 && (handlers & Luau::LSLEventBit::Timer) && !isEventPending(Luau::LSLEvent::Timer))
    {
        double elapsed = now - mTimerStart;
        double event_time = mTimerInterval - mTimerCorrection;
        if (elapsed >= event_time)
        {
            mTimerCorrection = elapsed - event_time;
            // More than a full interval off, just start over
            if (mTimerCorrection > mTimerInterval)
                mTimerCorrection = 0.0;
            mTimerStart = now;
            postEvent(Luau::LSLEvent::Timer, {});
        }
    }

    // handleTouches() and friends
    for (auto& [event, list] : mDetected)
    {
        if (list.working.empty() || isEventPending(event))
            continue;
        list.cb = std::move(list.working);
        list.working.clear();
        if (handlers & Luau::lslEventBit(event))
            postEvent(event, {HarnessValue{(int32_t)list.cb.size()}});
    }
}

void HarnessScript::pushQueuedArgs(lua_State* handler, void* ctx)
{
    const auto* args = static_cast<const std::vector<HarnessValue>*>(ctx);
    for (const HarnessValue& arg : *args)
        push_value(handler, arg);
}

// LLScriptExecute::runInstructions(): one resume, state step or queued event.
// False once the window has nothing more to do.
bool HarnessScript::stepOnce()
{
    RunResult result;
    if (isHandlerActive())
    {
        result = resumeEventHandler();
    }
    else
    {
        // A state change blows away whatever was pending for the old state
        if (isStateChangePending())
        {
            mQueue.clear();
            for (auto& entry : mDetected)
                entry.second.working.clear();
        }

        int event = harness_next_state_event(*this);
        if (event != Luau::LSLEvent::None)
        {
            result = callEventHandler(event, nullptr);
        }
        else
        {
            for (;;)
            {
                if (mQueue.empty())
                    return false;
                QueuedEvent queued = std::move(mQueue.front());
                mQueue.pop_front();

                // The handler may have gone away since this was queued
                if (eventHandlersKnown() && !(getEventHandlers() & Luau::lslEventBit(queued.event)))
                    continue;

                auto detected = mDetected.find(queued.event);
                mActiveDetected = detected != mDetected.end() ? &detected->second.cb : nullptr;
                result = callEventHandler(queued.event, pushQueuedArgs, &queued.args);
                break;
            }
        }
    }

    ++mStats.slices;
    switch (result.status)
    {
    case HandlerRunStatus::Preempted:
        ++mStats.preemptions;
        return false;
    case HandlerRunStatus::Ok:
    case HandlerRunStatus::StateChange:
    case HandlerRunStatus::NotRun:
        mActiveDetected = nullptr;
        return !isYieldDue() && getSleep() <= 0.0f;
    default:
        mActiveDetected = nullptr;
        return false;
    }
}

bool HarnessScript::run(double quanta)
{
    if (getFaultKind() != FaultKind::None)
        return false;

    Sim& sim = this->sim();
    double now = lua_clock();
    float pending_sleep = getSleep();
    if (pending_sleep > 0.0f)
    {
        if (!sim.mStandalone && now - mSleepStart <= (double)pending_sleep)
            return false;
        mStats.sleep += pending_sleep;
        setSleep(0.0f);
    }
    mSleepStart = now;

    raiseActiveEvents(now);

    // An overrun comes out of the next visit, mFrameTimeCorrection in the sim
    double adjusted_quanta = quanta - mFrameTimeCorrection;
    bool ran = false;
    if (adjusted_quanta > kMinQuanta && hasDispatchable())
    {
        ran = true;
        sim.mWindowScript = this;
        {
            RunWindow window(*this, adjusted_quanta);
            while (stepOnce())
            {
            }
        }
        sim.mWindowScript = nullptr;
    }

    double elapsed = lua_clock() - now;
    mFrameTimeCorrection = std::clamp(elapsed - quanta, 0.0, quanta);

    if (getFaultKind() != FaultKind::None && !mFaultReported)
    {
        mFaultReported = true;
        sim.reportFault(*this);
    }
    return ran;
}

// ---------------------------------------------------------------------------
// Natives for the sandboxed scripts
// ---------------------------------------------------------------------------

// The builtins.txt function a native stands in for, named by the upvalue at
// `upvalue` and looked up on every call so nothing in the VM points into
// the registry
const SLFunctionSignature& check_signature(lua_State* L, int upvalue)
{
    const char* name = lua_tostring(L, lua_upvalueindex(upvalue));
    const SLFunctionSignature* signature = Luau::luauSL_find_function(name);
    if (signature == nullptr)
        luaL_error(L, "%s is no longer in builtins.txt", name ? name : "?");
    return *signature;
}

// Upvalues: compat flag, builtins.txt name
int ll_trampoline(lua_State* L)
{
    bool compat = lua_toboolean(L, lua_upvalueindex(1)) != 0;
    const SLFunctionSignature& signature = check_signature(L, 2);
    HarnessScript* script = HarnessScript::of(L);
    if (script == nullptr)
        luaL_error(L, "%s called outside a script", signature.name.c_str());
    return script->sim().callDefine(L, *script, signature, compat);
}

// Upvalues: compat flag (where luaSL_checkindexlike() looks for it),
// builtins.txt name
int ll_detected(lua_State* L)
{
    int index = luaSL_checkindexlike(L, 1);
    const SLFunctionSignature& signature = check_signature(L, 2);
    const char* field = Luau::luauSL_detected_field(signature);
    LUAU_ASSERT(field != nullptr);

    HarnessScript* script = HarnessScript::of(L);
    const std::vector<DetectedRecord>* records = script != nullptr ? script->mActiveDetected : nullptr;
    if (records != nullptr && index >= 0 && (size_t)index < records->size())
    {
        const DetectedRecord& record = (*records)[index];
        auto found = record.find(field);
        if (found != record.end())
        {
            push_value(L, found->second);
            return 1;
        }
    }

    push_value(L, default_value(signature.returnType));
    return 1;
}

void set_timer_event_cb(lua_State* L, double interval)
{
    if (HarnessScript* script = HarnessScript::of(L))
        script->setTimerEvent(interval);
}

int ll_set_timer_event(lua_State* L)
{
    set_timer_event_cb(L, luaL_checknumber(L, 1));
    return 0;
}

int ll_owner_say(lua_State* L)
{
    const char* text = luaL_checkstring(L, 1);
    if (HarnessScript* script = HarnessScript::of(L))
        script->sim().output(*script, text);
    return 0;
}

int script_print(lua_State* L)
{
    std::string text;
    int nargs = lua_gettop(L);
    for (int i = 1; i <= nargs; ++i)
    {
        size_t len = 0;
        const char* str = luaL_tolstring(L, i, &len);
        if (i > 1)
            text += '\t';
        text.append(str, len);
        lua_pop(L, 1);
    }
    if (HarnessScript* script = HarnessScript::of(L))
        script->sim().output(*script, text.c_str());
    return 0;
}

// Keeps the handler register current, as the sim's host does
bool handler_registration_cb(lua_State* L, const char* event_name, bool registered)
{
    uint64_t bit = Luau::lslEventBit(Luau::lslEventIndex(event_name));
    if (bit == 0)
        return false;
    Script* script = Script::fromLuaState(L);
    LUAU_ASSERT(script != nullptr);
    uint64_t handlers = script->getEventHandlers();
    script->setEventHandlers(registered ? handlers | bit : handlers & ~bit);
    return true;
}

void populate_environment_cb(IEnvironment& environment, lua_State* L)
{
    Sim::of(environment.getProvisioner()).populateEnvironment(environment, L);
}

// ---------------------------------------------------------------------------
// Sim
// ---------------------------------------------------------------------------

HostCallbacks make_sim_callbacks(HostCallbacks callbacks)
{
    callbacks.populateEnvironment = populate_environment_cb;
    callbacks.setTimerEventCb = set_timer_event_cb;
    callbacks.eventHandlerRegistrationCb = handler_registration_cb;
    return callbacks;
}

Sim::Sim(const HostCallbacks& callbacks, const SimOptions& options)
    : Provisioner<HarnessScript>(make_sim_callbacks(callbacks))
    , mStandalone(options.standalone)
    , mQuanta(options.quanta)
    , mOptimizationLevel(options.optimization_level)
{
    if (!mStandalone)
    {
        setupManager();
        mPreviousLogCallback = logCallback();
        logCallbackContext() = this;
        logCallback() = log_cb;
    }
}

Sim::~Sim()
{
    if (!mStandalone)
    {
        logCallback() = mPreviousLogCallback;
        logCallbackContext() = nullptr;
        // Whatever no stepping call was left to hand over
        for (const LogEntry& entry : takeLogEntries())
            fprintf(stderr, "[%s] %s: %s\n", log_level_name(entry.level), entry.source.c_str(), entry.message.c_str());
    }

    mScripts.clear();
    if (mManager != nullptr)
        lua_close(mManager);
}

void Sim::log_cb(LogLevel level, const char* source, const char* message)
{
    auto* sim = static_cast<Sim*>(logCallbackContext());
    if (sim == nullptr)
        return;

    LogEntry entry;
    entry.level = level;
    entry.time = lua_clock();
    entry.source = source;
    entry.message = message;

    std::lock_guard<std::mutex> lock(sim->mLogMutex);
    sim->mLogEntries.push_back(std::move(entry));
}

std::vector<LogEntry> Sim::takeLogEntries()
{
    std::lock_guard<std::mutex> lock(mLogMutex);
    std::vector<LogEntry> entries = std::move(mLogEntries);
    mLogEntries.clear();
    return entries;
}

void Sim::populateEnvironment(IEnvironment& environment, lua_State* L)
{
    const bool is_lsl = environment.isLSL();
    harness_populate_environment(environment, L);

    struct LLTable
    {
        const char* name;
        bool compat;
    };
    // LSL's `ll` has the 0-based index semantics SLua keeps in `llcompat`
    const LLTable tables[] = {{"ll", is_lsl}, {"llcompat", true}};

    for (const LLTable& table : tables)
    {
        lua_getglobal(L, table.name);
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }

        lua_pushcfunction(L, ll_owner_say, "OwnerSay");
        lua_rawsetfield(L, -2, "OwnerSay");

        lua_pushcfunction(L, ll_set_timer_event, "SetTimerEvent");
        lua_rawsetfield(L, -2, "SetTimerEvent");

        // The test library's version takes the process down
        lua_pushnil(L);
        lua_rawsetfield(L, -2, "Die");

        for (const auto& [name, signature] : Luau::luauSL_functions())
        {
            if (name.size() <= 2 || name.compare(0, 2, "ll") != 0)
                continue;
            const char* short_name = name.c_str() + 2;

            // These read the detected records, over whatever the test library has
            const bool detected = Luau::luauSL_detected_field(signature) != nullptr;
            lua_rawgetfield(L, -1, short_name);
            bool present = !lua_isnil(L, -1);
            lua_pop(L, 1);
            if (present && !detected)
                continue;

            lua_pushboolean(L, table.compat);
            lua_pushlstring(L, name.data(), name.size());
            lua_pushcclosure(L, detected ? ll_detected : ll_trampoline, short_name, 2);
            lua_rawsetfield(L, -2, short_name);
        }

        lua_pop(L, 1);
    }

    lua_pushcfunction(L, script_print, "print");
    lua_setglobal(L, "print");
}

int Sim::callDefine(lua_State* L, HarnessScript& script, const SLFunctionSignature& signature, bool compat)
{
    const char* short_name = signature.name.c_str() + 2;
    // Null when there is no manager to have defined anything. Defines run on
    // the manager VM's main thread, which is otherwise idle.
    lua_State* M = mManager;
    if (M == nullptr)
        luaL_error(L, "ll.%s is not implemented in this harness", short_name);

    const int nparams = (int)signature.params.size();
    if (lua_gettop(L) < nparams)
        luaL_error(L, "ll.%s expects %d arguments, got %d", short_name, nparams, lua_gettop(L));

    std::string error;
    std::vector<HarnessValue> args(nparams);
    for (int i = 0; i < nparams; ++i)
    {
        const SLParam& param = signature.params[i];
        LSLIType type = param.type;
        // The id of a link message is rarely a real uuid, and the manager's
        // VM can't hold a key that isn't one. See script_post() for the way back.
        if (i == 3 && signature.name == "llMessageLinked")
            type = Luau::LST_STRING;
        if (!read_value(L, i + 1, args[i], error) || !coerce_value(args[i], type, false, error))
            luaL_error(L, "ll.%s argument %d (%s): %s", short_name, i + 1, param.name.c_str(), error.c_str());
    }

    const int base = lua_gettop(M);
    lua_checkstack(M, nparams + 4);

    lua_getref(M, mDefinesRef);
    lua_rawgetfield(M, -1, short_name);
    if (lua_isnil(M, -1))
    {
        lua_settop(M, base);
        luaL_error(L, "ll.%s is not implemented in this harness", short_name);
    }

    pushHandle(script);
    for (const HarnessValue& arg : args)
        push_value(M, arg);

    const bool returns = signature.returnType != Luau::LST_NULL;
    if (lua_pcall(M, nparams + 1, returns ? 1 : 0, 0) != LUA_OK)
    {
        const char* message = lua_tostring(M, -1);
        error = message ? message : "error in manager function";
        lua_settop(M, base);
        luaL_error(L, "ll.%s: %s", short_name, error.c_str());
    }
    if (!returns)
    {
        lua_settop(M, base);
        return 0;
    }

    HarnessValue result;
    bool ok = read_value(M, -1, result, error);
    lua_settop(M, base);
    if (!ok || !coerce_value(result, signature.returnType, script.isLSL() || compat, error))
        luaL_error(L, "ll.%s return value: %s", short_name, error.c_str());

    push_value(L, result);
    return 1;
}

void Sim::pushHandle(HarnessScript& script)
{
    lua_getref(mManager, script.mHandleRef);
}

void Sim::output(HarnessScript& script, const char* text)
{
    if (mStandalone)
    {
        printf("%s\n", text);
        return;
    }

    Event event;
    event.handle_ref = script.mHandleRef;
    event.time = lua_clock();
    event.text = text;
    mEvents.push_back(std::move(event));
}

void Sim::reportFault(HarnessScript& script)
{
    if (mStandalone)
    {
        fprintf(stderr, "Fault: %s\n", harness_fault_text(script).c_str());
        return;
    }

    Event event;
    event.handle_ref = script.mHandleRef;
    event.time = lua_clock();
    event.type = Event::Type::Fault;
    event.label = fault_kind_name(script.getFaultKind());
    event.text = harness_fault_text(script);
    mEvents.push_back(std::move(event));
}

int Sim::pushEvents(lua_State* L)
{
    std::vector<Event> events = std::move(mEvents);
    mEvents.clear();

    for (LogEntry& entry : takeLogEntries())
    {
        Event event;
        event.type = Event::Type::Log;
        event.time = entry.time;
        event.label = log_level_name(entry.level);
        event.source = std::move(entry.source);
        event.text = std::move(entry.message);
        events.push_back(std::move(event));
    }
    std::stable_sort(events.begin(), events.end(), [](const Event& a, const Event& b) {
        return a.time < b.time;
    });

    static const char* const type_names[] = {"output", "fault", "log"};
    // What each type calls its label, for those that have one
    static const char* const label_fields[] = {nullptr, "kind", "level"};

    lua_createtable(L, (int)events.size(), 0);
    int index = 0;
    for (const Event& event : events)
    {
        lua_createtable(L, 0, 6);

        lua_pushstring(L, type_names[(int)event.type]);
        lua_setfield(L, -2, "type");

        lua_pushnumber(L, event.time);
        lua_setfield(L, -2, "time");

        lua_pushlstring(L, event.text.data(), event.text.size());
        lua_setfield(L, -2, "text");

        if (const char* label_field = label_fields[(int)event.type])
        {
            lua_pushlstring(L, event.label.data(), event.label.size());
            lua_setfield(L, -2, label_field);
        }

        if (event.type == Event::Type::Log)
        {
            lua_pushlstring(L, event.source.data(), event.source.size());
            lua_setfield(L, -2, "source");
        }
        else
        {
            lua_getref(L, event.handle_ref);
            lua_setfield(L, -2, "script");
        }

        lua_rawseti(L, -2, ++index);
    }
    return 1;
}

std::shared_ptr<IImage> Sim::getImage(const std::string& path, std::string& error)
{
    auto cached = mImages.find(path);
    if (cached != mImages.end())
        return cached->second.image;

    CachedImage entry;
    bool is_lsl = false;
    if (!harness_compile_asset(path.c_str(), mOptimizationLevel, entry.asset, is_lsl, error))
        return nullptr;

    std::shared_ptr<IEnvironment>& environment = mEnvironments[is_lsl];
    if (environment == nullptr)
        environment = createEnvironment(is_lsl, 0);

    entry.image = harness_build_image(*this, environment, entry.asset, path.c_str(), error);
    if (entry.image == nullptr)
        return nullptr;

    std::shared_ptr<IImage> image = entry.image;
    mImages.emplace(path, std::move(entry));
    return image;
}

std::shared_ptr<HarnessScript> Sim::spawn(const std::string& path, const std::string& name, ScriptConfig config, std::string& error)
{
    std::shared_ptr<IImage> image = getImage(path, error);
    if (image == nullptr)
        return nullptr;

    config.scriptId = name.c_str();
    std::shared_ptr<HarnessScript> script = std::static_pointer_cast<HarnessScript>(instantiateScript(image, config));
    if (script == nullptr)
    {
        error = "Error: failed to instantiate " + path;
        return nullptr;
    }
    // Stages the main function (LSL's constructor) as the first handler
    if (!script->loadDefaultState())
    {
        error = "Load error: " + harness_fault_text(*script);
        return nullptr;
    }

    mScripts.push_back(script);
    return script;
}

void Sim::requireOutsideWindow(lua_State* L, const char* what)
{
    if (mWindowScript != nullptr)
        luaL_error(L, "%s cannot be called while a script is running (from a sim:define function)", what);
}

bool Sim::runStep()
{
    bool ran = false;
    // Nothing can spawn or remove a script mid-step: see requireOutsideWindow()
    for (const std::shared_ptr<HarnessScript>& script : mScripts)
        ran |= script->run(mQuanta);
    return ran;
}

double Sim::nextDue(double now) const
{
    double due = std::numeric_limits<double>::infinity();
    for (const std::shared_ptr<HarnessScript>& script : mScripts)
        due = std::min(due, script->nextWake(now));
    return due;
}

bool Sim::allIdle() const
{
    for (const std::shared_ptr<HarnessScript>& script : mScripts)
    {
        if (script->hasPending())
            return false;
    }
    return true;
}

void sleep_until_clock(double now, double wake)
{
    if (wake > now)
        std::this_thread::sleep_for(std::chrono::duration<double>(wake - now));
}

// ---------------------------------------------------------------------------
// Manager bindings
// ---------------------------------------------------------------------------

HarnessScript& check_script(lua_State* L, int idx)
{
    auto* handle = static_cast<ScriptHandle*>(lua_touserdatatagged(L, idx, kScriptHandleTag));
    if (handle == nullptr)
        luaL_typeerror(L, idx, kScriptHandleType);
    if (handle->script == nullptr)
        luaL_error(L, "script has been removed");
    return *handle->script;
}

// The `sim` global, which every sim method takes as its self
Sim& check_sim(lua_State* L, int idx)
{
    auto* handle = static_cast<SimHandle*>(lua_touserdatatagged(L, idx, kSimHandleTag));
    if (handle == nullptr)
        luaL_typeerror(L, idx, kSimHandleType);
    return *handle->sim;
}

int Sim::sim_spawn(lua_State* L)
{
    Sim& sim = check_sim(L, 1);
    sim.requireOutsideWindow(L, "sim:spawn");

    std::string path = luaL_checkstring(L, 2);
    std::string name = path;
    ScriptConfig config;
    if (lua_istable(L, 3))
    {
        lua_getfield(L, 3, "name");
        if (!lua_isnil(L, -1))
            name = luaL_checkstring(L, -1);
        lua_getfield(L, 3, "memory_limit");
        if (!lua_isnil(L, -1))
            config.memoryLimit = luaL_checkinteger(L, -1);
        lua_pop(L, 2);
    }

    std::string error;
    std::shared_ptr<HarnessScript> script = sim.spawn(path, name, config, error);
    if (script == nullptr)
        luaL_error(L, "%s", error.c_str());

    auto* handle = static_cast<ScriptHandle*>(lua_newuserdatataggedwithmetatable(L, sizeof(ScriptHandle), kScriptHandleTag));
    handle->script = script.get();
    script->mHandleRef = lua_ref(L, -1);
    return 1;
}

int Sim::sim_define(lua_State* L)
{
    Sim& sim = check_sim(L, 1);
    std::string name = luaL_checkstring(L, 2);
    if (!lua_isnil(L, 3))
        luaL_checktype(L, 3, LUA_TFUNCTION);

    if (Luau::luauSL_find_function(("ll" + name).c_str()) == nullptr)
        luaL_error(L, "ll.%s is not a function in builtins.txt (pass the name without its ll prefix)", name.c_str());

    lua_getref(L, sim.mDefinesRef);
    lua_pushvalue(L, 3);
    lua_setfield(L, -2, name.c_str());
    return 0;
}

int Sim::sim_step(lua_State* L)
{
    Sim& sim = check_sim(L, 1);
    int count = luaL_optinteger(L, 2, 1);

    StepLimits limits;
    limits.steps = count > 0 ? (size_t)count : 0;
    limits.wait = false;

    sim.requireOutsideWindow(L, "sim:step");
    StepResult result = sim.runSteps(limits);

    lua_pushboolean(L, result.ran);
    return 1 + sim.pushEvents(L);
}

int Sim::sim_run_for(lua_State* L)
{
    Sim& sim = check_sim(L, 1);
    double seconds = luaL_checknumber(L, 2);

    StepLimits limits;
    limits.seconds = seconds;

    sim.requireOutsideWindow(L, "sim:run_for");
    sim.runSteps(limits);
    return sim.pushEvents(L);
}

Sim::StepResult Sim::runSteps(const StepLimits& limits)
{
    double deadline = lua_clock() + limits.seconds;
    StepResult result;
    result.idle = allIdle();

    for (size_t i = 0; i < limits.steps; ++i)
    {
        if (limits.until_idle && result.idle)
            break;

        bool ran = runStep();
        result.ran |= ran;
        result.idle = allIdle();

        double now = lua_clock();
        if (now >= deadline || (limits.until_idle && result.idle))
            break;
        if (limits.wait && !ran)
            sleep_until_clock(now, std::min(deadline, nextDue(now)));
    }
    return result;
}

void Sim::runUntilIdle()
{
    StepLimits limits;
    limits.until_idle = true;
    runSteps(limits);
}

int Sim::sim_run_until_idle(lua_State* L)
{
    Sim& sim = check_sim(L, 1);
    double seconds = luaL_optnumber(L, 2, std::numeric_limits<double>::infinity());

    StepLimits limits;
    limits.seconds = seconds;
    limits.until_idle = true;

    sim.requireOutsideWindow(L, "sim:run_until_idle");
    bool idle = sim.runSteps(limits).idle;

    lua_pushboolean(L, idle);
    return 1 + sim.pushEvents(L);
}

int Sim::sim_time(lua_State* L)
{
    lua_pushnumber(L, lua_clock());
    return 1;
}

int Sim::script_index(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    const char* key = luaL_checkstring(L, 2);
    if (strcmp(key, "status") == 0)
    {
        lua_pushstring(L, script.statusName());
        return 1;
    }
    if (strcmp(key, "name") == 0)
    {
        lua_pushlstring(L, script.mName.data(), script.mName.size());
        return 1;
    }
    lua_rawgetfield(L, lua_upvalueindex(1), key);
    return 1;
}

bool read_detected_record(lua_State* L, int idx, DetectedRecord& record, std::string& error)
{
    idx = lua_absindex(L, idx);
    if (!lua_istable(L, idx))
    {
        error = "expected a table";
        return false;
    }

    lua_pushnil(L);
    while (lua_next(L, idx))
    {
        const char* key = lua_type(L, -2) == LUA_TSTRING ? lua_tostring(L, -2) : "";
        const SLFunctionSignature* signature = Luau::luauSL_find_function((std::string(kDetectedPrefix) + key).c_str());

        HarnessValue value;
        bool ok = signature != nullptr && Luau::luauSL_detected_field(*signature) != nullptr;
        if (!ok)
            error = std::string("unknown field '") + key + "'";
        else if (!read_value(L, -1, value, error) || !coerce_value(value, signature->returnType, true, error))
        {
            error = std::string(key) + ": " + error;
            ok = false;
        }
        if (!ok)
        {
            lua_pop(L, 2);
            return false;
        }

        record[key] = std::move(value);
        lua_pop(L, 1);
    }
    return true;
}

int Sim::script_post(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    const char* event_name = luaL_checkstring(L, 2);
    const int event = Luau::lslEventIndex(event_name);
    const std::vector<SLParam>* params = Luau::lslEventParams(event);
    if (event == Luau::LSLEvent::None || params == nullptr)
        luaL_error(L, "'%s' is not a known event", event_name);

    const int nargs = lua_gettop(L) - 2;
    std::string error;

    if (Luau::lslEventIsMulti(event))
    {
        if (nargs != 1 || !lua_istable(L, 3))
            luaL_error(L, "%s takes one array of detected records", event_name);

        std::vector<DetectedRecord> records(lua_objlen(L, 3));
        for (size_t i = 0; i < records.size(); ++i)
        {
            lua_rawgeti(L, 3, (int)i + 1);
            if (!read_detected_record(L, -1, records[i], error))
                luaL_error(L, "%s record %d: %s", event_name, (int)i + 1, error.c_str());
            lua_pop(L, 1);
        }
        lua_pushboolean(L, script.postDetected(event, std::move(records)));
        return 1;
    }

    if (nargs != (int)params->size())
        luaL_error(L, "%s takes %d arguments, got %d", event_name, (int)params->size(), nargs);

    std::vector<HarnessValue> args(nargs);
    for (int i = 0; i < nargs; ++i)
    {
        LSLIType type = (*params)[i].type;
        // The sim hands SLua the id of a link_message as a string, since it
        // is rarely a real uuid
        if (!script.isLSL() && event == Luau::LSLEvent::LinkMessage && i == 3)
            type = Luau::LST_STRING;
        if (!read_value(L, i + 3, args[i], error) || !coerce_value(args[i], type, true, error))
            luaL_error(L, "%s argument %d (%s): %s", event_name, i + 1, (*params)[i].name.c_str(), error.c_str());
    }
    lua_pushboolean(L, script.postEvent(event, std::move(args)));
    return 1;
}

int Sim::script_sleep(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    script.addSleep(luaL_checknumber(L, 2));
    return 0;
}

int Sim::script_fault(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    if (script.getFaultKind() == FaultKind::None)
        return 0;
    std::string text = harness_fault_text(script);
    lua_pushstring(L, fault_kind_name(script.getFaultKind()));
    lua_pushlstring(L, text.data(), text.size());
    return 2;
}

int Sim::script_used_memory(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    lua_pushinteger(L, script.getUsedMemory());
    return 1;
}

int Sim::script_reset(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    script.sim().requireOutsideWindow(L, "script:reset");
    script.clearHostState();
    if (!script.reset())
        luaL_error(L, "failed to reset %s", script.mName.c_str());
    return 0;
}

int Sim::script_remove(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    Sim& sim = script.sim();
    sim.requireOutsideWindow(L, "script:remove");

    static_cast<ScriptHandle*>(lua_touserdatatagged(L, 1, kScriptHandleTag))->script = nullptr;
    lua_unref(L, script.mHandleRef);
    auto found = std::find_if(sim.mScripts.begin(), sim.mScripts.end(), [&](const std::shared_ptr<HarnessScript>& entry) {
        return entry.get() == &script;
    });
    if (found != sim.mScripts.end())
        sim.mScripts.erase(found);
    return 0;
}

int Sim::script_stats(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    lua_createtable(L, 0, 4);
    lua_pushnumber(L, (double)script.mStats.slices);
    lua_setfield(L, -2, "slices");
    lua_pushnumber(L, (double)script.mStats.preemptions);
    lua_setfield(L, -2, "preemptions");
    lua_pushnumber(L, (double)script.mStats.dropped_events);
    lua_setfield(L, -2, "dropped_events");
    lua_pushnumber(L, script.mStats.sleep);
    lua_setfield(L, -2, "sleep");
    return 1;
}

void Sim::setupManager()
{
    lua_State* L = luaL_newstate();
    mManager = L;

    // Same recipe as the REPL's SLua mode
    luaL_openlibs(L);
    mManagerRuntime.slIdentifier = LUA_SL_IDENTIFIER;
    lua_setthreaddata(L, &mManagerRuntime);
    lua_callbacks(L)->userthread = luaSL_propagatethreaddata;
    luaopen_sl(L, true);
    luaopen_ll(L, true);
    lua_pop(L, 1);
    luaSL_set_constant_globals(L);

    static const luaL_Reg sim_methods[] = {
        {"spawn", sim_spawn},
        {"define", sim_define},
        {"step", sim_step},
        {"run_for", sim_run_for},
        {"run_until_idle", sim_run_until_idle},
        {"time", sim_time},
        {NULL, NULL},
    };
    lua_newtable(L);
    lua_pushstring(L, kSimHandleType);
    lua_setfield(L, -2, "__type");
    lua_newtable(L);
    luaL_register(L, NULL, sim_methods);
    lua_setfield(L, -2, "__index");
    lua_setuserdatametatable(L, kSimHandleTag);

    auto* sim_handle = static_cast<SimHandle*>(lua_newuserdatataggedwithmetatable(L, sizeof(SimHandle), kSimHandleTag));
    sim_handle->sim = this;
    lua_setglobal(L, "sim");

    static const luaL_Reg script_methods[] = {
        {"post", script_post},
        {"sleep", script_sleep},
        {"fault", script_fault},
        {"used_memory", script_used_memory},
        {"reset", script_reset},
        {"remove", script_remove},
        {"stats", script_stats},
        {NULL, NULL},
    };
    lua_newtable(L);
    lua_pushstring(L, kScriptHandleType);
    lua_setfield(L, -2, "__type");
    lua_newtable(L);
    luaL_register(L, NULL, script_methods);
    lua_pushcclosure(L, script_index, "__index", 1);
    lua_setfield(L, -2, "__index");
    lua_setuserdatametatable(L, kScriptHandleTag);

    lua_newtable(L);
    mDefinesRef = lua_ref(L, -1);
    lua_pop(L, 1);

    // The REPL's require(), for the manager only. The requirer is only known
    // to require() by address, so the registry keeps it alive.
    void* requirer = lua_newuserdatadtor(L, sizeof(ReplRequirer), [](lua_State*, void* ptr) {
        static_cast<ReplRequirer*>(ptr)->~ReplRequirer();
    });
    new (requirer) ReplRequirer{
        []() {
            return harness_compile_options(1);
        },
        []() {
            return false;
        },
        []() {
            return false;
        },
        [](lua_State*, int) {},
        []() {
            return false;
        },
        [](lua_State*, int) {},
    };
    lua_ref(L, -1);
    lua_pop(L, 1);
    luaopen_require(L, requireConfigInit, requirer);

    luaL_sandbox(L);
}

int Sim::runManager(const char* path)
{
    std::optional<std::string> source = readFile(path);
    if (!source)
    {
        fprintf(stderr, "Error: Could not open %s\n", path);
        return 1;
    }

    std::string bytecode = Luau::compile(*source, harness_compile_options(1));

    lua_State* L = lua_newthread(mManager);
    luaL_sandboxthread(L);

    std::string chunkname = std::string("@") + path;
    int status = luau_load(L, chunkname.c_str(), bytecode.data(), bytecode.size(), 0);
    if (status == 0)
        status = lua_resume(L, nullptr, 0);

    if (status == LUA_OK)
        return 0;

    if (status == LUA_YIELD || status == LUA_BREAK)
    {
        fprintf(stderr, "Manager error: the manager script yielded at its top level\n");
        return 1;
    }

    const char* message = lua_tostring(L, -1);
    fprintf(stderr, "Manager error: %s\n%s", message ? message : "unknown error", lua_debugtrace(L));
    return 1;
}

void print_watchdog_stats(const IProvisioner& provisioner)
{
    // Resident never fires or wakes, so this only shows for the deadline installers
    WatchdogStats wd_stats = provisioner.getWatchdogStats();
    if (wd_stats.fires == 0 && wd_stats.wakes == 0)
        return;

    double avg = wd_stats.fires > 0 ? wd_stats.latenessSum / (double)wd_stats.fires : 0.0;
    fprintf(
        stderr,
        "Watchdog lead: %.1f usecs, wakes: %llu, fires: %llu, late fires: %llu, lateness usecs min/avg/max: %.1f/%.1f/%.1f\n",
        wd_stats.fireLead * 1e6,
        (unsigned long long)wd_stats.wakes,
        (unsigned long long)wd_stats.fires,
        (unsigned long long)wd_stats.lateFires,
        wd_stats.latenessMin * 1e6,
        avg * 1e6,
        wd_stats.latenessMax * 1e6
    );
}

struct WindowTiming
{
    // Windows actually run, short of the request only when the body bailed
    size_t completed = 0;
    double total = 0.0;
    double min = 0.0;
    double max = 0.0;
};

// Runs `body` `count` times, timing each. The body returns false to stop.
template<typename Body>
WindowTiming time_windows(size_t count, Body&& body)
{
    WindowTiming timing;
    double phase_start = lua_clock();
    for (size_t i = 0; i < count; ++i)
    {
        double window_start = lua_clock();
        bool keep_going = body();
        double window_time = lua_clock() - window_start;

        ++timing.completed;
        if (i == 0 || window_time < timing.min)
            timing.min = window_time;
        if (window_time > timing.max)
            timing.max = window_time;
        if (!keep_going)
            break;
    }
    timing.total = lua_clock() - phase_start;
    return timing;
}

void print_window_timing(const char* label, const WindowTiming& timing)
{
    double avg = timing.completed > 0 ? timing.total / (double)timing.completed : 0.0;
    fprintf(
        stderr,
        "%s windows: %zu, total %.3fs, per window usecs avg/min/max: %.3f/%.1f/%.1f\n",
        label,
        timing.completed,
        timing.total,
        avg * 1e6,
        timing.min * 1e6,
        timing.max * 1e6
    );
}

// Times `count` scheduler visits twice over: once with a window opened on
// nothing, so the installer and GC bookkeeping are all that's measured, then
// once with a moving_start posted for each. The difference is the cost of
// queueing and dispatching an event.
int Sim::benchWindows(HarnessScript& script, size_t count)
{
    WindowTiming empty = time_windows(count, [&]() {
        RunWindow window(script, mQuanta);
        return true;
    });
    print_window_timing("Empty", empty);

    // A visit that preempts the handler is followed by one that resumes it,
    // rather than by another post
    bool posted = true;
    WindowTiming handler = time_windows(count, [&]() {
        if (!script.hasPending())
            posted = script.postEvent(Luau::LSLEvent::MovingStart, {});
        if (!posted)
            return false;
        script.run(mQuanta);
        return script.getFaultKind() == FaultKind::None;
    });
    print_window_timing("Handler", handler);

    // The script can't be torn down with a handler still staged
    runUntilIdle();

    if (script.getFaultKind() != FaultKind::None)
        return 1;
    // A missing handler is fine for a normal run, but here it means the
    // user's script has nothing to dispatch
    if (!posted)
    {
        fprintf(stderr, "Error: script has no moving_start handler to benchmark\n");
        return 1;
    }
    return 0;
}

int Sim::runStandalone(const char* path, size_t window_bench)
{
    std::string error;
    std::shared_ptr<HarnessScript> script = spawn(path, path, ScriptConfig{}, error);
    if (script == nullptr)
    {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    double start = lua_clock();
    runUntilIdle();
    double runtime = lua_clock() - start;
    // The last slice may have left a sleep that no later visit banked
    double accum_sleep = script->mStats.sleep + script->getSleep();
    fprintf(stderr, "Runtime: %f, Accum. Sleep: %f, Time Slices: %llu\n", runtime, accum_sleep, (unsigned long long)script->mStats.slices);

    int exit_code = script->getFaultKind() != FaultKind::None ? 1 : 0;
    if (exit_code == 0 && window_bench > 0)
        exit_code = benchWindows(*script, window_bench);

    print_watchdog_stats(*this);
    return exit_code;
}

} // namespace

int harness_run_manager(const char* path, const HostCallbacks& callbacks, double quanta, int optimization_level)
{
    SimOptions options;
    options.quanta = quanta;
    options.optimization_level = optimization_level;
    Sim sim(callbacks, options);
    return sim.runManager(path);
}

int harness_run_script(const char* path, const HostCallbacks& callbacks, double quanta, int optimization_level, size_t window_bench)
{
    SimOptions options;
    options.quanta = quanta;
    options.optimization_level = optimization_level;
    options.standalone = true;
    Sim sim(callbacks, options);
    return sim.runStandalone(path, window_bench);
}
