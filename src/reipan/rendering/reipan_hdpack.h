#ifndef REIPAN_HDPACK_H
#define REIPAN_HDPACK_H

struct sceGsTex0;

namespace ReiPanHdPack
{
/* Index a PCSX2-style replacements folder once, at startup. */
void Init();
/* Check one cold texture against the pack and accumulate hit statistics. */
void Probe(sceGsTex0 *tex0);
/* Print the final tally. */
void Shutdown();
}

#endif
