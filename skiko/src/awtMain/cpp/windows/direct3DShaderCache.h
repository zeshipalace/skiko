#pragma once

#include <memory>
#include <string>

struct ID3D12Device;
class Direct3DShaderCache;

struct Direct3DShaderCacheOptions {
    bool log;
    bool memoryOnly;
    std::wstring bundle;
    std::wstring capture;
};

std::shared_ptr<Direct3DShaderCache> openDirect3DShaderCache(
    ID3D12Device* device, const Direct3DShaderCacheOptions& options);
