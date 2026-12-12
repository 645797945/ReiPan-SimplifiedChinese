#ifndef REIPAN_HDPACK_H
#define REIPAN_HDPACK_H

#include <string>
#include <vector>

struct sceGsTex0;

namespace ReiPanHdPack
{
enum LoadResult
{
    kNoReplacement = 0,
    /* rgba holds fresh pixels; the caller must upload them and then call
     * MarkUploaded() so later hits on this DDS reuse that GPU texture. */
    kNewPixels = 1,
    /* This DDS is already on the GPU; rgba is empty and the caller must
     * reuse the handle registered for out_file. */
    kReuseUploaded = 2
};

/* Index a PCSX2-style replacements folder once, at startup. */
void Init();
/* Check one cold texture against the pack and accumulate hit statistics. */
void Probe(sceGsTex0 *tex0);
LoadResult Load(sceGsTex0 *tex0, std::vector<unsigned char> &rgba,
                int &width, int &height, std::string &out_file);
/* Record a successful upload.  Required for handle de-duplication. */
void MarkUploaded(const std::string &file, int width, int height);
/* Print the final tally. */
void Shutdown();
}

#endif
