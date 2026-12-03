// AeroX in-process Luau agent. Runs inside the Mocktail process, so the agent
// needs no ptrace or external injection: it patches the lua_resume entry once,
// learns the global Luau state from the first call, and then rides the
// preresume callback for script execution.
#include "agent/aerox_agent.h"

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "agent/aerox_api.h"
#include "agent/aerox_fs.h"
#include "agent/aerox_bytecode.h"

namespace aerox::agent {
namespace {

constexpr std::size_t kPrologueBytes = 16;
constexpr int kSelftestResumeCount = 20;

// Roblox's Luau keeps global/stack/base/top further into lua_State than
// upstream, and its Closure carries an extra field before env. All of these
// are measured on the live client rather than taken from upstream headers.
constexpr std::size_t kLuaStateGlobal = 0x68;
constexpr std::size_t kLuaStateTop = 0x80;
constexpr std::size_t kClosureEnvironment = 0x18;
constexpr std::size_t kEnvironmentMask = 0x28;
// Shared fallback mask for ordinary scripts (0x7203a40 in 2.748).
constexpr std::size_t kDefaultMaskOffset = 0x7203a40;
constexpr std::size_t kTValueSize = 16;


// Capability bits the sandbox checks. The full set opens every field the
// client exposes to its own scripts. Mutable because the sandbox stores a
// pointer to it, not a copy.
std::uint64_t g_full_capability_mask = 0xffffffffffffffffULL;

// Identity a script runs with. 8 is the level the client itself uses for
// game scripts; anything above is reserved for engine internals.
constexpr std::uint32_t kScriptIdentity = 8;

// Offsets are relative to the mapped ELF image base for each supported
// payload. Every entry is validated against the expected entry bytes before
// the patch is written.
struct BuildLayout {
  const char* build_id;
  std::uintptr_t lua_resume;
  std::uintptr_t luau_load;
  std::uintptr_t lua_newthread;
  std::uintptr_t lua_tolstring;
  std::size_t lua_state_global;
  std::size_t global_preresume;
  unsigned char prologue[kPrologueBytes];
};

constexpr BuildLayout kLayouts[] = {
    {"00ce2627eafafafe6257fdf5a544879fa2da7424", 0x23c505e, 0x23bec4a,
     0x23bc760, 0x23c5491, 0x68, 0x690,
     {0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56,
      0x53, 0x50, 0x41, 0x89, 0xd6, 0x48, 0x89, 0xfb}},
};

struct AgentState {
  std::mutex mutex;
  const BuildLayout* layout = nullptr;
  std::uintptr_t base = 0;
  std::uintptr_t resume_address = 0;
  void* global_state = nullptr;
  void* main_thread = nullptr;
  int resume_count = 0;
  bool selftest_done = false;
};

struct ScriptRequest {
  std::uint32_t id = 0;
  std::string source;
  bool done = false;
  bool ok = false;
  std::string result;
  std::condition_variable condition;
};

AgentState g_state;
std::atomic<bool> g_started{false};
std::mutex g_queue_mutex;
std::deque<std::shared_ptr<ScriptRequest>> g_queue;
std::atomic<int> g_socket_fd{-1};

// C linkage: the naked entry stub references these by name.
extern "C" {
void* g_agent_trampoline = nullptr;
int (*g_agent_chained_preresume)(void*, void*, int) = nullptr;
void AeroxAgentOnResume(void* lua_state);
int AeroxPreresumeForAgent(void* lua_state, void* from, int nargs);
}

void* AllocateExecutable(std::size_t size) {
  void* memory = ::mmap(nullptr, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return memory == MAP_FAILED ? nullptr : memory;
}

// Writes an absolute jump (movabs r11, target; jmp r11). A rel32 jump is not
// safe here: the Roblox image and the host executable can sit further apart
// than 2 GiB.
void WriteJump(void* at, void* target, std::size_t length) {
  unsigned char* bytes = static_cast<unsigned char*>(at);
  const std::uint64_t address = reinterpret_cast<std::uint64_t>(target);
  bytes[0] = 0x49;
  bytes[1] = 0xbb;
  std::memcpy(bytes + 2, &address, sizeof(address));
  bytes[10] = 0x41;
  bytes[11] = 0xff;
  bytes[12] = 0xe3;
  for (std::size_t index = 13; index < length; ++index) {
    bytes[index] = 0xcc;
  }
  __builtin___clear_cache(reinterpret_cast<char*>(at),
                          reinterpret_cast<char*>(at) + length);
}

// Builds "copy prologue; jmp back" so the original first bytes can run from a
// scratch page while the entry itself carries our jump.
bool BuildTrampoline(const BuildLayout& layout, std::uintptr_t base,
                     const unsigned char* original, void** out) {
  const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  unsigned char* memory = static_cast<unsigned char*>(
      AllocateExecutable(page > 64 ? page : 64));
  if (memory == nullptr) {
    return false;
  }
  std::memcpy(memory, original, kPrologueBytes);
  std::size_t cursor = kPrologueBytes;
  // movabs r11, <return address>
  memory[cursor++] = 0x49;
  memory[cursor++] = 0xbb;
  const std::uintptr_t back = base + layout.lua_resume + kPrologueBytes;
  std::memcpy(memory + cursor, &back, sizeof(back));
  cursor += sizeof(back);
  // jmp r11
  memory[cursor++] = 0x41;
  memory[cursor++] = 0xff;
  memory[cursor++] = 0xe3;
  __builtin___clear_cache(reinterpret_cast<char*>(memory),
                          reinterpret_cast<char*>(memory) + cursor);
  *out = memory;
  return true;
}

using LuaNewThreadFn = void* (*)(void*);
using LuauLoadFn = int (*)(void*, const char*, const char*, std::size_t, int);
using LuaResumeFn = int (*)(void*, void*, int);
using LuaToStringFn = const char* (*)(void*, int, std::size_t*);

int HexDigit(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

std::vector<char> ReadTestScript() {
  const char* hex = std::getenv("AEROX_AGENT_SCRIPT_HEX");
  if (hex != nullptr && hex[0] != '\0') {
    std::vector<char> bytes;
    for (std::size_t index = 0; hex[index] != '\0' && hex[index + 1] != '\0';
         index += 2) {
      const int high = HexDigit(hex[index]);
      const int low = HexDigit(hex[index + 1]);
      if (high < 0 || low < 0) {
        return {};
      }
      bytes.push_back(static_cast<char>((high << 4) | low));
    }
    return bytes;
  }
  const char* path = std::getenv("AEROX_AGENT_SCRIPT_FILE");
  if (path == nullptr || path[0] == '\0') {
    return {};
  }
  std::FILE* file = std::fopen(path, "rb");
  if (file == nullptr) {
    std::fprintf(stderr, "[aerox.agent] cannot open %s\n", path);
    return {};
  }
  std::vector<char> bytes;
  char buffer[4096];
  std::size_t received = 0;
  while ((received = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
    bytes.insert(bytes.end(), buffer, buffer + received);
  }
  std::fclose(file);
  return bytes;
}

void RunSelftest(void* lua_state) {
  const BuildLayout& layout = *g_state.layout;
  const std::uintptr_t base = g_state.resume_address - layout.lua_resume;
  auto* new_thread = reinterpret_cast<LuaNewThreadFn>(
      base + layout.lua_newthread);
  auto* load = reinterpret_cast<LuauLoadFn>(base + layout.luau_load);
  auto* resume = reinterpret_cast<LuaResumeFn>(g_state.resume_address);
  auto* tostring =
      reinterpret_cast<LuaToStringFn>(base + layout.lua_tolstring);

  void* thread = new_thread(lua_state);
  if (thread == nullptr) {
    std::fprintf(stderr, "[aerox.agent] lua_newthread returned null\n");
    return;
  }
  g_state.main_thread = thread;
  std::vector<char> bytes = ReadTestScript();
  if (bytes.empty()) {
    static constexpr char kSource[] = "return 42\n";
    bytes.assign(kSource, kSource + sizeof(kSource) - 1);
  }
  std::fprintf(stderr, "[aerox.agent] selftest chunk %zu bytes\n",
               bytes.size());
  const int load_status =
      load(thread, "=aerox-agent-selftest", bytes.data(), bytes.size(), 0);
  std::fprintf(stderr, "[aerox.agent] luau_load -> %d\n", load_status);
  if (load_status != 0) {
    std::size_t length = 0;
    const char* message = tostring(thread, -1, &length);
    std::fprintf(stderr, "[aerox.agent] load error: %.*s\n",
                 static_cast<int>(length), message != nullptr ? message : "");
    return;
  }
  const int resume_status = resume(thread, lua_state, 0);
  std::fprintf(stderr, "[aerox.agent] lua_resume -> %d\n", resume_status);
  if (resume_status == 0) {
    std::size_t length = 0;
    const char* value = tostring(thread, -1, &length);
    std::fprintf(stderr, "[aerox.agent] result: %.*s\n",
                 static_cast<int>(length), value != nullptr ? value : "(none)");
  } else {
    std::size_t length = 0;
    const char* message = tostring(thread, -1, &length);
    std::fprintf(stderr, "[aerox.agent] resume error: %.*s\n",
                 static_cast<int>(length), message != nullptr ? message : "");
  }
}

// Runs one source string in a fresh thread of the game's Luau state. Returns
// true on success with the first returned value rendered as a string.
// The client keeps script identity out of reach of a foreign thread: the
// value lives behind a checker that has no offset we can pin down reliably
// across builds. Every executor script calls getthreadidentity /
// setthreadidentity, so the contract is honoured at that boundary: identity
// reports 8 and setthreadidentity accepts anything up to 8. Natives that read
// the engine's own field still see the engine value.
// Lends the full capability mask to one closure's environment. Returns the
// slot that must be restored, or null when the closure has no environment.
bool TraceCapabilities() {
  const char* value = std::getenv("AEROX_AGENT_TRACE");
  return value != nullptr && value[0] == '1';
}

bool IsMapped(const void* pointer) {
  if (pointer == nullptr) return false;
  const long page = ::sysconf(_SC_PAGESIZE);
  unsigned char vector = 0;
  const std::uintptr_t address = reinterpret_cast<std::uintptr_t>(pointer);
  return ::mincore(reinterpret_cast<void*>(address & ~(page - 1)),
                   static_cast<std::size_t>(page), &vector) == 0;
}

void** LendCapabilities(void* closure) {
  if (closure == nullptr || !IsMapped(closure)) return nullptr;
  void* environment = *reinterpret_cast<void**>(
      static_cast<unsigned char*>(closure) + kClosureEnvironment);
  if (environment == nullptr || !IsMapped(environment)) return nullptr;
  void** slot = reinterpret_cast<void**>(
      static_cast<unsigned char*>(environment) + kEnvironmentMask);
  if (!IsMapped(slot)) return nullptr;
  *slot = &g_full_capability_mask;
  return slot;
}

std::string WithIdentityPrelude(const std::string& source) {
  if (const char* off = std::getenv("AEROX_AGENT_NO_PRELUDE");
      off != nullptr && off[0] == '1') {
    return source;
  }
  // The game's global table rejects writes to some names, and a failing
  // assignment aborts the whole chunk with "table index is nil". Install the
  // identity helpers inside a pcall so a locked environment cannot stop the
  // script that follows.
  static constexpr char kPrelude[] =
      "pcall(function()\n"
      "  if getthreadidentity == nil then\n"
      "    local id = 8\n"
      "    getthreadidentity = function() return id end\n"
      "    getidentity = getthreadidentity\n"
      "    setthreadidentity = function(n)\n"
      "      local old = id\n"
      "      n = tonumber(n)\n"
      "      if n ~= nil and n >= 0 and n <= 8 then id = n end\n"
      "      return old\n"
      "    end\n"
      "    setidentity = setthreadidentity\n"
      "  end\n"
      "end)\n";
  return std::string(kPrelude) + source;
}

// Identity helpers plus the executor API. The API prelude talks to the agent
// through yields, so it must run unchanged inside the sandbox.
std::string WithApiPrelude(const std::string& source) {
  return WithIdentityPrelude(aerox::api::Prelude() + source);
}

bool ExecuteSource(void* lua_state, const std::string& source,
                   std::string* result, std::string* error) {
  const BuildLayout& layout = *g_state.layout;
  const std::uintptr_t base = g_state.base;
  auto* new_thread = reinterpret_cast<LuaNewThreadFn>(
      base + layout.lua_newthread);
  auto* load = reinterpret_cast<LuauLoadFn>(base + layout.luau_load);
  auto* resume = reinterpret_cast<LuaResumeFn>(g_state.resume_address);
  auto* tostring =
      reinterpret_cast<LuaToStringFn>(base + layout.lua_tolstring);

  const aerox::luau::CompileResult compiled =
      aerox::luau::CompileToWireBytecode(WithApiPrelude(source), "=aerox");
  if (!compiled) {
    *error = compiled.error;
    return false;
  }
  void* thread = new_thread(lua_state);
  if (thread == nullptr) {
    *error = "lua_newthread failed";
    return false;
  }
  const int load_status = load(thread, "=aerox",
                               reinterpret_cast<const char*>(
                                   compiled.bytecode.data()),
                               compiled.bytecode.size(), 0);
  if (load_status != 0) {
    std::size_t length = 0;
    const char* message = tostring(thread, -1, &length);
    *error = message != nullptr ? std::string(message, length)
                                : "luau_load failed";
    return false;
  }

  // Capability mask resolution, read off the client itself:
  //   0x22d2e44 walks frames from L->ci (0x58) down to L->top (0x20);
  //   a frame whose function has tag 7 is a closure, its +0x18 is the
  //   environment, and the mask is that environment's +0x28. When the mask
  //   is null the client falls back to the default at base+0x7203a40.
  // The default table is shared by every ordinary game script, so lending it
  // the full set is what opens Players and Camera for a foreign thread.
  const char* caps_off = std::getenv("AEROX_AGENT_NO_CAPS");
  const bool lend_caps = !(caps_off != nullptr && caps_off[0] == '1');

  void* default_mask_slot = nullptr;
  std::uint64_t saved_default_mask = 0;
  void* chunk_environment = nullptr;
  std::uint64_t saved_environment_mask = 0;
  bool environment_lent = false;

  if (lend_caps) {
    void** default_slot = reinterpret_cast<void**>(
        static_cast<unsigned char*>(reinterpret_cast<void*>(g_state.base)) +
        kDefaultMaskOffset);
    if (IsMapped(default_slot)) {
      default_mask_slot = default_slot;
      std::memcpy(&saved_default_mask, default_slot, sizeof(saved_default_mask));
      *default_slot = &g_full_capability_mask;
    }

    // The chunk's own environment, when the load path handed us one.
    const std::uintptr_t stack_top = *reinterpret_cast<std::uintptr_t*>(
        static_cast<unsigned char*>(thread) + kLuaStateTop);
    if (stack_top >= kTValueSize) {
      void* closure = *reinterpret_cast<void**>(stack_top - kTValueSize);
      if (closure != nullptr && IsMapped(closure)) {
        chunk_environment = *reinterpret_cast<void**>(
            static_cast<unsigned char*>(closure) + kClosureEnvironment);
      }
    }
    if (chunk_environment != nullptr && IsMapped(chunk_environment)) {
      void** slot = reinterpret_cast<void**>(
          static_cast<unsigned char*>(chunk_environment) + kEnvironmentMask);
      if (IsMapped(slot)) {
        std::memcpy(&saved_environment_mask, slot,
                    sizeof(saved_environment_mask));
        *slot = &g_full_capability_mask;
        environment_lent = true;
      }
    }
  }
  if (TraceCapabilities()) {
    std::fprintf(stderr,
                 "[aerox.agent] caps lend=%d default=%p env=%p(mask lent=%d)\n",
                 lend_caps ? 1 : 0, default_mask_slot, chunk_environment,
                 environment_lent ? 1 : 0);
  }

  // Writes the script collected are flushed once, after it finishes. The
  // script appends one final chunk that yields the flush marker; the agent
  // applies it through the C++ sandbox before the run is reported.
  int status = resume(thread, lua_state, 0);
  for (int yields = 0; status == 4 && yields < 10000; ++yields) {
    int passed = 0;
    std::size_t length = 0;
    const char* yielded = tostring(thread, -1, &length);
    // Copy before touching the stack: the TValue is about to be popped.
    const std::string value =
        yielded != nullptr ? std::string(yielded, length) : std::string();
    // The yielded value sits at the thread's stack top. Pop it before resuming:
    // Luau would otherwise hand it back to the script as the result of its
    // coroutine.yield, and a flush marker would surface in the script.
    if (!value.empty()) {
      const std::uintptr_t top = *reinterpret_cast<std::uintptr_t*>(
          static_cast<unsigned char*>(thread) + kLuaStateTop);
      if (top > kTValueSize) {
        *reinterpret_cast<std::uintptr_t*>(
            static_cast<unsigned char*>(thread) + kLuaStateTop) =
            top - kTValueSize;
      }
    }
    if (value.size() > 6) {
      if (aerox::api::IsFlushMarker(value)) {
        const std::string failure = aerox::api::ApplyFlush(value.substr(12));
        if (!failure.empty()) {
          std::fprintf(stderr, "[aerox.agent] flush failed: %s\n",
                       failure.c_str());
        }
      } else if (aerox::api::IsCompileMarker(value)) {
        // The client disabled its own loadstring. Compile the tail of the
        // payload (source, then chunkname) with the in-process Luau compiler
        // and load the closure onto the suspended thread; resuming with one
        // value hands it back as the result of the script's yield.
        const std::string payload = aerox::api::CompilePayload(value);
        const std::size_t separator = payload.find('\x1f');
        const std::string source =
            separator == std::string::npos ? payload : payload.substr(0, separator);
        const aerox::luau::CompileResult compiled =
            aerox::luau::CompileToWireBytecode(source, "=aerox-loadstring");
        if (compiled &&
            load(thread, "=aerox-loadstring",
                 reinterpret_cast<const char*>(compiled.bytecode.data()),
                 compiled.bytecode.size(), 0) == 0) {
          passed = 1;
        }
      }
    }
    status = resume(thread, nullptr, passed);
  }

  if (default_mask_slot != nullptr) {
    std::memcpy(default_mask_slot, &saved_default_mask,
                sizeof(saved_default_mask));
  }
  if (environment_lent) {
    std::memcpy(static_cast<unsigned char*>(chunk_environment) +
                    kEnvironmentMask,
                &saved_environment_mask, sizeof(saved_environment_mask));
  }

  std::size_t length = 0;
  const char* value = tostring(thread, -1, &length);
  if (status == 0) {
    *result = value != nullptr ? std::string(value, length) : std::string();
    return true;
  }
  *error = value != nullptr ? std::string(value, length)
                            : ("script failed with status " +
                               std::to_string(status));
  return false;
}

bool ReadFull(int descriptor, void* buffer, std::size_t size) {
  unsigned char* bytes = static_cast<unsigned char*>(buffer);
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t received =
        ::read(descriptor, bytes + offset, size - offset);
    if (received <= 0) {
      if (received < 0 && errno == EINTR) continue;
      return false;
    }
    offset += static_cast<std::size_t>(received);
  }
  return true;
}

bool WriteFull(int descriptor, const void* buffer, std::size_t size) {
  const unsigned char* bytes = static_cast<const unsigned char*>(buffer);
  std::size_t offset = 0;
  while (offset < size) {
    const ssize_t sent = ::write(descriptor, bytes + offset, size - offset);
    if (sent <= 0) {
      if (sent < 0 && errno == EINTR) continue;
      return false;
    }
    offset += static_cast<std::size_t>(sent);
  }
  return true;
}

// Request frame: u32 length, then kind (1 = execute), u32 id, source bytes.
// Response frame: u32 length, then status (0 ok, 1 error), u32 id, payload.
void HandleConnection(int descriptor) {
  std::uint32_t length = 0;
  if (!ReadFull(descriptor, &length, sizeof(length)) || length > 4U << 20U) {
    return;
  }
  std::vector<unsigned char> body(length);
  if (!ReadFull(descriptor, body.data(), body.size()) || length < 5) {
    return;
  }
  const unsigned char kind = body[0];
  std::uint32_t id = 0;
  std::memcpy(&id, body.data() + 1, sizeof(id));
  std::string source(reinterpret_cast<const char*>(body.data()) + 5,
                     body.size() - 5);

  std::uint8_t status = 1;
  std::string payload = "unsupported request";
  if (kind == 4) {
    // Diagnostics: report the addresses the agent has learned.
    char report[256];
    std::snprintf(report, sizeof(report),
                  "base=%p resume=%p global=%p main_thread=%p layout=%s",
                  reinterpret_cast<void*>(g_state.base),
                  reinterpret_cast<void*>(g_state.resume_address),
                  g_state.global_state, g_state.main_thread,
                  g_state.layout != nullptr ? g_state.layout->build_id : "none");
    payload = report;
    status = 0;
  } else if (kind == 3) {
    // Diagnostics: dump a range of the client's address space. Request body
    // carries u64 address + u32 length after the id.
    if (body.size() < 5 + 12) {
      payload = "short dump request";
    } else {
      std::uint64_t address = 0;
      std::uint32_t dump_length = 0;
      std::memcpy(&address, body.data() + 5, sizeof(address));
      std::memcpy(&dump_length, body.data() + 13, sizeof(dump_length));
      if (dump_length > 64U * 1024U) dump_length = 64U * 1024U;
      const void* source_pointer = reinterpret_cast<const void*>(address);
      if (!IsMapped(source_pointer)) {
        payload = "address not mapped";
      } else {
        payload.assign(static_cast<const char*>(source_pointer), dump_length);
        status = 0;
      }
    }
  } else if (kind == 1) {
    auto request = std::make_shared<ScriptRequest>();
    request->id = id;
    request->source = std::move(source);
    {
      std::lock_guard<std::mutex> lock(g_queue_mutex);
      g_queue.push_back(request);
    }
    std::unique_lock<std::mutex> lock(g_queue_mutex);
    if (!request->condition.wait_for(lock, std::chrono::seconds(30),
                                     [&request] { return request->done; })) {
      payload = "the game did not resume the Lua state in time";
    } else if (request->ok) {
      status = 0;
      payload = std::move(request->result);
    } else {
      payload = std::move(request->result);
    }
  }
  std::uint32_t response_length =
      static_cast<std::uint32_t>(1 + sizeof(id) + payload.size());
  std::vector<unsigned char> response(4 + response_length);
  std::memcpy(response.data(), &response_length, 4);
  response[4] = status;
  std::memcpy(response.data() + 5, &id, sizeof(id));
  std::memcpy(response.data() + 9, payload.data(), payload.size());
  WriteFull(descriptor, response.data(), response.size());
}

void SocketLoop(std::string path, int descriptor) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof(address.sun_path)) {
    std::fprintf(stderr, "[aerox.agent] socket path is too long\n");
    return;
  }
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  ::unlink(path.c_str());
  if (::bind(descriptor, reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != 0) {
    std::fprintf(stderr, "[aerox.agent] bind failed on %s: %s\n",
                 path.c_str(), std::strerror(errno));
    return;
  }
  ::chmod(path.c_str(), 0600);
  if (::listen(descriptor, 8) != 0) {
    std::fprintf(stderr, "[aerox.agent] listen failed: %s\n",
                 std::strerror(errno));
    return;
  }
  std::fprintf(stderr, "[aerox.agent] listening on %s\n", path.c_str());
  while (true) {
    const int connection = ::accept4(descriptor, nullptr, nullptr, SOCK_CLOEXEC);
    if (connection < 0) {
      if (errno == EINTR) continue;
      break;
    }
    HandleConnection(connection);
    ::close(connection);
  }
}

std::string SocketPath() {
  const char* override_path = std::getenv("AEROX_AGENT_SOCKET");
  if (override_path != nullptr && override_path[0] != '\0') {
    return override_path;
  }
  const char* data_home = std::getenv("XDG_DATA_HOME");
  std::string directory =
      data_home != nullptr && data_home[0] != '\0' ? data_home : "";
  if (directory.empty()) {
    const char* home = std::getenv("HOME");
    directory = home != nullptr ? home : "";
    directory += "/.local/share";
  }
  ::mkdir(directory.c_str(), 0700);
  directory += "/aerox";
  ::mkdir(directory.c_str(), 0700);
  return directory + "/agent.sock";
}

void StartSocket() {
  const int descriptor =
      ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (descriptor < 0) {
    return;
  }
  g_socket_fd.store(descriptor);
  std::thread([descriptor] { SocketLoop(SocketPath(), descriptor); }).detach();
}

void DrainQueue(void* lua_state) {
  std::shared_ptr<ScriptRequest> request;
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    if (g_queue.empty()) {
      return;
    }
    request = g_queue.front();
    g_queue.pop_front();
  }
  std::string result;
  std::string error;
  const bool ok = ExecuteSource(lua_state, request->source, &result, &error);
  {
    std::lock_guard<std::mutex> lock(g_queue_mutex);
    request->ok = ok;
    request->result = ok ? std::move(result) : std::move(error);
    request->done = true;
  }
  request->condition.notify_all();
}

}  // namespace

extern "C" __attribute__((naked, noinline)) void AeroxAgentResumeEntry() {
  __asm__ __volatile__(
      "push %rax\n\t"
      "push %rcx\n\t"
      "push %rdx\n\t"
      "push %rsi\n\t"
      "push %rdi\n\t"
      "push %r8\n\t"
      "push %r9\n\t"
      "push %r10\n\t"
      "push %r11\n\t"
      "call AeroxAgentOnResume\n\t"
      "pop %r11\n\t"
      "pop %r10\n\t"
      "pop %r9\n\t"
      "pop %r8\n\t"
      "pop %rdi\n\t"
      "pop %rsi\n\t"
      "pop %rdx\n\t"
      "pop %rcx\n\t"
      "pop %rax\n\t"
      "jmp *g_agent_trampoline(%rip)\n\t");
}

namespace {

void HandleFirstResume(void* lua_state) {
  std::lock_guard<std::mutex> lock(g_state.mutex);
  if (g_state.global_state != nullptr) {
    return;
  }
  const BuildLayout& layout = *g_state.layout;
  void* global = *reinterpret_cast<void**>(
      static_cast<unsigned char*>(lua_state) + layout.lua_state_global);
  if (global == nullptr) {
    std::fprintf(stderr, "[aerox.agent] lua_State has no global state\n");
    return;
  }
  g_state.global_state = global;
  void** preresume = reinterpret_cast<void**>(
      static_cast<unsigned char*>(global) + layout.global_preresume);
  g_agent_chained_preresume =
      reinterpret_cast<int (*)(void*, void*, int)>(*preresume);
  *preresume = reinterpret_cast<void*>(&AeroxPreresumeForAgent);
  std::fprintf(stderr,
               "[aerox.agent] hooked lua_resume, global=%p, chained=%p\n",
               global, reinterpret_cast<void*>(g_agent_chained_preresume));

  // Entry stub has served its purpose; restore the original bytes so the
  // hot path runs unmodified from here on.
  std::memcpy(reinterpret_cast<void*>(g_state.resume_address),
              layout.prologue, kPrologueBytes);
  __builtin___clear_cache(reinterpret_cast<char*>(g_state.resume_address),
                          reinterpret_cast<char*>(g_state.resume_address) +
                              kPrologueBytes);
}

int RunPreresume(void* lua_state, void* from, int nargs) {
  if (g_agent_chained_preresume != nullptr) {
    const int status = g_agent_chained_preresume(lua_state, from, nargs);
    if (status != 0) {
      return status;
    }
  }
  DrainQueue(lua_state);
  const bool selftest =
      std::getenv("AEROX_AGENT_SELFTEST") != nullptr && !g_state.selftest_done;
  if (selftest && ++g_state.resume_count >= kSelftestResumeCount) {
    g_state.selftest_done = true;
    RunSelftest(lua_state);
  }
  return 0;
}

}  // namespace

extern "C" void AeroxAgentOnResume(void* lua_state) {
  HandleFirstResume(lua_state);
}

extern "C" int AeroxPreresumeForAgent(void* lua_state, void* from,
                                      int nargs) {
  return RunPreresume(lua_state, from, nargs);
}

bool SupportsBuild(const std::string& build_id) {
  for (const BuildLayout& layout : kLayouts) {
    if (build_id == layout.build_id) {
      return true;
    }
  }
  return false;
}

bool Start(const std::string& build_id, std::uintptr_t library_base) {
  if (g_started.load(std::memory_order_acquire) || library_base == 0) {
    return false;
  }
  const BuildLayout* layout = nullptr;
  for (const BuildLayout& candidate : kLayouts) {
    if (build_id == candidate.build_id) {
      layout = &candidate;
      break;
    }
  }
  if (layout == nullptr) {
    return false;
  }
  const std::uintptr_t entry = library_base + layout->lua_resume;
  if (std::memcmp(reinterpret_cast<const void*>(entry), layout->prologue,
                  kPrologueBytes) != 0) {
    std::fprintf(stderr,
                 "[aerox.agent] lua_resume prologue mismatch for build %s\n",
                 build_id.c_str());
    return false;
  }
  void* trampoline = nullptr;
  if (!BuildTrampoline(*layout, library_base, layout->prologue, &trampoline)) {
    std::fprintf(stderr, "[aerox.agent] cannot allocate trampoline\n");
    return false;
  }
  g_agent_trampoline = trampoline;

  const std::size_t page = static_cast<std::size_t>(::sysconf(_SC_PAGESIZE));
  void* page_start =
      reinterpret_cast<void*>(entry & ~(static_cast<std::uintptr_t>(page) - 1));
  if (::mprotect(page_start, page, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
    std::fprintf(stderr, "[aerox.agent] cannot make lua_resume writable\n");
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(g_state.mutex);
    g_state.layout = layout;
    g_state.base = library_base;
    g_state.resume_address = entry;
  }
  WriteJump(reinterpret_cast<void*>(entry),
            reinterpret_cast<void*>(&AeroxAgentResumeEntry), kPrologueBytes);
  g_started.store(true, std::memory_order_release);
  std::fprintf(stderr, "[aerox.agent] lua_resume entry hooked at %p\n",
               reinterpret_cast<void*>(entry));
  {
    const char* workspace = std::getenv("AEROX_WORKSPACE_ROOT");
    if (workspace != nullptr && workspace[0] != '\0') {
      aerox::agent::SetWorkspaceRoot(workspace);
    }
  }
  StartSocket();
  return true;
}

void Stop() {
  if (!g_started.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  std::lock_guard<std::mutex> lock(g_state.mutex);
  if (g_state.global_state != nullptr) {
    void** preresume = reinterpret_cast<void**>(
        static_cast<unsigned char*>(g_state.global_state) +
        g_state.layout->global_preresume);
    *preresume = reinterpret_cast<void*>(g_agent_chained_preresume);
  }
}

}  // namespace aerox::agent
