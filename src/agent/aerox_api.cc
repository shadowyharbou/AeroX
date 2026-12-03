// Executor API prelude and flush handling.
//
// The client exposes no Lua C API, so the functions are installed in Lua, the
// same way the reference executor does it. Reads come from a snapshot baked
// into the prelude; writes are collected and flushed in one yield, which the
// agent applies through the C++ sandbox. The Lua side never decides what a
// path means -- only the sandbox does.
#include "agent/aerox_api.h"

#include <sys/stat.h>

#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "agent/aerox_fs.h"

namespace aerox::api {
namespace {
namespace fs = std::filesystem;

constexpr char kFlushMarker[] = "\x1f" "aerox-flush";

std::string LuaQuote(const std::string& value) {
  std::string out;
  out.reserve(value.size() + 8);
  out.push_back('"');
  for (const unsigned char character : value) {
    switch (character) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (character < 0x20 || character == 0x7f) {
          char buffer[8];
          std::snprintf(buffer, sizeof(buffer), "\\%d", character);
          out += buffer;
        } else {
          out.push_back(static_cast<char>(character));
        }
    }
  }
  out.push_back('"');
  return out;
}

// Workspace snapshot, capped so a large workspace cannot blow up the chunk.
constexpr std::size_t kSnapshotFileLimit = 512U * 1024U;
constexpr std::size_t kSnapshotTotalLimit = 4U * 1024U * 1024U;

void WalkSnapshot(const fs::path& root, std::string* files, std::string* dirs,
                  std::size_t* total) {
  std::error_code ec;
  for (fs::recursive_directory_iterator it(root, ec), end; it != end;
       it.increment(ec)) {
    if (ec) break;
    const fs::path path = it->path();
    const std::string relative =
        fs::relative(path, root, ec).generic_string();
    if (ec || relative.empty()) continue;
    if (it->is_directory(ec)) {
      if (!dirs->empty()) *dirs += ',';
      *dirs += '[' + LuaQuote(relative) + "]=true";
      continue;
    }
    if (!it->is_regular_file(ec)) continue;
    const auto size = it->file_size(ec);
    if (ec || size > kSnapshotFileLimit) continue;
    if (*total + size > kSnapshotTotalLimit) continue;
    std::ifstream input(path, std::ios::binary);
    if (!input) continue;
    std::string data((std::istreambuf_iterator<char>(input)),
                     std::istreambuf_iterator<char>());
    *total += data.size();
    if (!files->empty()) *files += ',';
    *files += '[' + LuaQuote(relative) + "]=" + LuaQuote(data);
  }
}

}  // namespace

std::string Prelude() {
  std::string files;
  std::string dirs;
  std::size_t total = 0;
  const std::string& root = agent::WorkspaceRoot();
  if (!root.empty()) {
    WalkSnapshot(root, &files, &dirs, &total);
  }

  std::string source = R"LUA(
local __fs = _G.__aerox_fs
if type(__fs) ~= "table" then
  __fs = { files = {}, dirs = {}, writes = {}, dels = {}, mks = {}, rms = {}, root = %ROOT% }
  __fs.files = {%FILES%}
  __fs.dirs = {%DIRS%}
  _G.__aerox_fs = __fs
end

local function __norm(p)
  p = tostring(p):gsub("\\", "/")
  p = p:gsub("^%./", "")
  return (p:gsub("/+$", ""))
end
local function __prefix(p)
  if p == "" then return "" end
  return p .. "/"
end
local function __has_dir(p)
  if __fs.dirs[p] then return true end
  local pre = __prefix(p)
  for k in pairs(__fs.files) do
    if k:sub(1, #pre) == pre then return true end
  end
  return false
end
local function __parent_exists(p)
  local parent = p:match("^(.*)/[^/]+$")
  if parent == nil then return true end
  return __has_dir(parent)
end

local function __flush_now()
  local parts = {}
  for path in pairs(__fs.writes) do
    parts[#parts + 1] = "w" .. #path .. "\31" .. path .. #__fs.writes[path] .. "\31" .. __fs.writes[path]
  end
  for path in pairs(__fs.dels) do
    parts[#parts + 1] = "d" .. #path .. "\31" .. path .. "0\31"
  end
  for path in pairs(__fs.mks) do
    parts[#parts + 1] = "m" .. #path .. "\31" .. path .. "0\31"
  end
  for path in pairs(__fs.rms) do
    parts[#parts + 1] = "r" .. #path .. "\31" .. path .. "0\31"
  end
  __fs.writes, __fs.dels, __fs.mks, __fs.rms = {}, {}, {}, {}
  if #parts == 0 then return end
  coroutine.yield("\31aerox-flush" .. table.concat(parts))
end

writefile = function(p, d)
  p = __norm(p)
  if not __parent_exists(p) then error("aerox: parent folder does not exist", 2) end
  d = tostring(d)
  __fs.files[p] = d
  __fs.writes[p] = d
  __fs.dels[p] = nil
  __flush_now()
end
appendfile = function(p, d)
  p = __norm(p)
  if not __parent_exists(p) then error("aerox: parent folder does not exist", 2) end
  if __fs.files[p] == nil then error("aerox: no such file: " .. p, 2) end
  __fs.files[p] = __fs.files[p] .. tostring(d)
  __fs.writes[p] = __fs.files[p]
  __flush_now()
end
readfile = function(p)
  p = __norm(p)
  local v = __fs.files[p]
  if v == nil then error("aerox: no such file: " .. p, 2) end
  return v
end
isfile = function(p) return __fs.files[__norm(p)] ~= nil end
isfolder = function(p) return __has_dir(__norm(p)) end
makefolder = function(p)
  p = __norm(p)
  if not __parent_exists(p) then error("aerox: parent folder does not exist", 2) end
  __fs.dirs[p] = true
  __fs.mks[p] = true
  __flush_now()
end
delfile = function(p)
  p = __norm(p)
  __fs.files[p] = nil
  __fs.writes[p] = nil
  __fs.dels[p] = true
  __flush_now()
end
delfolder = function(p)
  p = __norm(p)
  if p == "" then error("aerox: cannot delete workspace folder", 2) end
  local pre = __prefix(p)
  for k in pairs(__fs.files) do
    if k:sub(1, #pre) == pre then
      __fs.files[k] = nil
      __fs.writes[k] = nil
      __fs.dels[k] = true
    end
  end
  for k in pairs(__fs.dirs) do
    if k == p or k:sub(1, #pre) == pre then
      __fs.dirs[k] = nil
      __fs.rms[k] = true
    end
  end
end
listfiles = function(p)
  p = __norm(p)
  local pre = __prefix(p)
  local seen, out = {}, {}
  local function add(k)
    if k:sub(1, #pre) ~= pre then return end
    local name = k:sub(#pre + 1):match("^[^/]+")
    if not name or seen[name] then return end
    seen[name] = true
    out[#out + 1] = __fs.root .. pre .. name
  end
  for k in pairs(__fs.files) do add(k) end
  for k in pairs(__fs.dirs) do add(k) end
  table.sort(out)
  return out
end
getfilesize = function(p)
  local v = __fs.files[__norm(p)]
  if v == nil then error("aerox: no such file: " .. tostring(p), 2) end
  return #v
end
copyfile = function(a, b)
  a, b = __norm(a), __norm(b)
  if not __fs.files[a] then error("aerox: no such file: " .. a, 2) end
  if not __parent_exists(b) then error("aerox: parent folder does not exist", 2) end
  __fs.files[b] = __fs.files[a]
  __fs.writes[b] = __fs.files[b]
  __fs.dels[b] = nil
  __flush_now()
end
movefile = function(a, b)
  a, b = __norm(a), __norm(b)
  if not __fs.files[a] then error("aerox: no such file: " .. a, 2) end
  if not __parent_exists(b) then error("aerox: parent folder does not exist", 2) end
  __fs.files[b] = __fs.files[a]
  __fs.writes[b] = __fs.files[b]
  __fs.files[a] = nil
  __fs.writes[a] = nil
  __fs.dels[a] = true
  __flush_now()
end
renamefile = movefile
loadfile = function(p, chunkname)
  local source = readfile(p)
  local fn, err = __aerox_loadstring(source, chunkname or "@" .. __norm(p))
  if fn then return fn end
  return nil, err
end
dofile = function(p)
  local fn, err = loadfile(p)
  if not fn then error(err, 2) end
  return fn()
end
getcustomasset = function(p) error("aerox: getcustomasset needs the host", 2) end

__aerox_loadstring = function(source, chunkname)
  local compiled = coroutine.yield("\31aerox-compile" .. #tostring(source) .. "\31" .. tostring(source) .. #tostring(chunkname or "") .. "\31" .. tostring(chunkname or ""))
  if compiled == nil then return nil, "aerox: compile failed" end
  if compiled:sub(1, 2) == "!!" then return nil, compiled:sub(3) end
  local fn = coroutine.yield("\31aerox-run" .. #compiled .. "\31" .. compiled)
  if fn == nil then return nil, "aerox: compile failed" end
  if fn:sub(1, 2) == "!!" then return nil, fn:sub(3) end
  return fn
end
loadstring = function(source, chunkname) return __aerox_loadstring(source, chunkname) end
identifyexecutor = function() return "AeroX", "AeroX" end
getexecutorname = identifyexecutor
is_sirhurt_closure = function() return false end
secure_load = nil
getgenv = function() return _G end
_G.__aerox_fs_flush = __flush_now
makestring = function(s) return tostring(s) end;
)LUA";

  const auto replace_all = [](std::string* text, const std::string& needle,
                              const std::string& value) {
    std::size_t position = 0;
    while ((position = text->find(needle, position)) != std::string::npos) {
      text->replace(position, needle.size(), value);
      position += value.size();
    }
  };
  replace_all(&source, "%ROOT%", LuaQuote(root + "/"));
  replace_all(&source, "%FILES%", files);
  replace_all(&source, "%DIRS%", dirs);
  return source;
}

bool IsFlushMarker(const std::string& value) {
  return value.size() >= sizeof(kFlushMarker) - 1 &&
         value.compare(0, sizeof(kFlushMarker) - 1, kFlushMarker) == 0;
}

std::string ApplyFlush(const std::string& payload) {
  std::string error;
  if (!agent::ApplyFlushPayload(payload, &error)) return error;
  return {};
}

}  // namespace aerox::api
