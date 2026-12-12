#include "reipan_hdpack.h"

#include "../gs/reipan_gs_c.h"
#include "../io/reipan_paths.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <unordered_set>

namespace ReiPanHdPack
{
namespace
{
std::unordered_set<std::string> g_full_keys;
std::unordered_set<std::string> g_tex_hashes;
std::unordered_set<std::string> g_unique_hits;
bool g_ready = false;
unsigned long long g_probes = 0;
unsigned long long g_tex_hits = 0;
unsigned long long g_full_hits = 0;
unsigned long long g_flat_tex_hits = 0;
unsigned long long g_flat_full_hits = 0;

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

void Report()
{
    SDL_Log("ReiPan: hdpack probe: %llu cold textures | PCSX2-block: %llu "
            "tex-hash hits, %llu full-key hits (%llu unique) | flat control: "
            "%llu tex-hash hits, %llu full-key hits",
            g_probes, g_tex_hits, g_full_hits,
            (unsigned long long)g_unique_hits.size(),
            g_flat_tex_hits, g_flat_full_hits);
}
}

void Init()
{
    if (g_ready) return;
    g_ready = true;

    std::filesystem::path dir;
    const char *override_dir = std::getenv("REIPAN_HDPACK_DIR");
    if (override_dir != nullptr && *override_dir != '\0')
    {
        dir = std::filesystem::u8path(override_dir);
    }
    else
    {
        /* ReiPan_PathResolveAsset() opens the path with SDL_IOFromFile(), so
         * it only ever succeeds for files -- asking it for the textures
         * directory returns 0.  Locate the assets root through a shipped
         * resource instead, then walk up from it. */
        char base[4096];
        if (!ReiPan_PathResolveAsset("resources/gamecontrollerdb.txt",
                                     base, sizeof(base)))
        {
            SDL_Log("ReiPan: hdpack probe: cannot locate the assets root");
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
        SDL_Log("ReiPan: hdpack probe: no replacements folder at %s",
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
        g_full_keys.insert(stem);
        const auto dash = stem.find('-');
        if (dash != std::string::npos)
        {
            g_tex_hashes.insert(stem.substr(0, dash));
        }
    }

    SDL_Log("ReiPan: hdpack probe: indexed %zu dds files from %s",
            g_full_keys.size(), PathStr(dir).c_str());
}

void Probe(sceGsTex0 *tex0)
{
    if (!g_ready) Init();
    if (g_full_keys.empty() || tex0 == nullptr) return;

    uint64_t tex_hash = 0;
    uint64_t flat_hash = 0;
    uint64_t clut_hash = 0;
    uint32_t bits = 0;
    if (!ReiPan_GsGetTexturePackKey(tex0, &tex_hash, &flat_hash,
                                    &clut_hash, &bits)) return;

    const std::string t = Hex64(tex_hash);
    const std::string flat = Hex64(flat_hash);
    const std::string suffix = Hex32(bits);
    const std::string key = clut_hash != 0
        ? t + "-" + Hex64(clut_hash) + "-" + suffix
        : t + "-" + suffix;
    const std::string flat_key = clut_hash != 0
        ? flat + "-" + Hex64(clut_hash) + "-" + suffix
        : flat + "-" + suffix;

    ++g_probes;
    if (tex_hash != 0 && g_tex_hashes.count(t) != 0) ++g_tex_hits;
    if (g_full_keys.count(key) != 0)
    {
        ++g_full_hits;
        g_unique_hits.insert(key);
    }
    if (g_tex_hashes.count(flat) != 0) ++g_flat_tex_hits;
    if (g_full_keys.count(flat_key) != 0) ++g_flat_full_hits;
    if (g_probes % 128 == 0) Report();
}

void Shutdown()
{
    if (g_probes != 0) Report();
}
}
