// Copyright Citra Emulator Project / Azahar Emulator Project
// Licensed under GPLv2 or any later version
// Refer to the license.txt file included.

#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <cafeglsl/CafeGLSLCompiler.h>
#include <gx2/mem.h>
#include "common/hash.h"
#include "common/logging/log.h"
#include "video_core/renderer_gx2/pixel/shader_cache.h"
#include "video_core/renderer_gx2/core/util.h"

namespace GX2::ShaderCache {

namespace {

constexpr char Magic[8] = {'C', 'T', 'R', 'G', 'X', '2', 'C', '1'};

std::string path;
bool loaded = false;
bool writable = false;
std::unordered_map<u64, std::vector<u8>> entries;

u32 HeaderTag() {
    // CafeGLSL version and struct layout: a cache from another build is not reused
    const std::string version = GetGLSLCompilerVersion();
    const u64 h = Common::ComputeHash64(version.data(), version.size());
    return static_cast<u32>(h) ^ (static_cast<u32>(sizeof(GX2VertexShader)) << 16) ^
           static_cast<u32>(sizeof(GX2PixelShader));
}

u64 Key(const std::string& vs, const std::string& ps) {
    std::string both = vs;
    both.push_back('\x01');
    both += ps;
    return Common::ComputeHash64(both.data(), both.size());
}

struct Writer {
    std::vector<u8> out;
    void Bytes(const void* p, std::size_t n) {
        const auto* b = static_cast<const u8*>(p);
        out.insert(out.end(), b, b + n);
    }
    template <typename T>
    void Put(const T& v) {
        Bytes(&v, sizeof(v));
    }
    void Str(const char* s) {
        const u16 n = s ? static_cast<u16>(std::strlen(s)) : 0;
        Put(n);
        Bytes(s, n);
    }
};

struct Reader {
    const u8* p;
    const u8* end;
    bool ok = true;
    void Bytes(void* dst, std::size_t n) {
        if (static_cast<std::size_t>(end - p) < n) {
            ok = false;
            return;
        }
        std::memcpy(dst, p, n);
        p += n;
    }
    template <typename T>
    T Get() {
        T v{};
        Bytes(&v, sizeof(v));
        return v;
    }
    char* Str() {
        const u16 n = Get<u16>();
        char* s = new char[n + 1];
        Bytes(s, n);
        s[ok ? n : 0] = '\0';
        return s;
    }
};

// Both shader kinds share the table layout; only the vertex shader has attributes
template <typename S>
void WriteShader(Writer& w, const S* s, bool attribs) {
    if constexpr (std::is_same_v<S, GX2VertexShader>) {
        // gx2_vs_cfsplit: the cache keeps the program as compiled (the rewrite runs at load)
        CfSplitOriginal original;
        if (GetCfSplitOriginal(s, original)) {
            S copy = *s;
            copy.program = original.program;
            copy.size = original.size;
            copy.regs.sq_pgm_resources_vs = original.sq_pgm_resources_vs;
            w.Put(copy);
            w.Bytes(original.program, original.size);
        } else {
            w.Put(*s);
            w.Bytes(s->program, s->size);
        }
    } else {
        w.Put(*s); // the pointers in it are rebuilt on load
        w.Bytes(s->program, s->size);
    }
    for (u32 i = 0; i < s->uniformBlockCount; i++) {
        w.Str(s->uniformBlocks[i].name);
        w.Put(s->uniformBlocks[i].offset);
        w.Put(s->uniformBlocks[i].size);
    }
    for (u32 i = 0; i < s->uniformVarCount; i++) {
        const auto& v = s->uniformVars[i];
        w.Str(v.name);
        w.Put(v.type);
        w.Put(v.count);
        w.Put(v.offset);
        w.Put(v.block);
    }
    w.Bytes(s->initialValues, s->initialValueCount * sizeof(GX2UniformInitialValue));
    w.Bytes(s->loopVars, s->loopVarCount * sizeof(GX2LoopVar));
    for (u32 i = 0; i < s->samplerVarCount; i++) {
        w.Str(s->samplerVars[i].name);
        w.Put(s->samplerVars[i].type);
        w.Put(s->samplerVars[i].location);
    }
    if constexpr (std::is_same_v<S, GX2VertexShader>) {
        for (u32 i = 0; attribs && i < s->attribVarCount; i++) {
            const auto& v = s->attribVars[i];
            w.Str(v.name);
            w.Put(v.type);
            w.Put(v.count);
            w.Put(v.location);
        }
    }
}

template <typename S>
S* ReadShader(Reader& r) {
    S* s = new S;
    r.Bytes(s, sizeof(S));
    s->program = nullptr;
    s->uniformBlocks = nullptr;
    s->uniformVars = nullptr;
    s->initialValues = nullptr;
    s->loopVars = nullptr;
    s->samplerVars = nullptr;
    if constexpr (std::is_same_v<S, GX2VertexShader>)
        s->attribVars = nullptr;
    std::memset(&s->gx2rBuffer, 0, sizeof(s->gx2rBuffer));
    if (!r.ok || s->size == 0 || s->size > (4u << 20)) {
        r.ok = false;
        return s;
    }
    s->program = AllocGPU(s->size, GX2_SHADER_PROGRAM_ALIGNMENT);
    r.Bytes(s->program, s->size);
    s->uniformBlocks = new GX2UniformBlock[s->uniformBlockCount];
    for (u32 i = 0; i < s->uniformBlockCount; i++) {
        s->uniformBlocks[i].name = r.Str();
        s->uniformBlocks[i].offset = r.Get<u32>();
        s->uniformBlocks[i].size = r.Get<u32>();
    }
    s->uniformVars = new GX2UniformVar[s->uniformVarCount];
    for (u32 i = 0; i < s->uniformVarCount; i++) {
        auto& v = s->uniformVars[i];
        v.name = r.Str();
        v.type = r.Get<GX2ShaderVarType>();
        v.count = r.Get<u32>();
        v.offset = r.Get<u32>();
        v.block = r.Get<s32>();
    }
    s->initialValues = new GX2UniformInitialValue[s->initialValueCount];
    r.Bytes(s->initialValues, s->initialValueCount * sizeof(GX2UniformInitialValue));
    s->loopVars = new GX2LoopVar[s->loopVarCount];
    r.Bytes(s->loopVars, s->loopVarCount * sizeof(GX2LoopVar));
    s->samplerVars = new GX2SamplerVar[s->samplerVarCount];
    for (u32 i = 0; i < s->samplerVarCount; i++) {
        s->samplerVars[i].name = r.Str();
        s->samplerVars[i].type = r.Get<GX2SamplerVarType>();
        s->samplerVars[i].location = r.Get<u32>();
    }
    if constexpr (std::is_same_v<S, GX2VertexShader>) {
        s->attribVars = new GX2AttribVar[s->attribVarCount];
        for (u32 i = 0; i < s->attribVarCount; i++) {
            auto& v = s->attribVars[i];
            v.name = r.Str();
            v.type = r.Get<GX2ShaderVarType>();
            v.count = r.Get<u32>();
            v.location = r.Get<u32>();
        }
    }
    GX2Invalidate(GX2_INVALIDATE_MODE_CPU_SHADER, s->program, s->size);
    return s;
}

template <typename S>
void FreeShader(S* s) {
    if (!s)
        return;
    FreeGPU(s->program);
    for (u32 i = 0; s->uniformBlocks && i < s->uniformBlockCount; i++)
        delete[] s->uniformBlocks[i].name;
    for (u32 i = 0; s->uniformVars && i < s->uniformVarCount; i++)
        delete[] s->uniformVars[i].name;
    for (u32 i = 0; s->samplerVars && i < s->samplerVarCount; i++)
        delete[] s->samplerVars[i].name;
    delete[] s->uniformBlocks;
    delete[] s->uniformVars;
    delete[] s->initialValues;
    delete[] s->loopVars;
    delete[] s->samplerVars;
    if constexpr (std::is_same_v<S, GX2VertexShader>) {
        for (u32 i = 0; s->attribVars && i < s->attribVarCount; i++)
            delete[] s->attribVars[i].name;
        delete[] s->attribVars;
    }
    delete s;
}

void LoadFile() {
    loaded = true;
    if (path.empty())
        return;
    const u32 tag = HeaderTag();
    if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
        char magic[8];
        u32 file_tag = 0;
        bool good = std::fread(magic, 1, 8, f) == 8 && std::memcmp(magic, Magic, 8) == 0 &&
                    std::fread(&file_tag, 4, 1, f) == 1 && file_tag == tag;
        while (good) {
            u64 key;
            u32 len;
            if (std::fread(&key, 8, 1, f) != 1 || std::fread(&len, 4, 1, f) != 1 ||
                len > (8u << 20))
                break;
            std::vector<u8> blob(len);
            if (std::fread(blob.data(), 1, len, f) != len)
                break; // a torn last entry (power-off while writing) is dropped
            entries[key] = std::move(blob);
        }
        std::fclose(f);
        if (good) {
            writable = true;
            LOG_INFO(Render, "GX2 shader cache {}: {} entries", path, entries.size());
            return;
        }
    }
    // Missing or from another build: start over
    if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(Magic, 1, 8, f);
        std::fwrite(&tag, 4, 1, f);
        std::fclose(f);
        writable = true;
        LOG_INFO(Render, "GX2 shader cache {}: new", path);
    }
}

} // namespace

// Load runs on the emulation thread, Store also on the async compile thread
std::mutex cache_mutex;
static std::atomic<u32> generation{1};

u32 Generation() {
    return generation.load(std::memory_order_relaxed);
}

// The per-game path is set after the game loads, but the renderer compiles its own shaders
// before that: the first Load/Store then marked the cache loaded with no path (never read or
// written again; every boot recompiled). A new path starts the cache over from its file.
void SetPath(const std::string& p) {
    std::scoped_lock lock{cache_mutex};
    if (p == path && loaded)
        return;
    path = p;
    generation++;
    loaded = false;
    writable = false;
    entries.clear();
}

bool Load(const std::string& vertex_source, const std::string& pixel_source,
          GX2VertexShader** vertex, GX2PixelShader** pixel) {
    std::scoped_lock lock{cache_mutex};
    if (!loaded)
        LoadFile();
    const auto it = entries.find(Key(vertex_source, pixel_source));
    if (it == entries.end())
        return false;
    Reader r{it->second.data(), it->second.data() + it->second.size()};
    GX2VertexShader* vs = ReadShader<GX2VertexShader>(r);
    GX2PixelShader* ps = r.ok ? ReadShader<GX2PixelShader>(r) : nullptr;
    if (!r.ok || !ps) {
        FreeShader(vs);
        FreeShader(ps);
        entries.erase(it);
        return false;
    }
    *vertex = vs;
    *pixel = ps;
    return true;
}

void Store(const std::string& vertex_source, const std::string& pixel_source,
           const GX2VertexShader* vertex, const GX2PixelShader* pixel) {
    std::scoped_lock lock{cache_mutex};
    if (!loaded)
        LoadFile();
    if (!writable)
        return;
    const u64 key = Key(vertex_source, pixel_source);
    Writer w;
    WriteShader(w, vertex, true);
    WriteShader(w, pixel, false);
    if (std::FILE* f = std::fopen(path.c_str(), "ab")) {
        const u32 len = static_cast<u32>(w.out.size());
        std::fwrite(&key, 8, 1, f);
        std::fwrite(&len, 4, 1, f);
        std::fwrite(w.out.data(), 1, len, f);
        std::fclose(f);
    }
    entries[key] = std::move(w.out);
}

// One-stage entries (key: the source plus a tag no GLSL source has), for shared shaders
static constexpr const char* VertexOnly = "\x02vertex-only";
static constexpr const char* PixelOnly = "\x03pixel-only";

template <typename S>
static S* LoadStage(const std::string& source, const char* stage) {
    std::scoped_lock lock{cache_mutex};
    if (!loaded)
        LoadFile();
    const auto it = entries.find(Key(source, stage));
    if (it == entries.end())
        return nullptr;
    Reader r{it->second.data(), it->second.data() + it->second.size()};
    S* shader = ReadShader<S>(r);
    if (!r.ok) {
        FreeShader(shader);
        entries.erase(it);
        return nullptr;
    }
    return shader;
}

template <typename S>
static void StoreStage(const std::string& source, const char* stage, const S* shader) {
    std::scoped_lock lock{cache_mutex};
    if (!loaded)
        LoadFile();
    if (!writable)
        return;
    const u64 key = Key(source, stage);
    if (entries.contains(key))
        return;
    Writer w;
    WriteShader(w, shader, true);
    if (std::FILE* f = std::fopen(path.c_str(), "ab")) {
        const u32 len = static_cast<u32>(w.out.size());
        std::fwrite(&key, 8, 1, f);
        std::fwrite(&len, 4, 1, f);
        std::fwrite(w.out.data(), 1, len, f);
        std::fclose(f);
    }
    entries[key] = std::move(w.out);
}

GX2VertexShader* LoadVertex(const std::string& vertex_source) {
    return LoadStage<GX2VertexShader>(vertex_source, VertexOnly);
}

void StoreVertex(const std::string& vertex_source, const GX2VertexShader* vertex) {
    StoreStage(vertex_source, VertexOnly, vertex);
}

GX2PixelShader* LoadPixel(const std::string& pixel_source) {
    return LoadStage<GX2PixelShader>(pixel_source, PixelOnly);
}

void StorePixel(const std::string& pixel_source, const GX2PixelShader* pixel) {
    StoreStage(pixel_source, PixelOnly, pixel);
}

void Free(GX2VertexShader* vertex, GX2PixelShader* pixel) {
    FreeShader(vertex);
    FreeShader(pixel);
}

} // namespace GX2::ShaderCache
