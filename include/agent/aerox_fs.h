#ifndef AEROX_AGENT_FS_H_
#define AEROX_AGENT_FS_H_

#include <string>

namespace aerox::agent {

// Root of the executor workspace. Scripts can never address anything outside
// it, by any spelling of the path.
void SetWorkspaceRoot(const std::string& root);
const std::string& WorkspaceRoot();

// Resolves a script-supplied relative path against the workspace root.
// Rejects absolute paths, parent traversal, control characters, and symlinks
// that point outside the root. On success `out` is a canonical absolute path.
bool ResolveWorkspacePath(const std::string& request, std::string* out,
                          std::string* error);

// Lua source prepended to a script. Injects %ROOT%/%FILES%/%DIRS% so reads
// never touch the disk mid-chunk, and collects writes for a flush.
std::string BuildWorkspaceSnapshotPrelude();

// Applies a flush payload produced by the prelude. Each entry is
//   <kind>\x1f<pathlen>\x1f<path><datalen>\x1f<data>
// where kind is w (write), a (append), d (delete file), m (mkdir), r (rmdir).
bool ApplyFlushPayload(const std::string& payload, std::string* error);

// Reads a file inside the workspace for loadfile/dofile.
bool ReadWorkspaceFile(const std::string& request, std::string* contents,
                       std::string* error);

}  // namespace aerox::agent

#endif  // AEROX_AGENT_FS_H_
