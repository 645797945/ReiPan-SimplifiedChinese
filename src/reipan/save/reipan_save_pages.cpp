#include "reipan_save_pages.h"
#include "reipan_save_codec.h"
#include "reipan/io/reipan_paths.h"
#include "system/mc/prg/mc_set_data.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <set>
#include <string_view>
#ifdef _WIN32
#include <process.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace ReiPanSave
{
namespace
{
namespace fs = std::filesystem;
constexpr int Slots = 5;
constexpr int LastPage = 99 - 1; // Zero-based, five slots per page.
using Heads = std::array<MC_PLAY_DATA_HEAD, Slots>;
static_assert(sizeof(Heads) + 4 == HeadSize);

// The game owns a single five-entry summary table while a save screen is open.
Heads original;
Heads selected;
std::set<int> pages;
int current;
bool writing;
std::array<std::optional<fs::file_time_type>, Slots> timestamps;
std::array<Bytes, Slots> bodies;

MC_PLAY_DATA_HEAD *ActiveHeads()
{
    void *data = nullptr;
    SetSave_PlayDataHead(&data);
    return static_cast<MC_PLAY_DATA_HEAD *>(data);
}

fs::path Directory()
{
    return fs::u8path(ReiPan_PathUserDir()) / "memcard" / "slots";
}

fs::path SlotPath(int page, int slot)
{
    return Directory() / (std::to_string(page * Slots + slot + 1) + ".sav");
}

// Each extended slot contains its own checksummed summary and native save.
// Keep both out of the PS2 directory, whose file count and size are fixed.
bool ReadFile(int page, int slot, MC_PLAY_DATA_HEAD &head, Bytes &data)
{
    Bytes summary(sizeof(head) + 4);
    std::ifstream in(SlotPath(page, slot), std::ios::binary | std::ios::ate);
    if (in.tellg() != std::streamoff(summary.size() + NativeSize()))
        return false;
    in.seekg(0);
    if (!in.read(reinterpret_cast<char *>(summary.data()), summary.size()) || !Checksum(summary))
        return false;
    std::memcpy(&head, summary.data(), sizeof(head));
    if (head.data_flg != 1)
        return false;
    data.resize(NativeSize());
    std::string error;
    return in.read(reinterpret_cast<char *>(data.data()), data.size()) &&
           Checksum(data) && !Empty(data) && ValidateEvents(data, error);
}

bool MatchesSelection(int slot)
{
    std::error_code ec;
    MC_PLAY_DATA_HEAD head;
    Bytes data;
    return timestamps[slot] && fs::last_write_time(SlotPath(current, slot), ec) == *timestamps[slot] && !ec &&
           ReadFile(current, slot, head, data) && data == bodies[slot] &&
           std::memcmp(&head, &selected[slot], sizeof(head)) == 0;
}

bool Select(int page, signed char *flags)
{
    Heads heads{};
    std::array<signed char, Slots> state{};
    std::array<std::optional<fs::file_time_type>, Slots> stamps;
    std::array<Bytes, Slots> loaded;
    if (page == 0)
        heads = original;
    for (int i = 0; i < Slots; ++i)
    {
        if (page != 0)
        {
            std::error_code ec;
            const auto stamp = fs::last_write_time(SlotPath(page, i), ec);
            if (ec == std::errc::no_such_file_or_directory)
                continue;
            if (ec || !ReadFile(page, i, heads[i], loaded[i]))
            {
                heads[i] = {};
                state[i] = -1;
                continue;
            }
            stamps[i] = stamp;
        }
        state[i] = heads[i].data_flg == 1;
    }
    if (!writing && std::find(state.begin(), state.end(), 1) == state.end())
        return false;
    current = page;
    selected = heads;
    timestamps = stamps;
    bodies = std::move(loaded);
    std::copy(heads.begin(), heads.end(), ActiveHeads());
    std::copy(state.begin(), state.end(), flags);
    return true;
}
} // namespace

int Page() { return current; }

void ResetPages()
{
    current = 0;
    pages.clear();
    timestamps.fill(std::nullopt);
    bodies = {};
}

bool BeginPages(bool saving, signed char *flags)
{
    ResetPages();
    writing = saving;
    std::copy_n(ActiveHeads(), Slots, original.begin());
    pages.insert(0);
    std::error_code ec;
    for (fs::directory_iterator it(Directory(), ec), end; !ec && it != end; it.increment(ec))
    {
        const auto name = it->path().filename().u8string();
        const auto *first = reinterpret_cast<const char *>(name.data());
        const std::string_view text(first, name.size());
        if (!text.ends_with(".sav") || text.front() == '0')
            continue;
        int number = 0;
        const auto *last = first + text.size() - 4;
        const auto parsed = std::from_chars(first, last, number);
        if (parsed.ec == std::errc{} && parsed.ptr == last && number > Slots && number <= (LastPage + 1) * Slots)
            pages.insert((number - 1) / Slots);
    }
    for (int page : pages)
        if (Select(page, flags))
            return true;
    return false;
}

static bool CanAddPage(const signed char *flags)
{
    return writing && !pages.empty() && current == *pages.rbegin() && current < LastPage &&
           std::find(flags, flags + Slots, 0) == flags + Slots;
}

bool CanTurnPage(int direction, const signed char *flags)
{
    return pages.size() > 1 || (direction > 0 && CanAddPage(flags));
}

bool TurnPage(int direction, signed char *flags)
{
    if (!CanTurnPage(direction, flags))
        return false;
    if (direction > 0 && CanAddPage(flags))
        pages.insert(current + 1);

    auto it = pages.find(current);
    for (size_t i = 1; i < pages.size(); ++i)
    {
        if (direction > 0)
        {
            if (++it == pages.end())
                it = pages.begin();
        }
        else
        {
            if (it == pages.begin())
                it = pages.end();
            --it;
        }
        if (Select(*it, flags))
            return true;
    }
    return false;
}

bool WriteSlot(int slot, const void *data, size_t size)
{
    if (!writing || !current || slot < 0 || slot >= Slots || !data || size != NativeSize())
        return false;
    const auto &head = ActiveHeads()[slot];
    Bytes summary(sizeof(head) + 4);
    std::memcpy(summary.data(), &head, sizeof(head));
    Seal(summary);
    std::error_code ec;
    fs::create_directories(Directory(), ec);
    if (ec)
        return false;
    const auto dest = SlotPath(current, slot);
#ifdef _WIN32
    // Hold a delete-on-close lock through the selection check and replacement.
    auto lockPath = dest;
    lockPath += ".lock";
    std::unique_ptr<std::FILE, decltype(&std::fclose)> lock(
        _wfsopen(lockPath.c_str(), L"wbD", _SH_DENYRW), &std::fclose);
    if (!lock)
        return false;
#endif
    auto temp = dest;
    temp += ".tmp." + std::to_string(getpid());
    std::ofstream out(temp, std::ios::binary | std::ios::trunc);
    if (!out)
        return false;
    out.write(reinterpret_cast<const char *>(summary.data()), summary.size());
    out.write(static_cast<const char *>(data), size);
    out.close();
    // A cloud sync or second instance may have changed the player's choice.
    // A new slot must still be vacant at the instant it is published.
    if (out && !timestamps[slot])
    {
#ifdef _WIN32
        if (_wrename(temp.c_str(), dest.c_str()) == 0)
            return true;
#else
        fs::create_hard_link(temp, dest, ec);
        if (!ec)
        {
            fs::remove(temp, ec);
            return true;
        }
#endif
    }
    else if (out && MatchesSelection(slot))
    {
        fs::rename(temp, dest, ec);
        if (!ec)
            return true;
    }
    fs::remove(temp, ec);
    return false;
}

bool ReadSlot(int slot, void *data, size_t size)
{
    if (!current || slot < 0 || slot >= Slots || !data || size != NativeSize())
        return false;
    if (!MatchesSelection(slot))
        return false;
    std::memcpy(data, bodies[slot].data(), size);
    return true;
}
} // namespace ReiPanSave
