// shader_compiler.hpp — wrapper around D3DCompile for HLSL effects, with a
// simple on-disk cache keyed on (path, mtime, target).

#pragma once

#include <d3d11.h>
#include <string>
#include <vector>

namespace mhfx::runtime {

struct CompiledBlob
{
    std::vector<uint8_t> bytecode;
    std::string          error_log;
    bool ok() const { return !bytecode.empty(); }
};

CompiledBlob compile_from_source(const std::string& source,
                                 const std::string& entry_point,
                                 const std::string& target /* "vs_5_0" / "ps_5_0" */);

// Reads the file at `path` (UTF-8 path) and compiles it. Returns an empty
// blob with `error_log` populated if the file cannot be read.
CompiledBlob compile_from_file(const std::string& path,
                               const std::string& entry_point,
                               const std::string& target);

// Returns the last-write time of `path` as a 64-bit FILETIME tick count.
// Returns 0 if the file does not exist or cannot be queried. Used by the
// auto-reload watcher to detect on-disk edits without re-reading the file.
uint64_t file_mtime(const std::string& path);

} // namespace mhfx::runtime
