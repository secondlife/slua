// The scheduler behind slua-harness, modelled on indra's
// LLScriptData::runInternal(). It drives either one script on its own, or
// whatever a manager script (trusted, in its own VM) spawns.
#pragma once

#include "Luau/Compiler.h"
#include "Luau/Executor.h"
#include "Luau/Script.h"

#include <memory>
#include <string>

// Compiling and environment setup, defined in Harness.cpp

// How the harness compiles SLua, sandboxed scripts and the manager alike
Luau::CompileOptions harness_compile_options(int optimization_level);

// Compiles the file at `path` into an asset, as LSL when the path says so.
// False with `error` holding the whole message to print.
bool harness_compile_asset(const char* path, int optimization_level, std::string& asset, bool& is_lsl, std::string& error);

// Seals `asset` into an image for `environment`. Null with `error` holding
// the whole message to print.
std::shared_ptr<Luau::Executor::IImage> harness_build_image(
    Luau::Executor::IProvisioner& provisioner,
    std::shared_ptr<Luau::Executor::IEnvironment> environment,
    const std::string& asset,
    const char* name,
    std::string& error
);

// The most detailed description the script has of its fault
const std::string& harness_fault_text(const Luau::Executor::Script& script);

// The natives every harness script gets, in either mode
void harness_populate_environment(Luau::Executor::IEnvironment& environment, lua_State* L);

double harness_script_clock(lua_State* L);

// Commits a pending state change and drops state events the state doesn't
// handle. Returns the state event to dispatch next, or LSLEvent::None. Only
// meaningful while no handler is active.
int harness_next_state_event(Luau::Executor::Script& script);

// Runs the one script at `path` on the same scheduler, with no manager: until
// it has nothing left to do, then through `window_bench` timed visits of its
// moving_start handler if that is non-zero. Sleeps are banked, not waited out.
// Returns the process exit code.
int harness_run_script(
    const char* path,
    const Luau::Executor::HostCallbacks& callbacks,
    double quanta,
    int optimization_level,
    size_t window_bench
);

// Runs the manager script at `path` to completion. `callbacks` carries the
// clock and interrupt settings; the environment and event callbacks are replaced.
// Returns the process exit code.
int harness_run_manager(const char* path, const Luau::Executor::HostCallbacks& callbacks, double quanta, int optimization_level);
