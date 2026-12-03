#ifndef AEROX_AGENT_BYTECODE_H_
#define AEROX_AGENT_BYTECODE_H_

#include <cstdint>
#include <string>
#include <vector>

namespace aerox::luau {

struct CompileResult {
  std::vector<std::uint8_t> bytecode;
  std::string error;

  explicit operator bool() const noexcept {
    return error.empty() && !bytecode.empty();
  }
};

// Compiles Luau source and rewrites the opcode bytes into the numbering the
// Roblox client expects (wire = 227 * upstream_opcode mod 256).
CompileResult CompileToWireBytecode(const std::string& source,
                                    const std::string& chunk_name);

}  // namespace aerox::luau

#endif  // AEROX_AGENT_BYTECODE_H_
