// Executor workspace sandbox.
//
// Every path a script supplies is relative to one root. The resolver rejects
// absolute paths, parent traversal, control characters and symlinks that
// escape the root, then verifies the final canonical path still starts with
// the canonical root. There is no spelling of a path that reaches outside.
#include "agent/aerox_fs.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace aerox::agent {
namespace {

namespace fs = std::filesystem;

std::string g_root;
std::string g_canonical_root;

// Extensions a script may never write: they can be executed by the host.
bool BlockedExtension(const std::string& path) {
  static const char* kBlocked[] = {
      ".exe", ".dll", ".so",   ".dylib", ".bat", ".cmd", ".sh",   ".bin",
      ".elf", ".desktop", ".sh", ".py",  ".js",  ".vbs", ".ps1",  ".jar",
      ".appimage", ".flatpakref", ".service", ".socket", ".timer", nullptr};
  std::string lower = path;
  for (char& character : lower) {
    character = static_cast<char>(std::tolower(
        static_cast<unsigned char>(character)));
  }
  for (int index = 0; kBlocked[index] != nullptr; ++index) {
    const std::string suffix = kBlocked[index];
    if (lower.size() > suffix.size() &&
        lower.compare(lower.size() - suffix.size(), suffix.size(), suffix) ==
            0) {
      return true;
    }
  }
  return false;
}

bool HasControlCharacter(const std::string& value) {
  for (const unsigned char character : value) {
    if (character < 0x20 || character == 0x7f) return true;
  }
  return false;
}

// True when `candidate` is `root` itself or a descendant of it, compared on
// whole path components so /root2 does not pass as a child of /root.
bool IsInsideRoot(const std::string& root, const std::string& candidate) {
  if (candidate == root) return true;
  if (candidate.size() <= root.size()) return false;
  if (candidate.compare(0, root.size(), root) != 0) return false;
  return candidate[root.size()] == '/';
}

}  // namespace

void SetWorkspaceRoot(const std::string& root) {
  g_root = root;
  std::error_code error;
  fs::path canonical = fs::weakly_canonical(fs::path(root), error);
  g_canonical_root = (error ? fs::path(root) : canonical).lexically_normal().string();
  while (g_canonical_root.size() > 1 && g_canonical_root.back() == '/') {
    g_canonical_root.pop_back();
  }
  fs::create_directories(g_canonical_root, error);
}

const std::string& WorkspaceRoot() { return g_canonical_root; }

bool ResolveWorkspacePath(const std::string& request, std::string* out,
                          std::string* error) {
  if (g_canonical_root.empty()) {
    *error = "workspace is not configured";
    return false;
  }
  if (HasControlCharacter(request)) {
    *error = "invalid path";
    return false;
  }
  if (request.find('\\') != std::string::npos) {
    // Backslashes are accepted as separators; nothing else about them is.
    std::string normalized = request;
    for (char& character : normalized) {
      if (character == '\\') character = '/';
    }
    return ResolveWorkspacePath(normalized, out, error);
  }
  if (!request.empty() && request.front() == '/') {
    *error = "access denied: path outside workspace";
    return false;
  }
  if (request.find(':') != std::string::npos) {
    *error = "invalid path";
    return false;
  }

  std::error_code ec;
  const fs::path joined =
      fs::path(g_canonical_root) / fs::path(request).lexically_normal();
  fs::path canonical = fs::weakly_canonical(joined, ec);
  if (ec) {
    // weakly_canonical only fails when a component is unusable; fall back to
    // the lexical form so a not-yet-created file can still be written.
    canonical = joined.lexically_normal();
  }
  const std::string resolved = canonical.string();
  if (!IsInsideRoot(g_canonical_root, resolved)) {
    *error = "access denied: path outside workspace";
    return false;
  }
  *out = resolved;
  return true;
}

bool ReadWorkspaceFile(const std::string& request, std::string* contents,
                       std::string* error) {
  std::string path;
  if (!ResolveWorkspacePath(request, &path, error)) return false;
  std::ifstream input(path, std::ios::binary);
  if (!input) {
    *error = "file does not exist";
    return false;
  }
  contents->assign(std::istreambuf_iterator<char>(input),
                   std::istreambuf_iterator<char>());
  return true;
}

bool ApplyFlushPayload(const std::string& payload, std::string* error) {
  std::size_t index = 0;
  const auto number = [&payload, &index](std::size_t* value) {
    std::size_t start = index;
    while (index < payload.size() &&
           std::isdigit(static_cast<unsigned char>(payload[index]))) {
      ++index;
    }
    if (start == index || index >= payload.size() || payload[index] != 0x1f) {
      return false;
    }
    *value = static_cast<std::size_t>(std::stoull(payload.substr(start, index - start)));
    ++index;
    return true;
  };

  while (index < payload.size()) {
    const char kind = payload[index++];
    if (index >= payload.size() || payload[index] != 0x1f) {
      *error = "malformed flush payload";
      return false;
    }
    ++index;
    std::size_t name_length = 0;
    if (!number(&name_length) || index + name_length > payload.size()) {
      *error = "malformed flush payload";
      return false;
    }
    const std::string name = payload.substr(index, name_length);
    index += name_length;
    std::size_t data_length = 0;
    if (!number(&data_length) || index + data_length > payload.size()) {
      *error = "malformed flush payload";
      return false;
    }
    const std::string data = payload.substr(index, data_length);
    index += data_length;

    std::string target;
    if (!ResolveWorkspacePath(name, &target, error)) {
      return false;
    }
    std::error_code ec;
    switch (kind) {
      case 'w':
      case 'a': {
        if (BlockedExtension(target)) {
          *error = "writing program files is not allowed";
          return false;
        }
        fs::create_directories(fs::path(target).parent_path(), ec);
        std::ofstream output(target,
                             std::ios::binary |
                                 (kind == 'a' ? std::ios::app : std::ios::trunc));
        if (!output) {
          *error = "failed to write file";
          return false;
        }
        output.write(data.data(), static_cast<std::streamsize>(data.size()));
        break;
      }
      case 'd':
        fs::remove(target, ec);
        break;
      case 'm':
        fs::create_directories(target, ec);
        break;
      case 'r':
        fs::remove_all(target, ec);
        break;
      default:
        *error = "unknown flush entry";
        return false;
    }
    if (ec) {
      *error = "filesystem operation failed: " + ec.message();
      return false;
    }
  }
  return true;
}

std::string BuildWorkspaceSnapshotPrelude() { return {}; }

}  // namespace aerox::agent
