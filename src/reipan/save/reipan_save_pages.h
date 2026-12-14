#pragma once

#include <cstddef>

namespace ReiPanSave
{
// Page zero is the original card. Other pages share its system file.
int Page();
void ResetPages();
bool BeginPages(bool saving, signed char *flags);
bool CanTurnPage(int direction, const signed char *flags);
bool TurnPage(int direction, signed char *flags);
bool WriteSlot(int slot, const void *data, size_t size);
bool ReadSlot(int slot, void *data, size_t size);
} // namespace ReiPanSave
