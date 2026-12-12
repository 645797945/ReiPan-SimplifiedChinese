#ifndef REIPAN_HDPACK_H
#define REIPAN_HDPACK_H

#include <vector>

struct sceGsTex0;

namespace ReiPanHdPack
{
/* Index a PCSX2-style replacements folder once, at startup. */
void Init();
/* Check one cold texture against the pack and accumulate hit statistics. */
void Probe(sceGsTex0 *tex0);
/* Decode a matching DDS (BC7 mip 0) into RGBA8. Returns true on a hit. */
bool Load(sceGsTex0 *tex0, std::vector<unsigned char> &rgba,
          int &width, int &height);
/* Print the final tally. */
void Shutdown();
}

#endif
