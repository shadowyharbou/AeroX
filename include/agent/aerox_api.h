#ifndef AEROX_AGENT_API_H_
#define AEROX_AGENT_API_H_

#include <string>

namespace aerox::api {

// Lua source prepended to a script. The workspace is snapshotted into the
// prelude as Lua literals, so reads never touch the disk mid-chunk; writes
// are collected and flushed to the agent through one yield marker.
std::string Prelude();

// True when a yielded value is the flush marker from the prelude.
bool IsFlushMarker(const std::string& value);

// True when a yielded value asks the agent to compile a chunk.
bool IsCompileMarker(const std::string& value);

// Returns the source/chunkname payload that follows the compile marker.
std::string CompilePayload(const std::string& value);

// Applies the writes carried by a flush marker. Returns an error string, or
// empty on success.
std::string ApplyFlush(const std::string& payload);

}  // namespace aerox::api

#endif  // AEROX_AGENT_API_H_
