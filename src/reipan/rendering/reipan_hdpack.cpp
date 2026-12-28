#include "reipan_hdpack.h"

#include "../gs/reipan_gs_c.h"
#include "../io/reipan_paths.h"

#define BCDEC_STATIC
#define BCDEC_IMPLEMENTATION
#include "bcdec.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace ReiPanHdPack
{
namespace
{
/* g_texture_cache never evicts, so cap the compressed data we hand to it.
 * BC7 is a quarter the size of RGBA8, so the default 12 GiB covers the whole
 * 4371-file pack with room to spare.  Lower it at launch with
 * REIPAN_HDPACK_CAP_MB if the driver starts paging. */
size_t ResidentCap()
{
    size_t mb = 12288;
    const char *env = std::getenv("REIPAN_HDPACK_CAP_MB");
    if (env != nullptr && *env != '\0')
    {
        const unsigned long v = std::strtoul(env, nullptr, 10);
        if (v >= 256 && v <= 16384) mb = (size_t)v;
    }
    return mb * 1024ull * 1024ull;
}

/* One indexed DDS file.  All lookup keys are numeric: PCSX2 prints hex hashes
 * without leading zeroes, so parsing both filename and GS hash to uint64_t
 * removes the padded/unpadded string variants and every per-probe allocation. */
struct Candidate
{
    uint64_t tex = 0;
    uint64_t clut = 0;
    uint32_t bits = 0;
    uint32_t id = 0;
    bool has_clut = false;
    std::string path;
};

std::vector<Candidate> g_candidates;
std::unordered_map<uint64_t, std::vector<uint32_t>> g_by_tex;
std::unordered_set<uint64_t> g_tex_hashes;
std::unordered_set<std::string> g_unique_hits;
bool g_ready = false;
bool g_load_enabled = true;
/* Off by default: when a tex hash has several CLUT candidates we cannot tell
 * which palette the dump used, so picking one is both a budget sink and the
 * only remaining source of a wrong texture.  Set REIPAN_HDPACK_LOOSE=1 to
 * restore the old behaviour. */
bool g_loose = false;
/* 0 = raw GS alpha (bug reproduction), 1 = match the ROM's own decode
 * (default), 2 = force every replacement opaque, 3 = normalise only. */
int g_alpha_mode = 1;
/* Set REIPAN_HDPACK_RGBA8=1 for the original CPU-decoded RGBA8 pipeline. */
bool g_rgba8_fallback = false;
/* HD DDS files are standalone images (unlike the packed GS sheets), so they
 * can carry a real mip chain.  Set REIPAN_HDPACK_MIP=0 for single-level BC7. */
bool g_mipmaps = true;
/* One GPU texture per DDS, shared by every GS hash that maps to it.  Keyed by
 * the candidate's numeric id so a repeated hit needs no path lookup. */
std::unordered_map<uint32_t, std::pair<int, int>> g_uploaded;
unsigned long long g_dedup_hits = 0;
unsigned long long g_alpha_pixels = 0;
unsigned long long g_source_opaque_textures = 0;
size_t g_resident_bytes = 0;
unsigned long long g_probes = 0;
unsigned long long g_tex_hits = 0;
unsigned long long g_full_hits = 0;
unsigned long long g_flat_tex_hits = 0;
unsigned long long g_exact_hits = 0;
unsigned long long g_unique_fallbacks = 0;
unsigned long long g_loose_fallbacks = 0;
unsigned long long g_loads = 0;
unsigned long long g_load_failures = 0;
int g_logged_replaced = 0;
int g_logged_diag = 0;
unsigned long long g_skipped_cap = 0;

std::string PathStr(const std::filesystem::path &p)
{
    const auto u8 = p.u8string();
    return std::string(reinterpret_cast<const char *>(u8.data()), u8.size());
}

std::string Hex64(uint64_t v)
{
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%016llx", (unsigned long long)v);
    return std::string(buf);
}

std::string Hex32(uint32_t v)
{
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%08x", (unsigned)v);
    return std::string(buf);
}

uint64_t ParseHex(const std::string &s)
{
    if (s.empty()) return 0;
    char *end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 16);
    return end != nullptr && *end == '\0' ? (uint64_t)v : 0ull;
}

std::vector<std::string> Split(const std::string &s, char sep)
{
    std::vector<std::string> out;
    size_t start = 0;
    for (;;)
    {
        const size_t dash = s.find(sep, start);
        if (dash == std::string::npos)
        {
            out.push_back(s.substr(start));
            break;
        }
        out.push_back(s.substr(start, dash - start));
        start = dash + 1;
    }
    return out;
}

void Report()
{
    SDL_Log("ReiPan: hdpack: %llu cold | block %llu tex hits, %llu full "
            "(exact %llu, unique %llu, loose %llu, %llu uniq keys) | "
            "flat %llu tex hits | loaded %llu, reused %llu, failed %llu, "
            "skipped-cap %llu, alpha-fixed %llu px, opaque-src %llu tex, "
            "%.0f/%.0f MiB%s",
            g_probes, g_tex_hits, g_full_hits,
            g_exact_hits, g_unique_fallbacks, g_loose_fallbacks,
            (unsigned long long)g_unique_hits.size(),
            g_flat_tex_hits, g_loads, g_dedup_hits, g_load_failures,
            g_skipped_cap, g_alpha_pixels, g_source_opaque_textures,
            (double)g_resident_bytes / (1024.0 * 1024.0),
            (double)ResidentCap() / (1024.0 * 1024.0),
            g_rgba8_fallback ? " (RGBA8)" :
                (g_mipmaps ? " (BC7+mip)" : " (BC7)"));
}

/* Read the DDS header and its BC7 blocks without decoding them.  The GPU
 * samples BC7 natively, so no RGBA8 buffer, alpha scan or padded copy is
 * needed on the CPU. */
bool ReadBc7(const std::string &path, std::vector<unsigned char> &bc7,
             int &out_w, int &out_h)
{
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary);
    if (!f) return false;

    unsigned char head[148];
    f.read(reinterpret_cast<char *>(head), sizeof(head));
    if (f.gcount() != (std::streamsize)sizeof(head)) return false;
    if (std::memcmp(head, "DDS ", 4) != 0) return false;
    if (std::memcmp(head + 84, "DX10", 4) != 0) return false;

    uint32_t height = 0, width = 0, linear = 0, dxgi = 0;
    std::memcpy(&height, head + 12, 4);
    std::memcpy(&width, head + 16, 4);
    std::memcpy(&linear, head + 20, 4);
    std::memcpy(&dxgi, head + 128, 4);
    if (dxgi != 98) return false; /* DXGI_FORMAT_BC7_UNORM */
    if (width == 0 || height == 0 || width > 8192 || height > 8192) return false;

    const int bx = (int)((width + 3u) / 4u);
    const int by = (int)((height + 3u) / 4u);
    const size_t compressed = (size_t)bx * (size_t)by * 16u;
    if (compressed != (size_t)linear || compressed > 64ull * 1024ull * 1024ull)
    {
        return false;
    }

    bc7.resize(compressed);
    f.read(reinterpret_cast<char *>(bc7.data()), (std::streamsize)compressed);
    if ((size_t)f.gcount() != compressed) return false;
    out_w = (int)width;
    out_h = (int)height;
    return true;
}

/* Only the base level is needed: the host renderer creates num_levels=1
 * textures and lets the sampler handle minification. */
bool DecodeDds(const std::string &path, std::vector<unsigned char> &rgba,
               int &out_w, int &out_h)
{
    std::ifstream f(std::filesystem::u8path(path), std::ios::binary);
    if (!f) return false;

    unsigned char head[148];
    f.read(reinterpret_cast<char *>(head), sizeof(head));
    if (f.gcount() != (std::streamsize)sizeof(head)) return false;
    if (std::memcmp(head, "DDS ", 4) != 0) return false;
    if (std::memcmp(head + 84, "DX10", 4) != 0) return false;

    uint32_t height = 0, width = 0, linear = 0, dxgi = 0;
    std::memcpy(&height, head + 12, 4);
    std::memcpy(&width, head + 16, 4);
    std::memcpy(&linear, head + 20, 4);
    std::memcpy(&dxgi, head + 128, 4);
    if (dxgi != 98) return false; /* DXGI_FORMAT_BC7_UNORM */
    if (width == 0 || height == 0 || width > 8192 || height > 8192) return false;

    const int bx = (int)((width + 3u) / 4u);
    const int by = (int)((height + 3u) / 4u);
    const size_t compressed = (size_t)bx * (size_t)by * 16u;
    if (compressed != (size_t)linear || compressed > 64ull * 1024ull * 1024ull)
    {
        return false;
    }

    std::vector<unsigned char> src(compressed);
    f.read(reinterpret_cast<char *>(src.data()), (std::streamsize)compressed);
    if ((size_t)f.gcount() != compressed) return false;

    const int pw = bx * 4;
    const int ph = by * 4;
    std::vector<unsigned char> padded((size_t)pw * (size_t)ph * 4u);
    for (int y = 0; y < by; y++)
    {
        for (int x = 0; x < bx; x++)
        {
            unsigned char *dst = padded.data() +
                ((size_t)y * 4u * (size_t)pw + (size_t)x * 4u) * 4u;
            bcdec_bc7(src.data() + ((size_t)y * (size_t)bx + (size_t)x) * 16u,
                      dst, pw * 4);
        }
    }

    rgba.assign((size_t)width * (size_t)height * 4u, 0);
    for (uint32_t y = 0; y < height; y++)
    {
        std::memcpy(rgba.data() + (size_t)y * (size_t)width * 4u,
                    padded.data() + (size_t)y * (size_t)pw * 4u,
                    (size_t)width * 4u);
    }
    out_w = (int)width;
    out_h = (int)height;
    return true;
}

struct PackKey
{
    bool valid = false;
    uint64_t tex = 0;
    uint64_t flat = 0;
    uint64_t clut[REIPAN_PACK_CLUT_VARIANTS] = {0};
    uint32_t bits = 0;
};

PackKey GetKey(sceGsTex0 *tex0)
{
    PackKey k;
    k.valid = ReiPan_GsGetTexturePackKey(tex0, &k.tex, &k.flat,
                                         k.clut, &k.bits) != 0;
    return k;
}

/* variant encoding: >= 0 = exact CLUT variant (+100 when the flat hash was
 * used); -2/-102 = unique-bits fallback; -4/-104 = sole candidate;
 * -3/-103 = first-of-several (loose). */
const Candidate *FindCandidate(const PackKey &k, int *variant)
{
    if (variant != nullptr) *variant = -99;
    const uint64_t texvalues[2] = {k.tex, k.flat};

    /* Pass 1: exact numeric match on tex, CLUT and bits. */
    for (int hi = 0; hi < 2; hi++)
    {
        if (texvalues[hi] == 0) continue;
        auto it = g_by_tex.find(texvalues[hi]);
        if (it == g_by_tex.end()) continue;
        for (uint32_t id : it->second)
        {
            const Candidate &c = g_candidates[id];
            if (c.bits != k.bits) continue;
            for (int i = 0; i < REIPAN_PACK_CLUT_VARIANTS; i++)
            {
                if (k.clut[i] == 0)
                {
                    if (!c.has_clut)
                    {
                        if (variant != nullptr) *variant = i + 100 * hi;
                        return &c;
                    }
                    continue;
                }
                if (c.has_clut && c.clut == k.clut[i])
                {
                    if (variant != nullptr) *variant = i + 100 * hi;
                    return &c;
                }
            }
        }
    }

    /* Pass 2: the texture hash is authoritative.  If the pack contains only
     * one file with this tex hash + bits, the palette segment carries no
     * information -- that file is the replacement regardless of CLUT hash. */
    for (int hi = 0; hi < 2; hi++)
    {
        if (texvalues[hi] == 0) continue;
        auto it = g_by_tex.find(texvalues[hi]);
        if (it == g_by_tex.end()) continue;
        const Candidate *match = nullptr;
        const Candidate *bits_match = nullptr;
        int count = 0;
        int bits_count = 0;
        for (uint32_t id : it->second)
        {
            const Candidate &c = g_candidates[id];
            ++count;
            if (match == nullptr) match = &c;
            if (c.bits == k.bits)
            {
                ++bits_count;
                if (bits_match == nullptr) bits_match = &c;
            }
        }
        if (bits_count == 1)
        {
            if (variant != nullptr) *variant = -2 - 100 * hi;
            return bits_match;
        }
        if (count == 1)
        {
            if (variant != nullptr) *variant = -4 - 100 * hi;
            return match;
        }
        if (g_loose)
        {
            if (variant != nullptr) *variant = -3 - 100 * hi;
            return (bits_match != nullptr ? bits_match : match);
        }
    }
    return nullptr;
}

void Diagnose(const PackKey &k, uint64_t tex)
{
    if (g_logged_diag >= 8) return;
    ++g_logged_diag;
    std::string want;
    auto it = g_by_tex.find(tex);
    if (it == g_by_tex.end()) it = g_by_tex.find(k.flat);
    std::string want_bits = "-";
    if (it != g_by_tex.end())
    {
        int n = 0;
        for (uint32_t id : it->second)
        {
            if (n >= 4) break;
            const Candidate &c = g_candidates[id];
            want += (n == 0 ? "" : ",") +
                (c.has_clut ? Hex64(c.clut) : std::string());
            if (n == 0) want_bits = Hex32(c.bits);
            ++n;
        }
    }
    SDL_Log("ReiPan: hdpack: diag tex=%s flat=%s bits=%08x "
            "wantbits=%s clut4=%s clut7=%s clut8=%s want=[%s]",
            Hex64(tex).c_str(), Hex64(k.flat).c_str(), k.bits,
            want_bits.c_str(),
            Hex64(k.clut[4]).c_str(), Hex64(k.clut[7]).c_str(),
            Hex64(k.clut[8]).c_str(), want.c_str());
}

}

void Init()
{
    if (g_ready) return;
    g_ready = true;

    const char *off = std::getenv("REIPAN_HDPACK");
    if (off != nullptr && off[0] == '0') g_load_enabled = false;
    const char *loose = std::getenv("REIPAN_HDPACK_LOOSE");
    if (loose != nullptr && *loose != '\0') g_loose = (loose[0] != '0');
    const char *alpha = std::getenv("REIPAN_HDPACK_ALPHA");
    if (alpha != nullptr && *alpha != '\0')
    {
        const int v = std::atoi(alpha);
        if (v >= 0 && v <= 3) g_alpha_mode = v;
    }
    const char *rgba8 = std::getenv("REIPAN_HDPACK_RGBA8");
    if (rgba8 != nullptr && rgba8[0] == '1') g_rgba8_fallback = true;
    const char *mip = std::getenv("REIPAN_HDPACK_MIP");
    if (mip != nullptr && mip[0] == '0') g_mipmaps = false;

    std::filesystem::path dir;
    const char *override_dir = std::getenv("REIPAN_HDPACK_DIR");
    if (override_dir != nullptr && *override_dir != '\0')
    {
        dir = std::filesystem::u8path(override_dir);
    }
    else
    {
        /* ReiPan_PathResolveAsset() opens with SDL_IOFromFile(), so it only
         * ever succeeds for files.  Locate the assets root through a shipped
         * resource, then walk up from it. */
        char base[4096];
        if (!ReiPan_PathResolveAsset("resources/gamecontrollerdb.txt",
                                     base, sizeof(base)))
        {
            SDL_Log("ReiPan: hdpack: cannot locate the assets root");
            return;
        }
        const std::filesystem::path assets =
            std::filesystem::u8path(base).parent_path().parent_path();
        const char *serial = std::getenv("REIPAN_HDPACK_SERIAL");
        dir = assets / "resources" / "textures"
            / ((serial != nullptr && *serial != '\0') ? serial : "SLPS-25544")
            / "replacements";
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
    {
        SDL_Log("ReiPan: hdpack: no replacements folder at %s",
                PathStr(dir).c_str());
        return;
    }

    for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
    {
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".dds")
        {
            continue;
        }
        const std::string stem = PathStr(entry.path().stem());
        const std::vector<std::string> parts = Split(stem, '-');
        if (parts.size() < 2) continue;
        const uint64_t tex = ParseHex(parts[0]);
        if (tex == 0) continue;

        Candidate c;
        c.tex = tex;
        c.has_clut = parts.size() >= 3 && !parts[1].empty();
        c.clut = c.has_clut ? ParseHex(parts[1]) : 0ull;
        c.bits = (uint32_t)ParseHex(parts.back());
        c.id = (uint32_t)g_candidates.size();
        c.path = PathStr(entry.path());

        g_by_tex[tex].push_back(c.id);
        g_tex_hashes.insert(tex);
        g_candidates.push_back(std::move(c));
    }

    SDL_Log("ReiPan: hdpack: indexed %zu dds files from %s "
            "(loading %s, loose %s, alpha %s, cap %llu MiB, %s)",
            g_candidates.size(), PathStr(dir).c_str(),
            g_load_enabled ? "on" : "off", g_loose ? "on" : "off",
            g_alpha_mode == 0 ? "raw" :
                (g_alpha_mode == 1 ? "match-source" :
                    (g_alpha_mode == 2 ? "force-opaque" : "normalize")),
            (unsigned long long)(ResidentCap() / (1024ull * 1024ull)),
            g_rgba8_fallback ? "RGBA8 fallback" :
                (g_mipmaps ? "BC7 direct + HD mipmaps" : "BC7 direct"));
}

void Probe(sceGsTex0 *tex0)
{
    if (!g_ready) Init();
    if (g_candidates.empty() || tex0 == nullptr) return;

    const PackKey k = GetKey(tex0);
    if (!k.valid) return;

    ++g_probes;
    const bool tex_hit = k.tex != 0 && g_tex_hashes.count(k.tex) != 0;
    if (tex_hit) ++g_tex_hits;

    const bool flat_hit = k.flat != 0 && g_tex_hashes.count(k.flat) != 0;
    if (flat_hit) ++g_flat_tex_hits;

    int variant = -99;
    const Candidate *c = FindCandidate(k, &variant);
    if (c != nullptr)
    {
        ++g_full_hits;
        g_unique_hits.insert(
            PathStr(std::filesystem::u8path(c->path).filename()));
        if (variant >= 0) ++g_exact_hits;
        else if (variant == -2 || variant == -102 ||
                 variant == -4 || variant == -104) ++g_unique_fallbacks;
        else ++g_loose_fallbacks;
        if (variant < 0) Diagnose(k, k.tex);
    }
    else if (tex_hit || flat_hit)
    {
        Diagnose(k, k.tex);
    }
    if (g_probes % 128 == 0) Report();
}

/* Common front half of Load() and LoadBc7(): resolve the candidate, check
 * dedup and budget, and report failures in one place. */
const Candidate *ResolveLoad(sceGsTex0 *tex0, int *variant, bool *reused)
{
    *reused = false;
    if (!g_ready) Init();
    if (!g_load_enabled || g_candidates.empty() || tex0 == nullptr)
        return nullptr;

    const PackKey k = GetKey(tex0);
    if (!k.valid) return nullptr;

    const Candidate *c = FindCandidate(k, variant);
    if (c == nullptr) return nullptr;

    /* Several GS content hashes / CLUT variants can resolve to the same DDS.
     * Each one gets its own TextureEntry (its own UV size), but the pixels are
     * identical -- so allocate the GPU texture once and share the handle. */
    if (g_uploaded.find(c->id) != g_uploaded.end())
    {
        *reused = true;
        return c;
    }

    const size_t cap = ResidentCap();
    /* Once the budget is mostly spent, reserve the remainder for exact key
     * matches -- loose fallbacks pick one of several palettes and are the
     * only ones that can look off-colour. */
    const bool loose = (*variant == -3 || *variant == -103);
    if (g_resident_bytes >= cap || (loose && g_resident_bytes > cap * 3u / 4u))
    {
        ++g_skipped_cap;
        if (g_logged_replaced < 4)
        {
            ++g_logged_replaced;
            SDL_Log("ReiPan: hdpack: resident cap reached, skipping %s",
                    c->path.c_str());
        }
        return nullptr;
    }
    return c;
}

void LogFailure(const std::string &path, const char *what)
{
    ++g_load_failures;
    if (g_logged_replaced < 20)
    {
        ++g_logged_replaced;
        SDL_Log("ReiPan: hdpack: %s failed for %s", what, path.c_str());
    }
}

/* Resolve the alpha mode using the small original GS texture, without
 * touching the replacement's BC7 blocks.  Kept out of ResolveLoad so the
 * RGBA8 fallback keeps its own inline pixel pass. */
unsigned char ComputeBc7AlphaMode(sceGsTex0 *tex0)
{
    const int ow = 1 << tex0->TW;
    const int oh = 1 << tex0->TH;
    if (g_alpha_mode == 0) return kAlphaRaw;
    if (g_alpha_mode == 2 || tex0->TCC == 0) return kAlphaOpaque;
    if (g_alpha_mode == 3) return kAlphaNormalise;

    bool source_solid = false;
    const unsigned char *src =
        ReiPan_GsDownloadTexture((sceGsTex0 *)tex0, nullptr);
    if (src != nullptr && ow > 0 && oh > 0)
    {
        const size_t count = (size_t)ow * (size_t)oh;
        size_t opaque = 0;
        for (size_t i = 3; i < count * 4u; i += 4)
        {
            if (src[i] >= 250) ++opaque;
        }
        source_solid = opaque * 200u >= count * 199u;
        if (source_solid) ++g_source_opaque_textures;
    }
    return source_solid ? kAlphaOpaque : kAlphaNormalise;
}

LoadResult LoadBc7(sceGsTex0 *tex0, std::vector<unsigned char> &bc7,
                   int &width, int &height, unsigned char &alpha_mode,
                   uint32_t &out_id)
{
    /* Escape hatch for isolating shader/BC7 behaviour from the old pipeline.
     * In this mode bc7 carries RGBA8 pixels and the CPU applies alpha. */
    if (g_rgba8_fallback)
    {
        return Load(tex0, bc7, width, height, out_id);
    }
    alpha_mode = kAlphaRaw;
    int variant = -99;
    bool reused = false;
    const Candidate *c = ResolveLoad(tex0, &variant, &reused);
    if (reused && c != nullptr)
    {
        auto it = g_uploaded.find(c->id);
        out_id = c->id;
        width = it->second.first;
        height = it->second.second;
        ++g_dedup_hits;
        return kReuseUploaded;
    }
    if (c == nullptr) return kNoReplacement;

    if (!ReadBc7(c->path, bc7, width, height))
    {
        LogFailure(c->path, "BC7 read");
        return kNoReplacement;
    }

    alpha_mode = ComputeBc7AlphaMode(tex0);
    /* The compressed blocks are only a staging source; the resident GPU
     * texture is RGBA8 with a full mip chain when HD mipmaps are enabled. */
    g_resident_bytes += g_mipmaps
        ? (size_t)width * (size_t)height * 5u
        : bc7.size();
    ++g_loads;
    if (g_logged_replaced < 20)
    {
        ++g_logged_replaced;
        SDL_Log("ReiPan: hdpack: replaced %dx%d with %s (variant %d, alpha %u)",
                width, height, c->path.c_str(), variant,
                (unsigned)alpha_mode);
    }
    out_id = c->id;
    return kNewBc7;
}

LoadResult Load(sceGsTex0 *tex0, std::vector<unsigned char> &rgba,
                int &width, int &height, uint32_t &out_id)
{
    int variant = -99;
    bool reused = false;
    const Candidate *c = ResolveLoad(tex0, &variant, &reused);
    if (reused && c != nullptr)
    {
        auto it = g_uploaded.find(c->id);
        out_id = c->id;
        width = it->second.first;
        height = it->second.second;
        ++g_dedup_hits;
        return kReuseUploaded;
    }
    if (c == nullptr) return kNoReplacement;

    if (!DecodeDds(c->path, rgba, width, height))
    {
        LogFailure(c->path, "decode");
        return kNoReplacement;
    }

    if (g_alpha_mode != 0)
    {
        bool source_solid = false;
        if (g_alpha_mode == 1)
        {
            const int ow = 1 << tex0->TW;
            const int oh = 1 << tex0->TH;
            const unsigned char *src =
                ReiPan_GsDownloadTexture((sceGsTex0 *)tex0, nullptr);
            if (src != nullptr && ow > 0 && oh > 0)
            {
                const size_t count = (size_t)ow * (size_t)oh;
                size_t opaque = 0;
                for (size_t i = 3; i < count * 4u; i += 4)
                {
                    if (src[i] >= 250) ++opaque;
                }
                source_solid = opaque * 200u >= count * 199u;
                if (source_solid) ++g_source_opaque_textures;
            }
        }

        const bool force_opaque = (g_alpha_mode == 2) || source_solid;
        const bool rgb_only = tex0->TCC == 0;
        for (size_t i = 3; i < rgba.size(); i += 4)
        {
            const unsigned char a = rgba[i];
            const unsigned char fixed =
                (force_opaque || rgb_only)
                    ? 0xff
                    : (a <= 127 ? (unsigned char)(a << 1) : 0xff);
            if (fixed != a)
            {
                rgba[i] = fixed;
                ++g_alpha_pixels;
            }
        }
    }

    g_resident_bytes += rgba.size() + (g_mipmaps ? rgba.size() / 3u : 0u);
    ++g_loads;
    if (g_logged_replaced < 20)
    {
        ++g_logged_replaced;
        SDL_Log("ReiPan: hdpack: replaced %dx%d with %s (variant %d)",
                width, height, c->path.c_str(), variant);
    }
    out_id = c->id;
    return kNewPixels;
}

bool UseMipmaps()
{
    return g_mipmaps;
}

void MarkUploaded(uint32_t id, int width, int height)
{
    g_uploaded.emplace(id, std::make_pair(width, height));
}

void Shutdown()
{
    if (g_probes != 0 || g_loads != 0 || g_dedup_hits != 0) Report();
}
}
