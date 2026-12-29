#pragma once

#include <string>

struct lua_State;

// Text dump of everything a user thread can reach, for comparing a thread
// against what an Ares round trip made of it. Objects are the ones the script
// memory walk reports, numbered in its visit order, so two heaps of the same
// shape dump identically whatever their addresses.
std::string dumpUserGraph(lua_State* L);
