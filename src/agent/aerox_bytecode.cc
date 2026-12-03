// Luau source -> Roblox wire bytecode.
//
// The Roblox client ships the Luau VM without the compiler, and its
// deserializer expects every opcode byte to be encoded as
// wire = 227 * upstream_opcode mod 256. Compile with the vendored Luau, then
// walk the blob and rewrite only the opcode bytes of real instructions
// (AUX words are left untouched).
#include "agent/aerox_bytecode.h"

#include <cstring>
#include <utility>

#include "Luau/Bytecode.h"
#include "Luau/BytecodeUtils.h"
#include "luacode.h"

namespace aerox::luau {
namespace {

constexpr std::uint32_t kWireFactor = 227;

constexpr std::uint8_t Wire(std::uint8_t opcode) {
  return static_cast<std::uint8_t>((kWireFactor * opcode) & 0xff);
}

class Reader {
 public:
  Reader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  bool U8(std::uint8_t* out) {
    if (offset_ + 1 > size_) return false;
    *out = data_[offset_++];
    return true;
  }

  bool I32(std::int32_t* out) {
    if (offset_ + 4 > size_) return false;
    std::memcpy(out, data_ + offset_, 4);
    offset_ += 4;
    return true;
  }

  bool U64(std::uint64_t* out) {
    if (offset_ + 8 > size_) return false;
    std::memcpy(out, data_ + offset_, 8);
    offset_ += 8;
    return true;
  }

  bool VarInt(std::uint32_t* out) {
    std::uint32_t value = 0;
    std::uint32_t shift = 0;
    for (int index = 0; index < 5; ++index) {
      std::uint8_t byte = 0;
      if (!U8(&byte)) return false;
      value |= static_cast<std::uint32_t>(byte & 0x7f) << shift;
      shift += 7;
      if ((byte & 0x80) == 0) {
        *out = value;
        return true;
      }
    }
    return false;
  }

  bool VarInt64(std::uint64_t* out) {
    std::uint64_t value = 0;
    std::uint32_t shift = 0;
    for (int index = 0; index < 10; ++index) {
      std::uint8_t byte = 0;
      if (!U8(&byte)) return false;
      value |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
      shift += 7;
      if ((byte & 0x80) == 0) {
        *out = value;
        return true;
      }
    }
    return false;
  }

  bool Skip(std::size_t count) {
    if (offset_ + count > size_) return false;
    offset_ += count;
    return true;
  }

  std::size_t offset() const { return offset_; }
  bool Seek(std::size_t offset) {
    if (offset > size_) return false;
    offset_ = offset;
    return true;
  }
  const std::uint8_t* data() const { return data_; }

 private:
  const std::uint8_t* data_ = nullptr;
  std::size_t size_ = 0;
  std::size_t offset_ = 0;
};

struct Format {
  std::uint8_t version = 0;
  std::uint8_t types_version = 0;
};

bool ReadUserdataRemapping(Reader* reader, std::uint8_t types_version) {
  if (types_version != 3) {
    return true;
  }
  std::uint8_t index = 0;
  do {
    if (!reader->U8(&index)) return false;
    if (index == 0) break;
    std::uint32_t string_id = 0;
    if (!reader->VarInt(&string_id)) return false;
  } while (true);
  return true;
}

bool SkipConstants(Reader* reader, std::uint32_t count) {
  for (std::uint32_t index = 0; index < count; ++index) {
    std::uint8_t tag = 0;
    if (!reader->U8(&tag)) return false;
    switch (tag) {
      case LBC_CONSTANT_NIL:
        break;
      case LBC_CONSTANT_BOOLEAN:
        if (!reader->Skip(1)) return false;
        break;
      case LBC_CONSTANT_NUMBER:
        if (!reader->Skip(8)) return false;
        break;
      case LBC_CONSTANT_STRING:
      case LBC_CONSTANT_CLOSURE: {
        std::uint32_t id = 0;
        if (!reader->VarInt(&id)) return false;
        break;
      }
      case LBC_CONSTANT_IMPORT:
        if (!reader->Skip(4)) return false;
        break;
      case LBC_CONSTANT_TABLE: {
        std::uint32_t keys = 0;
        if (!reader->VarInt(&keys)) return false;
        for (std::uint32_t key = 0; key < keys; ++key) {
          std::uint32_t id = 0;
          if (!reader->VarInt(&id)) return false;
        }
        break;
      }
      case LBC_CONSTANT_TABLE_WITH_CONSTANTS: {
        std::uint32_t keys = 0;
        if (!reader->VarInt(&keys)) return false;
        for (std::uint32_t key = 0; key < keys; ++key) {
          std::uint32_t id = 0;
          std::int32_t constant = 0;
          if (!reader->VarInt(&id) || !reader->I32(&constant)) return false;
        }
        break;
      }
      case LBC_CONSTANT_VECTOR:
        if (!reader->Skip(16)) return false;
        break;
      case LBC_CONSTANT_VECTORD:
        if (!reader->Skip(32)) return false;
        break;
      case LBC_CONSTANT_INTEGER_DEPRECATED:
        if (!reader->Skip(8)) return false;
        break;
      case LBC_CONSTANT_CLASS_SHAPE: {
        std::uint32_t classname = 0;
        std::uint8_t private_fields = 0;
        std::uint8_t private_methods = 0;
        std::uint32_t properties = 0;
        std::uint32_t methods = 0;
        if (!reader->VarInt(&classname) || !reader->U8(&private_fields) ||
            !reader->U8(&private_methods) || !reader->VarInt(&properties) ||
            !reader->VarInt(&methods)) {
          return false;
        }
        const std::uint32_t members =
            properties + methods -
            static_cast<std::uint32_t>(private_fields) -
            static_cast<std::uint32_t>(private_methods);
        for (std::uint32_t member = 0; member < members; ++member) {
          std::uint32_t id = 0;
          if (!reader->VarInt(&id)) return false;
        }
        break;
      }
      default:
        return false;
    }
  }
  return true;
}

bool ParseProto(Reader* reader, const Format& format, std::string* error) {
  if (!reader->Skip(4)) {  // maxstacksize, numparams, nups, is_vararg
    *error = "truncated proto header";
    return false;
  }
  std::uint8_t flags = 0;
  if (format.version >= 4 && !reader->U8(&flags)) {
    *error = "truncated proto flags";
    return false;
  }
  if (format.version >= 4) {
    if (format.types_version == 1 || format.types_version == 2 ||
        format.types_version == 3) {
      std::uint32_t types_size = 0;
      if (!reader->VarInt(&types_size) || !reader->Skip(types_size)) {
        *error = "truncated type info";
        return false;
      }
    }
  }

  std::uint32_t size_code = 0;
  if (!reader->VarInt(&size_code)) {
    *error = "truncated code size";
    return false;
  }
  const std::size_t code_offset = reader->offset();
  if (!reader->Skip(size_code * sizeof(std::uint32_t))) {
    *error = "truncated code";
    return false;
  }
  std::uint8_t* code = const_cast<std::uint8_t*>(reader->data()) + code_offset;
  for (std::uint32_t index = 0; index < size_code;) {
    std::uint32_t word = 0;
    std::memcpy(&word, code + index * sizeof(std::uint32_t), sizeof(word));
    const auto opcode = static_cast<LuauOpcode>(word & 0xff);
    word = (word & 0xffffff00u) | Wire(static_cast<std::uint8_t>(opcode));
    std::memcpy(code + index * sizeof(std::uint32_t), &word, sizeof(word));
    const int length = Luau::getOpLength(opcode);
    if (length <= 0 || index + static_cast<std::uint32_t>(length) > size_code) {
      *error = "invalid instruction length";
      return false;
    }
    index += static_cast<std::uint32_t>(length);
  }

  std::uint32_t size_k = 0;
  if (!reader->VarInt(&size_k) || !SkipConstants(reader, size_k)) {
    *error = "truncated constants";
    return false;
  }

  std::uint32_t size_p = 0;
  if (!reader->VarInt(&size_p)) {
    *error = "truncated child list";
    return false;
  }
  for (std::uint32_t index = 0; index < size_p; ++index) {
    std::uint32_t id = 0;
    if (!reader->VarInt(&id)) {
      *error = "truncated child id";
      return false;
    }
  }

  std::uint32_t linedefined = 0;
  std::uint32_t debugname = 0;
  if (!reader->VarInt(&linedefined) || !reader->VarInt(&debugname)) {
    *error = "truncated proto tail";
    return false;
  }

  std::uint8_t lineinfo = 0;
  if (!reader->U8(&lineinfo)) {
    *error = "truncated line info flag";
    return false;
  }
  if (lineinfo != 0) {
    std::uint8_t gap_log2 = 0;
    if (!reader->U8(&gap_log2) || !reader->Skip(size_code)) {
      *error = "truncated line info";
      return false;
    }
    const std::uint32_t intervals =
        ((size_code - 1) >> gap_log2) + 1;
    if (!reader->Skip(intervals * sizeof(std::int32_t))) {
      *error = "truncated line intervals";
      return false;
    }
  }

  std::uint8_t debuginfo = 0;
  if (!reader->U8(&debuginfo)) {
    *error = "truncated debug info flag";
    return false;
  }
  if (debuginfo != 0) {
    std::uint32_t locals = 0;
    if (!reader->VarInt(&locals)) {
      *error = "truncated local count";
      return false;
    }
    for (std::uint32_t index = 0; index < locals; ++index) {
      std::uint32_t name = 0;
      std::uint32_t start = 0;
      std::uint32_t end = 0;
      if (!reader->VarInt(&name) || !reader->VarInt(&start) ||
          !reader->VarInt(&end) || !reader->Skip(1)) {
        *error = "truncated local variable";
        return false;
      }
    }
    std::uint32_t upvalues = 0;
    if (!reader->VarInt(&upvalues)) {
      *error = "truncated upvalue count";
      return false;
    }
    for (std::uint32_t index = 0; index < upvalues; ++index) {
      std::uint32_t name = 0;
      if (!reader->VarInt(&name)) {
        *error = "truncated upvalue name";
        return false;
      }
    }
  }

  if (format.version >= 11) {
    std::uint32_t feedback = 0;
    if (!reader->VarInt(&feedback)) {
      *error = "truncated feedback vector";
      return false;
    }
    for (std::uint32_t index = 0; index < feedback; ++index) {
      std::uint8_t kind = 0;
      if (!reader->U8(&kind)) {
        *error = "truncated feedback slot";
        return false;
      }
      if (kind == LFT_CALLTARGET || kind == LFT_CONSTRUCT) {
        std::uint32_t id = 0;
        if (!reader->VarInt(&id)) {
          *error = "truncated feedback payload";
          return false;
        }
      } else {
        *error = "unknown feedback slot";
        return false;
      }
    }
  }

  if (format.version >= 12) {
    if ((flags & LPF_INLINABLE) != 0) {
      std::uint64_t cost = 0;
      if (!reader->VarInt64(&cost)) {
        *error = "truncated inline cost";
        return false;
      }
    }
  }
  return true;
}

bool Rewrite(const std::vector<std::uint8_t>& blob,
             std::vector<std::uint8_t>* out, std::string* error) {
  *out = blob;
  Reader reader(out->data(), out->size());
  Format format;
  if (!reader.U8(&format.version)) {
    *error = "empty bytecode";
    return false;
  }
  if (format.version == 0) {
    *error = std::string(
        reinterpret_cast<const char*>(out->data()) + 1, out->size() - 1);
    return false;
  }
  if (format.version >= 4 && !reader.U8(&format.types_version)) {
    *error = "truncated type version";
    return false;
  }

  std::uint32_t string_count = 0;
  if (!reader.VarInt(&string_count)) {
    *error = "truncated string count";
    return false;
  }
  for (std::uint32_t index = 0; index < string_count; ++index) {
    std::uint32_t length = 0;
    if (!reader.VarInt(&length) || !reader.Skip(length)) {
      *error = "truncated string table";
      return false;
    }
  }

  if (!ReadUserdataRemapping(&reader, format.types_version)) {
    *error = "truncated userdata remap";
    return false;
  }

  std::uint32_t proto_count = 0;
  if (!reader.VarInt(&proto_count)) {
    *error = "truncated proto count";
    return false;
  }
  for (std::uint32_t index = 0; index < proto_count; ++index) {
    if (format.version >= 12) {
      std::uint32_t proto_size = 0;
      const std::size_t start = reader.offset();
      if (!reader.VarInt(&proto_size)) {
        *error = "truncated proto size";
        return false;
      }
      const std::size_t body = reader.offset();
      if (!ParseProto(&reader, format, error)) {
        return false;
      }
      if (!reader.Seek(body + proto_size)) {
        *error = "proto size out of range";
        return false;
      }
      (void)start;
    } else if (!ParseProto(&reader, format, error)) {
      return false;
    }
  }
  return true;
}

// The client's luau_load switches format by size: below 0x118 bytes the blob
// is read as bare bytecode, at or above it the blob must be a signed
// container. The signature Roblox checks is payload-independent, so the
// wrapper below passes for any bytecode.
void WrapForClient(std::vector<std::uint8_t>* blob) {
  constexpr std::size_t kRawLimit = 0x118;
  if (blob->size() < kRawLimit) {
    return;
  }
  // pad[0..3] ^ pad[8..11] == 0x946ac432; the middle stays zero.
  const std::uint32_t pad_word = 0x946ac432U;
  for (int index = 0; index < 4; ++index) {
    blob->push_back(static_cast<std::uint8_t>((pad_word >> (index * 8)) & 0xff));
  }
  blob->insert(blob->end(), 12, 0);
  const std::size_t footer = blob->size();
  blob->insert(blob->end(), 0x18, 0);
  (*blob)[footer + 0] = 0x32;
  (*blob)[footer + 1] = 0xc4;
  (*blob)[footer + 2] = 0x6a;
  (*blob)[footer + 3] = 0x01;
  const std::uint32_t signature = 0x016ac432U ^ 0x74171870U;
  for (int index = 0; index < 4; ++index) {
    (*blob)[footer + 0x10 + index] =
        static_cast<std::uint8_t>((signature >> (index * 8)) & 0xff);
  }
}

}  // namespace

CompileResult CompileToWireBytecode(const std::string& source,
                                    const std::string& chunk_name) {
  lua_CompileOptions options{};
  options.optimizationLevel = 1;
  options.debugLevel = 1;
  std::size_t size = 0;
  char* compiled = luau_compile(source.data(), source.size(), &options, &size);
  if (compiled == nullptr) {
    return {{}, "compiler returned no bytecode"};
  }
  std::vector<std::uint8_t> blob(
      reinterpret_cast<std::uint8_t*>(compiled),
      reinterpret_cast<std::uint8_t*>(compiled) + size);
  std::free(compiled);

  std::vector<std::uint8_t> rewritten;
  std::string error;
  if (!Rewrite(blob, &rewritten, &error)) {
    return {{}, std::move(error)};
  }
  WrapForClient(&rewritten);
  (void)chunk_name;
  return {std::move(rewritten), {}};
}

}  // namespace aerox::luau
