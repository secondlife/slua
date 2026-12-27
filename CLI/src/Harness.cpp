// Standalone analogue of indra's lscriptharness.cpp: runs scripts through
// the full Executor stack (memory limiting, quanta preemption, punishment) so
// scheduling overhead that a bare REPL never exercises can be measured. This
// file is the command line, how scripts get compiled and the manager's VM;
// the scheduler that runs the scripts is Luau/Harness.h.
#include "lua.h"
#include "lualib.h"
#include "luacode.h"
#include "llsl.h"

#include "Luau/Common.h"
#include "Luau/Compiler.h"
#include "Luau/ParseResult.h"
#include "Luau/Executor.h"
#include "Luau/FileUtils.h"
#include "Luau/Flags.h"
#include "Luau/Harness.h"
#include "Luau/ReplRequirer.h"
#include "Luau/Script.h"
#include "Luau/LSLCompiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>

using namespace Luau::Executor;

// Script-visible wall clock backing os.clock() and the timer managers
static double script_clock(lua_State* L)
{
    return lua_clock();
}

// How the harness compiles SLua, sandboxed scripts and the manager alike
static Luau::CompileOptions compile_options(int optimization_level)
{
    Luau::CompileOptions copts = {};
    copts.optimizationLevel = optimization_level;
    copts.debugLevel = 1;
    copts.typeInfoLevel = 1;
    copts.libraryMemberConstantCb = &luauSL_lookup_constant_cb;
    return copts;
}

// Compiles the file at `path` into an asset, as LSL when the path says so.
// False with `error` holding the whole message to print.
static bool compile_asset(const char* path, int optimization_level, std::string& asset, std::string& error)
{
    std::optional<std::string> source = readFile(path);
    if (!source)
    {
        error = std::string("Error: Could not open ") + path;
        return false;
    }

    // Only picks which compiler to run; everything downstream reads the flavor
    // off the asset header instead.
    const bool is_lsl = strstr(path, ".lsl") != nullptr;
    const uint32_t api_version = 0;
    // What a host would have stored: the header, then the bytecode. A failed
    // compile throws instead, so nothing that isn't an asset reaches the engine.
    try
    {
        if (is_lsl)
        {
            asset = compileLSLAssetOrThrow(*source, api_version);
        }
        else
        {
            asset = Luau::compileAssetOrThrow(*source, api_version, compile_options(optimization_level));
        }
    }
    catch (Luau::ParseErrors& e)
    {
        error = "Compile error:";
        for (const Luau::ParseError& parse_error : e.getErrors())
            error += "\n" + std::to_string(parse_error.getLocation().begin.line + 1) + ": " + parse_error.what();
        return false;
    }
    catch (Luau::CompileError& e)
    {
        error = "Compile error:\n" + std::to_string(e.getLocation().begin.line + 1) + ": " + e.what();
        return false;
    }
    return true;
}

// The harness's assets are files. `ctx` is the optimization level.
static bool compile_asset_provider(void* ctx, const char* name, std::string& asset, std::string& error)
{
    return compile_asset(name, *static_cast<const int*>(ctx), asset, error);
}

static void log_to_stderr(LogLevel level, const char* source, const char* message)
{
    static const char* level_names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    fprintf(stderr, "[%s] %s: %s\n", level_names[(int)level], source, message);
}

// Where the engine's log lines go during a manager run: to the manager, with
// the events its stepping calls return. Atomic because the watchdog thread
// logs too.
static std::atomic<Harness*> log_harness{nullptr};

// The log sink from startup on, so it never changes under the watchdog thread
static void log_to_harness(LogLevel level, const char* source, const char* message)
{
    if (Harness* harness = log_harness.load())
        harness->addLog(level, source, message);
    else
        log_to_stderr(level, source, message);
}

// The VM a manager script runs in, with the harness as its `sim` global
struct ManagerVM
{
    ~ManagerVM()
    {
        // The harness lets go of the VM on its way out, so it goes first
        harness.reset();
        if (L != nullptr)
            lua_close(L);
    }

    lua_SLRuntimeState runtime;
    lua_State* L = nullptr;
    std::unique_ptr<Harness> harness;
};

static void open_manager_vm(ManagerVM& vm, const HarnessOptions& options)
{
    lua_State* L = luaL_newstate();
    vm.L = L;

    // Same recipe as the REPL's SLua mode
    luaL_openlibs(L);
    vm.runtime.slIdentifier = LUA_SL_IDENTIFIER;
    lua_setthreaddata(L, &vm.runtime);
    lua_callbacks(L)->userthread = luaSL_propagatethreaddata;
    luaopen_sl(L, true);
    luaopen_ll(L, true);
    lua_pop(L, 1);
    luaSL_set_constant_globals(L);

    vm.harness = std::make_unique<Harness>(L, options);
    vm.harness->push(L);
    lua_setglobal(L, "sim");

    // The REPL's require(), for the manager only. The requirer is only known
    // to require() by address, so the registry keeps it alive.
    void* requirer = lua_newuserdatadtor(L, sizeof(ReplRequirer), [](lua_State*, void* ptr) {
        static_cast<ReplRequirer*>(ptr)->~ReplRequirer();
    });
    new (requirer) ReplRequirer{
        []() {
            return compile_options(1);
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

// Runs `source` as a main chunk on a thread of its own, passing it `arg` if
// there is one. Returns the thread, the chunk's results on its stack, or null
// once it has printed what went wrong.
static lua_State* run_manager_chunk(lua_State* GL, const char* chunkname, const std::string& source, const char* arg)
{
    std::string bytecode = Luau::compile(source, compile_options(1));

    lua_State* L = lua_newthread(GL);
    luaL_sandboxthread(L);

    int status = luau_load(L, chunkname, bytecode.data(), bytecode.size(), 0);
    if (status == 0)
    {
        int nargs = 0;
        if (arg != nullptr)
        {
            lua_pushstring(L, arg);
            nargs = 1;
        }
        status = lua_resume(L, nullptr, nargs);
    }

    if (status == LUA_OK)
        return L;

    if (status == LUA_YIELD || status == LUA_BREAK)
    {
        fprintf(stderr, "Manager error: the manager script yielded at its top level\n");
        return nullptr;
    }

    const char* message = lua_tostring(L, -1);
    fprintf(stderr, "Manager error: %s\n%s", message ? message : "unknown error", lua_debugtrace(L));
    return nullptr;
}

// Runs the manager script at `path` to completion. Returns the process exit code.
static int run_manager(const char* path, const HarnessOptions& options)
{
    std::optional<std::string> source = readFile(path);
    if (!source)
    {
        fprintf(stderr, "Error: Could not open %s\n", path);
        return 1;
    }

    ManagerVM vm;
    open_manager_vm(vm, options);

    log_harness = vm.harness.get();

    std::string chunkname = std::string("@") + path;
    bool ok = run_manager_chunk(vm.L, chunkname.c_str(), *source, nullptr) != nullptr;

    log_harness = nullptr;
    // Whatever no stepping call was left to hand over
    static const char* level_names[] = {"debug", "info", "warn", "error"};
    for (const HarnessLogEntry& entry : vm.harness->takeLogEntries())
        fprintf(stderr, "[%s] %s: %s\n", level_names[(int)entry.level], entry.source.c_str(), entry.message.c_str());

    return ok ? 0 : 1;
}

// Single-script mode is a manager too: runs the script it is handed until
// there is nothing left for it to do, counting its sleeps up rather than
// waiting them out. Returns the runtime, the sleep, the time slices and the
// fault if there was one, or nil and why the script couldn't be started.
static const char* kSingleScriptManager = R"(
local path = ...

local slept = 0
local overrides = {
    Sleep = function(script, seconds)
        slept += seconds
    end,
}

local spawned, script = pcall(sim.spawn, sim, path, { overrides = overrides })
if not spawned then
    return nil, script
end

local start = sim:time()
local fault = nil
local idle = false
while not idle do
    local events
    idle, events = sim:run_until_idle(0.25)
    for _, event in events do
        if event.type == "output" then
            print(event.text)
        elseif event.type == "fault" then
            fault = event.text
        end
    end
end

return sim:time() - start, slept, script:stats().slices, fault
)";

// Runs the one script at `path` until it has nothing left to do. Returns the
// process exit code.
static int run_script(const char* path, const HarnessOptions& options)
{
    ManagerVM vm;
    open_manager_vm(vm, options);

    lua_State* L = run_manager_chunk(vm.L, "=harness", kSingleScriptManager, path);
    if (L == nullptr)
        return 1;
    if (lua_isnil(L, 1))
    {
        const char* error = lua_tostring(L, 2);
        fprintf(stderr, "%s\n", error ? error : "Error: failed to start the script");
        return 1;
    }

    const char* fault = lua_tostring(L, 4);
    if (fault != nullptr)
        fprintf(stderr, "Fault: %s\n", fault);
    fprintf(
        stderr,
        "Runtime: %f, Accum. Sleep: %f, Time Slices: %llu\n",
        lua_tonumber(L, 1),
        lua_tonumber(L, 2),
        (unsigned long long)lua_tonumber(L, 3)
    );

    return fault != nullptr ? 1 : 0;
}

static void displayHelp(const char* argv0)
{
    printf("Usage: %s [options] script\n", argv0);
    printf("       %s [options] --manager=<manager script>\n", argv0);
    printf("\n");
    printf("Simple script harness that implements script-preemption and memory limits,\n");
    printf("most useful for benchmarking and such..\n");
    printf("\n");
    printf("Options:\n");
    printf("  --manager=<file>: run an unsandboxed manager script that spawns sandboxed\n"
           "                 scripts through its `sim` global, posts events to them and\n"
           "                 steps the scheduler. Exits non-zero if the manager errors.\n"
           "                 Only the manager can require() other files.\n");
    printf("  --quanta=<usecs>: time slice per run window (default 200)\n");
    printf("  --fire-lead=<usecs>: how early the threaded or signal installer puts the\n"
           "                 interrupt handler in ahead of the deadline (default: per policy)\n");
    printf("  -O<n>: compile with optimization level n (default 1)\n");
    printf("  --fflags=<list>: comma-separated fast flag settings (name=true/false),\n");
    printf("  --use-lua-clock: Use lua_clock() instead of a specialized quanta timer\n");
    printf("  --interrupt=<resident|threaded|signal>: keep the interrupt handler resident,\n"
           "                 have the watchdog thread install it at the deadline, or have a\n"
           "                 POSIX timer signal install it (Linux only)\n");
}

int main(int argc, char** argv)
{
    const char* script_path = nullptr;
    const char* manager_path = nullptr;
    double quanta_usec = 200.0;
    double fire_lead_usec = 0.0;
    bool use_lua_clock = false;
    int optimization_level = 1;
    InterruptInstallPolicy interrupt_policy = InterruptInstallPolicy::Default;

    for (int i = 1; i < argc; ++i)
    {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0)
        {
            displayHelp(argv[0]);
            return 0;
        }
        else if (strncmp(argv[i], "--quanta=", 9) == 0)
        {
            quanta_usec = atof(argv[i] + 9);
            if (quanta_usec <= 0.0)
            {
                fprintf(stderr, "Error: --quanta must be a positive number of usecs.\n");
                return 1;
            }
        }
        else if (strncmp(argv[i], "--fire-lead=", 12) == 0)
        {
            fire_lead_usec = atof(argv[i] + 12);
            if (fire_lead_usec <= 0.0)
            {
                fprintf(stderr, "Error: --fire-lead must be a positive number of usecs.\n");
                return 1;
            }
        }
        else if (strncmp(argv[i], "--manager=", 10) == 0)
        {
            manager_path = argv[i] + 10;
        }
        else if (strncmp(argv[i], "--fflags=", 9) == 0)
        {
            setLuauFlags(argv[i] + 9);
        }
        else if (strncmp(argv[i], "--interrupt=", 12) == 0)
        {
            const char* value = argv[i] + 12;
            if (strcmp(value, "resident") == 0)
            {
                interrupt_policy = InterruptInstallPolicy::Resident;
            }
            else if (strcmp(value, "threaded") == 0)
            {
                interrupt_policy = InterruptInstallPolicy::Threaded;
            }
            else if (strcmp(value, "signal") == 0)
            {
                interrupt_policy = InterruptInstallPolicy::Signal;
            }
            else
            {
                fprintf(stderr, "Error: invalid --interrupt value.\n");
                return 1;
            }
        }
        else if (strcmp(argv[i], "--use-lua-clock") == 0)
        {
            use_lua_clock = true;
        }
        else if (strncmp(argv[i], "-O", 2) == 0)
        {
            int level = atoi(argv[i] + 2);
            if (level < 0 || level > 2)
            {
                fprintf(stderr, "Error: Optimization level must be between 0 and 2 inclusive.\n");
                return 1;
            }
            optimization_level = level;
        }
        else if (argv[i][0] == '-')
        {
            fprintf(stderr, "Error: Unrecognized option '%s'.\n\n", argv[i]);
            displayHelp(argv[0]);
            return 1;
        }
        else if (script_path != nullptr)
        {
            fprintf(stderr, "Error: Only one script path may be given.\n\n");
            displayHelp(argv[0]);
            return 1;
        }
        else
        {
            script_path = argv[i];
        }
    }

    if ((script_path == nullptr) == (manager_path == nullptr))
    {
        if (script_path != nullptr)
            fprintf(stderr, "Error: --manager spawns its own scripts, no script path may be given with it.\n\n");
        displayHelp(argv[0]);
        return 1;
    }
    Luau::setRequiredSLuaFlags();
    luauSL_init_global_builtins(nullptr);
    Luau::Executor::logCallback() = log_to_harness;

    HarnessOptions options;
    options.callbacks.clockProvider = script_clock;
    options.callbacks.interruptInstallPolicy = interrupt_policy;
    options.callbacks.interruptFireLead = fire_lead_usec * 1e-6;
    if (use_lua_clock)
    {
        // Leaving this null uses a platform-optimized quanta clock provider
        options.callbacks.quantaClockProvider = lua_clock;
    }
    options.quanta = quanta_usec * 1e-6;
    options.assetProvider = compile_asset_provider;
    options.assetContext = &optimization_level;

    if (manager_path != nullptr)
        return run_manager(manager_path, options);
    return run_script(script_path, options);
}
