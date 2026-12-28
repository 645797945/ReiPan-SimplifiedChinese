#ifndef REIPAN_HDPACK_H
#define REIPAN_HDPACK_H

#include <cstdint>
#include <string>
#include <vector>

struct sceGsTex0;

namespace ReiPanHdPack
{
enum LoadResult
{
    kNoReplacement = 0,
    /* rgba holds fresh RGBA8 pixels; the caller must upload them and then call
     * MarkUploaded() so later hits on this DDS reuse that GPU texture. */
    kNewPixels = 1,
    /* This DDS is already on the GPU; rgba/bc7 is empty and the caller must
     * reuse the handle registered for out_id. */
    kReuseUploaded = 2,
    /* bc7 holds the DDS's compressed BC7 blocks verbatim; the caller creates
     * a BC7_UNORM texture and applies alpha_mode in the fragment shader. */
    kNewBc7 = 3
};

/* PS2 alpha semantics for a BC7 replacement; passed to uHdAlpha.x.
 * 0 = verbatim, 1 = normalise (a <= 127 -> a << 1, else 0xff),
 * 2 = force opaque (solid source or TCC=0). */
enum HdAlphaMode : unsigned char
{
    kAlphaRaw = 0,
    kAlphaNormalise = 1,
    kAlphaOpaque = 2
};

/* Index a PCSX2-style replacements folder once, at startup. */
void Init();
/* Check one cold texture against the pack and accumulate hit statistics. */
void Probe(sceGsTex0 *tex0);
/* Legacy RGBA8 decode path (REIPAN_HDPACK_RGBA8=1). */
LoadResult Load(sceGsTex0 *tex0, std::vector<unsigned char> &rgba,
                int &width, int &height, uint32_t &out_id);
/* Default path: hand the BC7 blocks straight to the GPU without decoding. */
LoadResult LoadBc7(sceGsTex0 *tex0, std::vector<unsigned char> &bc7,
                   int &width, int &height, unsigned char &alpha_mode,
                   uint32_t &out_id);
/* Record a successful upload.  Required for handle de-duplication. */
void MarkUploaded(uint32_t id, int width, int height);
/* Whether HD replacements carry their own mip chain (REIPAN_HDPACK_MIP). */
bool UseMipmaps();
/* Print the final tally. */
void Shutdown();
}

#endif
