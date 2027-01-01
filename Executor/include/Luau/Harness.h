// A crappy harness that imitates the bindings that an SL simulator would
// normally supply. Basically, we provide bindings that approximate a
// "real" simulator driving the script and publishing events, aided by a
// "manager" script that lives outside the sandbox and orchestrates the scripts.
#pragma once

#include "Luau/Executor.h"
#include "Luau/LSLBuiltins.h"
#include "Luau/Script.h"

#include "lua.h"

#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

namespace Luau
{
namespace Executor
{

// The only thing that crosses between the host's VM and a script VM
struct HarnessValue
{
    // Shared so a list holds one copy of a string it has many times over,
    // and never null
    using Text = std::shared_ptr<const std::string>;

    struct Key
    {
        Text v;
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

    std::variant<std::monostate, bool, int32_t, double, Text, Key, Vector, Rotation, List> v;

    const char* typeName() const;

    // Can raise in `L`, so only on the caller's own VM or under a pcall
    static bool read(lua_State* L, int idx, HarnessValue& out, std::string& error, bool in_list = false);
    // With `typed_list_integers`, integers inside a list stay integers even
    // outside LSL, so the list can come back with its types.
    void push(lua_State* L, bool typed_list_integers = false) const;

    // Rewrites this into the alternative push() needs for a declared type.
    // With `bool_is_integer` off a boolean offered as an integer is kept,
    // which is what SLua's ll functions hand back for truth values.
    bool coerce(LSLIType type, bool bool_is_integer, std::string& error);

    static HarnessValue defaultFor(LSLIType type);
};

// A detected record is keyed by what follows "llDetected" in the ll function
// that reads the field: `TouchFace` is what ll.DetectedTouchFace() returns.
using HarnessDetectedRecord = std::unordered_map<std::string, HarnessValue>;

struct HarnessScriptStats
{
    uint64_t slices = 0;
    uint64_t preemptions = 0;
    uint64_t dropped_events = 0;
    double sleep = 0.0;
};

struct HarnessLogEntry
{
    LogLevel level = LogLevel::Info;
    double time = 0.0;
    std::string source;
    std::string message;
};

class Harness;

// Plays LLScriptData: the host state around one executor
class HarnessScript final : public Script, public std::enable_shared_from_this<HarnessScript>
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

    // The harness that provisioned this script
    Harness& harness() const;

    // Neither stopped nor faulted
    bool canRun() const { return !mStopped && getFaultKind() == FaultKind::None; }
    // One scheduler visit of a script that can run, LLScriptData::runInternal().
    // True if a window opened.
    bool run(double quanta);

    bool postEvent(int event, std::vector<HarnessValue> args);
    bool postDetected(int event, std::vector<HarnessDetectedRecord> records);
    void setTimerEvent(double interval);
    void addSleep(double seconds);
    void clearHostState();
    // The host's state and the engine's. False if the script faulted over it.
    bool resetNow();
    // If its window is open, it gets no further than its next safepoint
    void yieldIfRunning();

    // Whether a visit would find anything to raise or dispatch. Never true of
    // a stopped or faulted script, and says nothing of a sleep or an armed timer.
    bool hasPending() const;
    // The clock time run() next has something to do: `now` if it already
    // does, infinity if it never will unprompted
    double nextWakeTime(double now) const;
    const char* statusName() const;
    // The records of the detected event whose handler is in flight, if one is
    const std::vector<HarnessDetectedRecord>* activeDetected() const;

    const char* faultKindName() const;
    // The most detailed description the script has of its fault
    const std::string& faultText() const;

    std::string mName;
    HarnessScriptStats mStats;
    int mHandleRef = LUA_NOREF;
    // A frozen clone of the overrides table it was spawned with, in the
    // manager's VM
    int mOverridesRef = LUA_NOREF;
    // As after llSetScriptState(name, FALSE)
    bool mStopped = false;
    // A reset asked for from an override, due the next time the script is run
    bool mResetPending = false;

private:
    // LLScriptDetectedList: posts accumulate in `working` and move to `cb` when
    // the event is raised, where they stay put for the handler to read
    struct DetectedList
    {
        std::vector<HarnessDetectedRecord> working;
        std::vector<HarnessDetectedRecord> cb;
    };

    struct QueuedEvent
    {
        int event = LSLEvent::None;
        std::vector<HarnessValue> args;
    };

    bool stepOnce();
    void raiseActiveEvents(double now);
    // Commits a pending state change and drops state events the state doesn't
    // handle. Returns the state event to dispatch next, or LSLEvent::None.
    int nextStateEvent();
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

// Turns the name a manager spawns into the asset to run: a BytecodeHeader
// followed by bytecode. False with `error` holding the whole message.
// Name will generally be a filename here.
// `ctx` is an opaque pointer passed through from `HarnessOptions`' `assetContext`.
using HarnessAssetProvider = bool (*)(void* ctx, const char* name, std::string& asset, std::string& error);

struct HarnessOptions
{
    HostCallbacks callbacks;
    double quanta = 200e-6;
    HarnessAssetProvider assetProvider = nullptr;
    void* assetContext = nullptr;
};

// The provisioner is a base so that anything provisioned from it, script or
// environment, leads back here
class Harness final : public Provisioner<HarnessScript>
{
public:
    Harness(lua_State* L, const HarnessOptions& options);
    // Has to run before that VM closes, and not from inside an override.
    // Every handle the VM still holds goes dead.
    ~Harness();

    // Pushes the object spawn(), step() and the rest are called on. Sets no
    // globals. Embedders set this to a global themselves.
    void push(lua_State* L) const;

    static Harness& of(IProvisioner& provisioner)
    {
        return static_cast<Harness&>(provisioner);
    }

    // Every time the harness reads comes from here
    double now() const;

    // Buffer a log entry so it can be `taken()` at leisure by the embedder.
    void addLog(LogLevel level, const char* source, const char* message);
    std::vector<HarnessLogEntry> takeLogEntries();

    // For the natives the scripts call

    void populateEnvironment(IEnvironment& environment, lua_State* L);
    // Leaves the script's override for the function on the manager's stack,
    // if it has one
    bool pushOverride(const HarnessScript& script, const SLFunctionSignature& signature);
    // Calls what pushOverride() left
    int callOverride(lua_State* L, HarnessScript& script, const SLFunctionSignature& signature, bool compat);
    void output(HarnessScript& script, const char* text);
    void reportFault(HarnessScript& script);

    // The script whose run window is open, if any
    HarnessScript* mWindowScript = nullptr;

private:
    static void registerMetatables(lua_State* L);

    static int harness_spawn(lua_State* L);
    static int harness_step(lua_State* L);
    static int harness_run_for(lua_State* L);
    static int harness_run_until_idle(lua_State* L);
    static int harness_time(lua_State* L);

    static int script_index(lua_State* L);
    static int script_post(lua_State* L);
    static int script_sleep(lua_State* L);
    static int script_set_running(lua_State* L);
    static int script_fault(lua_State* L);
    static int script_used_memory(lua_State* L);
    static int script_reset(lua_State* L);
    static int script_remove(lua_State* L);
    static int script_stats(lua_State* L);

    std::shared_ptr<IImage> getImage(const std::string& name, std::string& error);
    // Null with `error` holding the whole message. `config.scriptId` is
    // replaced by `label`.
    std::shared_ptr<HarnessScript> spawn(
        const std::string& name,
        const std::string& label,
        ScriptConfig config,
        std::string& error
    );
    // Pushes what the scripts said and which of them faulted since the last
    // call, oldest first, as the array every stepping call returns last
    int pushEvents(lua_State* L);

    // Visits every script once, in spawn order. True if any of them ran.
    bool runStep();
    // Runs for `seconds`, sleeping to the next due time whenever a step
    // ran nothing, and stopping early once idle if `until_idle`. True if idle.
    bool runTimed(double seconds, bool until_idle);
    // Raises in `L` when called from an override, which runs with a script's
    // window open. Stepping there would run a script inside a script.
    void checkOutsideWindow(lua_State* L, const char* what);
    // The earliest nextWakeTime() of any script
    double nextWakeTime(double now) const;
    bool allIdle() const;

    // By flavor (is_lsl) and API version
    std::map<std::pair<bool, uint32_t>, std::shared_ptr<IEnvironment>> mEnvironments;

    struct CachedImage
    {
        std::string asset;
        std::shared_ptr<IImage> image;
    };
    // By asset name
    std::unordered_map<std::string, CachedImage> mImages;
    std::vector<std::shared_ptr<HarnessScript>> mScripts;

    double mQuanta = 0.0;
    HarnessAssetProvider mAssetProvider = nullptr;
    void* mAssetContext = nullptr;
    PopulateEnvironmentCallback mHostPopulate = nullptr;

    int mSelfRef = LUA_NOREF;
    // A thread of the manager's VM for what it runs on a script's behalf,
    // which today is overrides. The function that calls them sits at the
    // bottom of its stack.
    lua_State* mScriptCallThread = nullptr;
    int mScriptCallThreadRef = LUA_NOREF;

    struct Event
    {
        enum class Type
        {
            Output,
            Fault,
            Log,
        };
        Type type = Type::Output;
        // Empty for a log line, which only has the engine's name for its
        // source, and expired if the script was removed before hand-over
        std::weak_ptr<HarnessScript> script;
        double time = 0.0;
        // What was printed, the fault's message, or the log line
        std::string text;
        // The fault's kind or the log level
        std::string label;
        std::string source;
    };
    std::vector<Event> mEvents;

    std::vector<HarnessLogEntry> mLogEntries;
};

} // namespace Executor
} // namespace Luau
