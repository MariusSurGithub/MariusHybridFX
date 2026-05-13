// shader_compiler.cpp — D3DCompile wrapper.
//
// Phase 3a uses this to compile our tiny "PSWriteOne" pixel shader at first
// Present (when the device is available). Future phases will use it for
// SSAO/Bloom HLSL files loaded from disk.
//
// We currently DON'T cache the bytecode — each compile takes ~5 ms for the
// trivial shaders we have, called once at boot, so a cache layer is overkill.
// When we add user-editable HLSL effect files, mtime-keyed cache goes here.

#include "shader_compiler.hpp"
#include "../core/logger.hpp"

#include <windows.h>
#include <d3dcompiler.h>

#include <cstdio>
#include <fstream>
#include <sstream>

namespace mhfx::runtime {

CompiledBlob compile_from_source(const std::string& source,
                                 const std::string& entry_point,
                                 const std::string& target)
{
    CompiledBlob result;

    ID3DBlob* code   = nullptr;
    ID3DBlob* errors = nullptr;

    // Optimisation level 3 + strip reflect = smaller bytecode and avoids the
    // ~50% perf cliff of debug compiles. /Qstrip_reflect mirrors fxc's flag.
    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3
               | D3DCOMPILE_ENABLE_STRICTNESS;

    HRESULT hr = D3DCompile(
        source.data(), source.size(),
        /*sourceName*/  "mhfx_inline",
        /*defines*/     nullptr,
        /*include*/     D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry_point.c_str(),
        target.c_str(),
        flags, 0,
        &code, &errors);

    if (errors) {
        result.error_log.assign(static_cast<const char*>(errors->GetBufferPointer()),
                                errors->GetBufferSize());
        errors->Release();
    }

    if (FAILED(hr) || !code) {
        if (result.error_log.empty()) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "D3DCompile hr=0x%08lX", hr);
            result.error_log = buf;
        }
        if (code) code->Release();
        return result;
    }

    const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
    result.bytecode.assign(p, p + code->GetBufferSize());
    code->Release();
    return result;
}

CompiledBlob compile_from_file(const std::string& path,
                               const std::string& entry_point,
                               const std::string& target)
{
    CompiledBlob result;

    // Use std::ifstream — _SH_DENYNO equivalent (no exclusive lock) so the
    // user can keep the file open in their editor while we read it.
    std::ifstream file(path, std::ios::binary);
    if (!file.is_open()) {
        char buf[256];
        std::snprintf(buf, sizeof(buf), "shader file not found: %s",
                      path.c_str());
        result.error_log = buf;
        return result;
    }
    std::stringstream ss;
    ss << file.rdbuf();
    std::string source = ss.str();
    if (source.empty()) {
        result.error_log = "shader file is empty: " + path;
        return result;
    }

    ID3DBlob* code   = nullptr;
    ID3DBlob* errors = nullptr;

    UINT flags = D3DCOMPILE_OPTIMIZATION_LEVEL3
               | D3DCOMPILE_ENABLE_STRICTNESS;

    HRESULT hr = D3DCompile(
        source.data(), source.size(),
        path.c_str(),
        nullptr,
        D3D_COMPILE_STANDARD_FILE_INCLUDE,
        entry_point.c_str(),
        target.c_str(),
        flags, 0,
        &code, &errors);

    if (errors) {
        result.error_log.assign(static_cast<const char*>(errors->GetBufferPointer()),
                                errors->GetBufferSize());
        errors->Release();
    }
    if (FAILED(hr) || !code) {
        if (result.error_log.empty()) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "D3DCompile hr=0x%08lX", hr);
            result.error_log = buf;
        }
        if (code) code->Release();
        return result;
    }

    const auto* p = static_cast<const uint8_t*>(code->GetBufferPointer());
    result.bytecode.assign(p, p + code->GetBufferSize());
    code->Release();
    return result;
}

uint64_t file_mtime(const std::string& path)
{
    WIN32_FILE_ATTRIBUTE_DATA d = {};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &d)) {
        return 0;
    }
    ULARGE_INTEGER u;
    u.LowPart  = d.ftLastWriteTime.dwLowDateTime;
    u.HighPart = d.ftLastWriteTime.dwHighDateTime;
    return u.QuadPart;
}

} // namespace mhfx::runtime
