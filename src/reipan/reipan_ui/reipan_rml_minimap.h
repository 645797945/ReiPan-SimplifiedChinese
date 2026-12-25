#ifndef REIPAN_RML_MINIMAP_H
#define REIPAN_RML_MINIMAP_H

/*
 * The minimap, in RmlUi: the rooms round the player in the top right corner
 * during play, on or off in Options > Game ([game] minimap).
 *
 * It is the game's own map, closer in.  The floor layouts are the ones MapSnap
 * keeps loaded to know which room the player is in; their pictures, which the
 * game only loads with its Map screen, are read here the first time a floor is
 * shown.  What is on it follows the Map screen's rules: a room once it has
 * been visited, a door once a room beside it has been.
 *
 * Decoration only: it takes no input and never holds the game's controls.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Called for every tick of play that may show the map; a frame without a call
 * hides it. */
void ReiPan_RmlMinimapShow(void);

#ifdef __cplusplus
}

namespace Rml
{
class Context;
}

namespace ReiPanRmlMinimap
{
bool Init(Rml::Context *context);
void Shutdown();
void Frame();
}
#endif

#endif /* REIPAN_RML_MINIMAP_H */
