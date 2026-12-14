#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
namespace tvbox {
// One JNINativeMethod entry captured from the guest's RegisterNatives table.
struct Arm64RegisteredEntry {
  std::string name, signature;
};
struct Arm64LoaderIO {
  std::string package_name, cache_dir;
  size_t stream_chunk_limit = 8192;
};
struct Arm64LoaderResult {
  std::vector<uint8_t> archive;
  std::string guest_path, requested_class;
  size_t registered_methods = 0, bytes_read = 0, reads = 0;
  bool stream_closed = false, reached_dex_lookup = false;
  // Every entry the guest registered through RegisterNatives, in registration
  // order. Names/signatures are the guest's own strings.
  std::vector<Arm64RegisteredEntry> registered;
};
// Executes through the first DexClassLoader class lookup in a private memory
// VFS. A guest null return yields no handoff; unsupported guest operations
// throw.
Arm64LoaderResult runArm64LoaderIO(std::vector<uint8_t> elf,
                                   const std::vector<uint8_t> &input,
                                   const Arm64LoaderIO &options);
} // namespace tvbox
