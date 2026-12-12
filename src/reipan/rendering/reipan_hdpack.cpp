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
/* g_texture_cache never evicts, so cap the RGBA8 data we hand to it.  The
 * default (12 GiB) covers a full play session on a 16 GiB card; lower it
 * at launch with REIPAN_HDPACK_CAP_MB if the driver starts paging. */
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

struct Candidate
{
    std::string clut; /* verbatim hex as it appears in the filename */
    std::string bits;
    std::string path;
};

std::unordered_map<std::string, std::string> g_files; /* key stem -> file path */
std::unordered_map<std::string, std::vector<Candidate>> g_by_tex;
std::unordered_set<std::string> g_tex_hashes;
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
/* One RGBA8 GPU texture per DDS, shared by every GS hash that maps to it.
 * The renderer owns the handles; we only remember which files were uploaded
 * so a second hit skips decode, budget and allocation entirely. */
std::unordered_map<std::string, std::pair<int, int>> g_uploaded;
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

/* PCSX2 dumps hashes with "%" PRIx64, so leading zeroes are NOT printed.
 * Index the padded and unpadded spellings of every computed hash. */
std::vector<std::string> Forms(uint64_t v)
{
    char a[32], b[32];
    std::snprintf(a, sizeof(a), "%016llx", (unsigned long long)v);
    std::snprintf(b, sizeof(b), "%llx", (unsigned long long)v);
    std::vector<std::string> r;
    r.emplace_back(a);
    if (std::strcmp(a, b) != 0) r.emplace_back(b);
    return r;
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

std::string Key(const std::string &tex, const std::string &clut, uint32_t bits)
{
    return clut.empty() ? tex + "-" + Hex32(bits)
                        : tex + "-" + clut + "-" + Hex32(bits);
}

void Report()
{
    SDL_Log("ReiPan: hdpack: %llu cold | block %llu tex hits, %llu full "
            "(exact %llu, unique %llu, loose %llu, %llu uniq keys) | "
            "flat %llu tex hits | loaded %llu, reused %llu, failed %llu, "
            "skipped-cap %llu, alpha-fixed %llu px, opaque-src %llu tex, "
            "%.0f/%.0f MiB",
            g_probes, g_tex_hits, g_full_hits,
            g_exact_hits, g_unique_fallbacks, g_loose_fallbacks,
            (unsigned long long)g_unique_hits.size(),
            g_flat_tex_hits, g_loads, g_dedup_hits, g_load_failures,
            g_skipped_cap, g_alpha_pixels, g_source_opaque_textures,
            (double)g_resident_bytes / (1024.0 * 1024.0),
            (double)ResidentCap() / (1024.0 * 1024.0));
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
 * used); -2/-102 = unique-bits fallback; -3/-103 = first-of-several. */
std::string FindFile(const PackKey &k, int *variant)
{
    if (variant != nullptr) *variant = -99;
    const uint64_t texvalues[2] = {k.tex, k.flat};
    const std::string bits_str = Hex32(k.bits);

    /* Pass 1: exact filename match against every hash spelling / CLUT order. */
    for (int hi = 0; hi < 2; hi++)
    {
        if (texvalues[hi] == 0) continue;
        for (const auto &t : Forms(texvalues[hi]))
        {
            for (int i = 0; i < REIPAN_PACK_CLUT_VARIANTS; i++)
            {
                if (k.clut[i] == 0)
                {
                    auto it = g_files.find(Key(t, std::string(), k.bits));
                    if (it != g_files.end())
                    {
                        if (variant != nullptr) *variant = i + 100 * hi;
                        return it->second;
                    }
                    continue;
                }
                for (const auto &c : Forms(k.clut[i]))
                {
                    auto it = g_files.find(Key(t, c, k.bits));
                    if (it != g_files.end())
                    {
                        if (variant != nullptr) *variant = i + 100 * hi;
                        return it->second;
                    }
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
        for (const auto &t : Forms(texvalues[hi]))
        {
            auto it = g_by_tex.find(t);
            if (it == g_by_tex.end()) continue;
            /* Every file sharing a tex hash in this pack also shares the same
             * bits field, so an off-by-a-bit bits value on our side must not
             * disqualify an otherwise unambiguous match.  Prefer a bits
             * match, then fall back to the sole candidate overall. */
            const Candidate *match = nullptr;
            const Candidate *bits_match = nullptr;
            int count = 0;
            int bits_count = 0;
            for (const auto &c : it->second)
            {
                ++count;
                if (match == nullptr) match = &c;
                if (c.bits == bits_str)
                {
                    ++bits_count;
                    if (bits_match == nullptr) bits_match = &c;
                }
            }
            if (bits_count == 1)
            {
                if (variant != nullptr) *variant = -2 - 100 * hi;
                return bits_match->path;
            }
            if (count == 1)
            {
                if (variant != nullptr) *variant = -4 - 100 * hi;
                return match->path;
            }
            if (g_loose)
            {
                if (variant != nullptr) *variant = -3 - 100 * hi;
                return (bits_match != nullptr ? bits_match : match)->path;
            }
        }
    }
    return std::string();
}

void Diagnose(const PackKey &k, const std::string &t)
{
    if (g_logged_diag >= 8) return;
    ++g_logged_diag;
    std::string want;
    auto it = g_by_tex.find(t);
    if (it == g_by_tex.end())
    {
        for (const auto &f : Forms(k.flat))
        {
            auto alt = g_by_tex.find(f);
            if (alt != g_by_tex.end()) { it = alt; break; }
        }
    }
    std::string want_bits = "-";
    if (it != g_by_tex.end())
    {
        int n = 0;
        for (const auto &c : it->second)
        {
            if (n >= 4) break;
            want += (n == 0 ? "" : ",") + c.clut;
            if (n == 0) want_bits = c.bits;
            ++n;
        }
    }
    SDL_Log("ReiPan: hdpack: diag tex=%s flat=%s bits=%08x "
            "wantbits=%s clut4=%s clut7=%s clut8=%s want=[%s]",
            t.c_str(), Hex64(k.flat).c_str(), k.bits, want_bits.c_str(),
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
        g_files.emplace(stem, PathStr(entry.path()));
        const std::vector<std::string> parts = Split(stem, '-');
        if (parts.size() < 2) continue;
        g_tex_hashes.insert(parts[0]);
        Candidate c;
        c.bits = parts.back();
        c.clut = parts.size() >= 3 ? parts[1] : std::string();
        c.path = PathStr(entry.path());
        g_by_tex[parts[0]].push_back(std::move(c));
    }

    SDL_Log("ReiPan: hdpack: indexed %zu dds files from %s "
            "(loading %s, loose %s, alpha %s, cap %llu MiB)",
            g_files.size(), PathStr(dir).c_str(),
            g_load_enabled ? "on" : "off", g_loose ? "on" : "off",
            g_alpha_mode == 0 ? "raw" :
                (g_alpha_mode == 1 ? "match-source" :
                    (g_alpha_mode == 2 ? "force-opaque" : "normalize")),
            (unsigned long long)(ResidentCap() / (1024ull * 1024ull)));
}

void Probe(sceGsTex0 *tex0)
{
    if (!g_ready) Init();
    if (g_files.empty() || tex0 == nullptr) return;

    const PackKey k = GetKey(tex0);
    if (!k.valid) return;

    const std::string t = Hex64(k.tex);
    ++g_probes;
    const bool tex_hit = k.tex != 0 && g_tex_hashes.count(t) != 0;
    if (tex_hit) ++g_tex_hits;

    bool flat_hit = false;
    for (const auto &f : Forms(k.flat))
    {
        if (g_tex_hashes.count(f) != 0) { flat_hit = true; break; }
    }
    if (flat_hit) ++g_flat_tex_hits;

    int variant = -99;
    const std::string file = FindFile(k, &variant);
    if (!file.empty())
    {
        ++g_full_hits;
        g_unique_hits.insert(PathStr(std::filesystem::u8path(file).filename()));
        if (variant >= 0) ++g_exact_hits;
        else if (variant == -2 || variant == -102 ||
                 variant == -4 || variant == -104) ++g_unique_fallbacks;
        else ++g_loose_fallbacks;
        if (variant < 0) Diagnose(k, t);
    }
    else if (tex_hit || flat_hit)
    {
        Diagnose(k, t);
    }
    if (g_probes % 128 == 0) Report();
}

LoadResult Load(sceGsTex0 *tex0, std::vector<unsigned char> &rgba,
                int &width, int &height, std::string &out_file)
{
    if (!g_ready) Init();
    if (!g_load_enabled || g_files.empty() || tex0 == nullptr)
        return kNoReplacement;

    const PackKey k = GetKey(tex0);
    if (!k.valid) return kNoReplacement;

    int variant = -99;
    const std::string file = FindFile(k, &variant);
    if (file.empty()) return kNoReplacement;

    /* Several GS content hashes / CLUT variants can resolve to the same DDS.
     * Each one gets its own TextureEntry (its own UV size), but the pixels are
     * identical -- so allocate the GPU texture once and share the handle. */
    const auto uploaded = g_uploaded.find(file);
    if (uploaded != g_uploaded.end())
    {
        out_file = file;
        width = uploaded->second.first;
        height = uploaded->second.second;
        ++g_dedup_hits;
        return kReuseUploaded;
    }

    const size_t cap = ResidentCap();
    /* Once the budget is mostly spent, reserve the remainder for exact key
     * matches -- loose fallbacks pick one of several palettes and are the
     * only ones that can look off-colour. */
    const bool loose = (variant == -3 || variant == -103);
    if (g_resident_bytes >= cap || (loose && g_resident_bytes > cap * 3u / 4u))
    {
        ++g_skipped_cap;
        if (g_logged_replaced < 4)
        {
            ++g_logged_replaced;
            SDL_Log("ReiPan: hdpack: resident cap reached, skipping %s",
                    file.c_str());
        }
        return kNoReplacement;
    }

    if (!DecodeDds(file, rgba, width, height))
    {
        ++g_load_failures;
        if (g_logged_replaced < 20)
        {
            ++g_logged_replaced;
            SDL_Log("ReiPan: hdpack: decode failed for %s", file.c_str());
        }
        return kNoReplacement;
    }

    /* PCSX2 dumps keep alpha in GS terms: 0x80 is opaque, 0..0x7f partial.
     * ReiPan_GsDownloadTexture() runs AdjustPS2Alpha() (and forces TCC=RGB
     * to 0xff) on its own decode; uploading a replacement verbatim makes
     * every 0x80-alpha surface -- cupboards, walls, foreground props --
     * render 50% transparent, so the depth buffer no longer hides whatever
     * is behind them.
     *
     * Normalising alone is not enough: some dumps carry 0x00 alpha holes,
     * and a mismatched candidate can be a mask with holes that were never in
     * the original surface.  Use the ROM's own decode as ground truth.  If
     * it is essentially solid, the replacement must be solid too, whatever
     * its alpha channel claims.  Genuinely punched-out surfaces (foliage,
     * ghosts, fades) keep their alpha and are only normalised. */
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
                /* 99.5% tolerates a few genuinely cut-out texels while
                 * still catching a fully transparent or masked swap. */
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

    g_resident_bytes += rgba.size();
    ++g_loads;
    if (g_logged_replaced < 20)
    {
        ++g_logged_replaced;
        SDL_Log("ReiPan: hdpack: replaced %dx%d with %s (variant %d)",
                width, height, file.c_str(), variant);
    }
    out_file = file;
    return kNewPixels;
}

void MarkUploaded(const std::string &file, int width, int height)
{
    if (!file.empty()) g_uploaded.emplace(file, std::make_pair(width, height));
}

void Shutdown()
{
    if (g_probes != 0 || g_loads != 0 || g_dedup_hits != 0) Report();
}
}
