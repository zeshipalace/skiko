// Standalone Windows regression test. Include the implementation in this test executable
// so an isolated memory session can exercise private paths without new DLL exports.
#include "../../../awtMain/cpp/windows/direct3DShaderCache.cc"
#include <cstdlib>
#include <filesystem>
#include <thread>

namespace {
void check(bool ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s\n", what);
        std::exit(1);
    }
}

constexpr UINT flags = D3DCOMPILE_PACK_MATRIX_ROW_MAJOR;
constexpr char pixel[] = "float4 main() : SV_Target { return 1; }";
constexpr char vertex[] = "float4 main(float4 p : POSITION) : SV_Position { return p; }";

Key makeKey(const char* source, char stage = 'p', UINT options = flags) {
    Key key = {};
    check(sha256(source, static_cast<UINT>(strlen(source)), key.source), "hash");
    key.stage = stage;
    key.flags = options;
    return key;
}

ComPtr<ID3DBlob> compile(const char* source, const char* target = "ps_5_1", UINT options = flags) {
    ComPtr<ID3DBlob> blob;
    check(SUCCEEDED(D3DCompile(source, strlen(source), nullptr, nullptr, nullptr, "main",
                              target, options, 0, &blob, nullptr)) && blob, "compile");
    return blob;
}

bool equal(ID3DBlob* a, ID3DBlob* b) {
    return a->GetBufferSize() == b->GetBufferSize() &&
           memcmp(a->GetBufferPointer(), b->GetBufferPointer(), a->GetBufferSize()) == 0;
}

void testBundle(ID3DBlob* reference) {
    const auto path = std::filesystem::temp_directory_path() /
                      (L"skiko-test-" + std::to_wstring(GetCurrentProcessId()) + L".skdxbc");
    // A bundle also works without a system session (e.g. no ID3D12Device9).
    auto cache = std::make_shared<Direct3DShaderCache>();
    currentCache = cache;
    cache->capture = std::make_unique<ShaderCapture>();
    check(cache->capture->open(path), "create new capture");
    compile(pixel);
    compile(pixel);
    compile(vertex, "vs_5_1");
    compile(pixel, "ps_5_1", 0);
    cache->capture.reset();
    check(!ShaderCapture().open(path), "capture must not overwrite an existing bundle");
    check(cache->bundle.load(path) == 2, "deduplicated capture");
    ComPtr<ID3DBlob> blob;
    check(cache->bundle.find(makeKey(pixel), &blob) && equal(reference, blob.Get()), "prebuilt pixel shader");
    check(cache->bundle.find(makeKey(vertex, 'v'), &blob), "prebuilt vertex shader");
    check(!cache->bundle.find(makeKey(pixel, 'v'), &blob), "stage mismatch");
    check(!cache->bundle.find(makeKey(pixel, 'p', 0), &blob), "flags mismatch");
    check(!cache->bundle.find(makeKey("other source"), &blob), "source mismatch");
    check(equal(reference, compile(pixel).Get()), "bundle-only deployment");

    HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    check(file != INVALID_HANDLE_VALUE, "open test bundle");
    // Reassign one digest byte of the source key without updating the record hash.
    check(SetFilePointer(file, sizeof(bundleMagic) + sizeof(Digest), nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER,
          "locate source key");
    BYTE changed = makeKey(pixel).source[0] ^ 1;
    DWORD written = 0;
    check(WriteFile(file, &changed, 1, &written, nullptr) && written == 1, "modify test bundle");
    CloseHandle(file);
    ShaderBundle invalid;
    check(invalid.load(path) == 0, "reject altered key");
    file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    changed ^= 1;
    check(file != INVALID_HANDLE_VALUE &&
          SetFilePointer(file, sizeof(bundleMagic) + sizeof(Digest), nullptr, FILE_BEGIN) != INVALID_SET_FILE_POINTER &&
          WriteFile(file, &changed, 1, &written, nullptr) && written == 1 &&
          SetFilePointer(file, -1, nullptr, FILE_END) != INVALID_SET_FILE_POINTER &&
          SetEndOfFile(file), "truncate test bundle");
    CloseHandle(file);
    check(invalid.load(path) == 0, "reject truncation");
    check(DeleteFileW(path.c_str()), "remove test bundle");
    check(invalid.load(path) == 0, "missing bundle");
}
}

int main() {
    const auto uncached = compile(pixel);
    testBundle(uncached.Get());
    ComPtr<ID3D12Device9> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)))) {
        puts("SKIP: no ID3D12Device9. Uncached compilation passed.");
        return 0;
    }
    D3D12_SHADER_CACHE_SESSION_DESC desc = {};
    desc.Identifier = {0xf3ad0154, 0xb27c, 0x4fc2, {0xab, 0x10, 0xc6, 0x97, 0xd8, 0x54, 0x0c, 0xfe}};
    desc.Mode = D3D12_SHADER_CACHE_MODE_MEMORY;
    desc.MaximumInMemoryCacheSizeBytes = 1024 * 1024;
    desc.MaximumInMemoryCacheEntries = 32;
    auto cache = std::make_shared<Direct3DShaderCache>();
    check(SUCCEEDED(device->CreateShaderCacheSession(&desc, IID_PPV_ARGS(&cache->session))), "session");
    currentCache = cache;

    ComPtr<ID3DBlob> read;
    compile(pixel, "ps_5_1", 0);
    check(!cache->find(makeKey(pixel, 'p', 0), &read), "different flags must bypass the cache");
    check(equal(uncached.Get(), compile(pixel).Get()), "cold result");
    check(cache->find(makeKey(pixel), &read) && equal(uncached.Get(), read.Get()), "cached DXBC");
    check(!cache->find(makeKey(pixel, 'v'), &read), "different stage");
    compile(vertex, "vs_5_1");
    check(cache->find(makeKey(vertex, 'v'), &read), "vertex shader");
    std::thread readers[4];
    for (auto& reader : readers) {
        reader = std::thread([&] { check(equal(uncached.Get(), compile(pixel).Get()), "concurrent hit"); });
    }
    for (auto& reader : readers) reader.join();

    constexpr char invalid[] = "invalid shader";
    ComPtr<ID3DBlob> errors;
    check(FAILED(D3DCompile(invalid, strlen(invalid), nullptr, nullptr, nullptr, "main",
                            "ps_5_1", flags, 0, &read, &errors)) && errors, "compiler diagnostics");
    check(!cache->find(makeKey(invalid), &read), "compile failures must not be cached");

    constexpr char other[] = "float4 main() : SV_Target { return 0; }";
    auto key = makeKey(other);
    BYTE corrupt[sizeof(Digest) + 4] = {};
    memcpy(corrupt + sizeof(Digest), "DXBC", 4);
    check(SUCCEEDED(cache->session->StoreValue(&key, sizeof(key), corrupt, sizeof(corrupt))), "inject corruption");
    check(!cache->find(key, &read), "bad checksum");
    const auto recovered = compile(other);
    cache.reset();
    check(!activeCache() && equal(recovered.Get(), compile(other).Get()), "fallback and session lifetime");
    puts("PASS: Direct3D shader bytecode cache");
}
