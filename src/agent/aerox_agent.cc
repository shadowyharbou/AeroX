// AeroX in-process Luau agent. Runs inside the Mocktail process, so the agent
// needs no ptrace or external injection: it patches the lua_resume entry once,
// learns the global Luau state from the first call, and then rides the
// preresume callback for script execution.
#include "agent/aerox_agent.h"

#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace aerox::agent {
namespace {

constexpr std::size_t kPrologueBytes = 16;
constexpr int kSelftestResumeCount = 120;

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
  std::uintptr_t resume_address = 0;
  void* global_state = nullptr;
  void* main_thread = nullptr;
  int resume_count = 0;
  bool selftest_done = false;
};

AgentState g_state;
std::atomic<bool> g_started{false};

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

void WriteJump(void* at, void* target, std::size_t length) {
  unsigned char* bytes = static_cast<unsigned char*>(at);
  const std::ptrdiff_t delta =
      static_cast<unsigned char*>(target) - (bytes + 5);
  bytes[0] = 0xe9;
  const std::int32_t relative = static_cast<std::int32_t>(delta);
  std::memcpy(bytes + 1, &relative, sizeof(relative));
  for (std::size_t index = 5; index < length; ++index) {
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
    g_state.resume_address = entry;
  }
  WriteJump(reinterpret_cast<void*>(entry),
            reinterpret_cast<void*>(&AeroxAgentResumeEntry), kPrologueBytes);
  g_started.store(true, std::memory_order_release);
  std::fprintf(stderr, "[aerox.agent] lua_resume entry hooked at %p\n",
               reinterpret_cast<void*>(entry));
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
