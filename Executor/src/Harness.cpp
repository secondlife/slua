#include "Luau/Harness.h"

#include "lua.h"
#include "lualib.h"
#include "llsl.h"
#include "lobject.h"

#include "Luau/BytecodeHeader.h"
#include "Luau/Common.h"
#include "Luau/Variant.h"

#include <math.h>
#include <string.h>

#include <algorithm>
#include <chrono>
#include <new>
#include <thread>

namespace Luau
{
namespace Executor
{

namespace
{

// Same limits as the sim (MAX_EVENTS_IN_QUEUE, LSLL_MAX_DETECTS)
constexpr size_t kMaxQueuedEvents = 64;
constexpr size_t kMaxDetected = 8;
// Same as the sim's lsl_print() (MAX_PRINT_LEN)
constexpr size_t kMaxPrintLen = 10000;
// Same as the sim's llOwnerSay() (MAX_SCRIPT_CHAT_LENGTH)
constexpr size_t kMaxChatLen = 1024;
// Below this there is no point opening a window (indra's F_APPROXIMATELY_ZERO)
constexpr double kMinQuanta = 1e-5;

constexpr const char* kNullKey = "00000000-0000-0000-0000-000000000000";

// Marks a script as the one whose run window is open, for as long as it lives
struct WindowScope
{
    WindowScope(Harness& harness, HarnessScript& script)
        : harness(harness)
    {
        harness.mWindowScript = &script;
    }

    ~WindowScope()
    {
        harness.mWindowScript = nullptr;
    }

    Harness& harness;
};

} // namespace

// ---------------------------------------------------------------------------
// HarnessValue
// ---------------------------------------------------------------------------

const char* HarnessValue::typeName() const
{
    return std::visit(
        Luau::overloaded{
            [](std::monostate) { return "nil"; },
            [](bool) { return "boolean"; },
            [](int32_t) { return "integer"; },
            [](double) { return "number"; },
            [](const HarnessValue::Text&) { return "string"; },
            [](const HarnessValue::Key&) { return "key"; },
            [](const HarnessValue::Vector&) { return "vector"; },
            [](const HarnessValue::Rotation&) { return "rotation"; },
            [](const HarnessValue::List&) { return "list"; },
        },
        v
    );
}

bool HarnessValue::read(lua_State* L, int idx, HarnessValue& out, std::string& error, bool in_list)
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
        out.v = std::make_shared<const std::string>(str, len);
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
            out.v = HarnessValue::Key{std::make_shared<const std::string>(str, len)};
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
        // Strings are interned, and the table keeps these ones alive
        std::unordered_map<const char*, HarnessValue::Text> seen;
        for (size_t i = 0; i < list.size(); ++i)
        {
            lua_rawgeti(L, idx, (int)i + 1);
            bool ok = true;
            if (lua_type(L, -1) == LUA_TSTRING)
            {
                size_t len = 0;
                const char* str = lua_tolstring(L, -1, &len);
                HarnessValue::Text& text = seen[str];
                if (text == nullptr)
                    text = std::make_shared<const std::string>(str, len);
                list[i].v = text;
            }
            else
            {
                ok = read(L, -1, list[i], error, true);
            }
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

void HarnessValue::push(lua_State* L, bool typed_list_integers) const
{
    luaL_checkstack(L, 3, "harness value");
    std::visit(
        Luau::overloaded{
            [&](std::monostate) { lua_pushnil(L); },
            [&](bool b) { lua_pushboolean(L, b); },
            [&](int32_t i) { luaSL_pushnativeinteger(L, i); },
            [&](double d) { lua_pushnumber(L, d); },
            [&](const HarnessValue::Text& str) { lua_pushlstring(L, str->data(), str->size()); },
            [&](const HarnessValue::Key& key) {
                // Only LSL can hold a key that isn't a uuid, and keeps the text
                // it was given. Elsewhere anything a sim function would read
                // as a uuid is one, and the rest is NULL_KEY.
                if (LUAU_IS_LSL_VM(L))
                    luaSL_pushuuidlstring(L, key.v->data(), key.v->size());
                else if (!luaSL_trypushuuidlstring(L, key.v->data(), key.v->size()))
                    luaSL_pushuuidstring(L, kNullKey);
            },
            [&](const HarnessValue::Vector& vec) { lua_pushvector(L, vec.x, vec.y, vec.z); },
            [&](const HarnessValue::Rotation& rot) { luaSL_pushquaternion(L, rot.x, rot.y, rot.z, rot.s); },
            [&](const HarnessValue::List& list) {
                lua_createtable(L, (int)list.size(), 0);
                for (size_t i = 0; i < list.size(); ++i)
                {
                    const int32_t* integer = std::get_if<int32_t>(&list[i].v);
                    if (typed_list_integers && integer != nullptr)
                        luaSL_pushinteger(L, *integer);
                    else
                        list[i].push(L);
                    lua_rawseti(L, -2, (int)i + 1);
                }
            },
        },
        v
    );
}

bool HarnessValue::coerce(LSLIType type, bool bool_is_integer, std::string& error)
{
    switch (type)
    {
    case Luau::LST_NULL:
        v = std::monostate{};
        return true;
    case Luau::LST_INTEGER:
        if (std::holds_alternative<int32_t>(v))
            return true;
        if (const bool* b = std::get_if<bool>(&v))
        {
            if (bool_is_integer)
                v = (int32_t)*b;
            return true;
        }
        if (const double* d = std::get_if<double>(&v))
        {
            if (*d != floor(*d) || *d < -2147483648.0 || *d > 2147483647.0)
            {
                error = "number is not a 32-bit integer";
                return false;
            }
            v = (int32_t)*d;
            return true;
        }
        break;
    case Luau::LST_FLOATINGPOINT:
        if (const int32_t* i = std::get_if<int32_t>(&v))
        {
            v = (double)*i;
            return true;
        }
        if (const double* d = std::get_if<double>(&v))
        {
            v = (double)(float)*d;
            return true;
        }
        break;
    case Luau::LST_STRING:
        if (std::holds_alternative<HarnessValue::Text>(v))
            return true;
        if (HarnessValue::Key* key = std::get_if<HarnessValue::Key>(&v))
        {
            HarnessValue::Text str = std::move(key->v);
            v = std::move(str);
            return true;
        }
        break;
    case Luau::LST_KEY:
        if (std::holds_alternative<HarnessValue::Key>(v))
            return true;
        if (HarnessValue::Text* str = std::get_if<HarnessValue::Text>(&v))
        {
            HarnessValue::Key key{std::move(*str)};
            v = std::move(key);
            return true;
        }
        break;
    case Luau::LST_VECTOR:
        if (std::holds_alternative<HarnessValue::Vector>(v))
            return true;
        break;
    case Luau::LST_QUATERNION:
        if (std::holds_alternative<HarnessValue::Rotation>(v))
            return true;
        break;
    case Luau::LST_LIST:
        if (std::holds_alternative<HarnessValue::List>(v))
            return true;
        break;
    default:
        break;
    }

    const char* type_name = Luau::lslTypeName(type);
    error = std::string("expected ") + (type_name ? type_name : "?") + ", got " + typeName();
    return false;
}

HarnessValue HarnessValue::defaultFor(LSLIType type)
{
    switch (type)
    {
    case Luau::LST_INTEGER:
        return {(int32_t)0};
    case Luau::LST_FLOATINGPOINT:
        return {0.0};
    case Luau::LST_STRING:
        return {std::make_shared<const std::string>()};
    case Luau::LST_KEY:
        return {HarnessValue::Key{std::make_shared<const std::string>(kNullKey)}};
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

// ---------------------------------------------------------------------------
// HarnessScript
// ---------------------------------------------------------------------------

Harness& HarnessScript::harness() const
{
    return Harness::of(getProvisioner());
}

const char* HarnessScript::faultKindName() const
{
    switch (getFaultKind())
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

const std::string& HarnessScript::faultText() const
{
    return getExtendedFaultString().empty() ? getFaultString() : getExtendedFaultString();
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
    // A state_exit bit only counts during a state change, which is pending on its own
    return isHandlerActive() || !mQueue.empty() || isStateChangePending() || (getCurrentEvents() & Luau::LSLEventBit::StateEntry) != 0;
}

bool HarnessScript::hasPending() const
{
    if (!canRun())
        return false;
    if (mResetPending || hasDispatchable())
        return true;
    // Detected entries the next visit will raise an event for
    for (const auto& entry : mDetected)
    {
        if (!entry.second.working.empty())
            return true;
    }
    return false;
}

double HarnessScript::nextWakeTime(double now) const
{
    if (!canRun())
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
    if (mStopped)
        return "stopped";
    if (getFaultKind() != FaultKind::None)
        return "faulted";
    if (getSleep() > 0.0f)
        return "sleeping";
    return hasPending() ? "running" : "idle";
}

// LLScriptData::addEvent()
bool HarnessScript::postEvent(int event, std::vector<HarnessValue> args)
{
    if (!canRun())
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

bool HarnessScript::postDetected(int event, std::vector<HarnessDetectedRecord> records)
{
    if (!canRun())
        return false;

    DetectedList& list = mDetected[event];
    bool all_fit = true;
    for (HarnessDetectedRecord& record : records)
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
    mTimerStart = harness().now();
    mTimerCorrection = 0.0;
}

void HarnessScript::addSleep(double seconds)
{
    // Written so that a NaN is turned away too
    if (!(seconds > 0.0))
        return;
    // Sleeps are served from the start of the run that asked for them, and
    // nothing has run to set that if the manager is asking from outside
    Harness& harness = this->harness();
    if (getSleep() <= 0.0f && harness.mWindowScript != this)
        mSleepStart = harness.now();
    setSleep(getSleep() + (float)seconds);
}

const std::vector<HarnessDetectedRecord>* HarnessScript::activeDetected() const
{
    for (const auto& [event, list] : mDetected)
    {
        if (Luau::lslEventBit(event) == getCurrentHandler())
            return &list.cb;
    }
    return nullptr;
}

void HarnessScript::clearHostState()
{
    mResetPending = false;
    mQueue.clear();
    mDetected.clear();
    mTimerInterval = 0.0;
    mTimerCorrection = 0.0;
    mFrameTimeCorrection = 0.0;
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

    // handleTouches() and friends. Like the queue, they wait for a script
    // that may yet register the handler.
    if (!eventHandlersKnown())
        return;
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
        arg.push(handler);
}

// Only meaningful while no handler is active
int HarnessScript::nextStateEvent()
{
    for (;;)
    {
        // The engine only pends state_exit when the departing state handles it
        if (isStateChangePending() && !(getCurrentEvents() & Luau::LSLEventBit::StateExit))
            nextState();

        int event = Luau::LSLEvent::None;
        // The sim only looks at the state_exit bit during a state change
        if (isStateChangePending() && (getCurrentEvents() & Luau::LSLEventBit::StateExit))
            event = Luau::LSLEvent::StateExit;
        else if (getCurrentEvents() & Luau::LSLEventBit::StateEntry)
            event = Luau::LSLEvent::StateEntry;
        else
            return Luau::LSLEvent::None;

        // A state without the handler just drops the event
        const uint64_t event_bit = Luau::lslEventBit(event);
        if (getEventHandlers() & event_bit)
            return event;
        setCurrentEvents(getCurrentEvents() & ~event_bit);
    }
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

        int event = nextStateEvent();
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
        return !isYieldDue() && getSleep() <= 0.0f;
    default:
        return false;
    }
}

bool HarnessScript::resetNow()
{
    clearHostState();
    return reset();
}

void HarnessScript::yieldIfRunning()
{
    if (harness().mWindowScript == this)
        setForceYield(true);
}

bool HarnessScript::run(double quanta)
{
    // As runInternal(): a reset another script asked for waits for this one
    // to be run
    if (mResetPending && !resetNow())
        return false;

    Harness& harness = this->harness();
    double now = harness.now();
    float pending_sleep = getSleep();
    if (pending_sleep > 0.0f)
    {
        if (now - mSleepStart <= (double)pending_sleep)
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
        WindowScope open(harness, *this);
        RunWindow window(*this, adjusted_quanta);
        // An override can stop the script or have it reset itself
        while (stepOnce() && !mStopped && !mResetPending)
        {
        }
    }
    // Its own reset doesn't wait for the next visit, nor mind a fault picked
    // up since asking, which it clears
    if (mResetPending && !mStopped)
        resetNow();

    double elapsed = harness.now() - now;
    mFrameTimeCorrection = std::clamp(elapsed - quanta, 0.0, quanta);
    return ran;
}

// ---------------------------------------------------------------------------
// Natives for the sandboxed scripts
// ---------------------------------------------------------------------------

namespace
{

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

// Has the interrupt handler look at the script as soon as the ll call is
// over, so a sleep, stop or reset the call asked for doesn't wait for the
// next safepoint. Where the call can't be yielded out of, the handler runs
// here instead and raises if any of those is pending.
void interrupt_after_ll_call(lua_State* L)
{
    if (!luau_interruptoncalltail(L))
        luau_callinterrupthandler(L, LUA_INTERRUPT_LLLIB);
}

// What every ll function is in a script's environment, so scripts with
// different overrides can share one.
// Upvalues: compat flag, builtins.txt name, the function a script without an
// override gets. That one must not yield, being called from C.
int ll_stub(lua_State* L)
{
    const SLFunctionSignature& signature = check_signature(L, 2);
    HarnessScript* script = HarnessScript::of(L);
    if (script != nullptr && script->harness().pushOverride(*script, signature))
    {
        bool compat = lua_toboolean(L, lua_upvalueindex(1)) != 0;
        int nresults = script->harness().callOverride(L, *script, signature, compat);
        interrupt_after_ll_call(L);
        return nresults;
    }

    const int nargs = lua_gettop(L);
    lua_pushvalue(L, lua_upvalueindex(3));
    lua_insert(L, 1);
    lua_call(L, nargs, LUA_MULTRET);
    interrupt_after_ll_call(L);
    return lua_gettop(L);
}

// Upvalue: the name without its ll prefix
int ll_unimplemented(lua_State* L)
{
    luaL_error(L, "ll.%s is not implemented in this harness", lua_tostring(L, lua_upvalueindex(1)));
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
    const std::vector<HarnessDetectedRecord>* records = script != nullptr ? script->activeDetected() : nullptr;
    if (records != nullptr && index >= 0 && (size_t)index < records->size())
    {
        const HarnessDetectedRecord& record = (*records)[index];
        auto found = record.find(field);
        if (found != record.end())
        {
            found->second.push(L);
            return 1;
        }
    }

    HarnessValue::defaultFor(signature.returnType).push(L);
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
        script->harness().output(*script, text);
    return 0;
}

int ll_sleep(lua_State* L)
{
    double duration = luaL_checknumber(L, 1);
    if (HarnessScript* script = HarnessScript::of(L))
        script->addSleep(duration);
    return 0;
}

// There is no object to delete, so the script alone stops, with a fault
// that no pcall can catch
int ll_die(lua_State* L)
{
    if (Script* script = Script::fromLuaState(L))
        script->setFault(FaultKind::Runtime, "script died");
    lua_killerror(L, "script died");
}

int ll_get_used_memory(lua_State* L)
{
    Script* script = Script::fromLuaState(L);
    luaSL_pushnativeinteger(L, script != nullptr ? script->getUsedMemory() : 0);
    return 1;
}

int ll_get_free_memory(lua_State* L)
{
    Script* script = Script::fromLuaState(L);
    luaSL_pushnativeinteger(L, script != nullptr ? script->getMemoryLimit() - script->getUsedMemory() : 0);
    return 1;
}

int ll_set_memory_limit(lua_State* L)
{
    int limit = luaL_checkinteger(L, 1);
    Script* script = Script::fromLuaState(L);
    luaSL_pushnativeinteger(L, script != nullptr && script->setMemoryLimit(limit) ? 1 : 0);
    return 1;
}

int ll_get_memory_limit(lua_State* L)
{
    Script* script = Script::fromLuaState(L);
    luaSL_pushnativeinteger(L, script != nullptr ? script->getMemoryLimit() : 0);
    return 1;
}

int script_print(lua_State* L)
{
    std::string text;
    int nargs = lua_gettop(L);
    for (int i = 1; i <= nargs; ++i)
    {
        // As the sim's lsl_print(): no tab after nothing, and each argument
        // ends at its first NUL
        const char* str = luaL_tolstring(L, i, nullptr);
        if (!text.empty())
            text += '\t';
        text += str;
        lua_pop(L, 1);
        if (text.size() > kMaxPrintLen)
            break;
    }
    if (HarnessScript* script = HarnessScript::of(L))
        script->harness().output(*script, text.c_str());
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
    Harness::of(environment.getProvisioner()).populateEnvironment(environment, L);
}

HostCallbacks make_harness_callbacks(HostCallbacks callbacks)
{
    callbacks.populateEnvironment = populate_environment_cb;
    callbacks.setTimerEventCb = set_timer_event_cb;
    callbacks.eventHandlerRegistrationCb = handler_registration_cb;
    return callbacks;
}

void sleep_until_clock(double now, double wake)
{
    if (wake > now)
        std::this_thread::sleep_for(std::chrono::duration<double>(wake - now));
}

} // namespace

// ---------------------------------------------------------------------------
// Harness
// ---------------------------------------------------------------------------

double Harness::now() const
{
    return lua_clock();
}

void Harness::addLog(LogLevel level, const char* source, const char* message)
{
    HarnessLogEntry entry;
    entry.level = level;
    entry.time = now();
    entry.source = source;
    entry.message = message;
    mLogEntries.push_back(std::move(entry));
}

std::vector<HarnessLogEntry> Harness::takeLogEntries()
{
    std::vector<HarnessLogEntry> entries = std::move(mLogEntries);
    mLogEntries.clear();
    return entries;
}

void Harness::populateEnvironment(IEnvironment& environment, lua_State* L)
{
    const bool is_lsl = environment.isLSL();

    luaSL_set_constant_globals(L);
    // Pull in the test-lib helpers (StringLength, GetSubString, ...)
    luaopen_ll(L, true);
    lua_pop(L, 1);

    struct LLTable
    {
        const char* name;
        bool compat;
    };
    // LSL's `ll` has the 0-based index semantics SLua keeps in `llcompat`
    const LLTable tables[] = {{"ll", is_lsl}, {"llcompat", true}};

    struct Native
    {
        const char* name;
        lua_CFunction fn;
    };
    // What the harness does itself
    const Native natives[] = {
        {"llSleep", ll_sleep},
        {"llOwnerSay", ll_owner_say},
        {"llSetTimerEvent", ll_set_timer_event},
        {"llDie", ll_die},
        {"llGetUsedMemory", ll_get_used_memory},
        {"llGetFreeMemory", ll_get_free_memory},
        {"llSetMemoryLimit", ll_set_memory_limit},
        {"llGetMemoryLimit", ll_get_memory_limit},
    };
    // What the sim keeps out of SLua's `ll`, leaving it to `llcompat`
    const char* const compat_only[] = {"ResetTime", "GetAndResetTime", "SetTimerEvent", "SetMemoryLimit"};

    for (const LLTable& table : tables)
    {
        lua_getglobal(L, table.name);
        if (!lua_istable(L, -1))
        {
            lua_pop(L, 1);
            continue;
        }

        for (const Native& native : natives)
        {
            const char* short_name = native.name + 2;
            lua_pushcfunction(L, native.fn, short_name);
            lua_rawsetfield(L, -2, short_name);
        }

        for (const auto& [name, signature] : Luau::luauSL_functions())
        {
            if (name.size() <= 2 || name.compare(0, 2, "ll") != 0)
                continue;
            const char* short_name = name.c_str() + 2;

            lua_pushboolean(L, table.compat);
            lua_pushlstring(L, name.data(), name.size());

            // The stub's third upvalue. The detected records go over
            // whatever the test library has.
            if (Luau::luauSL_detected_field(signature) != nullptr)
            {
                lua_pushboolean(L, table.compat);
                lua_pushlstring(L, name.data(), name.size());
                lua_pushcclosure(L, ll_detected, short_name, 2);
            }
            else
            {
                lua_rawgetfield(L, -3, short_name);
                if (lua_isnil(L, -1))
                {
                    lua_pop(L, 1);
                    lua_pushstring(L, short_name);
                    lua_pushcclosure(L, ll_unimplemented, short_name, 1);
                }
            }

            lua_pushcclosure(L, ll_stub, short_name, 3);
            lua_rawsetfield(L, -2, short_name);
        }

        if (!table.compat)
        {
            for (const char* name : compat_only)
            {
                lua_pushnil(L);
                lua_rawsetfield(L, -2, name);
            }
        }

        lua_pop(L, 1);
    }

    lua_pushcfunction(L, script_print, "print");
    lua_setglobal(L, "print");

    if (mHostPopulate != nullptr)
        mHostPopulate(environment, L);
}

// How much of `text` the sim's utf8str_truncate() keeps of an llOwnerSay()
static size_t truncated_chat_length(const char* text)
{
    size_t len = strlen(text);
    if (len <= kMaxChatLen)
        return len;

    // Back off to the start of a character the limit lands inside of
    size_t end = kMaxChatLen;
    while (end > 0 && ((unsigned char)text[end] & 0xc0) == 0x80)
        --end;
    return end;
}

void Harness::output(HarnessScript& script, const char* text)
{
    Event event;
    event.script = script.weak_from_this();
    event.time = now();
    event.text.assign(text, truncated_chat_length(text));
    mEvents.push_back(std::move(event));
}

void Harness::reportFault(HarnessScript& script)
{
    Event event;
    event.script = script.weak_from_this();
    event.time = now();
    event.type = Event::Type::Fault;
    event.label = script.faultKindName();
    event.text = script.faultText();
    mEvents.push_back(std::move(event));
}

std::shared_ptr<IImage> Harness::getImage(const std::string& name, std::string& error)
{
    auto cached = mImages.find(name);
    if (cached != mImages.end())
        return cached->second.image;

    if (mAssetProvider == nullptr)
    {
        error = "Load error: this harness has nowhere to get " + name + " from";
        return nullptr;
    }

    CachedImage entry;
    if (!mAssetProvider(mAssetContext, name.c_str(), entry.asset, error))
        return nullptr;

    // The environment has to be picked before the image exists
    BytecodeHeader header;
    size_t bytecode_start = 0;
    if (!readBytecodeHeader(entry.asset.data(), entry.asset.size(), header, bytecode_start))
    {
        error = "Load error: " + name + " has no readable asset header";
        return nullptr;
    }

    std::shared_ptr<IEnvironment>& environment = mEnvironments[{header.isLSL, header.apiVersion}];
    if (environment == nullptr)
        environment = createEnvironment(header.isLSL, header.apiVersion);

    ImageConfig config;
    config.asset = entry.asset.data();
    config.assetSize = entry.asset.size();
    config.name = name.c_str();

    entry.image = buildImage(environment, config);
    if (entry.image == nullptr || !entry.image->isValid())
    {
        error = "Load error:\n" + (entry.image != nullptr ? entry.image->getError() : std::string("image build refused"));
        return nullptr;
    }

    std::shared_ptr<IImage> image = entry.image;
    mImages.emplace(name, std::move(entry));
    return image;
}

std::shared_ptr<HarnessScript> Harness::spawn(
    const std::string& name,
    const std::string& label,
    ScriptConfig config,
    std::string& error
)
{
    std::shared_ptr<IImage> image = getImage(name, error);
    if (image == nullptr)
        return nullptr;

    config.scriptId = label.c_str();
    std::shared_ptr<HarnessScript> script = std::static_pointer_cast<HarnessScript>(instantiateScript(image, config));
    if (script == nullptr)
    {
        error = "Error: failed to instantiate " + name;
        return nullptr;
    }
    // Stages the main function (LSL's constructor) as the first handler
    if (!script->loadDefaultState())
    {
        error = "Load error: " + script->faultText();
        return nullptr;
    }

    mScripts.push_back(script);
    return script;
}

bool Harness::runStep()
{
    bool ran = false;
    // A copy, since an override can spawn and remove scripts mid-step. One
    // spawned waits for the next step, and one removed is left stopped.
    const std::vector<std::shared_ptr<HarnessScript>> scripts = mScripts;
    for (const std::shared_ptr<HarnessScript>& script : scripts)
    {
        if (!script->canRun())
            continue;
        ran |= script->run(mQuanta);
        if (script->getFaultKind() != FaultKind::None)
            reportFault(*script);
    }
    return ran;
}

double Harness::nextWakeTime(double now) const
{
    double wake = std::numeric_limits<double>::infinity();
    for (const std::shared_ptr<HarnessScript>& script : mScripts)
        wake = std::min(wake, script->nextWakeTime(now));
    return wake;
}

bool Harness::allIdle() const
{
    for (const std::shared_ptr<HarnessScript>& script : mScripts)
    {
        if (script->hasPending())
            return false;
    }
    return true;
}

bool Harness::runTimed(double seconds, bool until_idle)
{
    double deadline = now() + seconds;
    bool idle = allIdle();

    while (!(until_idle && idle))
    {
        bool ran = runStep();
        idle = allIdle();

        double current = now();
        if (current >= deadline)
            break;
        if (!ran && !(until_idle && idle))
            sleep_until_clock(current, std::min(deadline, nextWakeTime(current)));
    }
    return idle;
}

// ---------------------------------------------------------------------------
// The host's VM
// ---------------------------------------------------------------------------

namespace
{

constexpr const char* kHarnessHandleType = "Harness";
constexpr const char* kScriptHandleType = "HarnessScript";
// Userdata tags for the handles in the host's VM, from the top of the range to
// stay clear of the UTAG_* the VM hands out from the bottom
constexpr int kScriptHandleTag = LUA_UTAG_LIMIT - 1;
constexpr int kHarnessHandleTag = LUA_UTAG_LIMIT - 2;

constexpr const char* kDetectedPrefix = "llDetected";

// What the userdata in the host's VM hold. Each one leads back to its harness, so
// nothing has to find it through a global.
struct HarnessHandle
{
    Harness* harness;
};

struct ScriptHandle
{
    // Expired once the script has been removed
    std::weak_ptr<HarnessScript> script;
    std::string name;
};

void destroy_script_handle(lua_State*, void* handle)
{
    static_cast<ScriptHandle*>(handle)->~ScriptHandle();
}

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

HarnessScript& check_script(lua_State* L, int idx)
{
    auto* handle = static_cast<ScriptHandle*>(lua_touserdatatagged(L, idx, kScriptHandleTag));
    if (handle == nullptr)
        luaL_typeerror(L, idx, kScriptHandleType);
    // The harness keeps it alive past this
    HarnessScript* script = handle->script.lock().get();
    if (script == nullptr)
        luaL_error(L, "script has been removed");
    return *script;
}

// The pushed object, which every harness method takes as its self
Harness& check_harness(lua_State* L, int idx)
{
    auto* handle = static_cast<HarnessHandle*>(lua_touserdatatagged(L, idx, kHarnessHandleTag));
    if (handle == nullptr)
        luaL_typeerror(L, idx, kHarnessHandleType);
    if (handle->harness == nullptr)
        luaL_error(L, "harness has been destroyed");
    return *handle->harness;
}

// Whether a value coerced to a key reads as a uuid, which every key the sim
// supplies is
bool is_uuid_key(lua_State* L, const HarnessValue& value)
{
    const HarnessValue::Key* key = std::get_if<HarnessValue::Key>(&value.v);
    if (key == nullptr || !luaSL_trypushuuidlstring(L, key->v->data(), key->v->size()))
        return false;
    lua_pop(L, 1);
    return true;
}

bool read_detected_record(lua_State* L, int idx, HarnessDetectedRecord& record, std::string& error)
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
        else if (!HarnessValue::read(L, -1, value, error) || !value.coerce(signature->returnType, true, error))
        {
            error = std::string(key) + ": " + error;
            ok = false;
        }
        else if (signature->returnType == Luau::LST_KEY && !is_uuid_key(L, value))
        {
            error = std::string(key) + ": not a uuid";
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

// True if the metatable for `tag` is the harness's own from an earlier
// harness in this VM, false if there is none. Anything else there is an error.
bool check_registered(lua_State* L, int tag, const char* type_name)
{
    lua_getuserdatametatable(L, tag);
    if (lua_isnil(L, -1))
    {
        lua_pop(L, 1);
        return false;
    }

    lua_rawgetfield(L, -1, "__type");
    const char* found = lua_tostring(L, -1);
    bool ours = found != nullptr && strcmp(found, type_name) == 0;
    lua_pop(L, 2);
    if (!ours)
        luaL_error(L, "userdata tag %d is taken, the harness needs it for %s", tag, type_name);
    return true;
}

} // namespace

// ---------------------------------------------------------------------------
// Calls from a script into the manager
// ---------------------------------------------------------------------------

namespace
{

struct OverrideCall
{
    int handle_ref = LUA_NOREF;
    const std::vector<HarnessValue>* args = nullptr;
    bool returns = false;

    bool read_ok = true;
    HarnessValue result;
    std::string error;
};

// Calls the override, its second argument, in the manager's VM. Run under
// lua_pcall() so nothing raised there unwinds into the calling script's VM.
int override_trampoline(lua_State* M)
{
    OverrideCall& call = *static_cast<OverrideCall*>(lua_tolightuserdata(M, 1));
    const int nargs = (int)call.args->size();
    luaL_checkstack(M, nargs + 2, "override arguments");

    lua_getref(M, call.handle_ref);
    // A list's elements have no declared type to be coerced back to, so its
    // integers have to still be integers if the manager returns them
    for (const HarnessValue& arg : *call.args)
        arg.push(M, true);
    lua_call(M, nargs + 1, call.returns ? 1 : 0);

    if (call.returns)
        call.read_ok = HarnessValue::read(M, -1, call.result, call.error);
    return 0;
}

} // namespace

bool Harness::pushOverride(const HarnessScript& script, const SLFunctionSignature& signature)
{
    if (script.mOverridesRef == LUA_NOREF)
        return false;

    lua_State* M = mScriptCallThread;
    lua_checkstack(M, 4);
    lua_pushvalue(M, 1);
    lua_getref(M, script.mOverridesRef);
    lua_rawgetfield(M, -1, signature.name.c_str() + 2);
    lua_remove(M, -2);
    if (!lua_isnil(M, -1))
        return true;
    lua_settop(M, 1);
    return false;
}

int Harness::callOverride(lua_State* L, HarnessScript& script, const SLFunctionSignature& signature, bool compat)
{
    const char* short_name = signature.name.c_str() + 2;
    lua_State* M = mScriptCallThread;
    // What the thread's stack goes back to: the trampoline alone
    const int base = 1;

    const int nparams = (int)signature.params.size();
    if (lua_gettop(L) < nparams)
    {
        lua_settop(M, base);
        luaL_error(L, "ll.%s expects %d arguments, got %d", short_name, nparams, lua_gettop(L));
    }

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
        if (!HarnessValue::read(L, i + 1, args[i], error) || !args[i].coerce(type, false, error))
        {
            lua_settop(M, base);
            luaL_error(L, "ll.%s argument %d (%s): %s", short_name, i + 1, param.name.c_str(), error.c_str());
        }
    }

    OverrideCall call;
    call.handle_ref = script.mHandleRef;
    call.args = &args;
    call.returns = signature.returnType != Luau::LST_NULL;

    lua_pushlightuserdata(M, &call);
    lua_insert(M, -2);
    if (lua_pcall(M, 2, 0, 0) != LUA_OK)
    {
        error = lua_type(M, -1) == LUA_TSTRING ? lua_tostring(M, -1) : "error in manager function";
        lua_settop(M, base);
        luaL_error(L, "ll.%s: %s", short_name, error.c_str());
    }
    lua_settop(M, base);

    if (!call.returns)
        return 0;

    if (!call.read_ok || !call.result.coerce(signature.returnType, script.isLSL() || compat, call.error))
        luaL_error(L, "ll.%s return value: %s", short_name, call.error.c_str());

    call.result.push(L);
    return 1;
}

// ---------------------------------------------------------------------------
// Manager bindings
// ---------------------------------------------------------------------------

void Harness::checkOutsideWindow(lua_State* L, const char* what)
{
    if (mWindowScript != nullptr)
        luaL_error(L, "%s cannot be called while a script is running (from an override)", what);
}

int Harness::pushEvents(lua_State* L)
{
    std::vector<Event> events = std::move(mEvents);
    mEvents.clear();

    for (HarnessLogEntry& entry : takeLogEntries())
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
        else if (std::shared_ptr<HarnessScript> script = event.script.lock())
        {
            lua_getref(L, script->mHandleRef);
            lua_setfield(L, -2, "script");
        }

        lua_rawseti(L, -2, ++index);
    }
    return 1;
}

// Pushes a validated, frozen copy of the overrides table at `idx`
static void clone_overrides(lua_State* L, int idx)
{
    lua_newtable(L);
    int clone_idx = lua_gettop(L);

    lua_pushnil(L);
    while (lua_next(L, idx) != 0)
    {
        if (lua_type(L, -2) != LUA_TSTRING)
            luaL_error(L, "overrides are keyed by function name, not by a %s", luaL_typename(L, -2));
        const char* name = lua_tostring(L, -2);
        if (Luau::luauSL_find_function((std::string("ll") + name).c_str()) == nullptr)
            luaL_error(L, "ll.%s is not a function in builtins.txt (name it without its ll prefix)", name);
        if (!lua_isfunction(L, -1))
            luaL_error(L, "the override for ll.%s is a %s, not a function", name, luaL_typename(L, -1));
        lua_rawsetfield(L, clone_idx, name);
    }
    lua_setreadonly(L, clone_idx, true);
}

int Harness::harness_spawn(lua_State* L)
{
    Harness& harness = check_harness(L, 1);

    std::string name = luaL_checkstring(L, 2);
    std::string label = name;
    ScriptConfig config;
    int overrides_idx = 0;
    if (lua_istable(L, 3))
    {
        lua_getfield(L, 3, "name");
        if (!lua_isnil(L, -1))
            label = luaL_checkstring(L, -1);
        lua_getfield(L, 3, "memory_limit");
        if (!lua_isnil(L, -1))
            config.memoryLimit = luaL_checkinteger(L, -1);
        lua_pop(L, 2);

        lua_getfield(L, 3, "overrides");
        if (lua_istable(L, -1))
        {
            clone_overrides(L, lua_gettop(L));
            overrides_idx = lua_gettop(L);
        }
        else if (!lua_isnil(L, -1))
        {
            luaL_error(L, "overrides is a %s, not a table", luaL_typename(L, -1));
        }
    }

    std::string error;
    std::shared_ptr<HarnessScript> script = harness.spawn(name, label, config, error);
    if (script == nullptr)
        luaL_error(L, "%s", error.c_str());

    if (overrides_idx != 0)
    {
        lua_pushvalue(L, overrides_idx);
        script->mOverridesRef = lua_ref(L, -1);
        lua_pop(L, 1);
    }

    new (lua_newuserdatataggedwithmetatable(L, sizeof(ScriptHandle), kScriptHandleTag)) ScriptHandle{script, script->mName};
    script->mHandleRef = lua_ref(L, -1);
    return 1;
}

int Harness::harness_step(lua_State* L)
{
    Harness& harness = check_harness(L, 1);
    int count = luaL_optinteger(L, 2, 1);

    harness.checkOutsideWindow(L, "step");
    bool ran = false;
    for (int i = 0; i < count; ++i)
        ran |= harness.runStep();

    lua_pushboolean(L, ran);
    return 1 + harness.pushEvents(L);
}

int Harness::harness_run_for(lua_State* L)
{
    Harness& harness = check_harness(L, 1);
    double seconds = luaL_checknumber(L, 2);

    harness.checkOutsideWindow(L, "run_for");
    harness.runTimed(seconds, false);
    return harness.pushEvents(L);
}

int Harness::harness_run_until_idle(lua_State* L)
{
    Harness& harness = check_harness(L, 1);
    double seconds = luaL_optnumber(L, 2, std::numeric_limits<double>::infinity());

    harness.checkOutsideWindow(L, "run_until_idle");
    bool idle = harness.runTimed(seconds, true);

    lua_pushboolean(L, idle);
    return 1 + harness.pushEvents(L);
}

int Harness::harness_time(lua_State* L)
{
    lua_pushnumber(L, check_harness(L, 1).now());
    return 1;
}

int Harness::script_index(lua_State* L)
{
    auto* handle = static_cast<ScriptHandle*>(lua_touserdatatagged(L, 1, kScriptHandleTag));
    if (handle == nullptr)
        luaL_typeerror(L, 1, kScriptHandleType);
    const char* key = luaL_checkstring(L, 2);
    // Answered once the script is gone, where the methods raise when called
    if (strcmp(key, "status") == 0)
    {
        std::shared_ptr<HarnessScript> script = handle->script.lock();
        lua_pushstring(L, script != nullptr ? script->statusName() : "dead");
        return 1;
    }
    if (strcmp(key, "name") == 0)
    {
        lua_pushlstring(L, handle->name.data(), handle->name.size());
        return 1;
    }
    lua_rawgetfield(L, lua_upvalueindex(1), key);
    return 1;
}

int Harness::script_post(lua_State* L)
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

        std::vector<HarnessDetectedRecord> records(lua_objlen(L, 3));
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
        // The id of a link_message is whatever a script sent, rarely a real
        // uuid, so the sim hands it to SLua as a string
        const bool script_supplied = event == Luau::LSLEvent::LinkMessage && i == 3;
        if (script_supplied && !script.isLSL())
            type = Luau::LST_STRING;
        if (!HarnessValue::read(L, i + 3, args[i], error) || !args[i].coerce(type, true, error))
            luaL_error(L, "%s argument %d (%s): %s", event_name, i + 1, (*params)[i].name.c_str(), error.c_str());
        if (type == Luau::LST_KEY && !script_supplied && !is_uuid_key(L, args[i]))
            luaL_error(L, "%s argument %d (%s): not a uuid", event_name, i + 1, (*params)[i].name.c_str());
    }
    lua_pushboolean(L, script.postEvent(event, std::move(args)));
    return 1;
}

int Harness::script_sleep(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    script.addSleep(luaL_checknumber(L, 2));
    return 0;
}

int Harness::script_set_running(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    luaL_checktype(L, 2, LUA_TBOOLEAN);
    script.mStopped = !lua_toboolean(L, 2);
    if (script.mStopped)
        script.yieldIfRunning();
    return 0;
}

int Harness::script_fault(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    if (script.getFaultKind() == FaultKind::None)
        return 0;
    std::string text = script.faultText();
    lua_pushstring(L, script.faultKindName());
    lua_pushlstring(L, text.data(), text.size());
    return 2;
}

int Harness::script_used_memory(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    lua_pushinteger(L, script.getUsedMemory());
    return 1;
}

int Harness::script_reset(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    Harness& harness = script.harness();
    // As reset_other_script_func(): mid-window, only a faulted script is
    // reset on the spot. A live one is reset when it is next run, losing any
    // events posted to it until then.
    if (harness.mWindowScript != nullptr && script.getFaultKind() == FaultKind::None)
    {
        script.mResetPending = true;
        script.yieldIfRunning();
        return 0;
    }
    if (!script.resetNow())
        luaL_error(L, "failed to reset %s", script.mName.c_str());
    return 0;
}

int Harness::script_remove(lua_State* L)
{
    HarnessScript& script = check_script(L, 1);
    Harness& harness = script.harness();

    lua_unref(L, script.mHandleRef);
    lua_unref(L, script.mOverridesRef);
    script.mHandleRef = script.mOverridesRef = LUA_NOREF;
    // Mid-step the script outlives this, held by the step, but dead to the
    // manager and never run again
    static_cast<ScriptHandle*>(lua_touserdatatagged(L, 1, kScriptHandleTag))->script.reset();
    script.mStopped = true;
    script.yieldIfRunning();
    harness.mScripts.erase(std::find(harness.mScripts.begin(), harness.mScripts.end(), script.shared_from_this()));
    return 0;
}

int Harness::script_stats(lua_State* L)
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

void Harness::registerMetatables(lua_State* L)
{
    bool harness_registered = check_registered(L, kHarnessHandleTag, kHarnessHandleType);
    bool script_registered = check_registered(L, kScriptHandleTag, kScriptHandleType);
    if (harness_registered && script_registered)
        return;

    static const luaL_Reg harness_methods[] = {
        {"spawn", harness_spawn},
        {"step", harness_step},
        {"run_for", harness_run_for},
        {"run_until_idle", harness_run_until_idle},
        {"time", harness_time},
        {NULL, NULL},
    };
    lua_newtable(L);
    lua_pushstring(L, kHarnessHandleType);
    lua_setfield(L, -2, "__type");
    lua_newtable(L);
    luaL_register(L, NULL, harness_methods);
    lua_setfield(L, -2, "__index");
    lua_setuserdatametatable(L, kHarnessHandleTag);

    static const luaL_Reg script_methods[] = {
        {"post", script_post},
        {"sleep", script_sleep},
        {"set_running", script_set_running},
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
    lua_setuserdatadtor(L, kScriptHandleTag, destroy_script_handle);
}

// The manager's tointeger(): a plain number inside a list reaches LSL as a float
static int manager_tointeger(lua_State* L)
{
    if (lua_type(L, 1) == LUA_TINTEGER)
    {
        lua_settop(L, 1);
        return 1;
    }

    double number = luaL_checknumber(L, 1);
    if (number != floor(number) || number < -2147483648.0 || number > 2147483647.0)
        luaL_error(L, "number is not a 32-bit integer");
    luaSL_pushinteger(L, (int32_t)number);
    return 1;
}

Harness::Harness(lua_State* L, const HarnessOptions& options)
    : Provisioner<HarnessScript>(make_harness_callbacks(options.callbacks))
    , mQuanta(options.quanta)
    , mAssetProvider(options.assetProvider)
    , mAssetContext(options.assetContext)
    , mHostPopulate(options.callbacks.populateEnvironment)
{
    if (!LUAU_IS_SL_VM(L))
        luaL_error(L, "the harness needs a VM with the SL runtime state installed");

    registerMetatables(L);

    lua_pushcfunction(L, manager_tointeger, "tointeger");
    lua_setglobal(L, "tointeger");

    mScriptCallThread = lua_newthread(L);
    mScriptCallThreadRef = lua_ref(L, -1);
    lua_pop(L, 1);
    lua_pushcfunction(mScriptCallThread, override_trampoline, "override");

    auto* handle = static_cast<HarnessHandle*>(lua_newuserdatataggedwithmetatable(L, sizeof(HarnessHandle), kHarnessHandleTag));
    handle->harness = this;
    mSelfRef = lua_ref(L, -1);
    lua_pop(L, 1);
}

// Whatever the VM still holds of the harness is left pointing at nothing
Harness::~Harness()
{
    LUAU_ASSERT(mWindowScript == nullptr);

    lua_State* L = mScriptCallThread;
    lua_checkstack(L, 1);

    // The scripts' handles go dead with the scripts
    for (const std::shared_ptr<HarnessScript>& script : mScripts)
    {
        lua_unref(L, script->mHandleRef);
        lua_unref(L, script->mOverridesRef);
    }

    lua_getref(L, mSelfRef);
    static_cast<HarnessHandle*>(lua_touserdatatagged(L, -1, kHarnessHandleTag))->harness = nullptr;
    lua_pop(L, 1);
    lua_unref(L, mSelfRef);
    lua_unref(L, mScriptCallThreadRef);

    mScripts.clear();
}

void Harness::push(lua_State* L) const
{
    lua_getref(L, mSelfRef);
}

} // namespace Executor
} // namespace Luau
