#ifndef AEROX_AGENT_AGENT_H_
#define AEROX_AGENT_AGENT_H_

#include <cstdint>
#include <string>

namespace aerox::agent {

// True when the current build has a known Luau layout.
bool SupportsBuild(const std::string& build_id);

// Starts the in-process agent: installs the lua_resume entry hook, then
// captures the global Luau state on the first resume and raises the
// preresume callback. The agent lives inside the Mocktail process, so no
// external injection is required. Returns false when the build is unknown or
// the hook could not be placed; the runtime continues normally.
bool Start(const std::string& build_id, std::uintptr_t library_base);

// Stops the agent worker and socket. Safe to call when Start failed.
void Stop();

}  // namespace aerox::agent

#endif  // AEROX_AGENT_AGENT_H_
