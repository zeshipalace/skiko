#ifdef SK_DIRECT3D

#include "direct3DShaderCache.h"
#include <Windows.h>
#include <bcrypt.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <winver.h>
#include <wrl/client.h>
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <new>
#include <set>
#include <span>

using Microsoft::WRL::ComPtr;

namespace {
// Keep the compiler loaded for the lifetime of the blobs it creates.
struct Compiler {
    HMODULE module = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    decltype(&D3DCompile) compile = module
        ? std::bit_cast<decltype(&D3DCompile)>(GetProcAddress(module, "D3DCompile")) : nullptr;
    decltype(&D3DCreateBlob) createBlob = module
        ? std::bit_cast<decltype(&D3DCreateBlob)>(GetProcAddress(module, "D3DCreateBlob")) : nullptr;

    UINT64 version() const {
        WCHAR path[MAX_PATH];
        DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
        if (!length || length >= MAX_PATH) return 0;
        DWORD size = GetFileVersionInfoSizeW(path, nullptr);
        if (!size) return 0;
        std::unique_ptr<BYTE[]> data(new (std::nothrow) BYTE[size]);
        if (!data || !GetFileVersionInfoW(path, 0, size, data.get())) return 0;
        void* value = nullptr;
        UINT bytes = 0;
        if (!VerQueryValueW(data.get(), L"\\", &value, &bytes) || bytes < sizeof(VS_FIXEDFILEINFO)) return 0;
        const auto* info = static_cast<const VS_FIXEDFILEINFO*>(value);
        return (UINT64(info->dwFileVersionMS) << 32) | info->dwFileVersionLS;
    }
};

const Compiler& compiler() {
    static const Compiler instance;
    return instance;
}

using Digest = std::array<BYTE, 32>;

bool sha256(const void* data, UINT size, Digest& result) {
    return BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0,
                      static_cast<PUCHAR>(const_cast<void*>(data)), size,
                      result.data(), static_cast<ULONG>(result.size())) == 0;
}

// Ganesh emits self-contained HLSL, with one fixed entry point and no macros or includes.
// Keep debug, custom and future profiles on the original compiler path.
struct Key {
    Digest source;
    UINT stage;
    UINT flags;
    auto operator<=>(const Key&) const = default;
};

constexpr UINT maxBytecodeSize = 1024 * 1024;

// SKDXBC01 is a portable collection of self-contained SM 5.1 programs, not an image
// of the system cache. All integer fields are little-endian on Windows x64 and ARM64.
// Each record carries SHA-256(Key || length || DXBC), followed by those exact bytes.
constexpr BYTE bundleMagic[] = {'S', 'K', 'D', 'X', 'B', 'C', '0', '1'};
constexpr UINT maxBundleSize = 16 * 1024 * 1024;
constexpr UINT maxEntries = 4096;
constexpr UINT recordHeader = sizeof(Digest) + sizeof(Key) + sizeof(UINT);
static_assert(sizeof(Key) == 40 && sizeof(Digest) == 32);

bool validBytecode(const BYTE* bytes, UINT length) {
    if (length < 32 || length > maxBytecodeSize || memcmp(bytes, "DXBC", 4)) return false;
    UINT declaredSize;
    memcpy(&declaredSize, bytes + 24, sizeof(declaredSize));
    return declaredSize == length;
}

bool makeBlob(const BYTE* bytes, UINT length, ID3DBlob** code) {
    ComPtr<ID3DBlob> blob;
    if (FAILED(compiler().createBlob(length, &blob))) return false;
    memcpy(blob->GetBufferPointer(), bytes, length);
    *code = blob.Detach();
    return true;
}

class ShaderBundle {
    std::unique_ptr<BYTE[]> data;
    std::map<Key, std::span<const BYTE>> entries;

public:
    size_t load(const std::wstring& path) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return 0;
        LARGE_INTEGER size = {};
        DWORD count = 0;
        std::unique_ptr<BYTE[]> bytes;
        if (GetFileSizeEx(file, &size) && size.QuadPart > static_cast<LONGLONG>(sizeof(bundleMagic)) &&
            size.QuadPart <= maxBundleSize) {
            bytes.reset(new (std::nothrow) BYTE[size.LowPart]);
            if (bytes && !ReadFile(file, bytes.get(), size.LowPart, &count, nullptr)) bytes.reset();
        }
        CloseHandle(file);
        if (!bytes || count != size.LowPart || memcmp(bytes.get(), bundleMagic, sizeof(bundleMagic))) return 0;

        // Validate the whole file before publishing any entries. Never expose a partial capture.
        std::map<Key, std::span<const BYTE>> index;
        UINT offset = sizeof(bundleMagic);
        while (offset < count) {
            if (count - offset < recordHeader || index.size() >= maxEntries) return 0;
            const BYTE* record = bytes.get() + offset;
            Key key;
            UINT length;
            memcpy(&key, record + sizeof(Digest), sizeof(key));
            memcpy(&length, record + sizeof(Digest) + sizeof(key), sizeof(length));
            offset += recordHeader;
            if ((key.stage != 'v' && key.stage != 'p') || key.flags != D3DCOMPILE_PACK_MATRIX_ROW_MAJOR ||
                length > count - offset || !validBytecode(bytes.get() + offset, length)) return 0;
            Digest hash;
            if (!sha256(record + sizeof(Digest), sizeof(Key) + sizeof(UINT) + length, hash) ||
                memcmp(record, hash.data(), hash.size())) return 0;
            if (!index.try_emplace(key, bytes.get() + offset, length).second) return 0;
            offset += length;
        }
        data = std::move(bytes);
        entries = std::move(index);
        return entries.size();
    }

    bool find(const Key& key, ID3DBlob** code) const {
        auto it = entries.find(key);
        return it != entries.end() && makeBlob(it->second.data(), static_cast<UINT>(it->second.size()), code);
    }
};

// Explicit developer capture only. Never overwrite an existing file or write shader sources.
class ShaderCapture {
    HANDLE file = INVALID_HANDLE_VALUE;
    std::mutex mutex;
    std::set<Key> recorded;
    UINT size = 0;

    bool write(const BYTE* bytes, UINT length) {
        DWORD written = 0;
        if (WriteFile(file, bytes, length, &written, nullptr) && written == length) {
            size += length;
            return true;
        }
        CloseHandle(file);
        file = INVALID_HANDLE_VALUE;
        return false;
    }

public:
    ~ShaderCapture() {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }

    bool open(const std::wstring& path) {
        file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        return file != INVALID_HANDLE_VALUE && write(bundleMagic, sizeof(bundleMagic));
    }

    void append(const Key& key, ID3DBlob* code) {
        std::lock_guard<std::mutex> guard(mutex);
        if (file == INVALID_HANDLE_VALUE || recorded.size() >= maxEntries || recorded.contains(key)) return;
        const auto* bytes = static_cast<const BYTE*>(code->GetBufferPointer());
        const UINT length = static_cast<UINT>(code->GetBufferSize());
        if (recordHeader + length > maxBundleSize - size || !validBytecode(bytes, length)) return;
        std::unique_ptr<BYTE[]> record(new (std::nothrow) BYTE[recordHeader + length]);
        if (!record) return;
        BYTE* body = record.get() + sizeof(Digest);
        memcpy(body, &key, sizeof(key));
        memcpy(body + sizeof(key), &length, sizeof(length));
        memcpy(record.get() + recordHeader, bytes, length);
        Digest hash;
        if (!sha256(body, sizeof(Key) + sizeof(UINT) + length, hash)) return;
        memcpy(record.get(), hash.data(), hash.size());
        if (write(record.get(), recordHeader + length)) recorded.insert(key);
    }
};

// D3DCompile has no device parameter. All AWT windows can reuse device-independent DXBC.
// Each device owns a strong reference; the last window releases the session and its device.
std::mutex cacheMutex;
std::weak_ptr<Direct3DShaderCache> currentCache;

std::shared_ptr<Direct3DShaderCache> activeCache() {
    std::lock_guard<std::mutex> guard(cacheMutex);
    return currentCache.lock();
}
}

class Direct3DShaderCache {
public:
    ComPtr<ID3D12ShaderCacheSession> session;
    ShaderBundle bundle;
    std::unique_ptr<ShaderCapture> capture;
    bool log = false;

    bool find(const Key& key, ID3DBlob** code) const {
        if (!session) return false;
        UINT size = 0;
        if (FAILED(session->FindValue(&key, sizeof(key), nullptr, &size)) ||
            size <= sizeof(Digest) || size > maxBytecodeSize + sizeof(Digest)) {
            return false;
        }

        std::unique_ptr<BYTE[]> data(new (std::nothrow) BYTE[size]);
        UINT actual = size;
        if (!data || FAILED(session->FindValue(&key, sizeof(key), data.get(), &actual)) ||
            actual != size) {
            return false;
        }

        const BYTE* bytes = data.get() + sizeof(Digest);
        const UINT length = size - sizeof(Digest);
        Digest checksum;
        if (!validBytecode(bytes, length) || !sha256(bytes, length, checksum) ||
            memcmp(data.get(), checksum.data(), checksum.size()) != 0) {
            return false;
        }

        return makeBlob(bytes, length, code);
    }

    void store(const Key& key, ID3DBlob* code) const {
        if (!code || !code->GetBufferSize() || code->GetBufferSize() > maxBytecodeSize) return;
        if (capture) capture->append(key, code);
        if (!session) return;
        const UINT length = static_cast<UINT>(code->GetBufferSize());
        const UINT size = sizeof(Digest) + length;
        std::unique_ptr<BYTE[]> data(new (std::nothrow) BYTE[size]);
        Digest checksum;
        if (!data || !sha256(code->GetBufferPointer(), length, checksum)) return;
        memcpy(data.get(), checksum.data(), checksum.size());
        memcpy(data.get() + checksum.size(), code->GetBufferPointer(), length);
        // A full cache or another window winning the same insert never invalidates the compile.
        HRESULT hr = session->StoreValue(&key, sizeof(key), data.get(), size);
        if (log && FAILED(hr)) fprintf(stderr, "[Skiko DXBC] store failed: 0x%08lx\n", hr);
    }
};

static ComPtr<ID3D12ShaderCacheSession> openSession(ID3D12Device* device, bool memoryOnly, bool log) {
    ComPtr<ID3D12Device9> device9;
    if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device9)))) {
        if (log) fprintf(stderr, "[Skiko DXBC] ID3D12Device9 unavailable\n");
        return {};
    }
    D3D12_SHADER_CACHE_SESSION_DESC desc = {};
    // Skiko DXBC format v1. Use a fresh identifier for incompatible key or value formats.
    desc.Identifier = {0xc0eb0aa5, 0x1b26, 0x40d6, {0x87, 0x8d, 0xd5, 0xff, 0x38, 0xa6, 0x2b, 0xa2}};
    desc.Mode = memoryOnly ? D3D12_SHADER_CACHE_MODE_MEMORY : D3D12_SHADER_CACHE_MODE_DISK;
    desc.MaximumInMemoryCacheSizeBytes = 4 * 1024 * 1024;
    desc.MaximumInMemoryCacheEntries = 512;
    desc.MaximumValueFileSizeBytes = memoryOnly ? 0 : 32 * 1024 * 1024;
    desc.Version = memoryOnly ? 1 : compiler().version();
    if (!desc.Version) {
        if (log) fprintf(stderr, "[Skiko DXBC] compiler version unavailable\n");
        return {};
    }

    ComPtr<ID3D12ShaderCacheSession> session;
    HRESULT hr = device9->CreateShaderCacheSession(&desc, IID_PPV_ARGS(&session));
    if (log) fprintf(stderr, "[Skiko DXBC] open %s: 0x%08lx\n", memoryOnly ? "memory" : "disk", hr);
    if (FAILED(hr)) return {};
    return session;
}

std::shared_ptr<Direct3DShaderCache> openDirect3DShaderCache(
    ID3D12Device* device, const Direct3DShaderCacheOptions& options) {
    std::lock_guard<std::mutex> guard(cacheMutex);
    if (auto existing = currentCache.lock()) return existing;
    if (!compiler().compile || !compiler().createBlob) return {};

    auto cache = std::make_shared<Direct3DShaderCache>();
    cache->log = options.log;
    size_t entries = 0;
    if (!options.capture.empty()) {
        cache->capture = std::make_unique<ShaderCapture>();
        if (!cache->capture->open(options.capture)) {
            fprintf(stderr, "[Skiko DXBC] cannot create capture file\n");
            cache->capture.reset();
        }
    } else if (!options.bundle.empty()) {
        entries = cache->bundle.load(options.bundle);
        if (cache->log) fprintf(stderr, "[Skiko DXBC] bundle entries: %zu\n", entries);
    }
    cache->session = openSession(device, options.memoryOnly || !options.capture.empty(), options.log);
    if (!entries && !cache->session && !cache->capture) return {};
    currentCache = cache;
    return cache;
}

extern "C" HRESULT WINAPI D3DCompile(
    LPCVOID source, SIZE_T size, LPCSTR name, const D3D_SHADER_MACRO* defines,
    ID3DInclude* include, LPCSTR entry, LPCSTR target, UINT flags, UINT flags2,
    ID3DBlob** code, ID3DBlob** errors) {
    const auto compile = compiler().compile;
    if (!compile) return E_NOTIMPL;
    const auto runCompiler = [&] {
        return compile(source, size, name, defines, include, entry, target, flags, flags2, code, errors);
    };
    if (!source || !size || size > UINT_MAX || name || defines || include || !entry || !target ||
        !code || strcmp(entry, "main") || flags != D3DCOMPILE_PACK_MATRIX_ROW_MAJOR || flags2 ||
        (strcmp(target, "ps_5_1") && strcmp(target, "vs_5_1"))) {
        return runCompiler();
    }

    auto cache = activeCache();
    Key key = {};
    if (!cache || !sha256(source, static_cast<UINT>(size), key.source)) return runCompiler();
    key.stage = target[0];
    key.flags = flags;
    const bool bundled = cache->bundle.find(key, code);
    const bool hit = bundled || cache->find(key, code);
    if (cache->log) fprintf(stderr, "[Skiko DXBC] %s %s %zu\n",
                            bundled ? "bundle" : hit ? "hit" : "miss", target, size);
    if (hit) {
        if (errors) *errors = nullptr;
        return S_OK;
    }

    HRESULT hr = runCompiler();
    // Ganesh reads diagnostics only on failure. Warnings on success can contain local
    // paths and addresses, so only the bytecode is persisted, never the diagnostic blob.
    if (hr == S_OK) cache->store(key, *code);
    return hr;
}

#endif
