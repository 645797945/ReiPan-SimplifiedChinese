#pragma once
#include <string>
#include <vector>
namespace ReiPanFonts
{
struct Image
{
    int width = 0, height = 0;
    std::vector<unsigned char> rgba;
};
// Fingerprint the original font packs once per launch, before gameplay.
void Prepare();
int CurrentSet();
const std::string &Identity();  // empty until Prepare(); active disc's font fingerprint
bool LoadOverride(int bank, int width, int height, Image &image);
}
