// Standalone analogue of indra's lscriptharness.cpp: runs scripts through
// the full Executor stack (memory limiting, quanta preemption, punishment) so
// scheduling overhead that a bare REPL never exercises can be measured. This
// file is the command line and how scripts get compiled; the scheduler that
// runs them is in HarnessSim.cpp.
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
#include "Luau/Script.h"
#include "Luau/LSLCompiler.h"

#include "HarnessSim.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <optional>
#include <string>

using namespace Luau::Executor;


static int harness_sleep(lua_State* L)
{
    double duration = luaL_checknumber(L, 1);
    Script* script = Script::fromLuaState(L);
    if (script != nullptr && duration > 0.0)
    {
        script->setSleep(script->getSleep() + (float)duration);
    }
    return 0;
}

static int harness_getusedmemory(lua_State* L)
{
    Script* script = Script::fromLuaState(L);
    luaSL_pushnativeinteger(L, script != nullptr ? script->getUsedMemory() : 0);
    return 1;
}

static int harness_getfreememory(lua_State* L)
{
    Script* script = Script::fromLuaState(L);
    luaSL_pushnativeinteger(L, script != nullptr ? script->getMemoryLimit() - script->getUsedMemory() : 0);
    return 1;
}

static void set_ll_function(lua_State* L, const char* table, const char* name, lua_CFunction fn)
{
    lua_getglobal(L, table);
    if (lua_istable(L, -1))
    {
        lua_pushcfunction(L, fn, name);
        lua_rawsetfield(L, -2, name);
    }
    lua_pop(L, 1);
}

void harness_populate_environment(IEnvironment& environment, lua_State* L)
{
    luaSL_set_constant_globals(L);

    for (const char* table : {"ll", "llcompat"})
    {
        set_ll_function(L, table, "Sleep", harness_sleep);
        set_ll_function(L, table, "GetUsedMemory", harness_getusedmemory);
        set_ll_function(L, table, "GetFreeMemory", harness_getfreememory);
    }

    // Pull in the test-lib helpers (StringLength, GetSubString, OwnerSay, ...).
    luaopen_ll(L, true);
    lua_pop(L, 1);
}

// Script-visible wall clock backing os.clock() and the timer managers
double harness_script_clock(lua_State* L)
{
    return lua_clock();
}

int harness_next_state_event(Script& script)
{
    for (;;)
    {
        // The engine only pends state_exit when the departing state handles it
        if (script.isStateChangePending() && !(script.getCurrentEvents() & Luau::LSLEventBit::StateExit))
            script.nextState();

        int event = Luau::LSLEvent::None;
        if (script.getCurrentEvents() & Luau::LSLEventBit::StateExit)
            event = Luau::LSLEvent::StateExit;
        else if (script.getCurrentEvents() & Luau::LSLEventBit::StateEntry)
            event = Luau::LSLEvent::StateEntry;
        else
            return Luau::LSLEvent::None;

        // A state without the handler just drops the event
        const uint64_t event_bit = Luau::lslEventBit(event);
        if (script.getEventHandlers() & event_bit)
            return event;
        script.setCurrentEvents(script.getCurrentEvents() & ~event_bit);
    }
}

Luau::CompileOptions harness_compile_options(int optimization_level)
{
    Luau::CompileOptions copts = {};
    copts.optimizationLevel = optimization_level;
    copts.debugLevel = 1;
    copts.typeInfoLevel = 1;
    copts.libraryMemberConstantCb = &luauSL_lookup_constant_cb;
    return copts;
}

std::shared_ptr<IImage> harness_build_image(
    IProvisioner& provisioner,
    std::shared_ptr<IEnvironment> environment,
    const std::string& asset,
    const char* name,
    std::string& error
)
{
    ImageConfig config;
    config.asset = asset.data();
    config.assetSize = asset.size();
    config.name = name;

    std::shared_ptr<IImage> image = provisioner.buildImage(std::move(environment), config);
    if (image == nullptr || !image->isValid())
    {
        error = "Load error:\n" + (image != nullptr ? image->getError() : std::string("image build refused"));
        return nullptr;
    }
    return image;
}

const std::string& harness_fault_text(const Script& script)
{
    return script.getExtendedFaultString().empty() ? script.getFaultString() : script.getExtendedFaultString();
}

bool harness_compile_asset(const char* path, int optimization_level, std::string& asset, bool& is_lsl, std::string& error)
{
    std::optional<std::string> source = readFile(path);
    if (!source)
    {
        error = std::string("Error: Could not open ") + path;
        return false;
    }

    // Only picks which compiler to run; everything downstream reads the flavor
    // off the asset header instead.
    is_lsl = strstr(path, ".lsl") != nullptr;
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
            asset = Luau::compileAssetOrThrow(*source, api_version, harness_compile_options(optimization_level));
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

static void log_to_stderr(LogLevel level, const char* source, const char* message)
{
    static const char* level_names[] = {"DEBUG", "INFO", "WARN", "ERROR"};
    fprintf(stderr, "[%s] %s: %s\n", level_names[(int)level], source, message);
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
    printf("  --window-bench=<n>: after the script completes, time n scheduler visits\n"
           "                 with an empty run window and n with a moving_start event\n"
           "                 posted, to measure the per-window overhead\n");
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
    size_t window_bench = 0;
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
        else if (strncmp(argv[i], "--window-bench=", 15) == 0)
        {
            long long count = atoll(argv[i] + 15);
            if (count <= 0)
            {
                fprintf(stderr, "Error: --window-bench must be a positive number of windows.\n");
                return 1;
            }
            window_bench = (size_t)count;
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
    if (manager_path != nullptr && window_bench > 0)
    {
        fprintf(stderr, "Error: --window-bench is not available with --manager.\n");
        return 1;
    }

    Luau::setRequiredSLuaFlags();
    luauSL_init_global_builtins(nullptr);
    Luau::Executor::logCallback() = log_to_stderr;

    HostCallbacks callbacks;
    callbacks.clockProvider = harness_script_clock;
    callbacks.populateEnvironment = harness_populate_environment;
    callbacks.interruptInstallPolicy = interrupt_policy;
    callbacks.interruptFireLead = fire_lead_usec * 1e-6;
    if (use_lua_clock)
    {
        // Leaving this null uses a platform-optimized quanta clock provider
        callbacks.quantaClockProvider = lua_clock;
    }

    double quanta = quanta_usec * 1e-6;
    if (manager_path != nullptr)
        return harness_run_manager(manager_path, callbacks, quanta, optimization_level);
    return harness_run_script(script_path, callbacks, quanta, optimization_level, window_bench);
}
