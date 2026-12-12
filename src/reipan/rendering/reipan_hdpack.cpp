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
#include <vector>

namespace ReiPanHdPack
{
namespace
{
/* g_texture_cache never evicts, so cap the RGBA8 data we hand to it. */
constexpr size_t kMaxResidentBytes = 1536ull * 1024ull * 1024ull;

std::unordered_map<std::string, std::string> g_files; /* key stem -> file path */
std::unordered_set<std::string> g_tex_hashes;
std::unordered_set<std::string> g_unique_hits;
bool g_ready = false;
bool g_load_enabled = true;
size_t g_resident_bytes = 0;
unsigned long long g_probes = 0;
unsigned long long g_tex_hits = 0;
unsigned long long g_full_hits = 0;
unsigned long long g_flat_tex_hits = 0;
unsigned long long g_flat_full_hits = 0;
unsigned long long g_loads = 0;
unsigned long long g_load_failures = 0;
int g_logged = 0;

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

std::string MakeKey(const std::string &tex_hash, uint64_t clut, uint32_t bits)
{
    return clut != 0
        ? tex_hash + "-" + Hex64(clut) + "-" + Hex32(bits)
        : tex_hash + "-" + Hex32(bits);
}

void Report()
{
    SDL_Log("ReiPan: hdpack: %llu cold textures | block-hash %llu tex hits, "
            "%llu full hits (%llu unique) | flat %llu/%llu | loaded %llu, "
            "failed %llu, %.0f MiB resident",
            g_probes, g_tex_hits, g_full_hits,
            (unsigned long long)g_unique_hits.size(),
            g_flat_tex_hits, g_flat_full_hits, g_loads, g_load_failures,
            (double)g_resident_bytes / (1024.0 * 1024.0));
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

/* Return the first pack filename matching any of the CLUT orderings. */
std::string FindFile(const PackKey &k, int *variant)
{
    const std::string t = Hex64(k.tex);
    for (int i = 0; i < REIPAN_PACK_CLUT_VARIANTS; i++)
    {
        const std::string key = MakeKey(t, k.clut[i], k.bits);
        auto it = g_files.find(key);
        if (it != g_files.end())
        {
            if (variant != nullptr) *variant = i;
            return it->second;
        }
    }
    return std::string();
}
}

void Init()
{
    if (g_ready) return;
    g_ready = true;

    const char *off = std::getenv("REIPAN_HDPACK");
    if (off != nullptr && off[0] == '0') g_load_enabled = false;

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
        const auto dash = stem.find('-');
        if (dash != std::string::npos)
        {
            g_tex_hashes.insert(stem.substr(0, dash));
        }
    }

    SDL_Log("ReiPan: hdpack: indexed %zu dds files from %s (loading %s)",
            g_files.size(), PathStr(dir).c_str(),
            g_load_enabled ? "on" : "off");
}

void Probe(sceGsTex0 *tex0)
{
    if (!g_ready) Init();
    if (g_files.empty() || tex0 == nullptr) return;

    const PackKey k = GetKey(tex0);
    if (!k.valid) return;

    const std::string t = Hex64(k.tex);
    const std::string flat = Hex64(k.flat);
    ++g_probes;
    if (k.tex != 0 && g_tex_hashes.count(t) != 0) ++g_tex_hits;
    if (g_tex_hashes.count(flat) != 0) ++g_flat_tex_hits;

    int variant = -1;
    const std::string file = FindFile(k, &variant);
    if (!file.empty())
    {
        ++g_full_hits;
        g_unique_hits.insert(MakeKey(t, k.clut[variant], k.bits));
    }
    for (int i = 0; i < REIPAN_PACK_CLUT_VARIANTS; i++)
    {
        if (g_files.count(MakeKey(flat, k.clut[i], k.bits)) != 0)
        {
            ++g_flat_full_hits;
            break;
        }
    }
    if (g_probes % 128 == 0) Report();
}

bool Load(sceGsTex0 *tex0, std::vector<unsigned char> &rgba,
          int &width, int &height)
{
    if (!g_ready) Init();
    if (!g_load_enabled || g_files.empty() || tex0 == nullptr) return false;

    const PackKey k = GetKey(tex0);
    if (!k.valid || k.tex == 0) return false;

    int variant = -1;
    const std::string file = FindFile(k, &variant);
    if (file.empty()) return false;

    if (g_resident_bytes >= kMaxResidentBytes)
    {
        if (g_logged < 20)
        {
            ++g_logged;
            SDL_Log("ReiPan: hdpack: resident cap reached, skipping %s",
                    file.c_str());
        }
        return false;
    }

    if (!DecodeDds(file, rgba, width, height))
    {
        ++g_load_failures;
        if (g_logged < 20)
        {
            ++g_logged;
            SDL_Log("ReiPan: hdpack: decode failed for %s", file.c_str());
        }
        return false;
    }

    g_resident_bytes += rgba.size();
    ++g_loads;
    if (g_logged < 20)
    {
        ++g_logged;
        SDL_Log("ReiPan: hdpack: replaced %dx%d with %s (clut variant %d)",
                width, height, file.c_str(), variant);
    }
    return true;
}

void Shutdown()
{
    if (g_probes != 0 || g_loads != 0) Report();
}
}
