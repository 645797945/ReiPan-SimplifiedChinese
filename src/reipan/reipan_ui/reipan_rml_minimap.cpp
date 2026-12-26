#include "reipan_rml_minimap.h"
#include "reipan_rmlui.h"

#include "graphics/graph2d/fade.h"
#include "ingame/ingame_wrk.h"
#include "ingame/map/MapSnap.h"
#include "ingame/map/MarkDat.h"
#include "ingame/map/MarkDoor.h"
#include "ingame/map/MarkEvent.h"
#include "ingame/photo/m_plyr_camera.h"
#include "ingame/plyr/player.h"
#include "ingame/story_menu_map.h"
#include "reipan/io/reipan_fileload.h"
#include "reipan/reipan_config.h"
#include "system/b2d/B2dCtl.h"
#include "system/b2d/B2dFile.h"
#include "system/b2d/BpCtl.h"
#include "system/eeiop/cd_file_dat.h"
#include "system/eeiop/cddat.h"

#include <RmlUi/Core.h>
#include <SDL3/SDL_log.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace
{
constexpr const char *kDocumentPath = "resources/rml/minimap.rml";

/* The window, as minimap.rcss sizes it, and how many dp one unit of the game's
 * map takes in it. */
constexpr float kWindowW = 132.0f;
constexpr float kWindowH = 104.0f;
constexpr float kZoom = 1.15f;
constexpr float kArrowZoom = 1.1f;

using Bytes = std::vector<uint8_t>;

unsigned U16(const uint8_t *p) { return unsigned(p[0]) | unsigned(p[1]) << 8; }
unsigned U32(const uint8_t *p) { return U16(p) | U16(p + 2) << 16; }

/* RGBA as the GS keeps it: 0x80 is opaque. */
using Palette = std::vector<uint8_t>;

struct Picture
{
    int w = 0;
    int h = 0;
    Bytes index;
    Palette colors;
};

/* A floor layout's picture pack: its textures by the number its items use, and
 * where its own copy of the layout puts them.  That copy is what the Map
 * screen draws, and it is not always the resident one: Rei's bedroom door is on
 * another wall in the latter. */
struct Pack
{
    std::map<int, Picture> tex;
    std::map<int, std::map<int, int>> items;    /* id -> B2D_PART_* -> value */
};

/* The three ways the Map screen colours a room, by MAP_SCREEN_ROOM_*. */
constexpr int kRoomLooks = 3;
constexpr int kRoomClut[kRoomLooks] = {MAPCL_TOUHA_CL2, MAPCL_MITOUHA_CL2, MAPCL_GENZAITI_CL2};

/* Their blues are meant for the Map screen's pale paper; over play they need
 * this much more light (the GS's modulate). */
constexpr uint32_t kRoomLight = 0xd0d0d0;

struct MinimapState
{
    Rml::ElementDocument *document = nullptr;
    Rml::Element *window = nullptr;
    Rml::Element *sheet = nullptr;
    Rml::Element *player = nullptr;

    /* By file number, kept once read; one that could not be is empty. */
    std::map<int, Pack> packs;
    std::map<int, Palette> cluts;

    /* What the sheet was last built from. */
    uint64_t shown = 0;
    int floor = -1;
    int world = -1;
    const MAP_SNAP_ROOM *room = nullptr;
    std::set<int> doors;            /* the door marks on it */

    float x = 0.0f;
    float y = 0.0f;
    float turn = 0.0f;
    float opacity = -1.0f;
    bool placed = false;

    bool visible = false;
    bool requested = false;
};

MinimapState g_minimap;

Bytes ReadFile(int file)
{
    if (file < 0 || file >= GetFileNum())
    {
        return {};
    }
    const bool compressed = cddatIsCmpFile(file) != 0;
    const unsigned size = GetFileSize(file);
    if (size == 0 || size > 1024 * 1024)        /* -1: not on the disc */
    {
        return {};
    }
    char name[256];
    GetFileNameBuffer(file, name);
    Bytes data(size);
    ReiPan_FileLoadReq req{};
    req.request_size = req.wrk_size = (int)(compressed ? GetFileCmpSize(file) : size);
    req.start_sector = GetFileStartSector(file);
    req.cmp_file_name = name;
    req.raw_file_name = name;
    req.raw_size = size;
    req.is_cmp = compressed;
    req.file_no = file;
    if (ReiPan_FileLoadReadData(&req, data.data(), nullptr) == 0)
    {
        SDL_Log("ReiPan minimap: could not read file %d", file);
        return {};
    }
    return data;
}

/* The first picture of the TIM2 at `tim2`: indices and palette.  A .CL2 has
 * the palette alone. */
bool DecodeTim2(const uint8_t *tim2, size_t size, Picture &out)
{
    if (size < 64 || (std::memcmp(tim2, "TIM2", 4) != 0 && std::memcmp(tim2, "CLT2", 4) != 0))
    {
        return false;
    }
    const size_t head = tim2[5] == 1 ? 128 : 16;
    if (head + 48 > size)
    {
        return false;
    }
    const uint8_t *pic = tim2 + head;
    const size_t clut_size = U32(pic + 4);
    const size_t image_size = U32(pic + 8);
    const size_t header = U16(pic + 12);
    const size_t colors = U16(pic + 14);
    const size_t left = size - head;
    if (header > left || image_size > left - header ||
        clut_size > left - header - image_size || (colors != 16 && colors != 256) ||
        (pic[18] & 0x3f) != 3 || clut_size < colors * 4)
    {
        return false;
    }

    const uint8_t *clut = pic + header + image_size;
    const bool linear = colors == 16 || (pic[18] & 0x80) != 0;
    out.colors.resize(colors * 4);
    for (size_t i = 0; i < colors; i++)
    {
        const size_t from = linear ? i : (i & 0xe7) | ((i & 8) << 1) | ((i & 16) >> 1);
        std::memcpy(&out.colors[i * 4], clut + from * 4, 4);
    }
    if (image_size == 0)
    {
        return true;
    }

    const int w = (int)U16(pic + 20);
    const int h = (int)U16(pic + 22);
    const bool half = pic[19] == 4;
    const size_t texels = (size_t)w * h;
    if ((!half && pic[19] != 5) || image_size < (half ? (texels + 1) / 2 : texels))
    {
        return false;
    }
    out.w = w;
    out.h = h;
    out.index.resize(texels);
    const uint8_t *image = pic + header;
    for (size_t i = 0; i < texels; i++)
    {
        out.index[i] = half ? (image[i / 2] >> ((i & 1) * 4)) & 0xf : image[i];
    }
    return true;
}

struct Member
{
    const uint8_t *data = nullptr;
    size_t size = 0;
};

/* The pack's members by name (PHF_HEAD, PHF_FILE). */
std::map<std::string, Member> Members(const Bytes &pack)
{
    std::map<std::string, Member> members;
    if (pack.size() < 0x10 || std::memcmp(pack.data(), "phf", 4) != 0)
    {
        return members;
    }
    const size_t num = U32(&pack[8]);
    const size_t base = U32(&pack[12]);
    for (size_t i = 0; i < num && 0x10 + (i + 1) * 0x20 <= pack.size(); i++)
    {
        const uint8_t *entry = &pack[0x10 + i * 0x20];
        const char *name = (const char *)entry;
        const size_t at = base + U32(entry + 0x18);
        const size_t size = U32(entry + 0x1c);
        if (at <= pack.size() && size <= pack.size() - at)
        {
            members[std::string(name, strnlen(name, 0x18))] = Member{pack.data() + at, size};
        }
    }
    return members;
}

/* What a layout command sets on an item: the part each of its arguments, from
 * the first, is the value of. */
const std::vector<int> &CommandParts(unsigned type)
{
    static const std::map<unsigned, std::vector<int>> parts = {
        {B2D_CMD_XFORM,
         {B2D_PART_X, B2D_PART_Y, B2D_PART_SX, B2D_PART_SY, B2D_PART_ALPHA}},
        {B2D_CMD_POS, {B2D_PART_X, B2D_PART_Y}},
        {B2D_CMD_SCALE, {B2D_PART_SX, B2D_PART_SY}},
        {B2D_CMD_ALPHA, {B2D_PART_ALPHA}},
        {B2D_CMD_ROT, {B2D_PART_ROT}},
        {B2D_CMD_RGB, {B2D_PART_RGB}},
        {B2D_CMD_ANCHOR, {B2D_PART_ANCHORX, B2D_PART_ANCHORY}},
    };
    static const std::vector<int> none;
    const auto found = parts.find(type);
    return found != parts.end() ? found->second : none;
}

/* The pack's textures, numbered as its layout's texture-load commands number
 * them (BpTexLoadFunc), and its layout's item placements. */
Pack LoadPack(int file)
{
    Pack pack;
    const Bytes data = ReadFile(file);
    const std::map<std::string, Member> members = Members(data);
    for (const auto &[name, layout] : members)
    {
        if (name.size() < 4 || name.compare(name.size() - 4, 4, ".b2d") != 0 ||
            layout.size < sizeof(B2D_FILE_HEAD))
        {
            continue;
        }
        const size_t strings = U32(layout.data + offsetof(B2D_FILE_HEAD, str_ofs));
        const size_t num = U32(layout.data + offsetof(B2D_FILE_HEAD, ncmd));
        size_t at = U32(layout.data + offsetof(B2D_FILE_HEAD, cmd_ofs));
        std::map<int, int> *item = nullptr;
        for (size_t i = 0; i < num && at + 8 <= layout.size; i++)
        {
            const unsigned type = U32(layout.data + at);
            const size_t count = std::max(1u, U32(layout.data + at + 4));
            if (count > (layout.size - at - 8) / 4)
            {
                break;
            }
            if (type == B2D_CMD_TEXLOAD && count >= 2)
            {
                const size_t text = strings + U32(layout.data + at + 8);
                if (text < layout.size)
                {
                    const char *s = (const char *)layout.data + text;
                    std::string tm2(s, strnlen(s, layout.size - text));
                    tm2 = (tm2 + ".tm2").substr(0, 0x17);
                    const auto found = members.find(tm2);
                    Picture picture;
                    if (found != members.end() &&
                        DecodeTim2(found->second.data, found->second.size, picture))
                    {
                        pack.tex[(int)U32(layout.data + at + 12)] = std::move(picture);
                    }
                }
            }
            else if (type == B2D_CMD_SELECT)
            {
                item = &pack.items[(int)U32(layout.data + at + 8)];
            }
            else if (item != nullptr)
            {
                /* A part starts at the first value it is given. */
                const std::vector<int> &parts = CommandParts(type);
                for (size_t j = 0; j < parts.size() && j < count; j++)
                {
                    item->emplace(parts[j], (int)U32(layout.data + at + 8 + j * 4));
                }
            }
            at += 8 + count * 4;
        }
        break;
    }
    return pack;
}

const Pack &GetPack(int file)
{
    const auto known = g_minimap.packs.find(file);
    return known != g_minimap.packs.end() ? known->second
                                          : (g_minimap.packs[file] = LoadPack(file));
}

const Palette &GetClut(int file)
{
    const auto known = g_minimap.cluts.find(file);
    if (known != g_minimap.cluts.end())
    {
        return known->second;
    }
    const Bytes data = ReadFile(file);
    Picture picture;
    DecodeTim2(data.data(), data.size(), picture);
    return g_minimap.cluts[file] = std::move(picture.colors);
}

/* One sprite of a layout, as the sheet shows it. */
struct Sprite
{
    int file = 0;                   /* its pack */
    int tex = 0;
    int u = 0;
    int v = 0;
    int w = 0;
    int h = 0;
    /* Where on the floor's map: its corner, size, and turn about its anchor. */
    float x = 0.0f;
    float y = 0.0f;
    float dw = 0.0f;
    float dh = 0.0f;
    float pivot_x = 0.0f;
    float pivot_y = 0.0f;
    int turn = 0;
    uint32_t rgb = 0x808080;        /* the GS's modulate, 0x80 a component as it is */
    int alpha = 0x80;
    uint32_t flags = 0;
    int clut = -1;                  /* the palette file to use for its own */
};

/* Flags of a B2D sprite (B2dDrawSpriteDirect). */
constexpr uint32_t kFlagAdd = 0x10;
constexpr uint32_t kFlagSubtract = 0x20;
constexpr uint32_t kFlagMirrorU = 0x1000;
constexpr uint32_t kFlagMirrorV = 0x2000;

/* The generated image of the sprite's texels in its colours, made the first
 * time; empty when there is none. */
std::string ImageOf(const Sprite &s)
{
    const Pack &pack = GetPack(s.file);
    const auto found = pack.tex.find(s.tex);
    if (found == pack.tex.end() || s.w <= 0 || s.h <= 0 || s.w > 1024 || s.h > 1024)
    {
        return std::string();
    }
    char id[128];
    std::snprintf(id, sizeof(id), "%sminimap_%x_%x_%d_%d_%d_%d_%x_%x_%x_%x",
                  ReiPanRml::kGeneratedPrefix, s.file, s.tex, s.u, s.v, s.w, s.h,
                  (unsigned)s.clut, (unsigned)(s.rgb & 0xffffff), (unsigned)s.alpha,
                  (unsigned)(s.flags & (kFlagAdd | kFlagMirrorU | kFlagMirrorV)));
    const std::string name = id;
    if (ReiPanRml::HasGeneratedImage(name))
    {
        return name;
    }

    const Picture &picture = found->second;
    const Palette *colors = &picture.colors;
    if (s.clut >= 0 && GetClut(s.clut).size() >= colors->size())
    {
        colors = &GetClut(s.clut);
    }
    const bool add = (s.flags & kFlagAdd) != 0;
    Bytes rgba((size_t)s.w * s.h * 4);
    for (int y = 0; y < s.h; y++)
    {
        for (int x = 0; x < s.w; x++)
        {
            const int u = s.u + ((s.flags & kFlagMirrorU) ? s.w - 1 - x : x);
            const int v = s.v + ((s.flags & kFlagMirrorV) ? s.h - 1 - y : y);
            if (u < 0 || v < 0 || u >= picture.w || v >= picture.h)
            {
                continue;
            }
            const uint8_t *from = &(*colors)[picture.index[(size_t)v * picture.w + u] * 4];
            uint8_t *to = &rgba[((size_t)y * s.w + x) * 4];
            const int alpha = std::min(255, from[3] * s.alpha * 2 / 0x80);
            for (int c = 0; c < 3; c++)
            {
                const int lit = std::min(255, from[c] * (int)((s.rgb >> (c * 8)) & 0xff) / 0x80);
                to[c] = (uint8_t)(add ? lit * alpha / 255 : lit);
            }
            to[3] = (uint8_t)(add ? 0 : alpha);
        }
    }
    ReiPanRml::SetGeneratedImage(name, rgba.data(), s.w, s.h, add);
    return name;
}

std::string ToRml(const Sprite &s, float zoom)
{
    const std::string image = ImageOf(s);
    if (image.empty())
    {
        return std::string();
    }
    char turn[128] = "";
    if (s.turn != 0)
    {
        std::snprintf(turn, sizeof(turn),
                      "transform-origin:%.2fdp %.2fdp;transform:rotate(%ddeg);",
                      s.pivot_x * zoom, s.pivot_y * zoom, s.turn);
    }
    char rml[512];
    std::snprintf(rml, sizeof(rml),
                  "<img class=\"art\" src=\"%s\" style=\"left:%.2fdp;top:%.2fdp;"
                  "width:%.2fdp;height:%.2fdp;%s\"/>",
                  image.c_str(), s.x * zoom, s.y * zoom, s.dw * zoom, s.dh * zoom, turn);
    return rml;
}

/* A layout's item as B2dDrawSpriteItem() takes it, `ox`, `oy` its layer's
 * place on the floor's map. */
Sprite FromItem(int file, const B2D_ITEM *item, const B2D_ITEM *parent, int ox, int oy)
{
    const B2D_PART *part = item->part;
    Sprite s;
    s.file = file;
    s.tex = part[B2D_PART_TEX].value;
    s.u = part[B2D_PART_U].value;
    s.v = part[B2D_PART_V].value;
    s.w = part[B2D_PART_W].value;
    s.h = part[B2D_PART_H].value;

    B2D_RECT rect;
    B2dItemGetRect(&rect, item, parent);
    s.x = (float)(rect.x + ox);
    s.y = (float)(rect.y + oy);
    s.dw = (float)rect.w;
    s.dh = (float)rect.h;
    s.pivot_x = s.dw * part[B2D_PART_ANCHORX].value / 1024.0f;
    s.pivot_y = s.dh * part[B2D_PART_ANCHORY].value / 1024.0f;
    s.turn = part[B2D_PART_ROT].value;
    s.alpha = part[B2D_PART_ALPHA].value;
    s.rgb = (uint32_t)part[B2D_PART_RGB].value;
    if (parent != nullptr)
    {
        s.turn += parent->part[B2D_PART_ROT].value;
        s.alpha = s.alpha * parent->part[B2D_PART_ALPHA].value / 0x80;
        s.rgb = B2dRgbaMul(s.rgb, (u_int)parent->part[B2D_PART_RGB].value);
    }
    if (part[B2D_PART_X].keys != nullptr)
    {
        s.flags |= part[B2D_PART_X].keys->flags & (kFlagMirrorU | kFlagMirrorV);
    }
    if (part[B2D_PART_ALPHA].keys != nullptr)
    {
        s.flags |= part[B2D_PART_ALPHA].keys->flags & (kFlagAdd | kFlagSubtract);
    }
    return s;
}

/* A resident item where the pack's layout has it. */
B2D_ITEM Placed(int file, const B2D_ITEM &item)
{
    B2D_ITEM placed = item;
    const auto &items = GetPack(file).items;
    const auto found = items.find(item.id);
    if (found != items.end())
    {
        for (const auto &[part, value] : found->second)
        {
            placed.part[part].value = value;
        }
    }
    return placed;
}

/* Where a layer's own map puts the world's origin: the layers of a floor are
 * each drawn on their own sheet, and this is what lines them up
 * (CMapLayer::SetScroll). */
void Origin(int floor, int layer, int &x, int &y)
{
    const MAP_SNAP_STAT *stat = MapSnapGetStat(floor, layer);
    x = stat != nullptr ? (int)MapSnapWorldToMapX(0.0f, stat) : 0;
    y = stat != nullptr ? (int)MapSnapWorldToMapY(0.0f, stat) : 0;
}

/* Every sprite of the floor the Map screen would show (MapScreenSpriteHook,
 * MapScreenQuadHook): the rooms, the current one over the rest, and the marks
 * over them all. */
std::string BuildSheet(int floor, const MAP_SNAP_ROOM *current)
{
    std::string rooms;
    std::string lit;
    std::string marks;
    CMarkDat *layouts = MapSnapGetMarkDat();
    int base_x;
    int base_y;
    Origin(2, 0, base_x, base_y);

    g_minimap.doors.clear();
    for (int layer = 0; layer < CMARK_LAYER_NUM; layer++)
    {
        const int handle = layouts->GetHandle(floor, layer);
        const int file = layouts->GetPhfNo(floor, layer);
        if (handle < 0 || file < 0 || BpCtlIsDataReady(handle) == 0 ||
            MapSnapGetStat(floor, layer) == nullptr)
        {
            continue;
        }
        int ox;
        int oy;
        Origin(floor, layer, ox, oy);
        ox = base_x - ox;
        oy = base_y - oy;

        std::set<int> seen;         /* the doors this layer is the first to draw */
        for (const B2D_ITEM *next = B2dCtlGetItemList(handle); next != nullptr;
             next = next->next)
        {
            B2D_ITEM placed = Placed(file, *next);
            B2D_ITEM *item = &placed;
            const bool marker =
                item->name != nullptr && std::strcmp(item->name, "R player") == 0;
            if ((item->kind & 0x1f) != 0 || marker || item->part[B2D_PART_ALPHA].value == 0 ||
                !MarkEventIsDrawn(floor, layer, item->id))
            {
                continue;
            }
            const int parent_id = item->part[B2D_PART_PARENT].value;
            const B2D_ITEM *parent = parent_id != -1 ? B2dCtlFindItem(handle, parent_id) : nullptr;
            B2D_ITEM placed_parent;
            if (parent != nullptr)
            {
                placed_parent = Placed(file, *parent);
                parent = &placed_parent;
            }
            if (parent != nullptr && (parent->kind & 0x10) != 0)
            {
                continue;
            }

            Sprite s = FromItem(file, item, parent, ox, oy);
            const int door = MapScreenItemGetDoor(item);
            if (door >= 0)
            {
                if (g_minimap.doors.count(door) != 0 ||
                    !MapSnapCheckItemRect(item, handle, floor, layer))
                {
                    continue;
                }
                seen.insert(door);
                s.rgb = MarkDoorGetRgb(door);
                marks += ToRml(s, kZoom);
                continue;
            }
            if (MapSnapNameIsRsaRex(item->name) &&
                !MapSnapCheckItemRect(item, handle, floor, layer))
            {
                continue;
            }
            const MAP_SNAP_ROOM *row = item->name != nullptr ? MapSnapItemGetRow(item) : nullptr;
            if (row == nullptr)
            {
                marks += ToRml(s, kZoom);
                continue;
            }
            if ((row->flags & MAP_SNAP_FLG_VISITED) == 0 ||
                (row->flags & (MAP_SNAP_FLG_01 | MAP_SNAP_FLG_02)) == 0)
            {
                continue;
            }
            int x = 0;
            int y = 0;
            MarkEventSpecialSprite(floor, layer, item->id, &x, &y, &s.u, &s.v, &s.w, &s.h);
            const int look = (row->flags & MAP_SNAP_FLG_01) == 0 ? MAP_SCREEN_ROOM_PART
                             : row == current                    ? MAP_SCREEN_ROOM_CUR
                                                                 : MAP_SCREEN_ROOM_DONE;
            s.clut = kRoomClut[look];
            s.rgb = kRoomLight;
            (look == MAP_SCREEN_ROOM_CUR ? lit : rooms) += ToRml(s, kZoom);
        }
        g_minimap.doors.insert(seen.begin(), seen.end());
    }
    return rooms + lit + marks;
}

/* The Map screen's own arrow, turning about its anchor. */
void BuildPlayer(int floor)
{
    CMarkDat *layouts = MapSnapGetMarkDat();
    for (int layer = 0; layer < CMARK_LAYER_NUM; layer++)
    {
        const int handle = layouts->GetHandle(floor, layer);
        if (handle < 0 || BpCtlIsDataReady(handle) == 0)
        {
            continue;
        }
        const B2D_ITEM *item = B2dCtlFindItemByName(handle, "R player");
        if (item == nullptr)
        {
            continue;
        }
        Sprite s = FromItem(layouts->GetPhfNo(floor, layer), item, nullptr, 0, 0);
        s.x = -s.pivot_x;
        s.y = -s.pivot_y;
        s.turn = 0;
        s.alpha = 0x80;
        g_minimap.player->SetInnerRML(ToRml(s, kArrowZoom));
        return;
    }
}

/* Everything the sheet's look hangs on, so it is only built again when some of
 * it changed: a room entered, a door unlocked, another floor or world, a mark
 * an event shows. */
uint64_t Fingerprint(int floor, const MAP_SNAP_ROOM *room)
{
    uint64_t hash = 1469598103934665603ull;
    auto mix = [&hash](const void *data, int size) {
        for (int i = 0; i < size; i++)
        {
            hash = (hash ^ ((const uint8_t *)data)[i]) * 1099511628211ull;
        }
    };
    mix(&floor, sizeof(floor));
    mix(&ingame_wrk.b03, sizeof(ingame_wrk.b03));
    mix(&room, sizeof(room));
    void *data = nullptr;
    int size = MapSnapSaveGet(&data);
    mix(data, size);
    size = MarkEventFlagSaveGet(&data);
    mix(data, size);
    const int special = MarkEventIsSpecialRoom();
    mix(&special, sizeof(special));
    for (const int door : g_minimap.doors)
    {
        const uint32_t rgb = MarkDoorGetRgb(door);
        mix(&rgb, sizeof(rgb));
    }
    return hash;
}

/* The sheet moves under the window's middle, where the arrow turns. */
void Place(float x, float y, float turn)
{
    if (!g_minimap.placed || x != g_minimap.x || y != g_minimap.y)
    {
        char value[80];
        std::snprintf(value, sizeof(value), "translate(%.2fdp, %.2fdp)",
                      kWindowW * 0.5f - x * kZoom, kWindowH * 0.5f - y * kZoom);
        g_minimap.sheet->SetProperty("transform", value);
    }
    if (!g_minimap.placed || turn != g_minimap.turn)
    {
        char value[48];
        std::snprintf(value, sizeof(value), "rotate(%.2fdeg)", turn);
        g_minimap.player->SetProperty("transform", value);
    }
    g_minimap.x = x;
    g_minimap.y = y;
    g_minimap.turn = turn;
    g_minimap.placed = true;
}

/* The game's fades cover its own picture, and this is over it: go with them. */
void FollowFade()
{
    const float opacity = 1.0f - (float)std::min<int>(fade_ctrl.alpha, 0x80) / 128.0f;
    if (opacity != g_minimap.opacity)
    {
        char value[24];
        std::snprintf(value, sizeof(value), "%.3f", opacity);
        g_minimap.window->SetProperty("opacity", value);
        g_minimap.opacity = opacity;
    }
}
}

namespace ReiPanRmlMinimap
{
bool Init(Rml::Context *context)
{
    if (context == nullptr)
    {
        return false;
    }
    g_minimap.document = context->LoadDocument(kDocumentPath);
    if (g_minimap.document == nullptr)
    {
        SDL_Log("ReiPan RmlUi: could not load %s", kDocumentPath);
        return false;
    }
    g_minimap.window = g_minimap.document->GetElementById("window");
    g_minimap.sheet = g_minimap.document->GetElementById("sheet");
    g_minimap.player = g_minimap.document->GetElementById("player");
    if (g_minimap.window == nullptr || g_minimap.sheet == nullptr || g_minimap.player == nullptr)
    {
        SDL_Log("ReiPan RmlUi: %s is missing its elements", kDocumentPath);
        g_minimap.document->Close();
        g_minimap = MinimapState();
        return false;
    }
    return true;
}

void Shutdown()
{
    g_minimap = MinimapState();
}

void Frame()
{
    if (g_minimap.visible && !g_minimap.requested)
    {
        g_minimap.document->Hide();
        g_minimap.visible = false;
    }
    g_minimap.requested = false;
}
}

extern "C" void ReiPan_RmlMinimapShow(void)
{
    /* Where the game would not open its Map screen -- a scene playing, the
     * Camera Obscura up -- this has no place either. */
    if (g_minimap.document == nullptr || reipan_config.minimap == 0 || !IsMapEnable())
    {
        return;
    }
    const int floor = MapSnapGetFloor();
    const MAP_SNAP_STAT *base = MapSnapGetStat(2, 0);
    if (floor < 0 || floor >= CMARK_FLOOR_NUM || base == nullptr || !MapSnapIsLoaded())
    {
        return;
    }

    /* Between two rooms, in a doorway, the player is in neither: keep the
     * last. */
    const int world = ingame_wrk.b03;
    const MAP_SNAP_ROOM *room = MapSnapGetWrk()->room;
    if (room == nullptr && floor == g_minimap.floor && world == g_minimap.world)
    {
        room = g_minimap.room;
    }
    if (Fingerprint(floor, room) != g_minimap.shown)
    {
        g_minimap.sheet->SetInnerRML(BuildSheet(floor, room));
        if (floor != g_minimap.floor || world != g_minimap.world)
        {
            BuildPlayer(floor);
        }
        g_minimap.floor = floor;
        g_minimap.world = world;
        g_minimap.room = room;
        /* With the doors the sheet has now. */
        g_minimap.shown = Fingerprint(floor, room);
    }

    const PLYR_WRK *plyr = ingame_wrk.plyr_wrk;
    Place(MapSnapWorldToMapX(plyr->pos[0], base), MapSnapWorldToMapY(plyr->pos[2], base),
          plyr->rot[1] * 180.0f / 3.14159265f + 180.0f);
    FollowFade();

    g_minimap.requested = true;
    if (!g_minimap.visible)
    {
        g_minimap.document->Show(Rml::ModalFlag::None, Rml::FocusFlag::None);
        g_minimap.visible = true;
    }
}
