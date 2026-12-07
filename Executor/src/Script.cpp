#include "Luau/Script.h"
#include "Luau/LSLBuiltins.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <exception>

#include "lualib.h"
#include "llsl.h"

#include "ldebug.h"
#include "lgc.h"
#include "lstate.h"

namespace Luau
{
namespace Executor
{

// Buckets unrecognized persisted fault kinds instead of trusting the byte
static FaultKind validate_fault_kind(uint8_t kind)
{
    if (kind <= (uint8_t)FaultKind::UnexpectedYield || kind == (uint8_t)FaultKind::Unknown)
        return (FaultKind)kind;
    return FaultKind::Unknown;
}

// basically just lua_resume, but it catches hard OoM errors too.
static int safe_lua_resume(lua_State* L, lua_State* from, int nargs)
{
    try
    {
        return lua_resume(L, from, nargs);
    }
    catch (lua_exception& ex)
    {
        // What can escape lua_resume's protected path is an allocation failure
        // at the memory limit while the error object is being materialized.
        if (ex.getStatus() == LUA_ERRMEM)
        {
            return LUA_ERRMEM;
        }
        throw;
    }
}

// Used when we're executing something in the current scope. Generally
// only used via its subclass `HandlerScope` except in the LSL ctor case.
class Script::ExecutionScope
{
public:
    explicit ExecutionScope(Script* execute)
        : mExecute(execute)
    {
        LUAU_ASSERT(!execute->mInExecution);
        execute->mInExecution = true;
        // If we started running this then we expect there to be allocations.
        // The exact size is almost certainly going to be dirty.
        execute->mExactSizeDirty = true;
    }
    ~ExecutionScope()
    {
        mExecute->mInExecution = false;
        mExecute->mExactSizeDirty = true;
    }

private:
    Script* mExecute;
};

// Cleans up handler context when throwing
// Handler context is a lot more sensitive and we _really_ don't want to mess it up,
// so we use RAII to ensure it's always sane when the stack is unwound.
class Script::HandlerScope
{
public:
    HandlerScope(Script* execute, bool new_thread)
        : mExecute(execute)
        , mExecutionScope(execute)
    {
        lua_State* instance = execute->mInstance.thread();
        if (new_thread)
        {
            // Handler thread lives permanently at position 1 on the instance and gets
            // reset via lua_resetthread between handlers - no allocation needed here.
            LUAU_ASSERT(lua_gettop(instance) == 1);
            LUAU_ASSERT(lua_isthreadreset(lua_tothread(instance, 1)));
        }
        else
        {
            LUAU_ASSERT(lua_gettop(instance) == 1);
        }

        LUAU_ASSERT(!execute->mHandlerState);
        execute->mHandlerState = lua_tothread(instance, 1);
        LUAU_ASSERT(execute->mHandlerState != nullptr);
    }
    ~HandlerScope()
    {
        mExecute->mHandlerState = nullptr;
    }

private:
    Script* mExecute;
    ExecutionScope mExecutionScope;
};

Script::Script(const std::shared_ptr<IImage>& image, const ScriptConfig& config)
    // Each script gets (well, _is_) its own lua_SLRuntimeState.
    : lua_SLRuntimeState(image->getRuntimeState())
    , mHostContext(config.hostContext)
    , mImage(image)
    , mIsLSL(image->isLSL())
    , mAPIVersion(image->getAPIVersion())
    , mChargedBytecodeSize(image->getChargedBytecodeSize())
    , mScriptId(config.scriptId ? config.scriptId : "")
    , mMemoryLimit(config.memoryLimit)
{
    LUAU_ASSERT(image->isValid());

    // This will mark our `lua_State` (and those of any of our child threads) as being owned
    // by a `Script`, and that `L->userdata` may be cast to a `Script*` to get back to `this`
    // from our `mInstance`'s `lua_State`.
    slStateKind = LUA_SLSTATE_SCRIPT;

    // Copy all these callbacks into members so we have quick access.
    const HostCallbacks& callbacks = image->getProvisioner().getCallbacks();
    clockProvider = callbacks.clockProvider;
    performanceClockProvider = callbacks.performanceClockProvider;
    randomProvider = callbacks.randomProvider;
    setTimerEventCb = callbacks.setTimerEventCb;
    eventHandlerRegistrationCb = callbacks.eventHandlerRegistrationCb;
    changeStateCb = Script::changeStateCallback;
    mQuantaClockProvider = callbacks.quantaClockProvider;

    mInterruptInstaller = image->getProvisioner().getInterruptInstaller();
    LUAU_ASSERT(mInterruptInstaller != nullptr);
    mCallbacks = lua_callbacks(image->getEnvironment().getBaseState());
}

Script::~Script()
{
    LUAU_ASSERT(!mHandlerState && !mInExecution && !mRunWindowOpen);
    // mInstance releases its anchor before mImage lets go of the VM, by
    // member declaration order.
}

RunWindow::RunWindow(Script& script, double quanta)
    : mScript(&script)
{
    script.beginRunWindow(quanta);
}

RunWindow::~RunWindow()
{
    close();
}

RunWindow::RunWindow(RunWindow&& other) noexcept
    : mScript(other.mScript)
{
    other.mScript = nullptr;
}

void RunWindow::close()
{
    if (mScript == nullptr)
        return;
    mScript->endRunWindow();
    mScript = nullptr;
}

// static
void Script::installVMCallbacks(lua_State* L)
{
    lua_Callbacks* callbacks = lua_callbacks(L);
    callbacks->interrupt = Script::interruptHandler;
    callbacks->userthread = Script::userThreadCallback;
    callbacks->beforeallocate = Script::memoryLimitCallback;
    callbacks->beforethreaduse = Script::threadUseCallback;
}

// Given an arbitrary `lua_State*`, see if it can be traced back to a
// particular `Script`
Script* Script::fromLuaState(lua_State* L)
{
    auto* runtime_state = static_cast<lua_SLRuntimeState*>(L->userdata);
    if (runtime_state == nullptr)
        return nullptr;
    if ((runtime_state->slIdentifier & LUA_SL_IDENTIFIER_MASK) != LUA_SL_IDENTIFIER)
        return nullptr;
    if (runtime_state->slStateKind != LUA_SLSTATE_SCRIPT)
        return nullptr;
    return static_cast<Script*>(runtime_state);
}

bool Script::reset()
{
    LUAU_ASSERT(!mInExecution);

    // Whatever was running is forfeit, so we always satisfy loadDefaultState()'s
    // "no live instance" precondition.
    mInstance = Instance();
    // A reset also puts the memory limit back to the default, like
    // llResetScript(). A first load keeps whatever the host configured.
    mMemoryLimit = kDefaultMemoryLimit;

    return loadDefaultState();
}

bool Script::loadDefaultState()
{
    // Loading over a live instance is a host sequencing bug, not a script state
    LUAU_ASSERT_ALWAYS(!mInExecution && !mInstance);

    mMaxPossibleSize = 0;
    mExactSize = 0;
    mExactSizeDirty = true;
    mYieldDue = false;
    mMandatoryYieldRaised = false;
    mMandatoryDeadline = 0.0;
    mExcludedTime = 0.0;
    mWindowAllocations = 0;
    mSleep = 0.0f;
    mMainFunctionComplete = false;
    clearFault();

    // Alright, let's fork off a new instance
    mInstance = mImage->forkInstance(this);
    if (!mInstance)
    {
        setFault(FaultKind::Runtime, "Failed to fork script instance");
        return false;
    }
    lua_State* instance = mInstance.thread();

    mCurrentState = 0;
    mNextState = 0;
    mCurrentHandler = LSLEventBit::StateEntry;
    mStickyHandler = LSLEventBit::StateEntry;
    // For LSL, we need to let it know that `state_entry()`
    // is pending, because we abuse `state_entry`'s handler
    // flag to also mean "in the main function".
    mCurrentEvents = mIsLSL ? LSLEventBit::StateEntry : 0;
    mEventHandlers = stateHandlerMask(0);

    // Attach the LLEvents/LLTimers managers for SLua
    if (!mIsLSL)
    {
        luaSL_createeventmanager(instance);
        lua_pushvalue(instance, -1);
        lua_pushvalue(instance, -1);
        lua_setglobal(instance, "LLEvents");
        lua_setglobal(instance, LLEVENTS_GLOBAL_NAME);

        luaSL_createtimermanager(instance);
        lua_pushvalue(instance, -1);
        lua_setglobal(instance, "LLTimers");
        lua_setglobal(instance, LLTIMERS_GLOBAL_NAME);
    }

    // Create the persistent handler thread and stage the main function on it,
    // to be run as the first handler.
    lua_newthread(instance);
    lua_insert(instance, 1);
    LUAU_ASSERT(lua_getmemcat(lua_tothread(instance, 1)) == kUserMemcat);
    lua_xmove(instance, lua_tothread(instance, 1), 1);

    LUAU_ASSERT(lua_gettop(instance) == 1);
    return true;
}

void Script::beginRunWindow(double quanta)
{
    LUAU_ASSERT(mInstance);
    LUAU_ASSERT(!mRunWindowOpen);
    LUAU_ASSERT(mSleep == 0.0f);
    LUAU_ASSERT(!mForceYield);

    mRunWindowOpen = true;
    mYieldDue = false;
    mMandatoryYieldRaised = false;
    mMandatoryDeadline = 0.0;
    mExcludedTime = 0.0;
    mWindowAllocations = 0;
    mWindowStart = mQuantaClockProvider();
    mQuanta = quanta;

    // Park the GC for the window, endRunWindow() pays down the debt.
    // The time it took to GC something arbitrary during the window doesn't
    // necessarily have any relation to anything that happened during the window,
    // so we just do it at the end to discount it for now.
    global_State* global = mImage->getEnvironment().getBaseState()->global;
    mSavedGCThreshold = global->GCthreshold;
    global->GCthreshold = SIZE_MAX;

    mInterruptInstaller->installWithin(mCallbacks, quanta);
}

void Script::endRunWindow()
{
    LUAU_ASSERT(mRunWindowOpen);
    mRunWindowOpen = false;
    mForceYield = false;

    mInterruptInstaller->cancel();
    // A fired handler would otherwise linger through the catch-up below
    mCallbacks->interrupt = nullptr;

    lua_State* base = mImage->getEnvironment().getBaseState();
    global_State* global = base->global;
    LUAU_ASSERT(global->GCthreshold == SIZE_MAX);
    // Restore before stepping, the pacer computes its debt from the threshold.
    global->GCthreshold = mSavedGCThreshold;
    while (luaC_needsGC(base))
        luaC_step(base, false);
}

void Script::setSleep(float sleep)
{
    mSleep = sleep;
    if (sleep > 0.0f && mRunWindowOpen)
        mInterruptInstaller->installNow();
}

void Script::setForceYield(bool force)
{
    mForceYield = force;
    if (force && mRunWindowOpen)
        mInterruptInstaller->installNow();
}

RunResult Script::callEventHandler(int event_index, PushArgsFn pushArgs, void* push_args_ctx)
{
    if (mFaultKind != FaultKind::None)
    {
        logWarn(logSource(), "Refusing to run event %d handler on a faulted script", event_index);
        return {HandlerRunStatus::Fault, 0};
    }
    if (isHandlerActive())
    {
        logWarn(logSource(), "Ignoring call to event %d handler while another handler is resumable", event_index);
        return {HandlerRunStatus::Refused, 0};
    }
    const char* event_name = lslEventName(event_index);
    LUAU_ASSERT_ALWAYS(event_name != nullptr);

    auto event_bit = lslEventBit(event_index);
    mStickyHandler = mCurrentHandler = event_bit;
    mCurrentEvents &= ~event_bit;

    // Track the new thread as mHandlerState and make sure it's cleaned up correctly
    HandlerScope handler_scope(this, true);
    MemcatGuard memcat_guard{mInstance.thread(), kUserMemcat};

    int status = LUA_OK;

    // Wrap setup in try/catch - stack growth or string operations can throw
    // LUA_ERRMEM if the script is at its memory limit.
    try
    {
        if (!mIsLSL)
        {
            lua_getfield(mHandlerState, LUA_REGISTRYINDEX, LLEVENTS_HANDLEEVENT_KEY);
            lua_getglobal(mHandlerState, LLEVENTS_GLOBAL_NAME);
        }
        else
        {
            pushEventHandlerFunction(mHandlerState, event_name);
        }

        if (!lua_isfunction(mHandlerState, 1))
        {
            // Either the host dispatched an event this script never handled,
            // or a handler global was replaced with a non-function.
            destroyHandlerThread();
            logWarn(logSource(), "No %s handler to call", event_name);
            return {HandlerRunStatus::NotRun, 0};
        }

        if (!mIsLSL)
        {
            // LLEvents needs a string event name before the args
            lua_pushstring(mHandlerState, event_name);
        }
    }
    catch (lua_exception& err)
    {
        // probably a memory error...
        status = err.getStatus();
    }

    if (status != LUA_OK)
        return handleEventHandlerStatus(status);

    const int arg_base = lua_gettop(mHandlerState);
    LUAU_ASSERT(arg_base == (mIsLSL ? 1 : 3));

    // push any arguments that need to be pushed onto the stack
    if (pushArgs)
    {
        try
        {
            pushArgs(mHandlerState, push_args_ctx);
        }
        catch (lua_exception& err)
        {
            // Sometimes we can't even allocate enough memory for the error message,
            // so Lua has to throw.
            status = err.getStatus();
        }
    }

    if (status != LUA_OK)
        return handleEventHandlerStatus(status);

    int num_args = lua_gettop(mHandlerState) - arg_base;

    if (!mIsLSL)
    {
        // Need to take `self` and `event_name` into account when calling into `LLEvents`!
        num_args += 2;
    }

    status = safe_lua_resume(mHandlerState, nullptr, num_args);
    return handleEventHandlerStatus(status);
}

RunResult Script::resumeEventHandler()
{
    if (mFaultKind != FaultKind::None)
    {
        logWarn(logSource(), "Refusing to resume a handler on a faulted script");
        return {HandlerRunStatus::Fault, 0};
    }
    // Resuming a reset handler thread would hand lua_resume an empty stack
    if (!isHandlerActive())
    {
        logWarn(logSource(), "Ignoring resume with no resumable handler");
        return {HandlerRunStatus::Refused, 0};
    }

    HandlerScope handler_scope(this, false);
    MemcatGuard memcat_guard{mInstance.thread(), kUserMemcat};

    int status = safe_lua_resume(mHandlerState, nullptr, 0);
    return handleEventHandlerStatus(status);
}

bool Script::isHandlerActive() const
{
    if (!mInstance || lua_gettop(mInstance.thread()) < 1)
        return false;
    lua_State* handler = lua_tothread(mInstance.thread(), 1);
    return handler != nullptr && !lua_isthreadreset(handler);
}

void Script::setLuaFaultFromStatus(lua_State* L, int status)
{
    if (status == LUA_OK)
        return;

    // Don't clobber an existing fault if we already have one
    if (mFaultKind != FaultKind::None)
        return;

    // Acts as a signal that we've registered all of our event handlers, and
    // don't need to be greedy about events anymore. Crashed scripts tell no tales.
    mMainFunctionComplete = true;

    if (status == LUA_YIELD)
    {
        mFaultKind = FaultKind::UnexpectedYield;
        mFaultString = "unexpected yield";
        mExtendedFaultString = "";
    }
    else if (status == LUA_BREAK)
    {
        // TODO: Uhhhh what? Would this even happen?
        //  this isn't really an error and needs no fault?
        mFaultKind = FaultKind::Timeout;
        mFaultString = "exceeded time limit";
        mExtendedFaultString = "";
    }
    else
    {
        // Nothing here may touch the script's heap: lua_resume() has returned,
        // so an allocation the limit refuses would throw straight into the host.
        std::string fault_string;
        if (status == LUA_ERRMEM)
        {
            fault_string = LUA_MEMERRMSG;
        }
        else if (lua_type(L, -1) == LUA_TSTRING)
        {
            size_t len;
            const char* msg = lua_tolstring(L, -1, &len);
            fault_string.assign(msg, len);
        }
        else
        {
            fault_string = std::string("error object is a ") + lua_typename(L, lua_type(L, -1)) + " value";
        }

        if (status == LUA_ERRMEM)
        {
            mFaultKind = FaultKind::OutOfMemory;
            mFaultString = fault_string;
        }
        else if (mMandatoryYieldRaised)
        {
            mFaultKind = FaultKind::Timeout;
            mFaultString = "exceeded time limit";
        }
        else
        {
            mFaultKind = FaultKind::Runtime;
            mFaultString = "runtime error";
        }

        mExtendedFaultString = fault_string;
        const char* traceback = lua_debugtrace(L);
        if (traceback != nullptr)
        {
            mExtendedFaultString += "\n";
            mExtendedFaultString += traceback;
        }

        logInfo(logSource(), "Script error: %s", fault_string.c_str());
    }
}

RunResult Script::handleEventHandlerStatus(int status)
{
    switch (status)
    {
    case LUA_OK:
    {
        if (mFaultKind != FaultKind::None)
        {
            destroyHandlerThread();
            return {HandlerRunStatus::Fault, 0};
        }
        // Report the completion on the transition only, so the host acts on
        // it exactly once.
        bool first_completion = !mMainFunctionComplete;
        mMainFunctionComplete = true;
        // state_exit is already part of a change, it can only retarget it
        bool state_changed = mIsLSL && isStateChangePending() && mCurrentHandler != LSLEventBit::StateExit;
        destroyHandlerThread();
        if (state_changed)
        {
            // The departing state's state_exit runs first, if it has one.
            // The host commits the change with nextState() after that.
            if (mEventHandlers & LSLEventBit::StateExit)
                mCurrentEvents |= LSLEventBit::StateExit;
            return {HandlerRunStatus::StateChange, mNextState, first_completion};
        }
        return {HandlerRunStatus::Ok, 0, first_completion};
    }
    case LUA_YIELD:
        if (mFaultKind != FaultKind::None)
        {
            destroyHandlerThread();
            return {HandlerRunStatus::Fault, 0};
        }
        // Preemption goes through lua_break, so a yield is the script's own
        // coroutine.yield on the handler thread
        if (lua_gettop(mHandlerState) > 0)
        {
            // Value-bearing yields are reserved for the engine's own use
            setFault(FaultKind::UnexpectedYield, "unexpected yield");
            destroyHandlerThread();
            return {HandlerRunStatus::Fault, 0};
        }
        return {HandlerRunStatus::Preempted, 0};
    case LUA_BREAK:
        if (mFaultKind != FaultKind::None)
        {
            destroyHandlerThread();
            return {HandlerRunStatus::Fault, 0};
        }
        return {HandlerRunStatus::Preempted, 0};
    default:
        setLuaFaultFromStatus(mHandlerState, status);
        destroyHandlerThread();
        return {HandlerRunStatus::Fault, 0};
    }
}

void Script::changeStateCallback(lua_State* L, int new_state)
{
    Script* script = fromLuaState(L);
    if (script == nullptr || !script->mIsLSL)
        luaL_error(L, "state changes are not supported here");
    if (new_state < 0 || (size_t)new_state >= script->mImage->getStateHandlerMasks().size())
        luaL_error(L, "invalid state change");
    // Asking for the current state does nothing, not even to an earlier request
    if (new_state != script->mCurrentState)
        script->mNextState = new_state;
}

void Script::destroyHandlerThread()
{
    lua_State* instance = mInstance.thread();
    LUAU_ASSERT(lua_gettop(instance) == 1 && lua_tothread(instance, 1) == mHandlerState);
    lua_resetthread(lua_tothread(instance, 1));
    mHandlerState = nullptr;
    mCurrentHandler = 0;
}

void Script::abortHandler()
{
    LUAU_ASSERT(!mInExecution);
    if (!isHandlerActive())
        return;
    // Whatever the handler left half-done, including coroutines it had
    // resumed, can't be trusted, so the script doesn't carry on past it
    logError(logSource(), "Host aborted an in-flight handler, faulting the script");
    setFault(FaultKind::Unknown, "handler aborted by host");
    lua_resetthread(lua_tothread(mInstance.thread(), 1));
    mCurrentHandler = 0;
}

uint64_t Script::stateHandlerMask(int state) const
{
    if (!mIsLSL)
        return 0;
    const std::vector<uint64_t>& masks = mImage->getStateHandlerMasks();
    if (state < 0 || (size_t)state >= masks.size())
        return 0;
    return masks[state];
}

void Script::setEventHandlers(uint64_t handlers)
{
    // The asset header is authoritative for LSL
    LUAU_ASSERT(!mIsLSL);
    mEventHandlers = handlers;
}

uint64_t Script::nextState()
{
    LUAU_ASSERT(mIsLSL);
    LUAU_ASSERT(!mInExecution);
    mCurrentState = mNextState;
    mEventHandlers = stateHandlerMask(mCurrentState);
    // A state without state_entry has nothing pending
    mCurrentEvents = LSLEventBit::StateEntry & mEventHandlers;
    return mEventHandlers;
}

void Script::pushEventHandlerFunction(lua_State* L, const char* event_name)
{
    LUAU_ASSERT(mIsLSL);

    // We don't want any allocs here to count against the user
    MemcatGuard guard{L, kSystemMemcat};

    // Figure out what the function name for this handler should be
    char eh_global_name[256] = {0};
    snprintf(eh_global_name, sizeof(eh_global_name), "_e%d/%s", mCurrentState, event_name);
    lua_getglobal(L, eh_global_name);
}

bool Script::serializeState(std::string& out)
{
    LUAU_ASSERT(!mInExecution);

    out.clear();

    if (!mInstance)
        return false;

    std::string ares_blob;
    if (!mImage->serializeInstance(mInstance, ares_blob))
        return false;

    const StateFingerprint fingerprint = getStateFingerprint();

    ByteWriter writer{out};
    // Our fingerprint leads as the family magic, so a tool that only knows
    // the base layout can read the core section of any subclass's payload.
    // The concrete class's fingerprint follows and says whose payload it is.
    writer.writeBytes(kScriptStateFingerprint.tag, sizeof(kScriptStateFingerprint.tag));
    writer.writeU32(kScriptStateFingerprint.major);
    writer.writeU32(kScriptStateFingerprint.minor);
    // Each fingerprint is followed by its section's required feature mask:
    // the blocks a reader has to understand to load this payload. No feature
    // exists yet, so it's zero, and a reader refuses any nonzero mask.
    writer.writeU64(0);
    writer.writeBytes(fingerprint.tag, sizeof(fingerprint.tag));
    writer.writeU32(fingerprint.major);
    writer.writeU32(fingerprint.minor);
    writer.writeU64(0);

    size_t core = writer.beginSection();
    writer.writeF32(mSleep);
    // The limit drifts at runtime (llSetMemoryLimit), so it is engine state
    // the payload must carry
    writer.writeU32((uint32_t)mMemoryLimit);
    writer.writeU8((uint8_t)mFaultKind);
    writer.writeString(mFaultString);
    writer.writeString(mExtendedFaultString.data(), std::min(mExtendedFaultString.size(), kMaxPersistedFaultLen));
    writer.writeU8((uint8_t)mMainFunctionComplete);
    // The image flavor this state came off, so restoring it into the wrong
    // image fails here rather than somewhere inside Ares
    writer.writeU8((uint8_t)mIsLSL);
    writer.writeU32(mAPIVersion);
    writer.writeS32(mCurrentState);
    writer.writeS32(mNextState);
    writer.writeU64(mCurrentHandler);
    writer.writeU64(mStickyHandler);
    writer.writeU64(mCurrentEvents);
    writer.writeU64(mEventHandlers);
    // Later core fields go in blocks here, and bump kScriptStateFingerprint.minor
    writer.endSection(core);

    writer.writeString(ares_blob);

    size_t extra = writer.beginSection();
    if (!serializeExtra(writer))
        return false;
    writer.endSection(extra);
    return true;
}

bool Script::restoreState(const char* data, size_t len)
{
    LUAU_ASSERT_ALWAYS(!mInExecution && !mInstance);

    // Parse the whole payload before touching anything, so a bad one leaves
    // us exactly as we were
    ByteReader reader{data, len};
    uint32_t major = 0;
    uint32_t minor = 0;
    float sleep = 0.0f;
    uint32_t memory_limit = 0;
    uint8_t fault_kind = 0;
    std::string fault_string;
    std::string extended_fault_string;
    uint8_t main_function_complete = 0;
    std::string ares_blob;
    uint8_t is_lsl = 0;
    uint32_t api_version = 0;
    int32_t current_state = 0;
    int32_t next_state = 0;
    uint64_t current_handler = 0;
    uint64_t sticky_handler = 0;
    uint64_t current_events = 0;
    uint64_t event_handlers = 0;
    uint64_t required_features = 0;
    ByteReader core{nullptr, 0};
    ByteReader extra{nullptr, 0};

    const StateFingerprint fingerprint = getStateFingerprint();

    char tag[sizeof(fingerprint.tag)];
    if (!reader.readBytes(tag, sizeof(tag)) || memcmp(tag, kScriptStateFingerprint.tag, sizeof(tag)) != 0)
    {
        logWarn(logSource(), "Script state has no recognisable header");
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }
    // Minor mismatch is allowed, but major needs the explicit addition of a new code path.
    if (!reader.readU32(major) || !reader.readU32(minor) || major != kScriptStateFingerprint.major)
    {
        logWarn(logSource(), "Unsupported script state version %u.%u", major, minor);
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }
    // Blocks of unknown features are stepped over. None are known yet, so any
    // required one is refused.
    if (!reader.readU64(required_features) || required_features != 0)
    {
        logWarn(logSource(), "Script state requires features 0x%llx this build doesn't know", (unsigned long long)required_features);
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }
    // A payload meant for another class is refused here, before anything is forked
    if (!reader.readBytes(tag, sizeof(tag)) || memcmp(tag, fingerprint.tag, sizeof(tag)) != 0)
    {
        logWarn(logSource(), "Script state belongs to another script class");
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }
    if (!reader.readU32(major) || !reader.readU32(minor) || major != fingerprint.major)
    {
        logWarn(logSource(), "Unsupported script extra state version %u.%u", major, minor);
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }
    if (!reader.readU64(required_features) || required_features != 0)
    {
        logWarn(logSource(), "Script extra state requires features 0x%llx this build doesn't know", (unsigned long long)required_features);
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }
// Every field fails the same way, keep each read to one line
#define READ_OR_BAIL(read_expr) \
    do \
    { \
        if (!(read_expr)) \
        { \
            logWarn(logSource(), "Script state is truncated"); \
            setFault(FaultKind::Runtime, "invalid script state"); \
            return false; \
        } \
    } while (false)

    READ_OR_BAIL(reader.readSection(core));
    READ_OR_BAIL(core.readF32(sleep));
    READ_OR_BAIL(core.readU32(memory_limit));
    READ_OR_BAIL(core.readU8(fault_kind));
    READ_OR_BAIL(core.readString(fault_string));
    READ_OR_BAIL(core.readString(extended_fault_string));
    READ_OR_BAIL(core.readU8(main_function_complete));
    READ_OR_BAIL(core.readU8(is_lsl));
    READ_OR_BAIL(core.readU32(api_version));
    READ_OR_BAIL(core.readS32(current_state));
    READ_OR_BAIL(core.readS32(next_state));
    READ_OR_BAIL(core.readU64(current_handler));
    READ_OR_BAIL(core.readU64(sticky_handler));
    READ_OR_BAIL(core.readU64(current_events));
    READ_OR_BAIL(core.readU64(event_handlers));
    // Later core fields are read here with ByteReader::blocks()

    READ_OR_BAIL(reader.readString(ares_blob));

    READ_OR_BAIL(reader.readSection(extra));

    if (!reader.atEnd())
    {
        logWarn(logSource(), "Script state has trailing bytes");
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }

#undef READ_OR_BAIL
    if ((is_lsl != 0) != mIsLSL || api_version != mAPIVersion)
    {
        logWarn(logSource(), "Script state is for a different flavor (lsl %d, api %u)", (int)is_lsl, api_version);
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }

    if (memory_limit <= 0 || memory_limit > INT32_MAX)
    {
        logWarn(logSource(), "Script state carries an unusable memory limit");
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }

    // SLua has no states, LSL's have to exist in the asset
    const int num_states = mIsLSL ? (int)mImage->getStateHandlerMasks().size() : 1;
    if (current_state < 0 || current_state >= num_states || next_state < 0 || next_state >= num_states)
    {
        logWarn(logSource(), "Script state names an LSL state the asset lacks (%d -> %d)", current_state, next_state);
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }

    mInstance = mImage->forkInstance(this, &ares_blob);
    if (!mInstance)
    {
        setFault(FaultKind::Runtime, "invalid script state");
        return false;
    }

    // Check our homework RE: handler registration.
    if (isHandlerActive() != (current_handler != 0))
    {
        logWarn(logSource(), "Script state's handler register disagrees with its handler thread");
        setFault(FaultKind::Runtime, "invalid script state");
        mInstance = Instance();
        return false;
    }

    // Subclass state comes last, with the class fingerprint's version
    if (!restoreExtra(extra, major, minor))
    {
        logWarn(logSource(), "Script state's trailing section is unusable");
        setFault(FaultKind::Runtime, "invalid script state");
        mInstance = Instance();
        return false;
    }

    mSleep = sleep;
    setMemoryLimitUnsafe((int)memory_limit);
    mFaultKind = validate_fault_kind(fault_kind);
    mFaultString = fault_string;
    mExtendedFaultString = extended_fault_string;
    mMainFunctionComplete = main_function_complete != 0;
    mCurrentState = current_state;
    mNextState = next_state;
    mCurrentHandler = current_handler;
    mStickyHandler = sticky_handler;
    mCurrentEvents = current_events;
    // Bytecode may be swapped behind a script's back, so LSL's handler set
    // comes off the asset it is actually running rather than the payload
    mEventHandlers = mIsLSL ? stateHandlerMask(mCurrentState) : event_handlers;
    mMaxPossibleSize = 0;
    mExactSize = 0;
    mExactSizeDirty = true;
    return true;
}

// static
void Script::interruptHandler(lua_State* L, int gc)
{
    Script* execute = fromLuaState(L);

    // If it's not a Script object or we're not executing a handler state, we don't really care.
    if (!execute || !execute->mInExecution || execute->mHandlerState == nullptr)
        return;

    // GC is parked for the whole window, this can't be ours
    if (gc >= 0)
        return;

    // This particular handler had better be _active_, or we're somehow triggering
    // interrupts through pushing handler arguments or something like that.
    LUAU_ASSERT(execute->mHandlerState->isactive);

    if (execute->mSleep > 0.0f || execute->mForceYield)
    {
        execute->tryYield(L, 0.0, true);
        return;
    }

    // Allocations are billed as time, so a window that produces garbage
    // instead of burning the clock still comes up for preemption and punishment.
    double elapsed = execute->mQuantaClockProvider() - execute->mWindowStart + execute->getAllocationCharge();
    if (elapsed > execute->mQuanta)
    {
        execute->tryYield(L, elapsed);
    }
    else
    {
        // Installed early (fire lead, or a withdrawn force-yield). Uninstalls
        // only if the deadline will bring us back.
        execute->mInterruptInstaller->uninstallIfPending();
    }
}

// static
void Script::userThreadCallback(lua_State* LP, lua_State* L)
{
    if (LP == nullptr)
    {
        // Thread destruction case
        return;
    }
    // Copy thread data pointer to the child thread
    lua_setthreaddata(L, lua_getthreaddata(LP));
}

// static
// Protect sensitive threads from misuse by user code
int Script::threadUseCallback(lua_State* L, lua_State* co, int inspect)
{
    if (co->memcat < LUA_FIRST_USER_MEMCAT || lua_status(co) == LUA_BREAK)
        return 1;

    // Belongs to another script
    if (lua_getthreaddata(co) != lua_getthreaddata(L))
        return 1;

    Script* script = fromLuaState(L);
    if (script == nullptr)
        return 0;
    if (co == script->getInstanceState())
        return 1;
    // The handler thread can be looked at, just not acted on
    if (!inspect && co == script->getHandlerState())
        return 1;

    return 0;
}

// static
// Helper callback that enforces reachability-based memory limits
int Script::memoryLimitCallback(lua_State* L, size_t osize, size_t nsize)
{
    Script* execute = fromLuaState(L);

    // Meh, not even running a script.
    if (!execute || !execute->mInExecution)
        return 0;

    if (!execute->mInstance)
    {
        // It's not deserialized yet, meh.
        return 0;
    }

    // This is a net shrink in memory, not relevant for our limiting logic. We can't assume that
    // memory being freed has anything to do with us, given that the GC can work on things unrelated
    // to the currently executing task.
    if (osize >= nsize)
        return 0;

    size_t net_gain = nsize - osize;

    // A single allocation larger than the whole limit can never fit, reject it
    // here so the int-typed accounting below can't overflow.
    if (net_gain > (size_t)execute->mMemoryLimit)
        return 1;

    // Figure out the actual current size of the heap if we didn't already have it,
    // or the alloc would push us over the limit given the current approximate size.
    execute->mMaxPossibleSize += (int)net_gain;

    if (execute->mExactSize == 0 || (execute->mMaxPossibleSize > execute->mMemoryLimit))
    {
        // Max possible size is now over the memory limit, or we didn't have a "actual"
        // base memory measurement before. Recalculate "actual" memory usage.

        // Discount only the baseline measurement's walk: its timing depends on engine
        // bookkeeping state, while walks forced by allocating near the limit are the
        // script's own work and stay charged.
        // TODO: Maybe simpler to get rid of the time exclusion mechanism and just opportunistically
        //  scan whenever we load a script?
        bool discount_walk = execute->mExactSize == 0 && execute->mHandlerState != nullptr;
        double walk_start = discount_walk ? execute->mQuantaClockProvider() : 0.0;

        size_t current_size = lua_userthreadgc(execute->mInstance.thread(), &execute->mImage->getFreeObjects()) + execute->mChargedBytecodeSize;

        if (discount_walk)
            execute->mExcludedTime += execute->mQuantaClockProvider() - walk_start;

        execute->mExactSize = execute->mMaxPossibleSize = (int)current_size;
        int new_size = execute->mExactSize + (int)net_gain;
        if (new_size > execute->mMemoryLimit)
            return 1;

        execute->mMaxPossibleSize = execute->mExactSize = new_size;
    }

    ++execute->mWindowAllocations;
    return 0;
}

static inline float calculate_slowness_punishment(double quanta, double elapsed)
{
    // Punish the script by forcing it to sleep 5x as long as it ran over its quanta
    constexpr float PUNISHMENT_MULTIPLIER = 5.0f;
    return (float)(std::max(elapsed - quanta, 0.0) * PUNISHMENT_MULTIPLIER);
}

void Script::tryYield(lua_State* L, double elapsed, bool mandatory)
{
    YieldableStatus interrupt_status = luaSL_may_interrupt(L);
    // Some quantas are extremely small, so don't punish if they were overrun due to blocking code.
    // Use a higher threshold for punishment in those cases.
    double punish_quanta = std::max(mQuanta, 0.001);
    // The script ran unbounded through the overrun, but that's the watchdog's
    // lateness, not the script's. Preemption still sees it in `elapsed`.
    double overrun = mInterruptInstaller->getInstallOverrun();
    // Discount time spent on work outside the script's control
    double charged = std::max(elapsed - mExcludedTime - overrun, 0.0);

    if (interrupt_status == YieldableStatus::OK)
    {
        // Reaching a yieldable point means any catchable mandatory-yield error
        // was caught and the script handed control back, so it has earned
        // a forced sleep instead.
        mMandatoryYieldRaised = false;
        mMandatoryDeadline = 0.0;

        // If the script was really abusive we need to punish it.
        // NB: This is mostly a copy of the existing Mono logic, except we only apply
        //  the punishment when the script is actually able to yield, rather than continuously
        //  try to punish the script over and over.
        if (charged > (punish_quanta * 3.0))
        {
            if (!mYieldDue)
                mSleep += calculate_slowness_punishment(punish_quanta, charged);
            logInfo(logSource(), "Punishing abusive script that took %f (charged %f) on quanta of %f", elapsed, charged, mQuanta);
        }
        // This will get us out of the host's `runQuanta()` loop
        mYieldDue = true;
        lua_break(L);
    }
    else
    {
        // Okay, we couldn't yield, but might it be time for capital punishment?
        if (charged > (punish_quanta * 3.5))
        {
            // They're over the time limit. Set a deadline. Don't kill immediately in case
            // a temporary performance blip caused them to go over time. The deadline is
            // in charged time so excluded work (heap walks) can't eat the grace.
            if (mMandatoryDeadline == 0.0)
            {
                mMandatoryDeadline = charged + punish_quanta * 0.5;
            }
            else if (charged >= mMandatoryDeadline)
            {
                // It's very easy for people to intentionally write un-yieldable code. Punish them
                // by killing their evil script. Yield is now mandatory.
                logInfo(logSource(), "Making yield mandatory due to quanta overrun (wall %f, charged %f)", elapsed, charged);
                mandatory = true;
            }
        }

        if (mandatory)
        {
            // Even if they eventually recover from the error, they'll have to eat
            // this cost eventually.
            if (!mYieldDue)
                mSleep += calculate_slowness_punishment(punish_quanta, charged);

            // This will get us out of the host's `runQuanta()` loop
            mYieldDue = true;

            // Still at yieldable depth, so a normal error is enough to get back to
            // preemptible code. Only kill once something unyieldable has been entered.
            // One way here: `pcall(function() return obj.x end); return obj.y` with an
            // `__index` on `obj`. The error raised entering `__index` for `x` was caught
            // by the pcall, and nothing breakable ran before `__index` is entered again
            // for `y`.
            bool at_yieldable_depth = !L->unbreakable && L->nCcalls == L->baseCcalls + 1;

            if (!mMandatoryYieldRaised || at_yieldable_depth)
            {
                // We're going to be polite. Throw a typical Lua error to try to
                // get back to a yieldable place in the script.
                mMandatoryYieldRaised = true;
                luaL_errorL(L, LUA_MANDATORYYIELDMSG);
            }

            // Here we are again. Okay, time to do an uncatchable killerror.
            // By convention, this renders the script inoperable rather than
            // letting the script run wild. Set the fault, make the kill.
            std::string extended = LUA_MANDATORYYIELDMSG;
            const char* traceback = lua_debugtrace(L);
            if (traceback != nullptr)
            {
                extended += '\n';
                extended += traceback;
            }
            setFault(FaultKind::Timeout, "exceeded time limit", extended.c_str());

            lua_killerror(L, LUA_MANDATORYYIELDMSG);
        }
    }
}

int Script::getUsedMemory()
{
    int bc_size = (int)mChargedBytecodeSize;
    if (!mInstance)
        return bc_size;

    // This check is basically free if we're not currently running and we haven't allocated
    // since it was last calculated
    if (!mExactSizeDirty && !mInExecution && mMaxPossibleSize == mExactSize)
        return mExactSize;

    mExactSize = mMaxPossibleSize = (int)lua_userthreadgc(mInstance.thread(), &mImage->getFreeObjects()) + bc_size;
    mExactSizeDirty = false;
    return mExactSize;
}

bool Script::setMemoryLimit(int memory_limit)
{
    int current_memory = getUsedMemory();
    // Shrinking the limit is okay even if we're above the typical limit.
    if (memory_limit >= current_memory && (memory_limit <= kDefaultMemoryLimit || memory_limit <= mMemoryLimit))
    {
        mMemoryLimit = memory_limit;
        return true;
    }
    return false;
}

void Script::setMemoryLimitUnsafe(int memory_limit)
{
    mMemoryLimit = std::max(0, memory_limit);
}

void Script::clearFault()
{
    mFaultKind = FaultKind::None;
    mFaultString.clear();
    mExtendedFaultString.clear();
}

void Script::setFault(FaultKind kind, const char* fault_string, const char* extended)
{
    // Don't clobber an existing fault if we already have one
    if (mFaultKind != FaultKind::None)
        return;
    // Well if we have a fault, then the main function is _definitely_ done executing.
    mMainFunctionComplete = true;
    mFaultKind = kind;
    mFaultString = fault_string ? fault_string : "";
    mExtendedFaultString = extended ? extended : "";
}

} // namespace Executor
} // namespace Luau
