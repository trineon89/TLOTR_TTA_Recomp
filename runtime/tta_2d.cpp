// The Third Age's 2D on BozoEngine's renderer (render map 3.2): the immediate primitives of LLPrims 0x218910 (legal
// and loading screens, title, menus, effects), drawn natively from the game's own data.
//
// Nothing is read from the packets the game builds (they are built and never sent, tta_render.cpp):
// - the vertices are 0x218910's arguments (positions, colours, texture coordinates as floats), taken to the screen
//   with the matrix the game chose, as its VU0 code does;
// - the material (ALPHA, TEST, PRMODE, TEX0) is the game's draw state, its LLDisSt object DS = *(0x36f850), read only;
// - the texture is the game's texture record, found by where the game placed its group (0x219ca8), and its pixels
//   come from the offline conversion of the player's disc (tools/tta_textures.py), keyed by the record's 64-bit id.
#include "tta_port.h"
#include "bozo/state.h"

#include "tta_addresses.h"
#include "tta_originals.h"

#include "bozo/render/renderer.h"
#include "bozo/render/texture_dump.h"

#include <algorithm>
#include <set>
#include <sstream>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace tta
{
    namespace
    {
        constexpr uint32_t kMask = 0x1ffffffu;

        uint32_t read32(const uint8_t *rdram, uint32_t address)
        {
            uint32_t v;
            std::memcpy(&v, rdram + (address & kMask), 4);
            return v;
        }

        uint64_t read64(const uint8_t *rdram, uint32_t address)
        {
            uint64_t v;
            std::memcpy(&v, rdram + (address & kMask), 8);
            return v;
        }

        uint16_t read16(const uint8_t *rdram, uint32_t address)
        {
            uint16_t v;
            std::memcpy(&v, rdram + (address & kMask), 2);
            return v;
        }

        float readFloat(const uint8_t *rdram, uint32_t address)
        {
            float v;
            std::memcpy(&v, rdram + (address & kMask), 4);
            return v;
        }

        // TTA_2D_TRACE=1: per frame, the primitives drawn and skipped; 2: each primitive.
        int traceLevel()
        {
            static const int level = []
            {
                const char *e = env("TTA_2D_TRACE");
                return e && *e ? std::atoi(e) : 0;
            }();
            return level;
        }

        uint32_t frame(const uint8_t *rdram) { return read32(rdram, addr::frame_counter); }

        // ---- Textures ------------------------------------------------------------------------------------------------
        std::string textureDir()
        {
            const char *e = env("TTA_TEXTURE_DIR");
            return e && *e ? e : TTA_TEXTURE_DIR;
        }

        // The converted pack's index (tools/tta_textures.py): each texture by its id (the first of its variants) and by
        // where it is on the disc, (resource type, index, the group's offset in the resource, record). The UI's groups
        // (apxf resources) reuse small ids (0x1c in 582 images), so their textures are found by place; the texture
        // groups' (txf*) ids are unique.
        // A resource type ("ter ", "txfe": four characters) as a number, for keys compared without memcmp.
        uint32_t typeKey(std::string_view type)
        {
            uint32_t k = 0;
            std::memcpy(&k, type.data(), std::min<size_t>(type.size(), 4u));
            return k;
        }

        struct Index
        {
            std::unordered_map<uint64_t, std::string> byId;
            // By (typeKey, resource index, offset, record): looked up for every record of every texture group the game
            // sends (thousands a frame), so no string in the key (its compares were a tenth of the game thread's time
            // in battles, report 210373).
            std::map<std::tuple<uint32_t, uint32_t, uint32_t, uint32_t>, std::string> byPlace;
            // The ids converted to more than one file, by level (its SCP's name, "E02C03"): id -> the file that level's
            // texture sets hold, the one most of them do when they differ. Levels reuse ids for their own images: Rohan's
            // two sky panels have Eregion's sky's ids (issue #28).
            std::unordered_map<std::string, std::unordered_map<uint64_t, std::string>> byLevel;
            // The same ids by resource ("E03C02", "txfe", 111): its file in that resource. A level's own texture sets also
            // differ (Minas Tirith's troll captain and its other trolls), so the set the game loaded last decides.
            std::map<std::tuple<std::string, std::string, uint32_t>, std::vector<std::pair<uint64_t, std::string>>> byResource;
        };

        const Index &index()
        {
            static const Index idx = []
            {
                Index i;
                FILE *f = std::fopen((textureDir() + "/index.txt").c_str(), "r");
                if (!f)
                {
                    std::fprintf(stderr, "[tta:2d] no texture pack at %s (tools/tta_textures.py)\n", textureDir().c_str());
                    return i;
                }
                char line[512];
                // id -> (level, file) of each record holding it, and its resource
                struct Where
                {
                    std::string level, file, type;
                    uint32_t index;
                };
                std::unordered_map<uint64_t, std::vector<Where>> files;
                while (std::fgets(line, sizeof(line), f))
                {
                    if (line[0] == '#')
                        continue;
                    // id  file/(type,index)  offset  record  psm  w  h  tbp0  tbw  clut  outfile
                    char id[32], where[256], offset[32], record[16], rest[256];
                    if (std::sscanf(line, "%31s %255s %31s %15s %255[^\n]", id, where, offset, record, rest) != 5)
                        continue;
                    const char *last = std::strrchr(rest, ' ');
                    const std::string file = last ? last + 1 : rest;
                    const char *open = std::strrchr(where, '(');
                    char type[8] = {};
                    unsigned resourceIndex = 0;
                    if (!open || std::sscanf(open, "(%7[^,],%u)", type, &resourceIndex) != 2)
                        continue;
                    i.byId.emplace(std::strtoull(id, nullptr, 16), file); // the first of its variants
                    if (std::strlen(type) <= 4) // a resource's type is four characters at most (loadResource)
                        i.byPlace.emplace(std::make_tuple(typeKey(type), static_cast<uint32_t>(resourceIndex),
                                                      static_cast<uint32_t>(std::strtoul(offset, nullptr, 16)),
                                                      static_cast<uint32_t>(std::atoi(record))),
                                      file);
                    // The level: the SCP's name before ".SCP/" (".../E02C03.SCP/(txfe,101)" -> "E02C03").
                    const std::string path = where;
                    const size_t scp = path.find(".SCP/");
                    if (scp != std::string::npos)
                    {
                        const size_t slash = path.rfind('/', scp);
                        files[std::strtoull(id, nullptr, 16)].push_back(
                            {path.substr(slash == std::string::npos ? 0 : slash + 1, scp - (slash == std::string::npos ? 0 : slash + 1)),
                             file, type, static_cast<uint32_t>(resourceIndex)});
                    }
                }
                std::fclose(f);
                for (const auto &[id, where] : files)
                {
                    if (std::all_of(where.begin(), where.end(), [&](const Where &w) { return w.file == where[0].file; }))
                        continue;
                    std::map<std::string, std::map<std::string, int>> counts; // level -> file -> records
                    for (const Where &w : where)
                    {
                        ++counts[w.level][w.file];
                        i.byResource[{w.level, w.type, w.index}].push_back({id, w.file});
                    }
                    for (const auto &[level, byFile] : counts)
                    {
                        const auto most = std::max_element(byFile.begin(), byFile.end(),
                                                           [](const auto &a, const auto &b) { return a.second < b.second; });
                        i.byLevel[level][id] = most->first;
                    }
                }
                return i;
            }();
            return idx;
        }

        // A converted texture by its file in the pack ("TTAX", u16 width, u16 height, u32 flags, u32 0, RGBA with the
        // GS's alpha); null when it cannot be read.
        std::shared_ptr<const bozo::render::Texture> texture(const std::string &file)
        {
            static std::unordered_map<std::string, std::shared_ptr<const bozo::render::Texture>> cache;
            if (auto it = cache.find(file); it != cache.end())
                return it->second;
            std::shared_ptr<bozo::render::Texture> t;
            if (FILE *f = std::fopen((textureDir() + "/" + file).c_str(), "rb"))
            {
                uint8_t header[16];
                if (std::fread(header, 1, 16, f) == 16 && std::memcmp(header, "TTAX", 4) == 0)
                {
                    t = std::make_shared<bozo::render::Texture>();
                    t->width = header[4] | header[5] << 8;
                    t->height = header[6] | header[7] << 8;
                    t->rgba.resize(static_cast<size_t>(t->width) * t->height);
                    if (std::fread(t->rgba.data(), 4, t->rgba.size(), f) != t->rgba.size())
                        t.reset();
                    else
                    {
                        t->key = std::hash<std::string>{}(file) | 1u;
                        t->version = 1;
                        t->asset = true; // the game's own image: texture upscaling and the player's texture pack apply to it
                        bozo::render::TextureDump::instance().note(*t, file); // PS2X_TEXTURE_DUMP: the start of a pack
                    }
                }
                std::fclose(f);
            }
            cache[file] = t;
            return t;
        }

        // The resources the game has loaded (0x1babe8 hands each to its type's loader; the object: +0 payload, +0x1c
        // type, +0x20 index, +0x24 size): their payload's range, type and index, to name the resource a texture group
        // lies in.
        struct Resource
        {
            uint32_t end;
            std::string type;
            uint32_t index;
        };
        std::map<uint32_t, Resource> g_resources; // by payload start
        // Each resource's load, numbered (not in save states: a state loaded starts them all again from a new number).
        uint32_t g_loads = 1, g_stateLoad = 1;
        std::unordered_map<uint32_t, uint32_t> g_loadOf; // payload start -> its load's number

        // The level being played (the map index at 0x35bd0c, tta_debug.cpp's table): textureById takes an id's file from
        // its texture sets. g_textureEpoch changes with it (the 3D batches look their texture up again then).
        const std::unordered_map<uint64_t, std::string> *g_levelVariants = nullptr;
        uint32_t g_mapIndex = ~0u, g_textureEpoch = 1;
        const char *g_levelName = nullptr;
        // Ids with variants -> the file of the texture set loaded last that holds them (loadResource): before the level's.
        std::unordered_map<uint64_t, std::string> g_loadedVariants;
        bool g_variantsFromResources = false; // a state was loaded: variantsFromResources at the next level noted
        void variantsFromResources();

        void noteLevel(const uint8_t *rdram)
        {
            const uint32_t map = read32(rdram, addr::map_index);
            if (map == g_mapIndex)
                return;
            g_mapIndex = map;
            ++g_textureEpoch;
            static const char *const kLevels[14] = {"E98C03", "E98C02", "E01C01", "E01C02", "E01C04", "E02C01", "E99C01",
                                                    "E02C03", "E02C04", "E02C05", "E03C01", "E03C02", "E03C03", "E03C04"};
            static const bool firstOnly = env("TTA_TEXTURE_FIRST_VARIANT") != nullptr; // as before #28, to compare
            const Index &idx = index();
            g_levelName = map < 14 && !firstOnly ? kLevels[map] : nullptr;
            const auto at = g_levelName ? idx.byLevel.find(g_levelName) : idx.byLevel.end();
            g_levelVariants = at == idx.byLevel.end() ? nullptr : &at->second;
            if (g_variantsFromResources)
                variantsFromResources();
        }

        // A texture set loaded (txf*): its ids' files, for those ids that have variants.
        void noteTextureSet(const char *type, uint32_t resourceIndex)
        {
            if (!g_levelName || std::strncmp(type, "txf", 3) != 0)
                return;
            const Index &idx = index();
            const auto it = idx.byResource.find({g_levelName, type, resourceIndex});
            if (it == idx.byResource.end())
                return;
            for (const auto &[id, file] : it->second)
                g_loadedVariants[id] = file;
            ++g_textureEpoch;
            if (traceLevel() >= 2)
                std::printf("[tta:2d] %s (%s,%u): %zu ids with variants\n", g_levelName, type, resourceIndex, it->second.size());
        }

        // After a state is loaded, the texture sets in memory again, in the order they lie (their loads' order is lost).
        void variantsFromResources()
        {
            g_variantsFromResources = false;
            g_loadedVariants.clear();
            for (const auto &[at, r] : g_resources)
                noteTextureSet(r.type.c_str(), r.index);
        }

        void loadResource(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], res = ctx->r[4].uw[0];
            const uint32_t payload = read32(rdram, res), size = read32(rdram, res + 0x24), type = read32(rdram, res + 0x1c);
            const char name[5] = {static_cast<char>(type >> 24), static_cast<char>(type >> 16), static_cast<char>(type >> 8),
                                  static_cast<char>(type), 0};
            // A new resource replaces those whose memory it takes.
            auto it = g_resources.lower_bound(payload);
            if (it != g_resources.begin() && std::prev(it)->second.end > payload)
                --it;
            while (it != g_resources.end() && it->first < payload + size)
                it = g_resources.erase(it);
            g_resources[payload] = {payload + size, name, read32(rdram, res + 0x20)};
            g_loadOf[payload] = ++g_loads;
            noteLevel(rdram);
            noteTextureSet(name, read32(rdram, res + 0x20));
            if (traceLevel() >= 4 || env("TTA_RES_TRACE"))
                std::printf("[tta:res] frame %u: %s %u at %x, %x bytes\n", frame(rdram), name, read32(rdram, res + 0x20),
                            payload, size);
            orig::load_resource(rdram, ctx, rt);
            ctx->pc = ra;
        }

        // Where the game placed its textures: a group's records carry their TBP0 relocated to the group's VRAM base when
        // the group is uploaded (0x219ca8); (TBP0, PSM) -> the record's id and its converted file ("": none).
        struct Placed
        {
            uint64_t id;
            std::string file;
            uint32_t logWidth, logHeight; // the record's size (+0x3f, +0x40)
            std::shared_ptr<const bozo::render::Texture> live; // an image the game builds in EE memory (the text canvas)
        };
        std::map<std::pair<uint32_t, uint32_t>, Placed> g_placed;

        // Save states: what the game told the port once. The resources it loaded and where it placed its converted
        // textures go into the state; the live ones (the text canvas, the water layer) are rebuilt when the game sends
        // them again, so a load keeps the ones this run has.
        void io(bozo::state::Archive &a, Resource &r) { bozo::state::fields(a, r.end, r.type, r.index); }
        struct PlacedFile
        {
            uint64_t id = 0;
            std::string file;
            uint32_t logWidth = 0, logHeight = 0;
        };
        void io(bozo::state::Archive &a, PlacedFile &p) { bozo::state::fields(a, p.id, p.file, p.logWidth, p.logHeight); }

        // The game's off-screen targets by FBP: the renderer's auxiliary target (1..7) and the size drawn into it.
        struct Target
        {
            uint8_t index = 0;
            float width = 0.0f, height = 0.0f;
        };
        std::map<uint32_t, Target> g_targets;
        uint32_t g_frameFbp = 0; // the frame buffer the scene is drawn into this frame (0 or kSecondFbp)

        uint8_t targetFor(uint32_t fbp)
        {
            auto &t = g_targets[fbp];
            if (!t.index)
            {
                uint8_t used = 0;
                for (const auto &[k, v] : g_targets)
                    used = std::max(used, v.index);
                if (used >= 7)
                    return 0;
                t.index = static_cast<uint8_t>(used + 1);
            }
            return t.index;
        }

        // 0x2c80e8: sends the UI's text canvas (EA Apt's text manager TM = *(0x37c490), canvas S = TM+0x18: +0 width,
        // +4 height, +8 TBP, +0x20 pitch, +0x2c the pixels) and its palette, CBP = TBP - 0x10 (ui_spec 1). The canvas is
        // plain 8-bit linear memory the game's font rasteriser (0x2fb040) fills, its palette (i << 24) | 0xbfbfbf: each
        // byte is the text's coverage over grey. Natively it becomes an RGBA texture placed where the game put it.
        void uploadCanvas(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            orig::apt_text_canvas(rdram, ctx, rt);
            ctx->pc = ra;
            const uint32_t s = read32(rdram, addr::apt_text_manager) + 0x18;
            const uint32_t width = read32(rdram, s), height = read32(rdram, s + 4), tbp = read32(rdram, s + 8) & 0x3fffu;
            const uint32_t pitch = read32(rdram, s + 0x20);
            uint32_t pixels = read32(rdram, s + 0x2c);
            if (width == 0 || height == 0 || width > 1024 || height > 1024 || pitch < width)
                return;
            if (pixels < 0x100000u || pixels >= 0x2000000u) // inline rather than a pointer
                pixels = s + 0x2c;
            // The game re-sends the canvas when it switches the UI slot back to it, mostly unchanged: the same pixels keep
            // the same texture (a 1 MB rebuild and upload each time showed in the battle's profile). The rows are
            // compared where they lie, in blocks the compiler vectorises: copied out and compared with the C library's
            // memcmp, a few 256 KB canvases a frame were a tenth of the game thread in battles (report 210373).
            static std::vector<uint8_t> lastPixels;
            static std::shared_ptr<const bozo::render::Texture> lastTexture;
            static uint32_t lastWidth = 0, lastHeight = 0;
            const auto row = [&](uint32_t y) { return rdram + ((pixels + y * pitch) & kMask); };
            const auto same = [&]
            {
                if (!lastTexture || width != lastWidth || height != lastHeight)
                    return false;
                for (uint32_t y = 0; y < height; ++y)
                {
                    const uint8_t *a = row(y), *b = lastPixels.data() + static_cast<size_t>(y) * width;
                    uint32_t x = 0;
                    for (; x + 64u <= width; x += 64u)
                    {
                        uint64_t wa[8], wb[8], diff = 0;
                        std::memcpy(wa, a + x, 64);
                        std::memcpy(wb, b + x, 64);
                        for (int i = 0; i < 8; ++i)
                            diff |= wa[i] ^ wb[i];
                        if (diff)
                            return false;
                    }
                    for (; x < width; ++x)
                        if (a[x] != b[x])
                            return false;
                }
                return true;
            };
            if (same())
            {
                uint32_t lw = 0, lh = 0;
                while ((1u << lw) < width)
                    ++lw;
                while ((1u << lh) < height)
                    ++lh;
                g_placed[{tbp, 0x13u}] = Placed{0, {}, lw, lh, lastTexture};
                return;
            }
            lastPixels.resize(static_cast<size_t>(width) * height);
            for (uint32_t y = 0; y < height; ++y)
                std::memcpy(lastPixels.data() + static_cast<size_t>(y) * width, row(y), width);
            lastWidth = width;
            lastHeight = height;
            static uint64_t version = 0;
            auto t = std::make_shared<bozo::render::Texture>();
            t->width = width;
            t->height = height;
            t->rgba.resize(static_cast<size_t>(width) * height);
            for (uint32_t y = 0; y < height; ++y)
            {
                const uint8_t *src = row(y);
                for (uint32_t x = 0; x < width; ++x)
                    t->rgba[static_cast<size_t>(y) * width + x] = (static_cast<uint32_t>(src[x]) << 24) | 0xbfbfbfu;
            }
            t->key = 0x7474615465787443ull; // "ttaTextC"
            t->version = ++version;
            uint32_t lw = 0, lh = 0;
            while ((1u << lw) < width)
                ++lw;
            while ((1u << lh) < height)
                ++lh;
            lastTexture = t;
            g_placed[{tbp, 0x13u}] = Placed{0, {}, lw, lh, std::move(t)};
        }

        // 0x2221c8(CLUT, pixels, width, height): the type-19 water module's second layer (0x222fd0, the mist banks'
        // world-mapped sheet) sends an EE-memory T8 image (0x3fef00, filled from the scratchpad by 0x21c4xx) with its
        // 256-colour CLUT (0x3ba300, grey with an alpha ramp the game cycles every frame) into the UI's VRAM slot: CLUT at
        // CBP = *(*(0x35d58c)), pixels at TBP = CBP + 0x10 (0x403808 holds the same TEX0 fields), the place the text
        // canvas uses later in the frame. Natively the image becomes an RGBA texture at that place each time the game
        // sends it, as the canvas does; without it the layer drew whatever UI texture was last placed there (a white sheet
        // at the battle's waterfall). The CLUT is in CSM1 order (entries 8-15 and 16-23 of each 32 swapped).
        void uploadWaterLayer(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], clut = ctx->r[4].uw[0], pixels = ctx->r[5].uw[0];
            const uint32_t width = ctx->r[6].uw[0], height = ctx->r[7].uw[0];
            orig::water_layer_upload(rdram, ctx, rt);
            ctx->pc = ra;
            if (width == 0 || height == 0 || width > 1024 || height > 1024 || env("TTA_NO_WATER_LAYER"))
                return;
            const uint32_t tbp = (read32(rdram, read32(rdram, addr::ui_vram_slot)) + 0x10u) & 0x3fffu;
            uint32_t palette[256];
            for (uint32_t i = 0; i < 256; ++i)
            {
                const uint32_t stored = (i & ~0x18u) | ((i & 0x08u) << 1) | ((i & 0x10u) >> 1);
                palette[i] = read32(rdram, clut + stored * 4u);
            }
            static uint64_t version = 0;
            auto t = std::make_shared<bozo::render::Texture>();
            t->width = width;
            t->height = height;
            t->rgba.resize(static_cast<size_t>(width) * height);
            const uint8_t *src = rdram + (pixels & kMask);
            for (size_t i = 0; i < t->rgba.size(); ++i)
                t->rgba[i] = palette[src[i]];
            if (env("TTA_MIST_TRACE") && frame(rdram) % 30 == 0)
            {
                size_t nonzero = 0;
                for (size_t i = 0; i < t->rgba.size(); ++i)
                    nonzero += src[i] != 0;
                std::printf("[tta:water] frame %u: %ux%u at TBP %x, %zu non-zero texels, palette[0] %08x [128] %08x\n", frame(rdram),
                            width, height, tbp, nonzero, palette[0], palette[128]);
            }
            t->key = 0x7474615761746572ull; // "ttaWater"
            t->version = ++version;
            uint32_t lw = 0, lh = 0;
            while ((1u << lw) < width)
                ++lw;
            while ((1u << lh) < height)
                ++lh;
            g_placed[{tbp, 0x13u}] = Placed{0, {}, lw, lh, std::move(t)};
        }

        // 0x219ca8(group): sends a texture group to GS memory for the draws that follow (the game re-sends a group
        // before the objects that use it). Natively nothing is sent: the group's records say where each texture now is.
        void uploadGroup(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], group = ctx->r[4].uw[0];
            orig::texture_group_upload(rdram, ctx, rt);
            noteLevel(rdram);
            const uint32_t records = read32(rdram, group + 0x20), count = read16(rdram, group + 0x12);
            // The resource holding the group (the loading screen's is in the executable: none).
            const Resource *resource = nullptr;
            uint32_t offset = 0;
            if (auto it = g_resources.upper_bound(group); it != g_resources.begin())
            {
                --it;
                if (group < it->second.end)
                {
                    resource = &it->second;
                    offset = group - it->first;
                }
            }
            const Index &idx = index();
            for (uint32_t i = 0; i < count && i < 4096; ++i)
            {
                const uint32_t r = records + i * 0x50;
                Placed placed{read64(rdram, r), {}, rdram[(r + 0x3f) & kMask], rdram[(r + 0x40) & kMask], nullptr};
                if (resource)
                    if (auto at = idx.byPlace.find({typeKey(resource->type), resource->index, offset, i}); at != idx.byPlace.end())
                        placed.file = at->second;
                if (placed.file.empty())
                    if (auto at = idx.byId.find(placed.id); at != idx.byId.end())
                        placed.file = at->second;
                if (traceLevel() >= 3)
                    std::printf("[tta:2d] group %x (%s %u +%x) record %u at TBP0 %x PSM %x: id %016llx -> %s\n", group,
                                resource ? resource->type.c_str() : "-", resource ? resource->index : 0, offset, i,
                                read16(rdram, r + 0x10), rdram[(r + 0x3c) & kMask],
                                static_cast<unsigned long long>(placed.id), placed.file.empty() ? "none" : placed.file.c_str());
                g_placed[{read16(rdram, r + 0x10), rdram[(r + 0x3c) & kMask]}] = std::move(placed);
            }
            ctx->pc = ra;
        }

        // ---- Primitives ----------------------------------------------------------------------------------------------
        uint32_t g_frameSeen = 0, g_drawn = 0, g_skipped = 0;

        // The overlay's draws of the frame so far, held (tta_port.h, hudIntoFrame / releaseOverlay).
        struct HeldOverlay
        {
            bozo::render::Material material;
            std::vector<bozo::render::Vertex> triangles;
            std::shared_ptr<const bozo::render::Texture> texture;
        };
        std::vector<HeldOverlay> g_held;
        size_t g_heldCount = 0; // the entries in use (kept allocated from frame to frame)

        void holdOverlay(const bozo::render::Material &material, std::vector<bozo::render::Vertex> &&triangles,
                         std::shared_ptr<const bozo::render::Texture> texture)
        {
            static const bool direct = env("TTA_HUD_OVER_ALL") != nullptr;
            if (direct)
            {
                (flushDraws(), bozo::render::Renderer::instance()).drawOverlay(material, triangles.data(),
                                                                               static_cast<uint32_t>(triangles.size()), texture);
                return;
            }
            if (g_heldCount == g_held.size())
                g_held.emplace_back();
            HeldOverlay &h = g_held[g_heldCount++];
            h.material = material;
            h.triangles = std::move(triangles);
            h.texture = std::move(texture);
            g_overlayHeld = true;
        }

        void count(const uint8_t *rdram, bool drawn)
        {
            if (traceLevel() < 1)
                return;
            if (frame(rdram) != g_frameSeen)
            {
                if (g_drawn || g_skipped)
                    std::printf("[tta:2d] frame %u: %u drawn, %u skipped\n", g_frameSeen, g_drawn, g_skipped);
                g_frameSeen = frame(rdram);
                g_drawn = g_skipped = 0;
            }
            ++(drawn ? g_drawn : g_skipped);
        }

        // The matrix 0x218910 takes its points with (P+0x90): 0 the object's own (P+0x40), 2 the render context's
        // screen matrix (RC+0x2e0), else its view matrix (RC+0x60); RC = **(0x36f350). Four columns of four floats.
        uint32_t matrixAddress(const uint8_t *rdram, uint32_t p)
        {
            const uint8_t mode = rdram[(p + 0x90) & kMask];
            if (mode == 0)
                return p + 0x40;
            const uint32_t rc = read32(rdram, read32(rdram, addr::render_context));
            // 0x218910 (0x2189cc): mode 2 the camera's projection RC+0x60, any other the object's matrix RC+0x2e0 (local
            // to screen, as 0x210d10 builds it from RC+0x20). The light beams (0x236218) set mode 1 with their points in
            // the emitting bone's frame; projected by RC+0x60 they started at the camera (issues #42, #43).
            if (env("TTA_2D_MODES_SWAPPED"))
                return rc + (mode == 2 ? 0x2e0 : 0x60);
            return rc + (mode == 2 ? 0x60 : 0x2e0);
        }

        // 0x218910 LLPrims_Draw(prim, xyz, rgba, st, n): n points (float4 each) with optional colours (float4, 1.0 =
        // 255; none: P+0xc0) and texture coordinates (float4: s, t), as primitive `prim` (the GS's types: 3 triangles,
        // 4 strip, 5 fan, 6 sprites). The game's own code still runs (its buffers stay as it keeps them).
        void drawImmediate(uint8_t *rdram, uint32_t ra, uint32_t type, uint32_t xyz, uint32_t rgba, uint32_t st,
                           uint32_t n, uint32_t p, const float m[16], uint32_t adcMask = 0, bool guardBand = false);

        // A vertex between two (x, y, u, v and each colour byte interpolated).
        bozo::render::Vertex lerp(const bozo::render::Vertex &a, const bozo::render::Vertex &b, float t)
        {
            bozo::render::Vertex r = a;
            r.x = a.x + (b.x - a.x) * t;
            r.y = a.y + (b.y - a.y) * t;
            r.z = a.z + (b.z - a.z) * t;
            r.u = a.u + (b.u - a.u) * t;
            r.v = a.v + (b.v - a.v) * t;
            r.q = a.q + (b.q - a.q) * t;
            uint32_t c = 0;
            for (int k = 0; k < 4; ++k)
            {
                const float ca = static_cast<float>((a.rgba >> (k * 8)) & 0xffu), cb = static_cast<float>((b.rgba >> (k * 8)) & 0xffu);
                c |= static_cast<uint32_t>(ca + (cb - ca) * t + 0.5f) << (k * 8);
            }
            r.rgba = c;
            return r;
        }

        // EA Apt's masks: shapes drawn with every colour channel masked (FBMSK 0xffffffff) write only depth; the masked
        // content follows with ZTST GEQUAL / GREATER and lands only inside them. A full-screen mask draw starts a new
        // mask (it resets the depth). Natively: the mask's triangles, and the content cut to their union.
        std::vector<bozo::render::Vertex> g_mask;
        uint32_t g_maskFrame = 0;

        // The part of triangle (a, b, c) inside the convex triangle m.
        void clipToTriangle(const bozo::render::Vertex *tri, const bozo::render::Vertex *m, std::vector<bozo::render::Vertex> &out)
        {
            std::vector<bozo::render::Vertex> poly(tri, tri + 3), next;
            const float area = (m[1].x - m[0].x) * (m[2].y - m[0].y) - (m[1].y - m[0].y) * (m[2].x - m[0].x);
            if (area == 0.0f)
                return;
            const float sign = area > 0 ? 1.0f : -1.0f;
            for (int e = 0; e < 3 && !poly.empty(); ++e)
            {
                const auto &p0 = m[e], &p1 = m[(e + 1) % 3];
                const auto side = [&](const bozo::render::Vertex &v)
                { return sign * ((p1.x - p0.x) * (v.y - p0.y) - (p1.y - p0.y) * (v.x - p0.x)); };
                next.clear();
                for (size_t i = 0; i < poly.size(); ++i)
                {
                    const auto &a = poly[i], &b = poly[(i + 1) % poly.size()];
                    const float da = side(a), db = side(b);
                    if (da >= 0)
                    {
                        next.push_back(a);
                        if (db < 0)
                            next.push_back(lerp(a, b, da / (da - db)));
                    }
                    else if (db >= 0)
                        next.push_back(lerp(a, b, da / (da - db)));
                }
                poly.swap(next);
            }
            for (size_t i = 2; i < poly.size(); ++i)
                out.insert(out.end(), {poly[0], poly[i - 1], poly[i]});
        }

        std::vector<bozo::render::Vertex> clipToMask(const std::vector<bozo::render::Vertex> &in)
        {
            std::vector<bozo::render::Vertex> out;
            for (size_t t = 0; t + 2 < in.size(); t += 3)
                for (size_t m = 0; m + 2 < g_mask.size(); m += 3)
                    clipToTriangle(&in[t], &g_mask[m], out);
            return out;
        }

        // Triangles cut to the rectangle [x0, x1) x [y0, y1) (Sutherland-Hodgman per triangle, then fanned again).
        std::vector<bozo::render::Vertex> clipTriangles(const std::vector<bozo::render::Vertex> &in, float x0, float y0, float x1,
                                                        float y1)
        {
            std::vector<bozo::render::Vertex> out, poly, next;
            for (size_t t = 0; t + 2 < in.size(); t += 3)
            {
                poly.assign(in.begin() + static_cast<std::ptrdiff_t>(t), in.begin() + static_cast<std::ptrdiff_t>(t) + 3);
                for (int edge = 0; edge < 4 && !poly.empty(); ++edge)
                {
                    const auto inside = [&](const bozo::render::Vertex &v)
                    { return edge == 0 ? v.x >= x0 : edge == 1 ? v.x <= x1 : edge == 2 ? v.y >= y0 : v.y <= y1; };
                    const auto cut = [&](const bozo::render::Vertex &a, const bozo::render::Vertex &b)
                    {
                        const float da = edge == 0 ? a.x - x0 : edge == 1 ? x1 - a.x : edge == 2 ? a.y - y0 : y1 - a.y;
                        const float db = edge == 0 ? b.x - x0 : edge == 1 ? x1 - b.x : edge == 2 ? b.y - y0 : y1 - b.y;
                        return lerp(a, b, da / (da - db));
                    };
                    next.clear();
                    for (size_t i = 0; i < poly.size(); ++i)
                    {
                        const auto &a = poly[i], &b = poly[(i + 1) % poly.size()];
                        if (inside(a))
                        {
                            next.push_back(a);
                            if (!inside(b))
                                next.push_back(cut(a, b));
                        }
                        else if (inside(b))
                            next.push_back(cut(a, b));
                    }
                    poly.swap(next);
                }
                for (size_t i = 2; i < poly.size(); ++i)
                    out.insert(out.end(), {poly[0], poly[i - 1], poly[i]});
            }
            return out;
        }

        void primitive(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            const uint32_t type = ctx->r[4].uw[0] & 0xffu, xyz = ctx->r[5].uw[0], rgba = ctx->r[6].uw[0],
                           st = ctx->r[7].uw[0], n = ctx->r[8].uw[0];
            const uint32_t p = read32(rdram, addr::prims_state);
            float m[16];
            const uint32_t at = matrixAddress(rdram, p);
            for (int i = 0; i < 16; ++i)
                m[i] = readFloat(rdram, at + i * 4);
            orig::prims_draw(rdram, ctx, rt);
            ctx->pc = ra;
            drawImmediate(rdram, ra, type, xyz, rgba, st, n, p, m, 0, true);
        }

        // 0x218fb8(prim, xyz, adc mask, rgba, st, n): the same immediate primitive for EA Apt's shapes and bitmaps (0x2c9a08:
        // the title, menus, HUD), its arrays at 0x418610 (xyz) and 0x418810 (st), the same matrix choice.
        void strip(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            const uint32_t type = ctx->r[4].uw[0] & 0xffu, xyz = ctx->r[5].uw[0], rgba = ctx->r[7].uw[0],
                           st = ctx->r[8].uw[0], n = ctx->r[9].uw[0], adcMask = ctx->r[6].uw[0]; // bit i: vertex i closes no triangle
            const uint32_t p = read32(rdram, addr::prims_state);
            float m[16];
            const uint32_t at = matrixAddress(rdram, p);
            for (int i = 0; i < 16; ++i)
                m[i] = readFloat(rdram, at + i * 4);
            orig::prims_strip(rdram, ctx, rt);
            ctx->pc = ra;
            drawImmediate(rdram, ra, type, xyz, rgba, st, n, p, m, adcMask);
        }

        void drawImmediate(uint8_t *rdram, uint32_t ra, uint32_t type, uint32_t xyz, uint32_t rgba, uint32_t st,
                           uint32_t n, uint32_t p, const float m[16], uint32_t adcMask, bool guardBand)
        {
            if (traceLevel() >= 6)
            {
                const uint32_t ds = read32(rdram, addr::draw_state);
                std::printf("[tta:2d] prim %x from %x: DS+0x6a0 %llx +0x6b0 %llx +0x6c0 %llx\n", type, ra,
                            static_cast<unsigned long long>(read64(rdram, ds + 0x6a0)),
                            static_cast<unsigned long long>(read64(rdram, ds + 0x6b0)),
                            static_cast<unsigned long long>(read64(rdram, ds + 0x6c0)));
            }
            // prim: the GS PRIM bits the caller passes (type in 0-2; IIP 8, TME 0x10, FGE 0x20, ABE 0x40).
            const uint32_t prim = type;
            type = prim & 7u;
            if (n == 0 || n > 4096 || type < 3 || type > 6)
                return count(rdram, false);

            // The draw state (context 1 block at DS+0x100; PRMODE at DS+0x6b0: ABE 0x40, TME 0x10).
            const uint32_t ds = read32(rdram, addr::draw_state);
            const uint64_t prmode = read64(rdram, ds + 0x6b0), alpha = read64(rdram, ds + 0x100),
                           test = read64(rdram, ds + 0x140), frameReg = read64(rdram, ds + 0x150),
                           tex0 = read64(rdram, ds + 0x1a0);
            const bool textured = (prmode & 0x10u) != 0, blended = (prmode & 0x40u) != 0;
            // Only the displayed frame, double-buffered at FBP 0 and kSecondFbp (NTSC: 512 x 448 x 4 bytes = 0x70 pages): the
            // off-screen targets (FBP 0x1c0: the menus' blurred background) are not drawn yet.
            const uint32_t fbp = frameReg & 0x1ffu;
            // Off-screen targets (FBP 0x1c0: the screen filters' 256 x 256 image, 0x1c0d34 .. 0x1ce4d4; the menus' blurred
            // background) are the renderer's auxiliary targets 1..7, one per FBP, FBW x 64 wide and as tall as the scissor;
            // the game draws into them through a window centred on 2048 (seen in a PCSX2 GS dump). TTA_NO_TARGETS=1 drops
            // them as before.
            uint8_t target = 0;
            float targetWidth = 0.0f, targetHeight = 0.0f;
            if (!isFrameBuffer(fbp))
            {
                if (traceLevel() >= 2)
                    std::printf("[tta:2d] frame %u: target FBP %x (FBW %u PSM %x) type %u n %u from %x tex %d TBP0 %x\n",
                                frame(rdram), static_cast<uint32_t>(frameReg & 0x1ffu),
                                static_cast<uint32_t>((frameReg >> 16) & 0x3fu), static_cast<uint32_t>((frameReg >> 24) & 0x3fu),
                                type, n, ra, textured ? 1 : 0, static_cast<uint32_t>(tex0 & 0x3fffu));
                if (env("TTA_NO_TARGETS"))
                    return count(rdram, false);
                target = targetFor(fbp);
                if (!target)
                    return count(rdram, false);
                const uint64_t scissor = read64(rdram, ds + 0x110);
                targetWidth = static_cast<float>(((frameReg >> 16) & 0x3fu) * 64u);
                targetHeight = static_cast<float>(((scissor >> 48) & 0x7ffu) + 1u);
                if (targetWidth <= 0.0f || targetHeight <= 1.0f)
                    return count(rdram, false);
                (flushDraws(), bozo::render::Renderer::instance()).setTargetSize(target, static_cast<uint16_t>(targetWidth),
                                                                 static_cast<uint16_t>(targetHeight));
            }
            // The movie's sprites (0x22b050) draw the picture the backdrop already shows.
            if (ra == addr::ret_movie_sprite)
                return count(rdram, false);
            // FRAME's FBMSK (its upper word): a draw that writes no colour channel only writes the alpha the game masks
            // with (EA Apt's masks): nothing to show.
            const bool alphaOnly = ((frameReg >> 32) & 0xffffffu) == 0xffffffu;

            std::vector<bozo::render::Vertex> points(n);
            std::vector<float> pointW(n, 1.0f); // each vertex's clip w (behind the camera when <= 0)
            std::vector<uint8_t> pointOut(n, 0); // outside the GS's drawing space (0x218910's guard band)
            if (static int shown = 0; env("TTA_MODE1_PROBE") && rdram[(p + 0x90) & kMask] == 1 && shown < 2)
            {
                ++shown;
                const uint32_t rc = read32(rdram, read32(rdram, addr::render_context));
                std::printf("[tta:mode1] from %x: point (%g %g %g %g)\n  m:", ra, readFloat(rdram, xyz), readFloat(rdram, xyz + 4),
                            readFloat(rdram, xyz + 8), readFloat(rdram, xyz + 12));
                for (int i = 0; i < 16; ++i)
                    std::printf(" %g", m[i]);
                std::printf("\n  RC+0x2e0:");
                for (int i = 0; i < 16; ++i)
                    std::printf(" %g", readFloat(rdram, rc + 0x2e0 + i * 4));
                std::printf("\n  RC+0x1a0:");
                for (int i = 0; i < 16; ++i)
                    std::printf(" %g", readFloat(rdram, rc + 0x1a0 + i * 4));
                std::printf("\n  P+0x40:");
                for (int i = 0; i < 16; ++i)
                    std::printf(" %g", readFloat(rdram, p + 0x40 + i * 4));
                std::printf("\n");
            }
            // A depth-tested primitive (TEST_1: ZTE with ZTST GEQUAL / GREATER) is part of the 3D scene: the effects'
            // strips (sword trails 0x23b988, light beams 0x236218, the particles' 0x2311f8 ..), sent with the scene's
            // TEST 0x5000a / 0x5080a; EA Apt's HUD and menus draw with Z ALWAYS (0x3080a, 0x3001b). Those go into the
            // 3D frame, depth-tested at their projected Z, instead of the overlay (over everything, past the screen
            // filters). EA Apt (its code at 0x2c0000 .. 0x310000: 0x2ca698, 0x2ca3ec, 0x305330) sometimes draws with the
            // scene's TEST still set (0x5080a in a battle), its Z no depth of the scene: it stays the overlay.
            // TTA_EFFECTS_IN_OVERLAY=1 for the old way.
            const uint32_t zTest = (test >> 17) & 3u;
            const bool apt = ra >= addr::range_apt_begin && ra < addr::range_apt_end;
            const bool sceneEffect = ((test >> 16) & 1u) && zTest >= 2u && !apt && !env("TTA_EFFECTS_IN_OVERLAY");
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint32_t a = xyz + i * 16;
                const float v[4] = {readFloat(rdram, a), readFloat(rdram, a + 4), readFloat(rdram, a + 8),
                                    readFloat(rdram, a + 12)};
                float r[4];
                for (int c = 0; c < 4; ++c)
                    r[c] = m[c] * v[0] + m[4 + c] * v[1] + m[8 + c] * v[2] + m[12 + c] * v[3];
                pointW[i] = r[3];
                if (r[3] != 1.0f && r[3] != 0.0f)
                    for (int c = 0; c < 3; ++c)
                        r[c] /= r[3];
                // TTA_2D_POINTS=<caller, hex>: that caller's points, in and out (debugging; the first 400, from game frame
                // TTA_2D_POINTS_FROM on).
                if (static const uint32_t pointsOf = [] { const char *e = env("TTA_2D_POINTS"); return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 16)) : 0u; }();
                    pointsOf == ra)
                    if (static int told = 0; frame(rdram) >= static_cast<uint32_t>(std::atoi(env("TTA_2D_POINTS_FROM") ? env("TTA_2D_POINTS_FROM") : "0")) && told++ < 400)
                    {
                        if (i == 0)
                        {
                            std::printf("[tta:points] m:");
                            for (int k = 0; k < 16; ++k)
                                std::printf(" %g", m[k]);
                            std::printf("\n");
                        }
                        std::printf("[tta:points] frame %u from %x mode %u: %u/%u in (%g %g %g %g) out (%g %g %g w %g)\n", frame(rdram), ra,
                                    rdram[(p + 0x90) & kMask], i, n, v[0], v[1], v[2], v[3], r[0], r[1], r[2], r[3]);
                    }
                bozo::render::Vertex &out = points[i];
                out.x = r[0];
                out.y = r[1];
                // 0x218910's guard band (VCLIP of x / 2048 - 1, y / 2048 - 1 and z - 1 against 1, flags x+ x- y+ y- z-):
                // a point outside x, y 0 .. 4096 or below Z 0 sets the ADC bit of the vertices that would close a
                // triangle with it, so the GS draws none of those (see unseen below).
                pointOut[i] = !(r[0] >= 0.0f && r[0] <= 4096.0f && r[1] >= 0.0f && r[1] <= 4096.0f && !(r[2] < 0.0f));
                out.z = sceneEffect ? r[2] : 0.0f; // GS Z (the projection's z / w)
                if (st)
                {
                    out.u = readFloat(rdram, st + i * 16);
                    out.v = readFloat(rdram, st + i * 16 + 4);
                }
                const uint32_t c = rgba ? rgba + i * 16 : p + 0xc0;
                uint32_t packed = 0;
                for (int k = 0; k < 4; ++k)
                {
                    const float f = readFloat(rdram, c + k * 4) * 255.0f;
                    const int32_t b = static_cast<int32_t>(f); // the game's VFTOI0: truncated
                    packed |= static_cast<uint32_t>(b < 0 ? 0 : b > 255 ? 255 : b) << (k * 8);
                }
                out.rgba = packed;
            }

            if (traceLevel() >= 8)
            {
                float bx0 = 1e9f, by0 = 1e9f, bx1 = -1e9f, by1 = -1e9f;
                for (const auto &q : points)
                {
                    bx0 = std::fmin(bx0, q.x);
                    by0 = std::fmin(by0, q.y);
                    bx1 = std::fmax(bx1, q.x);
                    by1 = std::fmax(by1, q.y);
                }
                std::printf("[tta:mask] frame %u from %x type %u n %u FBMSK %08x TEST %llx ALPHA %llx PRMODE %llx tex %d "
                            "(%.0f,%.0f)-(%.0f,%.0f) rgba %08x\n",
                            frame(rdram), ra, type, n, static_cast<uint32_t>(frameReg >> 32),
                            static_cast<unsigned long long>(test), static_cast<unsigned long long>(alpha),
                            static_cast<unsigned long long>(prmode), textured ? 1 : 0, bx0, by0, bx1, by1, points[0].rgba);
            }
            const bool fullScreenMask = alphaOnly && [&]
            {
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (const auto &q : points)
                {
                    x0 = std::fmin(x0, q.x);
                    y0 = std::fmin(y0, q.y);
                    x1 = std::fmax(x1, q.x);
                    y1 = std::fmax(y1, q.y);
                }
                return x0 <= 1793.0f && y0 <= kScreenTop + 1.0f && x1 >= 2303.0f && y1 >= kScreenBottom - 1.0f;
            }();
            if (frame(rdram) != g_maskFrame)
            {
                g_mask.clear();
                g_maskFrame = frame(rdram);
            }
            if (fullScreenMask)
                g_mask.clear();
            // 0x1c1d34 clears the frame's alpha before each highlight (tta_port.h, kHighlightMask): the mask image too.
            if (fullScreenMask && ra == addr::ret_highlight_clear && highlightMaskWanted())
            {
                bozo::render::Material clear = highlightMaskMaterial(bozo::render::Material{});
                clear.depthTest = false;
                const bozo::render::Vertex corner[4] = {{1792.0f, kScreenTop, 0.0f}, {2304.0f, kScreenTop, 0.0f},
                                                        {1792.0f, kScreenBottom, 0.0f}, {2304.0f, kScreenBottom, 0.0f}};
                bozo::render::Vertex quad[6] = {corner[0], corner[1], corner[2], corner[1], corner[3], corner[2]};
                for (auto &q : quad)
                    q.rgba = 0;
                static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                (flushDraws(), bozo::render::Renderer::instance()).draw(clear, identity, quad, 6u);
            }
            const uint32_t ztest = (test >> 16) & 7u; // ZTE bit 16, ZTST bits 17-18
            const bool masked = !alphaOnly && (ztest & 1u) && ((ztest >> 1) == 2u || (ztest >> 1) == 3u) && !g_mask.empty();

            // An opaque untextured sprite over the whole screen is the frame's clear (0x211de4 at each frame's start):
            // the window's clear colour, not a draw over the movie's backdrop.
            if (type == 6 && !textured && !blended && n == 2)
            {
                const float x0 = std::fmin(points[0].x, points[1].x), x1 = std::fmax(points[0].x, points[1].x);
                const float y0 = std::fmin(points[0].y, points[1].y), y1 = std::fmax(points[0].y, points[1].y);
                if (x0 <= 1792.0f + 1.0f && y0 <= kScreenTop + 1.0f && x1 >= 2304.0f - 1.0f && y1 >= kScreenBottom - 1.0f)
                {
                    (flushDraws(), bozo::render::Renderer::instance()).setClearColour(points[1].rgba & 0xffffffu);
                    return count(rdram, false);
                }
            }

            bozo::render::Material material;
            material.depthTest = false;
            material.depthWrite = false;
            material.blend = blended ? bozo::render::blendOf(alpha) : bozo::render::Material::Blend::Opaque;
            // ALPHA forms blendOf has no name for fall back to (Cs - Cd) As + Cd. The sunny battles' screen filter
            // (0x1cf1fc / 0x1cfce8) uses two: 0x89 = Cd As (the target times the source's alpha) and 0x46 =
            // Cd (1 - As) (four passes darken the blurred copy), and drawn as blends of the frame they kept the copy as
            // bright as the picture, which 0x1d0540 then adds back: the ground went white. Those take the GS's own
            // (A - B) C + D. TTA_NO_GS_BLEND_2D=1 for the old fallback.
            // The outpost's filter (by the crystal stone) runs the same 0x89 without the 0x46 darkening: there the
            // exact form multiplied its cream fill by the frame's alpha, which is 1 everywhere natively (the console's
            // scene alpha is not emulated), and the pulse whited the screen out. A 0x89 keeps the old fallback (a
            // copy of the frame: a milder brightening) unless a 0x46 pass ran in the last frames; TTA_GS_BLEND_89=1
            // takes the exact form always.
            static uint32_t darkenFrame = 0;
            if (blended && (alpha & 0xffu) == 0x46u)
                darkenFrame = frame(rdram);
            const bool keep89 = (alpha & 0xffu) == 0x89u && frame(rdram) - darkenFrame > 2u && !env("TTA_GS_BLEND_89");
            if (blended && !env("TTA_NO_GS_BLEND_2D") && !keep89)
            {
                const uint32_t a = alpha & 3u, b = (alpha >> 2) & 3u, c = (alpha >> 4) & 3u, d = (alpha >> 6) & 3u;
                const bool named = !(material.blend == bozo::render::Material::Blend::Alpha && !(a == 0u && b == 1u && d == 1u));
                if (!named)
                {
                    material.gsBlend = true;
                    material.blendA = static_cast<uint8_t>(a);
                    material.blendB = static_cast<uint8_t>(b);
                    material.blendC = static_cast<uint8_t>(c);
                    material.blendD = static_cast<uint8_t>(d);
                    material.blendFix = static_cast<uint8_t>((alpha >> 32) & 0xffu);
                }
            }
            if (test & 1u) // ATE: ATST in bits 1-3, AREF in 4-11
            {
                material.alphaTest = true;
                material.alphaFunc = static_cast<bozo::render::Material::AlphaFunc>((test >> 1) & 7u);
                material.alphaRef = static_cast<uint8_t>((test >> 4) & 0xffu);
            }
            std::shared_ptr<const bozo::render::Texture> picture;
            // A texture that is a frame buffer or a target: the screen filters' copies (the frame into the 256 x 256 target,
            // its blur, the target back over the frame). Source 0 is the frame being drawn, kPreviousFrame the other half of
            // the double buffer, n an auxiliary target; s, t become 0..1 of that image.
            int source = -1;
            float scaleU = 1.0f, scaleV = 1.0f;
            if (textured && !env("TTA_NO_TARGETS"))
            {
                const uint32_t tbp0 = tex0 & 0x3fffu;
                const float texW = static_cast<float>(1u << ((tex0 >> 26) & 0xfu)), texH = static_cast<float>(1u << ((tex0 >> 30) & 0xfu));
                if (tbp0 == g_frameFbp * 32u || tbp0 == 0u || tbp0 == kSecondFbp * 32u)
                {
                    source = tbp0 == g_frameFbp * 32u ? 0 : bozo::render::Material::kPreviousFrame;
                    scaleU = texW / 512.0f;
                    scaleV = texH / kScreenHeight;
                }
                else if (const auto at = g_targets.find(tbp0 / 32u); at != g_targets.end() && tbp0 % 32u == 0u)
                {
                    source = at->second.index;
                    scaleU = texW / at->second.width;
                    scaleV = texH / at->second.height;
                }
            }
            if (target)
            {
                auto &t = g_targets[fbp];
                t.width = targetWidth;
                t.height = targetHeight;
            }
            if (source >= 0)
            {
                material.textured = true;
                material.fromFrame = 1u;
                material.source = static_cast<uint8_t>(source);
                material.textureAlpha = false; // a 24-bit frame: the GS's alpha is TEXA.TA0 (0x80), i.e. the vertex's
                // The highlight filter reads the frame as CT32 with TCC: its alpha, the highlight mask (tta_port.h). Its
                // multiply (0x89, Cd As) and darkening (0x46, Cd (1 - As)) use only that alpha. The outpost's lone 0x89
                // (keep89, no darkening) keeps its fallback.
                const uint32_t op = static_cast<uint32_t>(alpha & 0xffu);
                if (source == 0 && ((tex0 >> 20) & 0x3fu) == 0u && ((tex0 >> 34) & 1u) && blended &&
                    (op == 0x46u || (op == 0x89u && !keep89)) && highlightMaskWanted())
                {
                    material.source = kHighlightMask;
                    material.textureAlpha = true;
                }
                const uint32_t tfx = (tex0 >> 35) & 3u;
                material.textureFunction = static_cast<bozo::render::Material::TextureFunction>(tfx);
                for (auto &q : points)
                {
                    q.u *= scaleU;
                    q.v *= scaleV;
                }
            }
            else if (textured)
            {
                const uint32_t tbp0 = tex0 & 0x3fffu, psm = (tex0 >> 20) & 0x3fu;
                const auto placed = g_placed.find({tbp0, psm});
                // The draw's window must be what was placed there (a record, or the UI's text canvas).
                const uint32_t tw = (tex0 >> 26) & 0xfu, th = (tex0 >> 30) & 0xfu;
                if (placed != g_placed.end() && placed->second.logWidth == tw && placed->second.logHeight == th)
                    picture = placed->second.live ? placed->second.live
                              : placed->second.file.empty() ? nullptr
                                                            : texture(placed->second.file);
                if (!picture)
                {
                    if (traceLevel() >= 2)
                        std::printf("[tta:2d] frame %u: no texture for TBP0 %x PSM %x (%s %016llx) from %x\n", frame(rdram),
                                    tbp0, psm, placed == g_placed.end() ? "not placed" : "not converted",
                                    placed == g_placed.end() ? 0ull : static_cast<unsigned long long>(placed->second.id), ra);
                    return count(rdram, false);
                }
                material.textured = true;
                material.tex0 = picture->key;
                material.textureAlpha = ((tex0 >> 34) & 1u) != 0;
                const uint32_t tfx = (tex0 >> 35) & 3u;
                material.textureFunction = static_cast<bozo::render::Material::TextureFunction>(tfx);
                // The game's s, t are 0..1 across the texture's 2^TW x 2^TH; the converted image is that size.
            }
            else
                material.textured = false;

            // A point on or behind the camera plane under a projective matrix (its w column not constant: the view
            // projection RC+0x60 of matrix mode 1 makes w = the view z) has no place on screen. The point was left
            // undivided, at its raw x and y, thousands of pixels off: Aura of the Valar's strips (0x231d44, view-space
            // points at z 0 in the self-target close-up) became triangles across the whole screen, a navy wash (issue
            // #9). The console's microcode clips them away; here every triangle using one is left out. Constant-w
            // matrices (the 2D: P+0x40, w 1) are unaffected. TTA_KEEP_W0=1 for the old way.
            static const bool keepW0 = env("TTA_KEEP_W0") != nullptr;
            const bool projective = !(m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f);
            // A triangle with a point outside the guard band is not drawn either: the Ringwraiths' death rays (0x237368)
            // reach close to the camera, their far ends projected to x 27000 and beyond, and each ray came out as a
            // wedge of orange across the scene (issue #43). TTA_NO_GUARD_BAND=1 for the old way.
            static const bool noGuardBand = env("TTA_NO_GUARD_BAND") != nullptr;
            const auto unseen = [&](uint32_t i)
            { return (projective && !keepW0 && !(pointW[i] > 0.0f)) || (guardBand && !noGuardBand && pointOut[i]); };
            // The primitive as triangles.
            std::vector<bozo::render::Vertex> triangles;
            if (type == 6) // sprites: two corners each
                for (uint32_t i = 0; i + 1 < n; i += 2)
                {
                    if (unseen(i) || unseen(i + 1))
                        continue;
                    const bozo::render::Vertex &a = points[i], &b = points[i + 1];
                    bozo::render::Vertex c[4] = {a, a, a, b};
                    c[1].x = b.x;
                    c[1].u = b.u;
                    c[2].y = b.y;
                    c[2].v = b.v;
                    for (auto &k : c)
                        k.rgba = b.rgba; // a sprite takes its colour from the second corner (flat)
                    triangles.insert(triangles.end(), {c[0], c[1], c[2], c[1], c[3], c[2]});
                }
            else if (type == 3)
            {
                for (uint32_t i = 0; i + 2 < n; i += 3)
                    if (!unseen(i) && !unseen(i + 1) && !unseen(i + 2))
                        triangles.insert(triangles.end(), {points[i], points[i + 1], points[i + 2]});
            }
            else if (type == 4)
                for (uint32_t i = 2; i < n; ++i)
                {
                    if (i < 32 && (adcMask >> i) & 1u) // the GS's ADC: this vertex closes no triangle
                        continue;
                    if (unseen(i - 2) || unseen(i - 1) || unseen(i))
                        continue;
                    triangles.insert(triangles.end(), {points[i - 2], points[i - 1], points[i]});
                }
            else
                for (uint32_t i = 2; i < n; ++i)
                    if (!unseen(0) && !unseen(i - 1) && !unseen(i))
                        triangles.insert(triangles.end(), {points[0], points[i - 1], points[i]});
            if (triangles.empty())
                return count(rdram, false);
            // TTA_2D_SKIP=<caller, hex>[,...]: those callers' draws left out (debugging).
            if (static const std::string skip = [] { const char *e = env("TTA_2D_SKIP"); return std::string(e ? e : ""); }(); !skip.empty())
            {
                char text[16];
                std::snprintf(text, sizeof(text), "%x", ra);
                std::istringstream in(skip);
                for (std::string item; std::getline(in, item, ',');)
                    if (item == text)
                        return count(rdram, false);
            }
            if (alphaOnly)
            {
                if (!fullScreenMask)
                    g_mask.insert(g_mask.end(), triangles.begin(), triangles.end());
                return count(rdram, false);
            }
            if (masked)
                triangles = clipToMask(triangles);
            // The screen filters' code (0x1c1d34 .. 0x1d235c) also draws plain sprites into the frame itself: Aura of the
            // Valar's backdrop (0x1cce44, a full-screen navy at alpha up to 0x7f, ALPHA 0x44) is drawn in the frame's
            // order, the caster and the spell's light after it. In the overlay it covered them too: a navy screen for the
            // whole spell (issue #9). Those go to the 3D frame's list in order. TTA_FILTER_SPRITES_IN_OVERLAY=1 for the
            // old way.
            static const bool filterSpritesInOverlay = env("TTA_FILTER_SPRITES_IN_OVERLAY") != nullptr;
            // Only untextured ones: the region title cards' map and caption (0x1c0b3c, 0x1c0f58) are textured sprites from
            // the same code, drawn over a black screen. They stay in the overlay (their shape kept in widescreen); in the
            // frame's list they came out white.
            const bool filterSprite = !target && source < 0 && !picture && !apt && ra >= addr::range_filters_begin && ra < addr::range_filters_end &&
                                      !filterSpritesInOverlay;
            // Into a target or from one: the 3D frame's list (the overlay is composited after it and samples nothing), in GS
            // screen space; a target's window (centred on 2048) spread over the screen rectangle the renderer maps onto it.
            if (target || source >= 0 || filterSprite)
            {
                // The GS samples a pixel at its integer position, the GPU at its centre (+0.5): moved by half a destination
                // pixel the filters' chain (frame -> 256 -> 128 -> 64 -> frame) samples what the GS does. Without it each
                // downsample drifts half a pixel up-left and the bloom came back ~7 pixels off, a halo up-left of things.
                // Only for what samples: a plain colour sprite (the cutscenes' black bars, 0x1c68b0 / 0x1c68c8) moved with
                // it left the screen's first row and column uncovered, a line of the scene above the top bar (issue #44).
                // A pass back into the frame that started at its edge still starts there. TTA_NO_EDGE_SNAP=1 for the old way.
                static const bool noEdgeSnap = env("TTA_NO_EDGE_SNAP") != nullptr;
                if (!env("TTA_NO_HALF_PIXEL") && (noEdgeSnap || !filterSprite))
                    for (auto &q : triangles)
                    {
                        const bool edgeX = q.x == 1792.0f, edgeY = q.y == kScreenTop;
                        q.x += 0.5f;
                        q.y += 0.5f;
                        if (!target && !noEdgeSnap)
                        {
                            if (edgeX)
                                q.x = 1792.0f;
                            if (edgeY)
                                q.y = kScreenTop;
                        }
                    }
                if (target)
                    for (auto &q : triangles)
                    {
                        q.x = 1792.0f + (q.x - (2048.0f - targetWidth * 0.5f)) * 512.0f / targetWidth;
                        q.y = kScreenTop + (q.y - (2048.0f - targetHeight * 0.5f)) * kScreenHeight / targetHeight;
                    }
                material.target = target;
                // A filter pass back into the frame with the scene's depth test (ZTE, ZTST GEQUAL / GREATER) keeps it: the
                // cutscenes' depth of field (0x1cbce0) lays the blurred frame over it 15 times, each sprite a step further
                // away at fading alpha, so only what lies behind each step is blurred. Without the test the whole picture
                // was (the cutscene after the Watcher, all blur). TTA_DOF_NO_DEPTH=1 for the old way.
                if (!target && sceneEffect && !env("TTA_DOF_NO_DEPTH"))
                {
                    material.depthTest = true;
                    material.depthGreater = zTest == 3u;
                    material.depthWrite = false;
                }
                material.frameWidth = 512u;
                material.frameHeight = kScreenLines;
                // A plain sprite into the frame keeps FRAME's write mask (FBMSK), as on the GS: the spells' tint leaves the
                // frame's alpha alone (0xff000000).
                if (filterSprite)
                {
                    const uint32_t fbmsk = static_cast<uint32_t>(frameReg >> 32);
                    uint8_t mask = 0;
                    for (uint32_t c = 0; c < 4; ++c)
                        if (((fbmsk >> (c * 8)) & 0xffu) != 0xffu)
                            mask |= static_cast<uint8_t>(1u << c);
                    material.colourMask = mask;
                }
                static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                // The GS's integer blend: each of the filters' faint additive passes (the frame into a target at alpha ~7)
                // adds floor(floor(Ct Cv / 128) As / 128), so a dark texel adds nothing and every pass loses half a level on
                // average; the GPU rounds instead and the bloom lifted the shadows. The target's first read-back (its
                // downsample into its own corner) takes that loss off what it copies, by the shader's levels (rgb - low,
                // clamped at 0): the passes' count / 2 levels (TTA_BLOOM_FLOOR=n levels instead, TTA_NO_BLOOM_FLOOR off).
                // A separate (Cd - Cs) draw did the same but about one capture in twelve came out all black with it.
                {
                    static uint32_t passes[16] = {};
                    if (target && target < 16)
                    {
                        if (source == 0 && material.blend == bozo::render::Material::Blend::Additive && (points[0].rgba >> 24) < 0x40u)
                            ++passes[target];
                        else if (source == target && passes[target])
                        {
                            const char *floorEnv = env("TTA_BLOOM_FLOOR");
                            const int asked = floorEnv ? std::atoi(floorEnv) : 0;
                            const uint32_t loss = asked > 0 ? static_cast<uint32_t>(asked) : (passes[target] + 1u) / 2u;
                            if (loss && !env("TTA_NO_BLOOM_FLOOR"))
                            {
                                material.levels.enabled = true;
                                for (int c = 0; c < 3; ++c)
                                {
                                    material.levels.gain[c] = 1.0f;
                                    material.levels.high[c] = 1.0f;
                                    material.levels.low[c] = std::min(static_cast<float>(loss) / 255.0f, 1.0f);
                                }
                            }
                            passes[target] = 0;
                        }
                        else if (source != 0)
                            passes[target] = 0;
                    }
                }
                if (!triangles.empty())
                    (flushDraws(), bozo::render::Renderer::instance()).draw(material, identity, triangles.data(), static_cast<uint32_t>(triangles.size()), picture);
                // GS alpha goes to 0xff (As ~ 2): the screen filters add their blurred target back over the frame at alpha
                // 0xff, twice the target. The GPU's alpha stops at 1, so an additive draw past 0x80 is drawn again with the
                // rest (Cs As + Cd = Cs 1 + Cs (As - 1) + Cd; the sum saturates as COLCLAMP does).
                if (!triangles.empty() && material.blend == bozo::render::Material::Blend::Additive &&
                    std::any_of(triangles.begin(), triangles.end(), [](const bozo::render::Vertex &q) { return (q.rgba >> 24) > 0x80u; }) &&
                    !env("TTA_NO_DOUBLE_ALPHA"))
                {
                    for (auto &q : triangles)
                    {
                        const uint32_t a = q.rgba >> 24;
                        q.rgba = (q.rgba & 0xffffffu) | ((a > 0x80u ? a - 0x80u : 0u) << 24);
                    }
                    (flushDraws(), bozo::render::Renderer::instance()).draw(material, identity, triangles.data(), static_cast<uint32_t>(triangles.size()), picture);
                }
                if (traceLevel() >= 2 || frameReportActive(rdram))
                {
                    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, u0 = 1e9f, v0 = 1e9f, u1 = -1e9f, v1 = -1e9f;
                    for (const auto &q : triangles)
                    {
                        x0 = std::min(x0, q.x), x1 = std::max(x1, q.x), y0 = std::min(y0, q.y), y1 = std::max(y1, q.y);
                        u0 = std::min(u0, q.u), u1 = std::max(u1, q.u), v0 = std::min(v0, q.v), v1 = std::max(v1, q.v);
                    }
                    std::printf("[tta:2d] frame %u: post draw from %x into target %u (FBP %x, frame FBP %x) from source %d (TBP0 %x), "
                                "%zu triangles, blend %d, alpha %llx, tex0 %llx, rgba %08x, xy (%.1f,%.1f)-(%.1f,%.1f) st (%.4f,%.4f)-(%.4f,%.4f)\n",
                                frame(rdram), ra, target, fbp, g_frameFbp, source, static_cast<uint32_t>(tex0 & 0x3fffu),
                                triangles.size() / 3, static_cast<int>(material.blend), static_cast<unsigned long long>(alpha),
                                static_cast<unsigned long long>(tex0),
                                points[0].rgba, x0, y0, x1, y1, u0, v0, u1, v1);
                }
                return count(rdram, true);
            }
            if (sceneEffect)
            {
                material.depthTest = true;
                material.depthGreater = zTest == 3u;
                material.depthWrite = ((read64(rdram, ds + 0x120) >> 32) & 1u) == 0; // ZBUF_1.ZMSK
                material.frameWidth = 512u;
                material.frameHeight = kScreenLines;
                if (widescreen())
                    for (auto &q : triangles)
                        q.x = wideX(q.x);
                static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
                (flushDraws(), bozo::render::Renderer::instance()).draw(material, identity, triangles.data(),
                                                                       static_cast<uint32_t>(triangles.size()), picture);
                if (traceLevel() >= 2)
                    std::printf("[tta:2d] frame %u: scene effect from %x: %zu triangles, TEST %llx, first at %.0f,%.0f Z %.0f "
                                "rgba %08x, matrix mode %u, w %g..%g\n",
                                frame(rdram), ra, triangles.size() / 3, static_cast<unsigned long long>(test), triangles[0].x,
                                triangles[0].y, triangles[0].z, triangles[0].rgba, rdram[(p + 0x90) & kMask],
                                *std::min_element(pointW.begin(), pointW.end()), *std::max_element(pointW.begin(), pointW.end()));
                return count(rdram, true);
            }
            // The GS scissor (SCISSOR_1, DS+0x110: x0 bits 0-10, x1 16-26, y0 32-42, y1 48-58, in the frame's pixels):
            // EA Apt clips its minimap and panels with it. The overlay has no clip of its own: the triangles are cut.
            {
                const uint64_t scissor = read64(rdram, read32(rdram, addr::draw_state) + 0x110);
                const float sx0 = 1792.0f + static_cast<float>(scissor & 0x7ffu),
                            sx1 = 1792.0f + static_cast<float>((scissor >> 16) & 0x7ffu) + 1.0f,
                            sy0 = kScreenTop + static_cast<float>((scissor >> 32) & 0x7ffu),
                            sy1 = kScreenTop + static_cast<float>((scissor >> 48) & 0x7ffu) + 1.0f;
                if (traceLevel() >= 7 && (points[0].rgba & 0xffffffu) == 0x31492bu)
                    std::printf("[tta:2d] scissor %llx -> (%.0f,%.0f)-(%.0f,%.0f), DS+0x1f0 %llx frame %llx\n",
                                static_cast<unsigned long long>(scissor), sx0, sy0, sx1, sy1,
                                static_cast<unsigned long long>(test), static_cast<unsigned long long>(alpha),
                                static_cast<unsigned long long>(frameReg));
                if (sx0 > 1792.0f || sy0 > kScreenTop || sx1 < 2304.0f || sy1 < kScreenBottom)
                    triangles = clipTriangles(triangles, sx0, sy0, sx1, sy1);
            }
            if (triangles.empty())
                return count(rdram, false);
            // Widescreen: the HUD and menus keep their shape, in the picture's middle; what spans the whole width (a
            // tint, a fade, the attack cameras' bars) keeps spanning it.
            if (widescreen())
            {
                const auto [lo, hi] = std::minmax_element(triangles.begin(), triangles.end(),
                                                          [](const auto &a, const auto &b) { return a.x < b.x; });
                if (!(lo->x <= 1793.0f && hi->x >= 2303.0f))
                {
                    // Cut to the 4:3 screen first: what the game parks just off it (the battle menu's panels slid
                    // out to the left) stays hidden instead of showing in the side bands.
                    if (lo->x < 1792.0f || hi->x > 2304.0f)
                        triangles = clipTriangles(triangles, 1792.0f, kScreenTop, 2304.0f, kScreenBottom);
                    for (auto &q : triangles)
                        q.x = wideX(q.x);
                }
                if (triangles.empty())
                    return count(rdram, false);
            }
            holdOverlay(material, std::move(triangles), picture);
            if (traceLevel() >= 2)
                std::printf("[tta:2d] frame %u: type %u n %u from %x tex %s (TEX0 %016llx: TBW %u TW %u TH %u CBP %x) blend %d "
                            "(%.1f,%.1f)-(%.1f,%.1f) st (%.3f,%.3f)-(%.3f,%.3f) rgba %08x rgba-arg %x ALPHA %llx FBMSK %08x\n",
                            frame(rdram), type, n, ra,
                            picture ? g_placed[{static_cast<uint32_t>(tex0 & 0x3fffu), static_cast<uint32_t>((tex0 >> 20) & 0x3fu)}].file.c_str() : "-",
                            static_cast<unsigned long long>(tex0), static_cast<uint32_t>((tex0 >> 14) & 0x3fu),
                            static_cast<uint32_t>((tex0 >> 26) & 0xfu), static_cast<uint32_t>((tex0 >> 30) & 0xfu),
                            static_cast<uint32_t>((tex0 >> 37) & 0x3fffu), static_cast<int>(material.blend), points[0].x,
                            points[0].y, points[n - 1].x, points[n - 1].y, points[0].u, points[0].v, points[n - 1].u,
                            points[n - 1].v, points[0].rgba, rgba, static_cast<unsigned long long>(alpha),
                            static_cast<uint32_t>(frameReg >> 32));
            count(rdram, true);
        }
    }

    // The game sends its 2D and 3D in one chain, in order. Natively the 2D not tied to the scene is the overlay, composited
    // over the finished 3D frame, which keeps the HUD over everything; but the battles' opening transitions (the Eye of
    // Sauron in Moria, the first battle's swirl: glows with Z ALWAYS, rendered after EA Apt's HUD) cover the HUD on the
    // console, and the screen filters and letterbox bars run over both. So the overlay's draws are held, and the first 3D
    // draw after them (the draw queue's push) puts them into the 3D frame's list as they are, under it: no depth, the
    // overlay's clamped textures, the frame's size. TTA_HUD_OVER_ALL=1 for the old way (the HUD always the overlay).
    bool g_overlayHeld = false;

    void glowIntoOverlay(const bozo::render::Material &material, const bozo::render::Vertex *triangles, uint32_t count,
                         std::shared_ptr<const bozo::render::Texture> texture)
    {
        std::vector<bozo::render::Vertex> copy(triangles, triangles + count);
        for (auto &q : copy)
            q.x = wideX(q.x);
        // The overlay knows the flat blends only: the glow's GS ALPHA as one of them (the lights' Cs As + Cd as
        // additive; drawn as alpha blends they came out dim, in darker squares).
        bozo::render::Material m = material;
        if (m.gsBlend)
            m.blend = bozo::render::blendOf(static_cast<uint64_t>(m.blendA) | static_cast<uint64_t>(m.blendB) << 2 |
                                            static_cast<uint64_t>(m.blendC) << 4 | static_cast<uint64_t>(m.blendD) << 6 |
                                            static_cast<uint64_t>(m.blendFix) << 32);
        holdOverlay(m, std::move(copy), std::move(texture));
    }

    void hudIntoFrame()
    {
        if (!g_overlayHeld)
            return;
        g_overlayHeld = false; // first: flushDraws below must not come back here
        flushDraws();
        static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        auto &r = bozo::render::Renderer::instance();
        for (size_t i = 0; i < g_heldCount; ++i)
        {
            HeldOverlay &h = g_held[i];
            bozo::render::Material m = h.material;
            m.depthTest = false;
            m.depthWrite = false;
            m.clampU = m.clampV = true;
            m.frameWidth = 512u;
            m.frameHeight = kScreenLines;
            r.draw(m, identity, h.triangles.data(), static_cast<uint32_t>(h.triangles.size()), h.texture);
            h.texture.reset();
        }
        if (traceLevel() >= 1)
            std::printf("[tta:2d] HUD into the frame: %zu draws, under a later 3D draw\n", g_heldCount);
        g_heldCount = 0;
    }

    void releaseOverlay()
    {
        g_overlayHeld = false;
        auto &r = bozo::render::Renderer::instance();
        for (size_t i = 0; i < g_heldCount; ++i)
        {
            HeldOverlay &h = g_held[i];
            r.drawOverlay(h.material, h.triangles.data(), static_cast<uint32_t>(h.triangles.size()), h.texture);
            h.texture.reset();
        }
        g_heldCount = 0;
    }

    namespace
    {
        std::string guestString(const uint8_t *rdram, uint32_t at, size_t max = 120)
        {
            std::string s;
            for (size_t i = 0; i < max; ++i)
            {
                const uint8_t c = rdram[(at + i) & kMask];
                if (!c)
                    break;
                s += c >= 0x20 && c < 0x7f ? static_cast<char>(c) : '.';
            }
            return s;
        }

        // UI debugging traces (each line once per distinct value): TTA_STR_TRACE=1 the localised-string lookups 0x190a68(key)
        // (subT; e.g. crd_Aspr_hlp -> "Attack a single target."), TTA_APT_TRACE=1 the C-to-ActionScript calls by name
        // 0x2d5970(function, ?, target path, argc, args...), TTA_BIND_TRACE=1 the ActionScript reads of the game's bound
        // variables 0x2d2190(object, "tag_name", &type, &value) (the combat HUD's table 0x395460: ht = the hint text at
        // menu+0x37c, con, hp, ap, md0 ...).
        // The lookup itself is always hooked: the port changes some of the strings (statsHelpText).
        void stringLookup(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            static const bool trace = env("TTA_STR_TRACE") != nullptr;
            const uint32_t ra = ctx->r[31].uw[0], key = ctx->r[4].uw[0];
            const std::string k = trace ? guestString(rdram, key) : std::string();
            orig::string_lookup(rdram, ctx, rt);
            ctx->r[2].ud[0] = statsHelpText(rdram, ra, ctx->r[2].uw[0]);
            static std::set<std::string> seen;
            if (trace && seen.insert(k).second)
                std::printf("[tta:str] frame %u from %x \"%s\" -> %x \"%s\"\n", frame(rdram), ra, k.c_str(), ctx->r[2].uw[0],
                            guestString(rdram, ctx->r[2].uw[0]).c_str());
            ctx->pc = ra;
        }

        void aptCallTrace(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            std::string line = "[tta:apt] from ";
            char buffer[64];
            std::snprintf(buffer, sizeof(buffer), "%x", ra);
            line += buffer;
            for (int r = 4; r < 12; ++r)
            {
                const uint32_t v = ctx->r[r].uw[0];
                std::snprintf(buffer, sizeof(buffer), " a%d=%x", r - 4, v);
                line += buffer;
                if (v > 0x100000u && v < 0x2000000u && rdram[v & kMask] >= 0x20 && rdram[v & kMask] < 0x7f)
                    line += "\"" + guestString(rdram, v, 40) + "\"";
            }
            static std::set<std::string> seen;
            if (seen.insert(line).second)
                std::printf("%s (frame %u)\n", line.c_str(), frame(rdram));
            orig::apt_call(rdram, ctx, rt);
            ctx->pc = ra;
        }

        void bindingTrace(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], name = ctx->r[5].uw[0], typeAt = ctx->r[6].uw[0], valueAt = ctx->r[7].uw[0];
            const std::string n = guestString(rdram, name, 24);
            orig::apt_binding_read(rdram, ctx, rt);
            // The binding's own variable: 0x2d2190 leaves its address in v1 (the value types).
            const uint32_t source = ctx->r[3].uw[0];
            // TTA_BIND_SET=<name>=<value>: that binding's variable set before each read (debugging: pm, the Perfect Mode
            // bar's fill, makes the battle's gold ring show).
            static const std::pair<std::string, uint32_t> forced = []() -> std::pair<std::string, uint32_t>
            {
                const char *e = env("TTA_BIND_SET");
                const char *eq = e ? std::strchr(e, '=') : nullptr;
                return eq ? std::make_pair(std::string(e, eq), static_cast<uint32_t>(std::strtoul(eq + 1, nullptr, 0)))
                          : std::make_pair(std::string(), 0u);
            }();
            if (!forced.first.empty() && n == forced.first && source > 0x100000u && source < 0x2000000u)
            {
                std::memcpy(rdram + (source & kMask), &forced.second, 4);
                std::memcpy(rdram + (valueAt & kMask), &forced.second, 4);
            }
            static std::set<std::string> seen;
            const uint32_t value = read32(rdram, valueAt);
            if (env("TTA_BIND_TRACE") && seen.insert(n + "=" + std::to_string(value)).second)
                std::printf("[tta:bind] frame %u get \"%s\" from %x -> %u type %u value %x \"%s\" (at %x)\n", frame(rdram), n.c_str(),
                            ra, ctx->r[2].uw[0], read32(rdram, typeAt), value,
                            value > 0x100000u && value < 0x2000000u ? guestString(rdram, value, 40).c_str() : "", source);
            ctx->pc = ra;
        }

        // 0x1bbea0(font, text state, string): lays out one queued string (render map 3.2.4).
        void layoutString(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], a0 = ctx->r[4].uw[0], a1 = ctx->r[5].uw[0], a2 = ctx->r[6].uw[0];
            static std::set<std::string> seen;
            if (traceLevel() >= 5 || (env("TTA_TEXT_TRACE") && seen.insert(guestString(rdram, a2)).second))
                std::printf("[tta:text] frame %u: %x %x %x \"%s\" at (%.1f, %.1f)\n", frame(rdram), a0, a1, a2,
                            guestString(rdram, a2).c_str(), readFloat(rdram, a1 + 0x70), readFloat(rdram, a1 + 0x74));
            orig::layout_string(rdram, ctx, rt);
            ctx->pc = ra;
        }
    }

    bool resourceAt(uint32_t address, std::string &type, uint32_t &index, uint32_t &offset)
    {
        uint32_t size = 0;
        return resourceAt(address, type, index, offset, size);
    }

    bool resourceAt(uint32_t address, std::string &type, uint32_t &index, uint32_t &offset, uint32_t &size)
    {
        auto it = g_resources.upper_bound(address);
        if (it == g_resources.begin())
            return false;
        --it;
        if (address >= it->second.end)
            return false;
        type = it->second.type;
        index = it->second.index;
        offset = address - it->first;
        size = it->second.end - it->first;
        return true;
    }

    std::shared_ptr<const bozo::render::Texture> textureById(uint64_t id)
    {
        // TTA_VARIANT_TRACE=1: each id once per level, with the file taken and why (the set loaded last, the level's
        // most common, or the first converted).
        static const bool trace = env("TTA_VARIANT_TRACE") != nullptr;
        const auto said = [&](const char *why, const std::string &file)
        {
            if (!trace)
                return;
            static std::set<std::pair<uint32_t, uint64_t>> seen;
            if (seen.insert({g_mapIndex, id}).second)
                std::printf("[tta:variant] %s %016llx %s %s\n", g_levelName ? g_levelName : "?",
                            static_cast<unsigned long long>(id), why, file.c_str());
        };
        if (auto loaded = g_loadedVariants.find(id); loaded != g_loadedVariants.end())
        {
            said("loaded", loaded->second);
            return texture(loaded->second);
        }
        if (g_levelVariants)
            if (auto own = g_levelVariants->find(id); own != g_levelVariants->end())
            {
                said("level", own->second);
                return texture(own->second);
            }
        const Index &idx = index();
        auto it = idx.byId.find(id);
        if (it != idx.byId.end())
            said("first", it->second);
        return it == idx.byId.end() ? nullptr : texture(it->second);
    }

    uint32_t textureEpoch() { return g_textureEpoch; }

    void noteSceneFbp(uint32_t fbp) { g_frameFbp = fbp; }

    bool isRenderTarget(uint32_t tbp0) { return tbp0 % 32u == 0u && g_targets.count(tbp0 / 32u) != 0u; }

    std::shared_ptr<const bozo::render::Texture> textureAtPlace(uint32_t tbp0, uint32_t psm)
    {
        const auto placed = g_placed.find({tbp0, psm});
        if (placed == g_placed.end())
            return nullptr;
        return placed->second.live ? placed->second.live : placed->second.file.empty() ? nullptr : texture(placed->second.file);
    }

    void installTwoD(bozo::port::Registry &registry)
    {
        registry.registerFunction(addr::layout_string, layoutString);
        registry.registerFunction(addr::string_lookup, stringLookup);
        if (env("TTA_APT_TRACE"))
            registry.registerFunction(addr::apt_call, aptCallTrace);
        if (env("TTA_BIND_TRACE") || env("TTA_BIND_SET"))
            registry.registerFunction(addr::apt_binding_read, bindingTrace);
        registry.registerFunction(addr::apt_text_canvas, uploadCanvas);
        registry.registerFunction(addr::water_layer_upload, uploadWaterLayer);
        registry.registerFunction(addr::load_resource, loadResource);
        registry.registerFunction(addr::texture_group_upload, uploadGroup);
        registry.registerFunction(addr::prims_draw, primitive);
        registry.registerFunction(addr::prims_strip, strip);
    }

    uint32_t resourceLoad(uint32_t payload)
    {
        const auto it = g_loadOf.find(payload);
        return it == g_loadOf.end() ? g_stateLoad : it->second;
    }

    void twoDState(bozo::state::Archive &a)
    {
        bozo::state::fields(a, g_resources);
        if (a.loading())
        {
            g_loadOf.clear();
            g_stateLoad = ++g_loads;
            g_mapIndex = ~0u; // the level again at the next upload or load (noteLevel)
            g_variantsFromResources = true;
        }
        std::map<std::pair<uint32_t, uint32_t>, PlacedFile> placed;
        if (!a.loading())
            for (const auto &[at, p] : g_placed)
                if (!p.live)
                    placed[at] = PlacedFile{p.id, p.file, p.logWidth, p.logHeight};
        bozo::state::fields(a, placed);
        if (a.loading())
        {
            for (auto it = g_placed.begin(); it != g_placed.end();)
                it = it->second.live ? std::next(it) : g_placed.erase(it);
            for (const auto &[at, p] : placed)
                g_placed[at] = Placed{p.id, p.file, p.logWidth, p.logHeight, nullptr};
        }
    }
}
