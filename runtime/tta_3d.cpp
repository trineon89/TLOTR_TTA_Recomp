// The Third Age's 3D on BozoEngine's renderer (render map 3.3): LLObj nodes (terrain, trees, static objects) drawn
// from meshes converted offline from the player's disc (tools/tta_meshes.py), keyed by the node's record in its
// resource, with the game's matrices. No VIF/GIF packet is read while the game runs.
//
// LLObj_Render 0x1bdbe8(node) runs each node's shader render (node+0x58 set: (*(node+0x54))[+8](node+0x28)) then its
// children; the port draws the node's converted batches there. Node: +0 its record in the resource (record +0x88 the
// shader type). Matrices: RC = **(0x36f350), RC+0x2e0 world (or object) -> GS screen; a type-21 node (instanced
// terrain, trees) carries its own instance matrix in its geometry (in the converted mesh).
#include "tta_port.h"

#include "tta_addresses.h"
#include "tta_originals.h"

#include "bozo/render/renderer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <condition_variable>
#include <cstring>
#include <sstream>
#include <map>
#include <mutex>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <set>
#include <span>
#include <thread>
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

        float g_lastMeshScreen[16] = {}; // the last mesh's RC+0x2e0 (TTA_GLOW_DUMP compares the glows' with it)

        // TTA_3D_TRACE=1: per second, the nodes drawn and missing by kind.
        int traceLevel()
        {
            static const int level = []
            {
                const char *e = env("TTA_3D_TRACE");
                return e && *e ? std::atoi(e) : 0;
            }();
            return level;
        }

        uint32_t frame(const uint8_t *rdram) { return read32(rdram, addr::frame_counter); }

        std::string meshDir()
        {
            const char *e = env("TTA_MESH_DIR");
            return e && *e ? e : TTA_MESH_DIR;
        }

        // ---- The converted meshes (tools/tta_meshes.py, format in its docstring) -----------------------------------
        struct Batch
        {
            uint64_t texture = 0;
            uint16_t prim = 0;
            uint8_t colourMode = 0; // 0 RGBA, 1 index into the node's colour table, 2 RGBA animated (shader type 4)
            std::vector<std::pair<uint8_t, uint64_t>> registers;
            std::vector<bozo::render::Vertex> vertices;
            std::vector<uint8_t> adc;
            std::vector<uint32_t> colours; // as stored (RGBA or an index)
            // Colour mode 2 (shader type 4, the flames): per vertex the colour's delta and its weight's index (VU 4..7).
            std::vector<std::array<int16_t, 4>> deltas;
            std::vector<uint8_t> weightIndex;
            // Skinned (kind 3): the batch's section (its bit in the visibility mask G+0x280), per vertex the normal and
            // four skeleton bones with their weights; positions in the model space the bones blend.
            uint32_t section = 0;
            std::vector<std::array<float, 3>> normals;
            std::vector<std::array<uint8_t, 4>> bones;
            std::vector<std::array<float, 4>> weights;
            // The vertices' bounding box (filled on first use; static batches only): a box wholly inside the depth
            // range needs no clipping.
            mutable bool boundsKnown = false;
            mutable float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
            // Texture coordinates wholly within [0, 1] on that axis (found with the bounds): no wrap needed there.
            mutable bool insideU = false, insideV = false;
            mutable bool uvKnown = false; // insideU / V found (skins: skinEdgeClamp)
            // Its texture, looked up once (textureById goes through two maps keyed by strings).
            mutable uint32_t textureKnown = 0; // the textureEpoch() it was looked up at (0: not yet)
            mutable std::shared_ptr<const bozo::render::Texture> textureCache;
            mutable bool textureSolid = false; // no texel of it is cut out (alpha below 0x80): distantLevels
        };

        struct Node
        {
            int8_t shader = 0;
            uint8_t kind = 0; // 0 own batches, 1 a type-21 instance of `master`'s, 2 not converted, 3 skinned
            uint16_t number = 0;
            uint32_t master = 0xffffffffu;
            bool hasMatrix = false;
            float matrix[16] = {};
            std::vector<uint32_t> colours;
            std::vector<Batch> batches;
            mutable int maxBone = -1; // a skinned node's highest bone index (found on first draw)
            // Mesh version 3: the node's geometry in the payload and the CRC-32 of each 512-byte block of it on the disc.
            uint32_t geoOffset = 0, geoLength = 0;
            std::vector<uint32_t> geoBlocks;
        };

        struct Mesh
        {
            std::string path;
            uint32_t version = 0;
            uint32_t payloadSize = 0;
            std::unordered_map<uint32_t, Node> byOffset; // record offset -> node
            std::unordered_map<uint32_t, uint32_t> offsetByNumber;
        };

        template <typename T> bool get(FILE *f, T &v) { return std::fread(&v, sizeof(T), 1, f) == 1; }

        std::shared_ptr<Mesh> loadMesh(const std::string &path)
        {
            FILE *f = std::fopen(path.c_str(), "rb");
            if (!f)
                return nullptr;
            auto mesh = std::make_shared<Mesh>();
            mesh->path = path;
            char magic[4], type[4];
            uint32_t nodes = 0, index = 0;
            bool ok = std::fread(magic, 1, 4, f) == 4 && std::memcmp(magic, "TTAM", 4) == 0 && get(f, mesh->version) &&
                      get(f, nodes) && std::fread(type, 1, 4, f) == 4 && get(f, index) && get(f, mesh->payloadSize);
            for (uint32_t n = 0; ok && n < nodes; ++n)
            {
                uint32_t offset = 0, batchCount = 0, vertexCount = 0;
                Node node;
                ok = get(f, offset) && get(f, node.shader) && get(f, node.kind) && get(f, node.number) &&
                     get(f, batchCount) && get(f, vertexCount) && get(f, node.master);
                if (ok && mesh->version >= 3)
                {
                    uint32_t blocks = 0;
                    ok = get(f, node.geoOffset) && get(f, node.geoLength) && get(f, blocks) &&
                         blocks == (node.geoLength + 511) / 512;
                    if (ok)
                    {
                        node.geoBlocks.resize(blocks);
                        ok = std::fread(node.geoBlocks.data(), 4, blocks, f) == blocks;
                    }
                }
                if (ok && node.shader == 21)
                {
                    uint16_t instance = 0, group = 0;
                    uint32_t word = 0;
                    node.hasMatrix = true;
                    ok = std::fread(node.matrix, 4, 16, f) == 16 && get(f, instance) && get(f, group) && get(f, word);
                    node.colours.resize(256);
                    ok = ok && std::fread(node.colours.data(), 4, 256, f) == 256;
                }
                if (ok && node.kind == 3)
                {
                    // Skinned: sections of batches, 64-byte vertices (f32 xyz, f32 normal, f32 st, u32 rgba, u8 bone[4],
                    // f32 weight[4], u8 adc, 7 pad).
                    uint32_t sections = 0;
                    ok = get(f, sections);
                    for (uint32_t sct = 0; ok && sct < sections; ++sct)
                    {
                        uint32_t sectionIndex = 0, count = 0;
                        ok = get(f, sectionIndex) && get(f, count);
                        for (uint32_t b = 0; ok && b < count; ++b)
                        {
                            Batch batch;
                            batch.section = sectionIndex;
                            uint8_t registerCount = 0;
                            uint32_t vertices = 0;
                            ok = get(f, batch.texture) && get(f, batch.prim) && get(f, batch.colourMode) &&
                                 get(f, registerCount) && get(f, vertices);
                            for (uint32_t r = 0; ok && r < registerCount; ++r)
                            {
                                uint8_t reg = 0, pad[7];
                                uint64_t value = 0;
                                ok = get(f, reg) && std::fread(pad, 1, 7, f) == 7 && get(f, value);
                                batch.registers.emplace_back(reg, value);
                            }
                            batch.vertices.resize(vertices);
                            batch.adc.resize(vertices);
                            batch.colours.resize(vertices);
                            batch.normals.resize(vertices);
                            batch.bones.resize(vertices);
                            batch.weights.resize(vertices);
                            for (uint32_t v = 0; ok && v < vertices; ++v)
                            {
                                float p[8];
                                uint8_t pad[7];
                                ok = std::fread(p, 4, 8, f) == 8 && get(f, batch.colours[v]) &&
                                     std::fread(batch.bones[v].data(), 1, 4, f) == 4 &&
                                     std::fread(batch.weights[v].data(), 4, 4, f) == 4 && get(f, batch.adc[v]) &&
                                     std::fread(pad, 1, 7, f) == 7;
                                bozo::render::Vertex &out = batch.vertices[v];
                                out.x = p[0];
                                out.y = p[1];
                                out.z = p[2];
                                batch.normals[v] = {p[3], p[4], p[5]};
                                out.u = p[6];
                                out.v = p[7];
                            }
                            node.batches.push_back(std::move(batch));
                        }
                    }
                    batchCount = 0; // read above
                }
                for (uint32_t b = 0; ok && b < batchCount; ++b)
                {
                    Batch batch;
                    uint8_t registerCount = 0;
                    uint32_t count = 0;
                    ok = get(f, batch.texture) && get(f, batch.prim) && get(f, batch.colourMode) && get(f, registerCount) &&
                         get(f, count);
                    for (uint32_t r = 0; ok && r < registerCount; ++r)
                    {
                        uint8_t reg = 0, pad[7];
                        uint64_t value = 0;
                        ok = get(f, reg) && std::fread(pad, 1, 7, f) == 7 && get(f, value);
                        batch.registers.emplace_back(reg, value);
                    }
                    batch.vertices.resize(count);
                    batch.adc.resize(count);
                    batch.colours.resize(count);
                    for (uint32_t v = 0; ok && v < count; ++v)
                    {
                        float xyzst[5];
                        uint32_t colour = 0;
                        uint8_t adc = 0, pad[3];
                        ok = std::fread(xyzst, 4, 5, f) == 5 && get(f, colour) && get(f, adc) && std::fread(pad, 1, 3, f) == 3;
                        bozo::render::Vertex &out = batch.vertices[v];
                        out.x = xyzst[0];
                        out.y = xyzst[1];
                        out.z = xyzst[2];
                        out.u = xyzst[3];
                        out.v = xyzst[4];
                        batch.colours[v] = colour;
                        batch.adc[v] = adc;
                    }
                    if (ok && batch.colourMode == 2)
                    {
                        batch.deltas.resize(count);
                        batch.weightIndex.resize(count);
                        for (uint32_t v = 0; ok && v < count; ++v)
                        {
                            uint8_t pad[3];
                            ok = std::fread(batch.deltas[v].data(), 2, 4, f) == 4 && get(f, batch.weightIndex[v]) &&
                                 std::fread(pad, 1, 3, f) == 3;
                            batch.weightIndex[v] &= 3u;
                        }
                    }
                    node.batches.push_back(std::move(batch));
                }
                if (ok)
                {
                    mesh->offsetByNumber[node.number] = offset;
                    mesh->byOffset.emplace(offset, std::move(node));
                }
            }
            std::fclose(f);
            if (!ok)
                std::fprintf(stderr, "[tta:3d] %s: truncated or malformed\n", path.c_str());
            return ok ? mesh : nullptr;
        }

        // CRC-32 (zlib's: reflected, polynomial 0xedb88320) of n bytes of RAM from `address`.
        uint32_t crc32(const uint8_t *rdram, uint32_t address, uint32_t n)
        {
            static const auto table = []
            {
                std::array<uint32_t, 256> t{};
                for (uint32_t i = 0; i < 256; ++i)
                {
                    uint32_t c = i;
                    for (int k = 0; k < 8; ++k)
                        c = (c & 1) ? 0xedb88320u ^ (c >> 1) : c >> 1;
                    t[i] = c;
                }
                return t;
            }();
            uint32_t c = 0xffffffffu;
            for (uint32_t i = 0; i < n; ++i)
                c = table[(c ^ rdram[(address + i) & 0x1ffffffu]) & 0xffu] ^ (c >> 8);
            return c ^ 0xffffffffu;
        }

        // How many 512-byte blocks of mesh m's geometry the resource whose payload is in RAM at `payload` still has as
        // they were on the disc (the game patches a few bytes of the geometry when it creates the object).
        uint32_t geometryScore(const uint8_t *rdram, const Mesh &m, uint32_t payload)
        {
            uint32_t score = 0;
            for (const auto &[offset, node] : m.byOffset)
                for (uint32_t b = 0; b < node.geoBlocks.size(); ++b)
                {
                    const uint32_t at = b * 512, n = std::min<uint32_t>(512, node.geoLength - at);
                    if (crc32(rdram, payload + node.geoOffset + at, n) == node.geoBlocks[b])
                        ++score;
                }
            return score;
        }

        // The mesh of a loaded resource: <type>_<index>[_vN].mesh, the variant whose payload size is the resource's.
        // `record` is the drawn node's record in RAM, at `offset` into the resource's payload.
        // Every level reuses the same indices, and different payloads can share an index and a size: Helm's Deep's
        // villager's upper body and a lower body of the East Emnet Gullies are both (scbm, 70490), 5760 bytes, and
        // the first file found was drawn in both (issue #29; 23 such skins and 228 static meshes on the disc). Those
        // variants are told apart by their geometry (tools/tta_meshes.py, mesh version 3: the CRC-32 of each 512-byte block of each node's geometry, the variant
        // with the most blocks as in RAM), once
        // per resource in memory and again when it is loaded again or a save state is (resourceLoad).
        std::shared_ptr<Mesh> meshFor(const uint8_t *rdram, const std::string &type, uint32_t index, uint32_t size,
                                      uint32_t record, uint32_t offset)
        {
            struct Pick
            {
                uint32_t generation = 0;
                std::shared_ptr<Mesh> mesh;
            };
            struct Candidates
            {
                std::vector<std::shared_ptr<Mesh>> meshes;     // the variants with this payload size, in file order
                std::unordered_map<uint32_t, Pick> byPayload; // several: the one picked for the payload at an address
            };
            // Keyed by the type's four characters as a number: with its name a string, every key compared called
            // memcmp, and most draws miss the last answer below (a tenth of the game thread in battles, report 210373).
            uint32_t fourcc = 0;
            std::memcpy(&fourcc, type.data(), std::min<size_t>(type.size(), 4u));
            static std::map<std::tuple<uint32_t, uint32_t, uint32_t>, Candidates> cache;
            // The scene draws a mesh's nodes one after another: the last answer first.
            static uint32_t lastType = 0, lastIndex = 0, lastSize = 0;
            static Candidates *last = nullptr;
            Candidates *c = nullptr;
            if (last && index == lastIndex && size == lastSize && fourcc == lastType)
                c = last;
            else
            {
                const auto key = std::make_tuple(fourcc, index, size);
                auto it = cache.find(key);
                if (it == cache.end())
                {
                    std::string name = type;
                    while (!name.empty() && name.back() == ' ')
                        name.pop_back();
                    Candidates found;
                    for (int v = 0; v < 64; ++v)
                    {
                        const std::string path = meshDir() + "/" + name + "_" + std::to_string(index) +
                                                 (v ? "_v" + std::to_string(v) : std::string()) + ".mesh";
                        std::shared_ptr<Mesh> m = loadMesh(path);
                        if (!m)
                        {
                            if (v > 0)
                                break;
                            continue;
                        }
                        if (m->payloadSize == size)
                            found.meshes.push_back(std::move(m));
                    }
                    it = cache.emplace(key, std::move(found)).first;
                }
                c = &it->second;
                lastType = fourcc, lastIndex = index, lastSize = size, last = c;
            }
            if (c->meshes.empty())
                return nullptr;
            if (c->meshes.size() < 2 || c->meshes.front()->version < 3)
                return c->meshes.front();
            const uint32_t payload = record - offset, generation = resourceLoad(record - offset);
            Pick &pick = c->byPayload[payload];
            if (pick.mesh && pick.generation == generation)
                return pick.mesh;
            pick.generation = generation;
            pick.mesh = nullptr;
            // The variant with the most blocks as in RAM; a tie with none better: the first one, as before.
            uint32_t best = 0, second = 0;
            std::string scores;
            static const bool trace = env("TTA_MESH_PICK") != nullptr;
            for (const auto &m : c->meshes)
            {
                const uint32_t score = geometryScore(rdram, *m, payload);
                if (trace)
                    scores += " " + std::to_string(score);
                if (score > best)
                    second = best, best = score, pick.mesh = m;
                else if (score > second)
                    second = score;
            }
            if (best == second)
                pick.mesh = c->meshes.front();
            if (trace)
                std::printf("[tta:mesh] %s %u (%u bytes) at %x: %s (blocks matching:%s)\n", type.c_str(), index, size,
                            payload, pick.mesh->path.c_str(), scores.c_str());
            return pick.mesh;
        }

        // ---- Drawing -----------------------------------------------------------------------------------------------
        // a * b (column-major 4x4: column c is m[4c..4c+3], p' = M p).
        void multiply(const float a[16], const float b[16], float out[16])
        {
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    out[c * 4 + r] = a[r] * b[c * 4] + a[4 + r] * b[c * 4 + 1] + a[8 + r] * b[c * 4 + 2] + a[12 + r] * b[c * 4 + 3];
        }

        uint32_t g_frameSeen = 0, g_drawn = 0, g_missing = 0, g_unconverted = 0, g_offscreen = 0;

        void count(const uint8_t *rdram, uint32_t &which)
        {
            if (traceLevel() >= 1 && frame(rdram) != g_frameSeen)
            {
                if (g_frameSeen % 60 == 0 && (g_drawn || g_missing || g_unconverted))
                    std::printf("[tta:3d] frame %u: %u nodes drawn, %u without a mesh, %u not converted or skinned, %u off-screen\n",
                                g_frameSeen, g_drawn, g_missing, g_unconverted, g_offscreen);
                g_frameSeen = frame(rdram);
                g_drawn = g_missing = g_unconverted = g_offscreen = 0;
            }
            ++which;
        }

        // The VU programs only send triangles that land inside the GS's guard band and Z range (ADC otherwise; the
        // nodes that reach the camera go through the clipping programs). The renderer divides z by w per vertex and
        // wraps GS Z past its range as the GS does, so a triangle reaching behind the camera or past the near Z gets a
        // wrong depth and disappears. Cut here instead, in clip space where the planes are linear: w > 0, the GS Z
        // (z / w) >= 0 and <= the 24-bit range. TTA_NO_NEAR_CLIP turns it off.
        // The range kept is the GS's 24 bits less a margin: a cut vertex lands on the plane, and the renderer computes
        // its Z again as z / w in floats. There w is small (0.07 in the forest) and comes out of a sum of terms in the
        // hundreds, so its last bits move Z by thousands of units; on the maximum itself some vertices came out past
        // it, where the renderer wraps Z as the GS does, to the far end. The triangle's depth went wrong, and the coarse
        // ground under the forest's grass layer showed through at the camera's feet for single frames as the camera
        // moved (issue #5). 1/64 of the range off the near end: a few millimetres of world in front of the lens.
        constexpr float kDepthClip = 16777215.0f * (1.0f - 1.0f / 64.0f);
        void clipToDepthRange(std::vector<bozo::render::Vertex> &triangles, const float m[16])
        {
            static const bool off = env("TTA_NO_NEAR_CLIP") != nullptr; // read once: the draw workers call this too
            if (off)
                return;
            constexpr float kWMin = 1.0e-3f;
            const auto distance = [m](const bozo::render::Vertex &v, int plane)
            {
                const float w = m[3] * v.x + m[7] * v.y + m[11] * v.z + m[15];
                if (plane == 0)
                    return w - kWMin;
                const float z = m[2] * v.x + m[6] * v.y + m[10] * v.z + m[14];
                return plane == 1 ? z : kDepthClip * w - z;
            };
            bool change = false;
            for (size_t i = 0; i < triangles.size() && !change; ++i)
                for (int p = 0; p < 3 && !change; ++p)
                    change = !(distance(triangles[i], p) >= 0.0f);
            if (!change)
                return;
            const auto lerp = [](const bozo::render::Vertex &a, const bozo::render::Vertex &b, float t)
            {
                bozo::render::Vertex o = a;
                o.x = a.x + t * (b.x - a.x), o.y = a.y + t * (b.y - a.y), o.z = a.z + t * (b.z - a.z);
                o.u = a.u + t * (b.u - a.u), o.v = a.v + t * (b.v - a.v), o.fog = a.fog + t * (b.fog - a.fog);
                o.q = a.q + t * (b.q - a.q);
                uint32_t rgba = 0;
                for (int ch = 0; ch < 32; ch += 8)
                {
                    const float ca = static_cast<float>((a.rgba >> ch) & 0xffu), cb = static_cast<float>((b.rgba >> ch) & 0xffu);
                    rgba |= static_cast<uint32_t>(std::lround(ca + t * (cb - ca))) << ch;
                }
                o.rgba = rgba;
                return o;
            };
            thread_local std::vector<bozo::render::Vertex> out; // reused (swapped with the caller's buffer), per thread
            out.clear();
            out.reserve(triangles.size());
            for (size_t t = 0; t + 2 < triangles.size(); t += 3)
            {
                bozo::render::Vertex poly[12], next[12];
                int n = 3;
                for (int k = 0; k < 3; ++k)
                    poly[k] = triangles[t + static_cast<size_t>(k)];
                for (int p = 0; p < 3 && n >= 3; ++p)
                {
                    float d[12];
                    bool allIn = true;
                    for (int k = 0; k < n; ++k)
                        allIn = (d[k] = distance(poly[k], p)) >= 0.0f && allIn;
                    if (allIn)
                        continue;
                    int n2 = 0;
                    for (int k = 0; k < n && n2 < 11; ++k)
                    {
                        const int k1 = (k + 1) % n;
                        if (d[k] >= 0.0f)
                            next[n2++] = poly[k];
                        // The cut always from the inside vertex: two triangles sharing an edge walk it in opposite
                        // directions, and computed each way the cut point can differ in its last bits (a sliver drawn
                        // twice or not at all). No capture changed with it.
                        if (d[k] >= 0.0f && !(d[k1] >= 0.0f))
                            next[n2++] = lerp(poly[k], poly[k1], d[k] / (d[k] - d[k1]));
                        else if (!(d[k] >= 0.0f) && d[k1] >= 0.0f)
                            next[n2++] = lerp(poly[k1], poly[k], d[k1] / (d[k1] - d[k]));
                    }
                    for (int k = 0; k < n2; ++k)
                        poly[k] = next[k];
                    n = n2;
                }
                for (int f = 1; f + 1 < n; ++f)
                    out.insert(out.end(), {poly[0], poly[f], poly[f + 1]});
            }
            triangles.swap(out);
        }

        // Whether the box lo..hi lies wholly inside clipToDepthRange's planes (w > kWMin, 0 <= z <= the 24-bit range
        // x w): the planes are linear in position, so its eight corners decide.
        bool boxInsideDepthRange(const float lo[3], const float hi[3], const float m[16])
        {
            constexpr float kWMin = 1.0e-3f;
            for (int c = 0; c < 8; ++c)
            {
                const float x = (c & 1) ? hi[0] : lo[0], y = (c & 2) ? hi[1] : lo[1], z = (c & 4) ? hi[2] : lo[2];
                const float w = m[3] * x + m[7] * y + m[11] * z + m[15];
                const float gz = m[2] * x + m[6] * y + m[10] * z + m[14];
                if (!(w - kWMin >= 0.0f && gz >= 0.0f && kDepthClip * w - gz >= 0.0f))
                    return false;
            }
            return true;
        }

        // ---- The draw queue: the per-vertex work off the game thread ----
        //
        // The 3D draws go to the renderer in the game's order, but their vertex work (a static batch's colours, fog,
        // triangles and clipping; later the skinning) is a job run by a pool of workers. The game thread records each
        // draw (its material, matrix, texture and what the job needs, copied out of RAM where RAM can change), and the
        // queue is flushed, its jobs run in parallel and its draws submitted in order, before any other use of the
        // renderer (the 2D, the screen filters, the frame's end: tta::flushDraws). Ready draws (vertices already built)
        // queue as they are. TTA_DRAW_THREADS=<n> sets the workers (0: the jobs run on the game thread at the flush).
        void transformPoint(const float m[16], const float in[3], float w, float out[3]);

        uint32_t g_dumpFrame = 0; // the game frame being built (TTA_DRAW_DUMP)

        struct Deferred
        {
            bozo::render::Material material;
            float matrix[16];
            std::shared_ptr<const bozo::render::Texture> texture;
            std::vector<bozo::render::Vertex> vertices; // the job's output, or the ready draw's
            // A static batch (drawNode): its source data stays in the mesh cache for the program's life.
            const Batch *batch = nullptr;
            const Node *node = nullptr;
            float fogK = 0.0f;
            bool fogged = false, clip = false;
            // Set 1's texture animation (shader type 5): added to every vertex's s / t.
            float stShift[2] = {0.0f, 0.0f};
            bool fullWidth = false; // covers the whole picture: widescreen does not squeeze it
            // Shader type 4's colour animation: VU 4..7's w (DS+0x5cc + 0x10 i, the set-up 0x2201a8's doubled
            // instance values) and VU 130.y less 8388608 (DS+0x534: 128).
            float colourWeights[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            float colourBias = 128.0f;
            // A skinned batch (drawSkin): the batch, its draw's inputs (SkinInputs, by index), and for the silhouette
            // pass the fog colour its vertices take.
            const Batch *skin = nullptr;
            size_t skinInputs = 0;
            bool silhouette = false;
            uint32_t silhouetteColour = 0;
            // A second pass over the same vertices (the skins' alpha split): the entry whose vertices it draws.
            long copyFrom = -1;
            // The object it belongs to, stable from one game frame to the next (Renderer::setKey: a window frame rate
            // above the game's draws it between its two frames' matrices); 0 none (drawn as the newest frame has it).
            uint64_t key = 0, base = 0; // base: what alike instances share (Renderer::setKey's)
            // Screen-space triangles tracked from one game frame to the next (Renderer::drawTracked): one id per
            // triangle (0: none); empty for an ordinary draw.
            std::vector<uint64_t> ids;
        };

        // A skinned draw's inputs, copied out of RAM when it is recorded: the bones it uses, W, the lighting, the fade.
        struct SkinInputs
        {
            std::vector<std::array<float, 16>> bones;
            float w[16];
            float lighting[10][3];
            uint32_t fade = 0;
            bool fresh = true; // false: the node's own bind pose (the bones are the identity)
        };

        // The skinning of drawSkin's batches (the same arithmetic): each vertex blended by its four bones, lit on its
        // world-space normal, then the triangles and the clipping.
        void buildSkinBatch(Deferred &d, const SkinInputs &in)
        {
            static const std::array<float, 16> identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            static const bool noLight = env("TTA_SKIN_NOLIGHT") != nullptr;
            const Batch &batch = *d.skin;
            const uint32_t type = batch.prim & 7u;
            thread_local std::vector<bozo::render::Vertex> skinned;
            skinned = batch.vertices;
            for (size_t v = 0; v < skinned.size(); ++v)
            {
                float p[3] = {}, n[3] = {};
                const float inPos[3] = {batch.vertices[v].x, batch.vertices[v].y, batch.vertices[v].z};
                for (int k = 0; k < 4; ++k)
                {
                    const float weight = batch.weights[v][k];
                    if (weight == 0.0f)
                        continue;
                    const uint8_t b = batch.bones[v][k];
                    const auto &m = in.fresh && b < in.bones.size() ? in.bones[b] : identity;
                    float bp[3], bn[3];
                    transformPoint(m.data(), inPos, 1.0f, bp);
                    transformPoint(m.data(), batch.normals[v].data(), 0.0f, bn);
                    for (int c = 0; c < 3; ++c)
                    {
                        p[c] += weight * bp[c];
                        n[c] += weight * bn[c];
                    }
                }
                skinned[v].x = p[0];
                skinned[v].y = p[1];
                skinned[v].z = p[2];
                float wn[3];
                transformPoint(in.w, n, 0.0f, wn);
                const float len = std::sqrt(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
                if (len > 0.0f)
                    for (float &c : wn)
                        c /= len;
                const float terms[10] = {1.0f, wn[0] * wn[0], wn[1] * wn[1], wn[2] * wn[2], wn[0] * wn[1],
                                         wn[0] * wn[2], wn[1] * wn[2], wn[0], wn[1], wn[2]};
                uint32_t rgba = 0;
                for (int c = 0; c < 3; ++c)
                {
                    float light = 0.0f;
                    for (int k = 0; k < 10; ++k)
                        light += in.lighting[k][c] * terms[k];
                    const float value = static_cast<float>((batch.colours[v] >> (c * 8)) & 0xffu) * (light > 0.0f ? light : 0.0f);
                    rgba |= static_cast<uint32_t>(value < 255.0f ? value : 255.0f) << (c * 8);
                }
                if (noLight)
                    rgba = batch.colours[v] & 0xffffffu;
                const uint32_t alpha = ((batch.colours[v] >> 24) & 0xffu) * in.fade / 0x80u;
                skinned[v].rgba = rgba | std::min<uint32_t>(alpha, 0xffu) << 24;
            }
            std::vector<bozo::render::Vertex> &triangles = d.vertices;
            triangles.clear();
            for (size_t i = 2; i < skinned.size(); ++i)
            {
                if (batch.adc[i])
                    continue;
                if (type == 3)
                {
                    if (i % 3 == 2)
                        triangles.insert(triangles.end(), {skinned[i - 2], skinned[i - 1], skinned[i]});
                }
                else if (type == 4)
                    triangles.insert(triangles.end(), {skinned[i - 2], skinned[i - 1], skinned[i]});
                else
                    triangles.insert(triangles.end(), {skinned[0], skinned[i - 1], skinned[i]});
            }
            if (!triangles.empty())
                clipToDepthRange(triangles, d.matrix);
            if (d.silhouette)
                for (auto &v : triangles)
                    v.rgba = (v.rgba & 0xff000000u) | d.silhouetteColour;
        }

        void buildStaticBatch(Deferred &d)
        {
            const Batch &batch = *d.batch;
            const Node &node = *d.node;
            const uint32_t type = batch.prim & 7u;
            const float *matrix = d.matrix;
            thread_local std::vector<bozo::render::Vertex> v;
            v.assign(batch.vertices.begin(), batch.vertices.end());
            for (size_t i = 0; i < v.size(); ++i)
            {
                const uint32_t c = batch.colours[i];
                v[i].u += d.stShift[0];
                v[i].v += d.stShift[1];
                v[i].rgba = batch.colourMode == 1 ? (node.colours.empty() ? 0x80808080u : node.colours[c & 0xffu]) : c;
                // Set 0's program 0x3b38 (type 4): RGBA = colour + (delta - bias) x weight, FTOI0 (truncated), the GS
                // keeping each field's low byte.
                if (batch.colourMode == 2)
                {
                    const float w = d.colourWeights[batch.weightIndex[i]];
                    uint32_t rgba = 0;
                    for (int k = 0; k < 4; ++k)
                    {
                        const float base = static_cast<float>((c >> (k * 8)) & 0xffu);
                        const float value = base + (static_cast<float>(batch.deltas[i][k]) - d.colourBias) * w;
                        rgba |= (static_cast<uint32_t>(static_cast<int32_t>(value)) & 0xffu) << (k * 8);
                    }
                    v[i].rgba = rgba;
                }
                // The VU programs' fog (fog_spec 1): F = min(K / clip.w, 255), K = DS+0x54c; GS F 255 = no fog.
                if (d.fogged)
                {
                    const float w = matrix[3] * v[i].x + matrix[7] * v[i].y + matrix[11] * v[i].z + matrix[15];
                    const float f = d.fogK / w;
                    v[i].fog = w > 0.0f ? (f < 255.0f ? f : 255.0f) / 255.0f : 1.0f;
                }
            }
            std::vector<bozo::render::Vertex> &triangles = d.vertices;
            triangles.clear();
            for (size_t i = 2; i < v.size(); ++i)
            {
                if (batch.adc[i])
                    continue;
                if (type == 3)
                {
                    if (i % 3 == 2)
                        triangles.insert(triangles.end(), {v[i - 2], v[i - 1], v[i]});
                }
                else if (type == 4)
                    triangles.insert(triangles.end(), {v[i - 2], v[i - 1], v[i]});
                else
                    triangles.insert(triangles.end(), {v[0], v[i - 1], v[i]});
            }
            if (d.clip && !triangles.empty())
                clipToDepthRange(triangles, matrix);
        }

        class DrawQueue
        {
        public:
            DrawQueue()
            {
                const char *n = env("TTA_DRAW_THREADS");
                const unsigned cores = std::max(1u, std::thread::hardware_concurrency());
                const unsigned want = n ? static_cast<unsigned>(std::atoi(n)) : std::min(6u, cores > 4u ? cores / 2u : 1u);
                for (unsigned i = 0; i < want; ++i)
                    m_workers.emplace_back([this] { work(); });
            }
            ~DrawQueue()
            {
                {
                    std::lock_guard lock(m_mutex);
                    m_stop = true;
                }
                m_wake.notify_all();
                for (auto &t : m_workers)
                    t.join();
            }

            // The next entry, in order; `job`: its vertices come from a job (a static batch), else they are set now.
            Deferred &push(bool job)
            {
                if (m_count == m_entries.size())
                    m_entries.emplace_back();
                Deferred &d = m_entries[m_count++];
                d.batch = nullptr;
                d.node = nullptr;
                d.stShift[0] = d.stShift[1] = 0.0f; // else a static draw keeps the last animated one's (issue #57)
                d.fullWidth = false;
                d.skin = nullptr;
                d.silhouette = false;
                d.copyFrom = -1;
                d.key = m_key;
                d.base = m_base;
                d.ids.clear();
                m_jobs += job ? 1 : 0;
                return d;
            }
            // The key push() gives the entries that follow (0: none), and what alike instances share (0: the key).
            void setKey(uint64_t key, uint64_t base = 0)
            {
                m_key = key;
                m_base = base;
            }
            long index(const Deferred &d) const { return static_cast<long>(&d - m_entries.data()); }
            Deferred &lastEntry() { return m_entries[m_count - 1]; }

            // A skinned draw's inputs, kept until the flush (by index: the pool grows).
            size_t pushSkinInputs()
            {
                if (m_skinCount == m_skins.size())
                    m_skins.emplace_back();
                return m_skinCount++;
            }
            SkinInputs &skinInputs(size_t i) { return m_skins[i]; }

            void flush()
            {
                if (m_count == 0)
                    return;
                if (m_jobs > 0)
                    runJobs();
                auto &renderer = bozo::render::Renderer::instance();
                uint64_t lastKey = 0;
                // TTA_DRAW_DUMP=<game frame>: every queued draw of that frame, in order (debugging).
                if (static const char *dump = env("TTA_DRAW_DUMP"); dump && static_cast<uint32_t>(std::atoi(dump)) == g_dumpFrame)
                    for (size_t i = 0; i < m_count; ++i)
                    {
                        const Deferred &d = m_entries[i];
                        const auto &v = d.copyFrom >= 0 ? m_entries[static_cast<size_t>(d.copyFrom)].vertices : d.vertices;
                        const auto &m = d.material;
                        uint32_t lo = 0xffffffffu, hi = 0;
                        for (const auto &q : v)
                            lo = std::min(lo, q.rgba), hi = std::max(hi, q.rgba);
                        std::printf("[tta:draw] %zu: %zu verts blend %d gs %d(%u%u%u%u fix %u) mask %x tex %d key %llx z %d/%d at %d ref %u fog %d rgba %08x..%08x\n",
                                    i, v.size(), static_cast<int>(m.blend), m.gsBlend ? 1 : 0, m.blendA, m.blendB, m.blendC, m.blendD,
                                    m.blendFix, m.colourMask, m.textured ? 1 : 0,
                                    d.texture ? static_cast<unsigned long long>(d.texture->key) : 0ull, m.depthTest ? 1 : 0,
                                    m.depthWrite ? 1 : 0, m.alphaTest ? 1 : 0, m.alphaRef, m.fog ? 1 : 0, lo, hi);
                    }
                renderer.setKey(0);
                for (size_t i = 0; i < m_count; ++i)
                {
                    Deferred &d = m_entries[i];
                    const auto &vertices = d.copyFrom >= 0 ? m_entries[static_cast<size_t>(d.copyFrom)].vertices : d.vertices;
                    // Widescreen: x' = 2048 + (x - 2048) 3/4 after the projection, i.e. row 0 = 3/4 row 0 + 512 row 3.
                    if (widescreen() && !d.fullWidth)
                        for (int c = 0; c < 4; ++c)
                            d.matrix[4 * c] = kWideSqueeze * d.matrix[4 * c] + 2048.0f * (1.0f - kWideSqueeze) * d.matrix[4 * c + 3];
                    // TTA_DRAW_SKIP=<texture key, hex>: that texture's draws left out (debugging).
                    // bN: blend N's draws; untex: the untextured ones; mN: colour mask N; vN: N vertices; several, comma separated.
                    static const std::string skipList = [] { const char *e = env("TTA_DRAW_SKIP"); return std::string(e ? e : ""); }();
                    bool skipped = false;
                    if (!skipList.empty())
                    {
                        char text[24];
                        std::snprintf(text, sizeof(text), "%llx", d.texture ? static_cast<unsigned long long>(d.texture->key) : 0ull);
                        const std::string blend = "b" + std::to_string(static_cast<int>(d.material.blend));
                        std::istringstream in(skipList);
                        for (std::string item; std::getline(in, item, ',') && !skipped;)
                            skipped = (d.texture && item == text) || item == blend || (item == "untex" && !d.material.textured) ||
                                      item == "m" + std::to_string(d.material.colourMask) ||
                                      item == "v" + std::to_string(vertices.size());
                    }
                    if (!vertices.empty() && !skipped)
                    {
                        if (d.key != lastKey)
                            renderer.setKey(lastKey = d.key, d.base);
                        if (!d.ids.empty() && d.ids.size() * 3 == vertices.size())
                        {
                            // Tracked draws are in screen space (no matrix): widescreen's squeeze on the vertices.
                            const bozo::render::Vertex *v = vertices.data();
                            static std::vector<bozo::render::Vertex> wide;
                            if (widescreen())
                            {
                                wide.assign(vertices.begin(), vertices.end());
                                for (auto &q : wide)
                                    q.x = wideX(q.x);
                                v = wide.data();
                            }
                            renderer.drawTracked(d.material, v, static_cast<uint32_t>(vertices.size()), d.texture, d.ids.data());
                        }
                        else
                            renderer.draw(d.material, d.matrix, vertices.data(), static_cast<uint32_t>(vertices.size()), d.texture);
                    }
                    d.texture.reset();
                }
                renderer.setKey(0); // the 2D and the screen filters that follow: not interpolated
                m_count = 0;
                m_jobs = 0;
                m_skinCount = 0;
            }

        private:
            // The entries [0, m_count) shared out: the workers and the game thread take them by index until none is
            // left. m_total is what the takers compare with: 0 outside a run, so a worker late out of the last run
            // never touches entries the game thread is filling.
            void runJobs()
            {
                m_done.store(0);
                m_total.store(m_count);
                m_next.store(0);
                if (!m_workers.empty())
                {
                    {
                        std::lock_guard lock(m_mutex);
                        ++m_generation;
                    }
                    m_wake.notify_all();
                }
                drain();
                if (!m_workers.empty())
                {
                    std::unique_lock lock(m_mutex);
                    m_finished.wait(lock, [&] { return m_done.load() >= m_count; });
                }
                m_total.store(0);
            }
            void drain()
            {
                for (;;)
                {
                    const size_t i = m_next.fetch_add(1);
                    if (i >= m_total.load())
                        return;
                    Deferred &d = m_entries[i];
                    if (d.batch)
                        buildStaticBatch(d);
                    else if (d.skin)
                        buildSkinBatch(d, m_skins[d.skinInputs]);
                    if (m_done.fetch_add(1) + 1 >= m_total.load())
                    {
                        std::lock_guard lock(m_mutex);
                        m_finished.notify_all();
                    }
                }
            }
            void work()
            {
                uint64_t seen = 0;
                for (;;)
                {
                    {
                        std::unique_lock lock(m_mutex);
                        m_wake.wait(lock, [&] { return m_stop || m_generation != seen; });
                        if (m_stop)
                            return;
                        seen = m_generation;
                    }
                    drain();
                }
            }

            std::vector<Deferred> m_entries; // reused: their vertex buffers keep their capacity
            size_t m_count = 0;
            std::vector<SkinInputs> m_skins;
            size_t m_skinCount = 0;
            int m_jobs = 0;
            std::vector<std::thread> m_workers;
            std::mutex m_mutex;
            std::condition_variable m_wake, m_finished;
            uint64_t m_generation = 0;
            bool m_stop = false;
            uint64_t m_key = 0, m_base = 0;
            std::atomic<size_t> m_next{0}, m_done{0}, m_total{0};
        };

        DrawQueue &drawQueue()
        {
            static DrawQueue queue;
            return queue;
        }

        // A draw whose vertices are ready, queued in order (the vertices copied).
        void queueDraw(const bozo::render::Material &material, const float matrix[16], const bozo::render::Vertex *vertices,
                       uint32_t count, std::shared_ptr<const bozo::render::Texture> texture = nullptr)
        {
            if (count == 0)
                return;
            Deferred &d = drawQueue().push(false);
            d.material = material;
            std::memcpy(d.matrix, matrix, sizeof(d.matrix));
            d.texture = std::move(texture);
            d.vertices.assign(vertices, vertices + count);
        }

        // Shader type 5's texture animation: set 1's program 0x58 reads the parameter qword P after each PRIM tag (kept by
        // the converter as pseudo-registers 0xf0 = (x, y), 0xf1 = (z, w)) and adds floor(frac(P.xy x T) x P.z) x P.w to
        // s and t, T = VU 130.x, the time 0x221630 stores at DS+0x530 (the game's counter / 29970) before the render.
        // The river's flow sheet (Cobj 33: P = (0, 22, 16384, 1/16384), a scroll in t) and the ripple quad (Cobj
        // 70000: (1000, 0, 8, 1/8), an 8-frame flipbook in s). TTA_NO_TEXTURE_ANIMATION=1 leaves them still.
        void textureAnimation(const uint8_t *rdram, const Batch &batch, float shift[2])
        {
            static const bool off = env("TTA_NO_TEXTURE_ANIMATION") != nullptr;
            if (off)
                return;
            uint64_t xy = 0, zw = 0;
            bool found = false;
            for (const auto &[reg, value] : batch.registers)
                if (reg == 0xf0)
                    xy = value, found = true;
                else if (reg == 0xf1)
                    zw = value;
            if (!found)
                return;
            const auto asFloat = [](uint32_t bits)
            {
                float f;
                std::memcpy(&f, &bits, 4);
                return f;
            };
            const float time = readFloat(rdram, read32(rdram, addr::draw_state) + 0x530);
            const float p[4] = {asFloat(static_cast<uint32_t>(xy)), asFloat(static_cast<uint32_t>(xy >> 32)),
                                asFloat(static_cast<uint32_t>(zw)), asFloat(static_cast<uint32_t>(zw >> 32))};
            for (int c = 0; c < 2; ++c)
            {
                const float a = p[c] * time;
                const float f = a - static_cast<float>(static_cast<int32_t>(a)); // FTOI0 truncates
                shift[c] = static_cast<float>(static_cast<int32_t>(f * p[2])) * p[3];
            }
            if (traceLevel() >= 2)
            {
                static uint32_t n = 0;
                if (n++ % 120 == 0)
                    std::printf("[tta:3d] texture animation frame %u: T %g P (%g %g %g %g) shift (%g %g)\n", frame(rdram), time,
                                p[0], p[1], p[2], p[3], shift[0], shift[1]);
            }
        }

        // A key told apart from the same `base` drawn earlier in this game frame (its n-th draw: base ^ n x a large odd
        // constant; the first keeps the base), so each draw of an object drawn several times has its own key.
        uint64_t instanceKey(const uint8_t *rdram, uint64_t base)
        {
            static std::unordered_map<uint64_t, uint32_t> seen;
            static uint32_t seenFrame = ~0u;
            if (frame(rdram) != seenFrame)
            {
                seen.clear();
                seenFrame = frame(rdram);
            }
            const uint32_t n = seen[base]++;
            return n == 0 ? base : base ^ (static_cast<uint64_t>(n) * 0xc2b2ae3d27d4eb4full);
        }

        // instanceKey for a node drawn at screen point (x, y) that may be drawn several times a frame: each draw takes
        // the key of the nearest unclaimed draw of that node the frame before, not of the draw at its rank. By rank, the
        // battle's selection ring paired with another character's ring whenever the rings' number or order changed, and
        // the frames between the game's drew it part way between the two: off its character's feet (issue #27, seen at
        // more than 60 frames a second). A node drawn once keeps its plain key. TTA_KEY_BY_RANK=1 for the old way.
        uint64_t instanceKeyNear(const uint8_t *rdram, uint64_t base, float x, float y)
        {
            static const bool byRank = env("TTA_KEY_BY_RANK") != nullptr;
            if (byRank)
                return instanceKey(rdram, base);
            struct Draw
            {
                float x, y;
                uint64_t key;
                bool claimed;
            };
            static std::unordered_map<uint64_t, std::vector<Draw>> before, now;
            static uint32_t nowFrame = ~0u;
            if (frame(rdram) != nowFrame)
            {
                before.swap(now);
                now.clear();
                nowFrame = frame(rdram);
            }
            auto &mine = now[base];
            if (mine.size() >= 32) // a node drawn this often (foliage): by rank, the matching would cost too much
            {
                const uint64_t key = base ^ (static_cast<uint64_t>(mine.size()) * 0xc2b2ae3d27d4eb4full);
                mine.push_back({x, y, key, true});
                return key;
            }
            const auto taken = [&](uint64_t key)
            {
                return std::any_of(mine.begin(), mine.end(), [&](const Draw &d) { return d.key == key; });
            };
            uint64_t key = 0;
            bool found = false;
            if (auto prev = before.find(base); prev != before.end())
            {
                Draw *best = nullptr;
                float bestDistance = 0.0f;
                for (Draw &d : prev->second)
                {
                    const float distance = (d.x - x) * (d.x - x) + (d.y - y) * (d.y - y);
                    if (!d.claimed && !taken(d.key) && (!best || distance < bestDistance))
                    {
                        best = &d;
                        bestDistance = distance;
                    }
                }
                if (best)
                {
                    best->claimed = true;
                    key = best->key;
                    found = true;
                }
            }
            if (!found)
                for (uint64_t n = 0;; ++n)
                {
                    key = n == 0 ? base : base ^ (n * 0xc2b2ae3d27d4eb4full);
                    if (!taken(key))
                        break;
                }
            mine.push_back({x, y, key, false});
            return key;
        }

        // The payload of the resource whose node drawFor draws (its batches' TEX1 lie in it), 0 elsewhere.
        uint32_t g_drawPayload = 0;

        // A batch's TEX1 as the game set it. On the disc the meshes' TEX1 is 0; the game writes the real one when it loads
        // them: 0xffffffc00000016c on the ground (MXL 3: three levels below the image, MMAG and MMIN linear, the levels
        // blended, K -4) and ...160 on the rest (no levels). Without the levels the ground's distant textures were drawn
        // from the full image, a different texel every frame as the camera moved: the "shuffling" backgrounds of East
        // Moria, the Gullies and the warg caves (issue #24). The levels go through the renderer's GS LOD (Mipmap::FromQ,
        // -log2(1/w) 2^L + K). Only with texture smoothing off ("as the console does"); the PC's smoothing keeps its own.
        // TTA_NO_TEX1=1: as before.
        void gsTex1(uint64_t tex1, bozo::render::Material &material)
        {
            static const bool off = env("TTA_NO_TEX1") != nullptr;
            if (off || bozo::render::Renderer::instance().textureSmoothing() > 0)
                return;
            const uint32_t mxl = static_cast<uint32_t>((tex1 >> 2) & 7u), mmin = static_cast<uint32_t>((tex1 >> 6) & 7u);
            if (mxl == 0u || mmin < 2u) // one level: what the batch draws already
                return;
            auto &mip = material.mipmap;
            mip.levels = static_cast<uint8_t>(mxl);
            mip.linearTexel = mmin == 4u || mmin == 5u;
            mip.linearLevels = mmin == 3u || mmin == 5u;
            mip.lod = (tex1 & 1u) ? bozo::render::Material::Mipmap::Lod::Fixed : bozo::render::Material::Mipmap::Lod::FromQ;
            mip.shift = static_cast<uint8_t>((tex1 >> 19) & 3u);
            const int32_t k = static_cast<int32_t>(static_cast<uint32_t>(tex1 >> 32) << 20) >> 20; // signed 12 bits, 7.4
            mip.bias = static_cast<float>(k) / 16.0f;
        }

        // Scenery the game loads without levels (TEX1 ...160: MXL 0), most of Rohan's ground, its hills and walls among it:
        // the GS drew the full image at every distance, and so did the port: the far texels of such a texture changed
        // from frame to frame as the camera moved, the shimmer issue #24 still saw
        // at Rohan's bridge after gsTex1 gave the ground of Moria and the Gullies its levels. A solid texture (no texel
        // cut out) drawn without levels of the game's gets the GPU's own, blended, chosen by the distance as the GS
        // chooses the ground's (Lod::FromQ, -log2(1/w) + K). By the screen footprint instead (texture smoothing's
        // trilinear, without its anisotropy) the ground at a slant blurred long before it was far: the forest battle's
        // pebbles came out flat. K -5, one level later than the game's own ground (-4): on Rohan's far hill the shimmer
        // between frames falls from 11.5 to 6.3 (aligned frame differences; 4.9 at -4, but the hill went flat), and
        // the near ground keeps every texel. TTA_DISTANT_K sets K. Cut-out textures (leaves, grass) keep the full
        // image: their levels would thin out with the distance. Texture smoothing on already gives every draw levels.
        // TTA_NO_DISTANT_LEVELS=1: as before.
        void distantLevels(bozo::render::Material &material)
        {
            static const bool off = env("TTA_NO_DISTANT_LEVELS") != nullptr;
            auto &mip = material.mipmap;
            if (off || mip.levels != 0u || bozo::render::Renderer::instance().textureSmoothing() > 0)
                return;
            // Three levels below the image, as the game gives its own ground (MXL 3): enough for the ground's shimmer
            // (#24: the same as down to 1 x 1), and the sky, the farthest thing drawn, keeps its clouds' detail (issue #46:
            // down to 1 x 1 it was drawn from its smallest levels, a blur). TTA_DISTANT_LEVELS=<n> to compare.
            static const uint8_t levels = []
            {
                const char *e = env("TTA_DISTANT_LEVELS");
                return static_cast<uint8_t>(e && *e ? std::atoi(e) : 3);
            }();
            mip.levels = levels;
            mip.linearTexel = true;
            mip.linearLevels = true;
            mip.lod = bozo::render::Material::Mipmap::Lod::FromQ;
            mip.shift = 0;
            static const float k = []
            {
                const char *e = env("TTA_DISTANT_K");
                return e && *e ? static_cast<float>(std::atof(e)) : -5.0f;
            }();
            mip.bias = k;
        }

        void drawNode(const uint8_t *rdram, const Mesh &mesh, const Node &node, const float screen[16])
        {
            const Node *source = &node;
            if (node.kind == 1)
            {
                auto at = mesh.offsetByNumber.find(node.master);
                if (at == mesh.offsetByNumber.end())
                    return;
                source = &mesh.byOffset.at(at->second);
            }
            float matrix[16];
            if (node.hasMatrix)
                multiply(screen, node.matrix, matrix);
            else
                std::memcpy(matrix, screen, sizeof(matrix));
            // The scene's fog (fog_spec 1): K at DS+0x54c, FOGCOL at DS+0x720 (R, G, B bytes).
            const uint32_t ds = read32(rdram, addr::draw_state);
            const float fogK = readFloat(rdram, ds + 0x54c);
            const uint32_t fogColour = read32(rdram, ds + 0x720) & 0xffffffu;
            if (traceLevel() >= 2)
            {
                static uint32_t lastFrame = 0, fogBatches = 0, batches = 0;
                if (frame(rdram) / 120 != lastFrame / 120)
                {
                    std::printf("[tta:fog] frame %u: K %g colour %06x, %u of %u batches fogged\n", frame(rdram), fogK, fogColour,
                                fogBatches, batches);
                    fogBatches = batches = 0;
                }
                lastFrame = frame(rdram);
                for (const Batch &batch : source->batches)
                {
                    ++batches;
                    fogBatches += (batch.prim & 0x20u) ? 1u : 0u;
                }
            }
            for (const Batch &batch : source->batches)
            {
                const uint32_t type = batch.prim & 7u;
                if (type < 3 || type > 5 || batch.vertices.size() < 3)
                    continue;
                if (!batch.boundsKnown)
                {
                    for (int c = 0; c < 3; ++c)
                    {
                        batch.lo[c] = 1e30f;
                        batch.hi[c] = -1e30f;
                    }
                    batch.insideU = batch.insideV = true;
                    for (const auto &p : batch.vertices)
                    {
                        const float q[3] = {p.x, p.y, p.z};
                        for (int c = 0; c < 3; ++c)
                        {
                            batch.lo[c] = std::fmin(batch.lo[c], q[c]);
                            batch.hi[c] = std::fmax(batch.hi[c], q[c]);
                        }
                        batch.insideU = batch.insideU && p.u >= 0.0f && p.u <= 1.0f;
                        batch.insideV = batch.insideV && p.v >= 0.0f && p.v <= 1.0f;
                    }
                    batch.boundsKnown = true;
                }
                const bool fogged = (batch.prim & 0x20u) != 0;
                bozo::render::Material material;
                material.depthTest = true;
                // Z writes follow ZBUF_1's ZMSK (bit 32; DS+0x120, on for the scene, 0x1a8600), not PRIM.ABE: the
                // whole scene (sky, ground, trees) is drawn with ABE and opaque texels (alpha 0x80), and a cut-out texel
                // fails the alpha test, which writes nothing on the GS either.
                material.depthWrite = ((read64(rdram, ds + 0x120) >> 32) & 1u) == 0;
                material.blend = (batch.prim & 0x40u) ? bozo::render::Material::Blend::Alpha
                                                     : bozo::render::Material::Blend::Opaque;
                // A blended batch without an ALPHA_1 of its own blends with the one in force (DS+0x100): the battle
                // menu's selection ring (Cobj 17, an opaque black-backed texture) is drawn with 0x68, Cs * FIX + Cd
                // (FIX pulsing 0x1d..0x22), so its black adds nothing.
                bool ownAlpha = false;
                for (const auto &[reg, value] : batch.registers)
                    ownAlpha = ownAlpha || reg == 0x42 || reg == 0x43;
                if ((batch.prim & 0x40u) && !ownAlpha && !env("TTA_NO_DS_ALPHA"))
                {
                    const uint64_t alpha = read64(rdram, ds + 0x100);
                    material.gsBlend = true;
                    material.blendA = static_cast<uint8_t>(alpha & 3u);
                    material.blendB = static_cast<uint8_t>((alpha >> 2) & 3u);
                    material.blendC = static_cast<uint8_t>((alpha >> 4) & 3u);
                    material.blendD = static_cast<uint8_t>((alpha >> 6) & 3u);
                    material.blendFix = static_cast<uint8_t>((alpha >> 32) & 0xffu);
                }
                // The depth test follows the TEST in force (DS+0x140, or the batch's own): GEQUAL for the scene
                // (0x5000d), ALWAYS for the HUD's 3D models drawn after the scene, such as the Perfect Mode ring
                // (isfx.UI_PerfectFull's gold ring, TEST 0x3080a), which the ground and weapons nearer the camera hid
                // natively (issue #18). TTA_MESH_DEPTH_ALWAYS_TESTED=1 for the old way.
                uint64_t depthTest = read64(rdram, ds + 0x140);
                for (const auto &[reg, value] : batch.registers)
                    if (reg == 0x47 || reg == 0x48)
                        depthTest = value;
                static const bool alwaysTested = env("TTA_MESH_DEPTH_ALWAYS_TESTED") != nullptr;
                if (!alwaysTested && (depthTest & 0x10000u) && ((depthTest >> 17) & 3u) == 1u)
                    material.depthTest = false;
                for (const auto &[reg, value] : batch.registers)
                {
                    if (reg == 0x42 || reg == 0x43) // ALPHA_1/2
                        material.blend = (batch.prim & 0x40u) ? bozo::render::blendOf(value) : material.blend;
                    else if (reg == 0x47 || reg == 0x48) // TEST_1/2
                    {
                        if (value & 1u)
                        {
                            material.alphaTest = true;
                            material.alphaFunc = static_cast<bozo::render::Material::AlphaFunc>((value >> 1) & 7u);
                            material.alphaRef = static_cast<uint8_t>((value >> 4) & 0xffu);
                        }
                    }
                    else if (reg == 0x08 || reg == 0x09) // CLAMP_1/2
                    {
                        material.clampU = (value & 3u) == 1u;
                        material.clampV = ((value >> 2) & 3u) == 1u;
                    }
                    else if (reg == 0xf2 && g_drawPayload) // TEX1, in the payload where the game wrote it at load
                        gsTex1(read64(rdram, g_drawPayload + static_cast<uint32_t>(value)), material);
                }
                // The edges of a texture drawn within [0, 1]: the GPU's bilinear filter, through REPEAT, mixes in the
                // opposite edge half a texel deep (gsTex1: the game sets linear filters at load): Rohan's sky panorama (two 512 x
                // 512 textures whose own edges differ, each matching the other's) showed a light vertical line where
                // its panels meet. A batch whose coordinates stay within [0, 1] on an axis is clamped there; the
                // animated ones (types 4 and 5: s / t shifted) keep wrapping.
                if (node.shader != 4 && node.shader != 5 && !env("TTA_NO_EDGE_CLAMP"))
                {
                    material.clampU = material.clampU || batch.insideU;
                    material.clampV = material.clampV || batch.insideV;
                }
                if (batch.textureKnown != textureEpoch())
                {
                    batch.textureCache = (batch.prim & 0x10u) && batch.texture ? textureById(batch.texture) : nullptr;
                    batch.textureKnown = textureEpoch();
                    const auto &t = batch.textureCache;
                    batch.textureSolid = t && std::all_of(t->rgba.begin(), t->rgba.end(), [](uint32_t p) { return (p >> 24) >= 0x80u; });
                    // TTA_MISSING_TRACE=1: each texture id a textured batch asks for and does not find (once per id).
                    if (static const bool missingTrace = env("TTA_MISSING_TRACE") != nullptr; missingTrace && !t && (batch.prim & 0x10u) && batch.texture)
                    {
                        static std::set<uint64_t> told;
                        if (told.insert(batch.texture).second)
                            std::printf("[tta:missing] frame %u: texture %016llx\n", frame(rdram), static_cast<unsigned long long>(batch.texture));
                    }
                }
                const std::shared_ptr<const bozo::render::Texture> &texture = batch.textureCache;
                if (texture && batch.textureSolid)
                    distantLevels(material);
                material.fog = fogged;
                material.fogColour = fogColour;
                material.textured = texture != nullptr;
                if (texture)
                {
                    material.tex0 = texture->key;
                    // Without a TEST of its own the batch keeps the shader's cut-out test (leaves, grass, branches: their
                    // texels are 0 or 0x80 in alpha).
                    if (!material.alphaTest && !env("TTA_NO_CUTOUT"))
                    {
                        material.alphaTest = true;
                        material.alphaFunc = bozo::render::Material::AlphaFunc::Greater;
                        material.alphaRef = 0; // the scene's TEST (0x1a8600): alpha > 0
                    }
                }
                // The vertices (colours, fog, triangles, clipping) are the queue's job.
                Deferred &d = drawQueue().push(true);
                d.material = material;
                std::memcpy(d.matrix, matrix, sizeof(d.matrix));
                d.texture = texture;
                d.batch = &batch;
                d.node = &node;
                d.fogK = fogK;
                d.fogged = fogged;
                d.clip = !boxInsideDepthRange(batch.lo, batch.hi, matrix);
                if (node.shader == 5 || node.shader == 4)
                    textureAnimation(rdram, batch, d.stShift);
                if (batch.colourMode == 2)
                {
                    for (int k = 0; k < 4; ++k)
                        d.colourWeights[k] = readFloat(rdram, ds + 0x5cc + 0x10 * k);
                    d.colourBias = readFloat(rdram, ds + 0x534) - 8388608.0f;
                }
            }
        }

        // A node's converted batches, drawn with the game's current screen matrix.


        void drawFor(const uint8_t *rdram, uint32_t node)
        {
            // Only the passes into the displayed frame (FBP 0 / kSecondFbp, the draw state's FRAME_1 at DS+0x150): an
            // off-screen pass has its own camera and target (not drawn yet).
            const uint32_t ds = read32(rdram, addr::draw_state), fbp = read32(rdram, ds + 0x150) & 0x1ffu;
            if (!isFrameBuffer(fbp))
            {
                count(rdram, g_offscreen);
                return;
            }
            noteSceneFbp(fbp);
            {
                const uint32_t record = read32(rdram, node);
                std::string type;
                uint32_t index = 0, offset = 0, size = 0;
                const std::shared_ptr<Mesh> mesh = resourceAt(record, type, index, offset, size)
                                                       ? meshFor(rdram, type, index, size, record, offset)
                                                       : nullptr;
                const Mesh *m = mesh.get();
                const auto it = m ? m->byOffset.find(offset) : decltype(m->byOffset)::const_iterator{};
                if (!m || it == m->byOffset.end())
                {
                    count(rdram, g_missing);
                    if (traceLevel() >= 2)
                    {
                        static std::set<std::string> seen;
                        char key[96];
                        std::snprintf(key, sizeof(key), "%s %u +%x (payload %x bytes)", type.c_str(), index, offset, size);
                        if (seen.insert(key).second)
                            std::printf("[tta:3d] without a mesh: %s%s (frame %u)\n", key, m ? ", no node there" : "",
                                        frame(rdram));
                    }
                }
                else if (it->second.kind == 2 || it->second.kind == 3) // not converted, or skinned (drawSkin)
                {
                    count(rdram, g_unconverted);
                    if (traceLevel() >= 2)
                    {
                        static std::set<std::string> seen;
                        char key[96];
                        std::snprintf(key, sizeof(key), "%s %u +%x shader %d", type.c_str(), index, offset, it->second.shader);
                        if (seen.insert(key).second)
                            std::printf("[tta:3d] %s: %s (frame %u)\n",
                                        it->second.kind == 2 ? "not converted" : "skinned (the skin path draws it)", key, frame(rdram));
                    }
                }
                else
                {
                    // RC+0x2e0: object (RC+0x20) -> GS screen, the 2048 centre and Z range in it (= RC+0x1a0, world ->
                    // screen, while RC+0x20 is the identity: terrain). A type-21 node's instance matrix comes on top.
                    const uint32_t rc = read32(rdram, read32(rdram, addr::render_context));
                    float screen[16];
                    for (int i = 0; i < 16; ++i)
                        screen[i] = readFloat(rdram, rc + 0x2e0 + i * 4);
                    // TTA_3D_ONLY=<hex offset>[,...]: draw only these record offsets (debugging).
                    if (const char *only = env("TTA_3D_ONLY"))
                    {
                        char want[16];
                        std::snprintf(want, sizeof(want), "%x", offset);
                        bool listed = false;
                        for (const char *p = only; *p && !listed;)
                        {
                            const char *e = std::strchr(p, ',');
                            const size_t len = e ? static_cast<size_t>(e - p) : std::strlen(p);
                            listed = len == std::strlen(want) && std::strncmp(p, want, len) == 0;
                            p = e ? e + 1 : p + len;
                        }
                        if (!listed)
                            return;
                    }
                    // Its key for frames between the game's: the node in RAM (a placed instance), the node as what the
                    // alike draws share. A node drawn more than once (the selection ring under each character) takes the
                    // key of its nearest draw the frame before (instanceKeyNear).
                    const uint64_t base = (1ull << 40) | node;
                    const float w = screen[15] != 0.0f ? screen[15] : 1.0f;
                    drawQueue().setKey(instanceKeyNear(rdram, base, screen[12] / w, screen[13] / w), base);
                    std::memcpy(g_lastMeshScreen, screen, sizeof(screen));
                    g_drawPayload = record - offset;
                    drawNode(rdram, *m, it->second, screen);
                    g_drawPayload = 0;
                    drawQueue().setKey(0);
                    count(rdram, g_drawn);
                    // TTA_3D_DUMP_FRAME=<n>: every node drawn in frame n, with its screen bounds (GS pixels, 2048 centre)
                    // and the camera's place; =%<n> every n-th frame.
                    const char *d = env("TTA_3D_DUMP_FRAME");
                    const uint32_t f = frame(rdram);
                    if (d && (d[0] == '%' ? f % static_cast<uint32_t>(std::max(1, std::atoi(d + 1))) == 0
                                          : f == static_cast<uint32_t>(std::atoi(d))))
                    {
                        const Node &n = it->second.kind == 1 ? m->byOffset.at(m->offsetByNumber.at(it->second.master)) : it->second;
                        float mat[16];
                        if (it->second.hasMatrix)
                            multiply(screen, it->second.matrix, mat);
                        else
                            std::memcpy(mat, screen, sizeof(mat));
                        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f, w0 = 1e9f, w1 = -1e9f;
                        size_t verts = 0;
                        for (const Batch &b : n.batches)
                            for (const auto &v : b.vertices)
                            {
                                const float w = mat[3] * v.x + mat[7] * v.y + mat[11] * v.z + mat[15];
                                ++verts;
                                w0 = std::fmin(w0, w);
                                w1 = std::fmax(w1, w);
                                if (w <= 0.0f)
                                    continue;
                                const float x = (mat[0] * v.x + mat[4] * v.y + mat[8] * v.z + mat[12]) / w;
                                const float y = (mat[1] * v.x + mat[5] * v.y + mat[9] * v.z + mat[13]) / w;
                                x0 = std::fmin(x0, x); x1 = std::fmax(x1, x); y0 = std::fmin(y0, y); y1 = std::fmax(y1, y);
                            }
                        std::printf("[tta:dump] %s %u +%x kind %d shader %d: %zu batches %zu verts, x %.0f..%.0f y %.0f..%.0f w %.1f..%.1f\n",
                                    type.c_str(), index, offset, it->second.kind, it->second.shader, n.batches.size(), verts,
                                    x0, x1, y0, y1, w0, w1);
                        // The matrices it was placed by: the object's RC+0x20 and RC+0x2e0 against the skins' way
                        // (viewport RC+0x440 / 0x450 x clip RC+0x260 x RC+0x20).
                        float obj[16], clipM[16], vp[16] = {}, s1[16], s2[16];
                        for (int i = 0; i < 16; ++i)
                        {
                            obj[i] = readFloat(rdram, rc + 0x20 + i * 4);
                            clipM[i] = readFloat(rdram, rc + 0x260 + i * 4);
                        }
                        for (int r = 0; r < 3; ++r)
                        {
                            vp[r * 4 + r] = readFloat(rdram, rc + 0x440 + r * 4);
                            vp[12 + r] = readFloat(rdram, rc + 0x450 + r * 4);
                        }
                        vp[15] = 1.0f;
                        multiply(vp, clipM, s1);
                        multiply(s1, obj, s2);
                        float diff = 0.0f;
                        for (int i = 0; i < 16; ++i)
                            diff = std::fmax(diff, std::fabs(s2[i] - screen[i]) / (1.0f + std::fabs(screen[i])));
                        std::printf("[tta:dump]   RC %x object translation %.1f %.1f %.1f, diag %.3f %.3f %.3f; RC+0x2e0 vs "
                                    "viewport x clip x object: %.3g\n",
                                    rc, obj[12], obj[13], obj[14], obj[0], obj[5], obj[10], diff);
                        // The camera's world place: where the clip matrix's x, y and w rows are all zero.
                        {
                            const float *c = clipM;
                            const double a[3][3] = {{c[0], c[4], c[8]}, {c[1], c[5], c[9]}, {c[3], c[7], c[11]}};
                            const double b[3] = {-c[12], -c[13], -c[15]};
                            const auto det3 = [](const double m[3][3])
                            {
                                return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) -
                                       m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                                       m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
                            };
                            const double det = det3(a);
                            double p[3] = {};
                            for (int k = 0; det != 0.0 && k < 3; ++k)
                            {
                                double t[3][3];
                                for (int r = 0; r < 3; ++r)
                                    for (int q = 0; q < 3; ++q)
                                        t[r][q] = q == k ? b[r] : a[r][q];
                                p[k] = det3(t) / det;
                            }
                            std::printf("[tta:dump]   frame %u camera at %.1f %.1f %.1f\n", frame(rdram), p[0], p[1], p[2]);
                            std::printf("[tta:dump]   screen");
                            for (int i = 0; i < 16; ++i)
                                std::printf(" %.9g", screen[i]);
                            std::printf("\n");
                        }
                    }
                }
            }
        }

        void dumpShaderTable(const uint8_t *rdram)
        {
            static bool done = false;
            if (done || traceLevel() < 2 || frame(rdram) < 3000)
                return;
            done = true;
            for (uint32_t i = 0; i < 22; ++i)
            {
                std::printf("[tta:3d] shader type %u:", i);
                for (uint32_t w = 0; w < 0x44; w += 4)
                    std::printf(" %x", read32(rdram, addr::shader_type_table + i * 0x44 + w));
                std::printf("\n");
            }
        }

        // 0x1bdbe8 LLObj_Render(node): the node's shader render, then its children (through this same override).
        void render(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], node = ctx->r[4].uw[0];
            dumpShaderTable(rdram);
            if (traceLevel() >= 4)
            {
                static std::map<std::pair<int, int>, uint32_t> seen; // (shader type, has shader) -> nodes
                static uint32_t last = 0;
                ++seen[{rdram[(read32(rdram, node) + 0x88) & kMask], rdram[(node + 0x58) & kMask] != 0}];
                if (frame(rdram) / 300 != last)
                {
                    last = frame(rdram) / 300;
                    for (const auto &[k, n] : seen)
                        std::printf("[tta:3d] LLObj nodes frame %u: type %d shader %d x%u\n", frame(rdram), k.first, k.second, n);
                    seen.clear();
                }
            }
            if (rdram[(node + 0x58) & kMask] != 0 && rdram[(read32(rdram, node) + 0x88) & kMask] != 21)
                drawFor(rdram, node);
            orig::llobj_render(rdram, ctx, rt);
            ctx->pc = ra;
        }

        // 0x2111f8: the camera set-up (RC in a0). In widescreen the picture shows a third more on each side than the game's
        // 4:3 view, but the game culls what lies outside its own view (issue #10: Eastern Moria's save point appeared only
        // once inside the 4:3 part). The set-up makes the horizontal slope RC+0x540 = F4 x *(*(RC+0x14)+0x28) x
        // *(*(RC+0x18)+0x28) and builds the side frustum planes from it in the same call, so the second factor is widened
        // by 4/3 for the call alone and put back after: the game's own slope and planes come out as wide as the picture.
        // Nothing else in the set-up reads it (the projection, RC+0x524, comes from elsewhere). TTA_WIDE_NO_CULL=1: as
        // the game set it.
        void cameraSetup(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], rc = ctx->r[4].uw[0];
            static const bool off = env("TTA_WIDE_NO_CULL") != nullptr;
            const uint32_t dims = rc ? read32(rdram, rc + 0x18) : 0;
            const bool widen = widescreen() && !off && dims;
            g_dumpFrame = frame(rdram);
            float kept = 0.0f;
            if (widen)
            {
                kept = readFloat(rdram, dims + 0x28);
                const float wide = kept / kWideSqueeze;
                std::memcpy(rdram + ((dims + 0x28) & kMask), &wide, 4);
            }
            orig::camera_setup(rdram, ctx, rt);
            if (widen)
            {
                std::memcpy(rdram + ((dims + 0x28) & kMask), &kept, 4);
                // Only the culling planes (RC+0x548 .. 0x564) keep the wide view. The slope RC+0x540 and the scale RC+0x56c
                // (view units per screen unit) go back to the game's 4:3 values: the screen-attached effects are placed
                // with them, and the Perfect Mode ring (UI_PerfectFull) came out a third farther from the middle than the
                // HUD's bar it belongs to (issue #13). TTA_WIDE_PLACE_WIDE=1 leaves them wide.
                static const bool placeWide = env("TTA_WIDE_PLACE_WIDE") != nullptr;
                if (!placeWide)
                {
                    const float slope = readFloat(rdram, rc + 0x540) * kWideSqueeze;
                    const float scale = readFloat(rdram, rc + 0x56c) / kWideSqueeze;
                    std::memcpy(rdram + ((rc + 0x540) & kMask), &slope, 4);
                    std::memcpy(rdram + ((rc + 0x56c) & kMask), &scale, 4);
                }
            }
            ctx->pc = ra;
        }

        // 0x2221b8: the water's (type 19) per-node render, instance = node + 0x28: it only marks the node visible this
        // frame (inst+0x1e) for the water driver 0x2246e8. Natively the node's converted surface is drawn here (at rest:
        // the driver's waves, 0x2236a0, are not reproduced yet).
        void water(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            if (traceLevel() >= 2)
            {
                static uint32_t calls = 0;
                if (++calls % 60 == 1)
                {
                    std::string type;
                    uint32_t index = 0, offset = 0, size = 0;
                    resourceAt(read32(rdram, ctx->r[4].uw[0] - 0x28), type, index, offset, size);
                    std::printf("[tta:3d] water render %u: %s %u +%x (size %u) frame %u\n", calls, type.c_str(), index, offset, size,
                                frame(rdram));
                }
            }
            if (env("TTA_MIST_AT_REST"))
                drawFor(rdram, ctx->r[4].uw[0] - 0x28);
            orig::water_render(rdram, ctx, rt);
            ctx->pc = ra;
        }

        // 0x221178: the type-21 render (instanced terrain, trees), instance = node + 0x28. Called by the scene directly.
        void terrain(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], node = ctx->r[4].uw[0] - 0x28;
            drawFor(rdram, node);
            orig::type21_render(rdram, ctx, rt);
            ctx->pc = ra;
        }
    }

    namespace
    {
        // Discovery: which static shader renders run, and for which node types (TTA_3D_TRACE=3).
        std::map<std::pair<uint32_t, int>, uint32_t> g_staticCalls;

        template <uint32_t Address, void (*Original)(uint8_t *, R5900Context *, Runtime *)>
        void staticRender(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], a0 = ctx->r[4].uw[0];
            if (traceLevel() >= 3)
            {
                const uint32_t record = read32(rdram, a0 - 0x28);
                const int type = (record > 0x100000 && record < 0x2000000) ? rdram[(record + 0x88) & kMask] : -1;
                ++g_staticCalls[{Address, type}];
                if (frame(rdram) % 300 == 0 && g_staticCalls.size())
                {
                    for (const auto &[k, c] : g_staticCalls)
                        std::printf("[tta:3d] render %x node type %d: %u\n", k.first, k.second, c);
                    g_staticCalls.clear();
                }
            }
            // Type 0 (0x2207a8: the ground, rocks, static objects; instance = node + 0x28): drawn natively.
            if (Address == addr::type0_render)
                drawFor(rdram, a0 - 0x28);
            Original(rdram, ctx, rt);
            // Type 5 (0x221760: set 1, the instance's packet at inst+8 like type 0): drawn after the game's render,
            // which sets its draw state (DS mode 5) first.
            static const bool noType5 = env("TTA_NO_TYPE5") != nullptr, noType4 = env("TTA_NO_TYPE4") != nullptr;
            // Type 4 (0x220330: set 0's program 0x3b38, the flames, Cobj 19-21): likewise after the game's render, which
            // sets its additive ALPHA (0x48) and the colour animation's weights.
            if (Address == addr::type4_render && !noType4)
                drawFor(rdram, a0 - 0x28);
            if (Address == addr::type5_render && !noType5)
            {
                if (traceLevel() >= 2)
                {
                    const uint32_t ds = read32(rdram, addr::draw_state);
                    static uint32_t n = 0;
                    if (n++ < 8)
                        std::printf("[tta:3d] type 5 node %x: ALPHA_1 %llx TEST_1 %llx PRMODE %x ZBUF_1 %llx\n", a0 - 0x28,
                                    static_cast<unsigned long long>(read64(rdram, ds + 0x100)),
                                    static_cast<unsigned long long>(read64(rdram, ds + 0x140)), read32(rdram, ds + 0x6b0),
                                    static_cast<unsigned long long>(read64(rdram, ds + 0x120)));
                }
                drawFor(rdram, a0 - 0x28);
            }
            ctx->pc = ra;
        }
    }

    namespace
    {
        // ---- Characters: shader type 17, WeightedSkin (build/bozo/skin_spec.md) -----------------------------------
        // At 0x225fb0(instance = node + 0x28) the game's skin context is G = *(0x403a60) (VisualEntity E = G - 0x1d0):
        // the bone matrices *(G+0x290) (4x4 floats, rows, model space before W), W = *(G+0x294) (the character's
        // placement), the visible sections G+0x280 (128 bits), the fade G+0x2bc (0..0x80, 0 = not drawn) and the
        // lighting: order-2 coefficients at G+0x00..0x9f (C0, xx, yy, zz, xy, xz, yz, x, y, z; float4 RGB each, world
        // space), applied to the skinned normal: colour = vertex RGBA x max(c, 0). Screen: clip = p W RC+0x260, then
        // screen = clip / w x A + B (A = RC+0x440.., B = RC+0x450..). The vertices are skinned here, on the CPU.
        void transformPoint(const float m[16], const float in[3], float w, float out[3])
        {
            for (int r = 0; r < 3; ++r)
                out[r] = m[r] * in[0] + m[4 + r] * in[1] + m[8 + r] * in[2] + m[12 + r] * w;
        }

        // F10's one-frame report (requestFrameReport): asked from the window's thread, taken by the next skin draw.
        std::atomic<bool> g_reportAsked{false};
        uint32_t g_reportFrame = 0;
        bool reporting(const uint8_t *rdram)
        {
            if (g_reportAsked.exchange(false))
            {
                g_reportFrame = frame(rdram);
                std::printf("[tta:report] game frame %u\n", g_reportFrame);
            }
            return g_reportFrame != 0 && frame(rdram) == g_reportFrame;
        }

        uint32_t g_skinsDrawn = 0;
        bool g_flatDebug = false; // the type-18 pass under TTA_TYPE18_DEBUG: drawn flat magenta
        // The type-18 pass (0x2255d0): the shadow section's skinned triangles, in world space, and the screen matrix.
        bool g_shadowPass = false;
        std::vector<std::array<float, 3>> g_shadowWorld;
        struct QueuedShadow
        {
            float matrix[16];
            std::vector<bozo::render::Vertex> up, down;
            uint32_t strength = 0;
            uint64_t key = 0; // the character's volume (frames between the game's)
        };
        // This frame's volumes (the first g_shadowCount), drawn at the shadow layer (flushShadows). The entries stay between
        // frames, so their vertex storage is reused instead of copied into the queue each frame.
        std::vector<QueuedShadow> g_shadowQueue;
        size_t g_shadowCount = 0;
        uint32_t g_shadowQueueFrame = 0;
        void flushShadows(const uint8_t *rdram);
        float g_shadowScreen[16];

        // The skins' textures wrap as the static batches' do (drawFor): the GS samples them nearest, the GPU bilinear,
        // which mixes a texture's last texel with its first through REPEAT; an axis whose coordinates stay within [0, 1]
        // is clamped instead.
        void skinEdgeClamp(const Batch &batch, bozo::render::Material &material)
        {
            static const bool off = env("TTA_NO_EDGE_CLAMP") != nullptr;
            if (off)
                return;
            if (!batch.uvKnown)
            {
                batch.insideU = batch.insideV = true;
                for (const auto &p : batch.vertices)
                {
                    batch.insideU = batch.insideU && p.u >= 0.0f && p.u <= 1.0f;
                    batch.insideV = batch.insideV && p.v >= 0.0f && p.v <= 1.0f;
                }
                batch.uvKnown = true;
            }
            material.clampU = batch.insideU;
            material.clampV = batch.insideV;
        }

        void drawSkin(const uint8_t *rdram, uint32_t node)
        {
            if (reporting(rdram))
            {
                // Every character draw of the frame, before the off-screen filter: the target, the mode (G+0x2b0), the
                // fade, the sections, the light's constant term, the shine layer's inputs (0x20000: inst+0x10 / +0x14,
                // the scales 0x377a84 / 0x377a88 and colour 0x377a90, its lights G+0xa0) and the scene's ALPHA / FBMSK.
                const uint32_t g = read32(rdram, addr::skin_context), ds = read32(rdram, addr::draw_state), inst = node + 0x28;
                const uint32_t frameReg = read32(rdram, ds + 0x154);
                std::printf("[tta:report] skin node %x record %x fbp %x fbmsk %08x mode %x fade %u sections %08x %08x %08x %08x "
                            "C0 %.3f %.3f %.3f | inst+10 %x +14 %x scales %.3f %.3f colour %.3f %.3f %.3f | C0' %.3f %.3f %.3f "
                            "ALPHA %llx\n",
                            node, read32(rdram, node), read32(rdram, ds + 0x150) & 0x1ffu, frameReg, read32(rdram, g + 0x2b0),
                            rdram[(g + 0x2bc) & kMask], read32(rdram, g + 0x280), read32(rdram, g + 0x284),
                            read32(rdram, g + 0x288), read32(rdram, g + 0x28c), readFloat(rdram, g), readFloat(rdram, g + 4),
                            readFloat(rdram, g + 8), read32(rdram, inst + 0x10), read32(rdram, inst + 0x14),
                            readFloat(rdram, addr::shine_scale_a), readFloat(rdram, addr::shine_scale_b), readFloat(rdram, addr::shine_colour_r),
                            readFloat(rdram, addr::shine_colour_g), readFloat(rdram, addr::shine_colour_b), readFloat(rdram, g + 0xa0),
                            readFloat(rdram, g + 0xa4), readFloat(rdram, g + 0xa8),
                            static_cast<unsigned long long>(read64(rdram, ds + 0x100)));
                std::fflush(stdout);
            }
            // Only the passes into the displayed frame (FBP 0 / kSecondFbp): a character is also drawn into off-screen targets
            // (shadows, reflections) with other cameras.
            {
                const uint32_t ds = read32(rdram, addr::draw_state), fbp = read32(rdram, ds + 0x150) & 0x1ffu;
                if (!isFrameBuffer(fbp))
                    return;
            }
            const uint32_t record = read32(rdram, node);
            std::string type;
            uint32_t index = 0, offset = 0, size = 0;
            if (!resourceAt(record, type, index, offset, size))
                return;
            const std::shared_ptr<Mesh> mesh = meshFor(rdram, type, index, size, record, offset);
            if (!mesh)
                return;
            const auto it = mesh->byOffset.find(offset);
            if (it == mesh->byOffset.end() || it->second.kind != 3)
                return;
            const uint32_t g = read32(rdram, addr::skin_context);
            // Its key for frames between the game's: the node, and the layer's mode (G+0x2b0: one node is drawn in
            // several passes a frame), for everything it queues until it returns.
            struct KeyScope
            {
                explicit KeyScope(uint64_t key) { drawQueue().setKey(key); }
                ~KeyScope() { drawQueue().setKey(0); }
            } keyScope(instanceKey(rdram, ((2ull << 40) | node | (static_cast<uint64_t>(read32(rdram, g + 0x2b0) % 65521u) << 48)) ^
                                              (static_cast<uint64_t>(g) * 0x9e3779b97f4a7c15ull)));
            const uint32_t bones = read32(rdram, g + 0x290), placement = read32(rdram, g + 0x294);
            const uint32_t fade = rdram[(g + 0x2bc) & kMask]; // a byte (0x226458: lbu)
            // TTA_SKIN_LAYERS=<mask>: draw only these layer passes (1 normal "01", 2 0x20000 "02", 4 0x200 "03",
            // 8 0x1000 "04"; debugging).
            if (const char *layers = env("TTA_SKIN_LAYERS"))
            {
                const uint32_t m = read32(rdram, g + 0x2b0);
                const uint32_t bit = (m & 0x80000u) ? 16u : (m & 0x200u) ? 4u : (m & 0x1000u) ? 8u : (m & 0x20000u) ? 2u : 1u;
                if (!(std::strtoul(layers, nullptr, 0) & bit))
                    return;
            }
            if (traceLevel() >= 2)
            {
                // The draw modes (G+0x2b0: 0x200 additive, 0x1000 subtractive, 0x2000 fade, 0x20000 two passes,
                // 0x40000 / 0x80000 silhouette or shadow) and the sections asked for (G+0x280).
                static std::map<std::pair<uint32_t, uint32_t>, uint32_t> modes;
                static uint32_t last = 0;
                ++modes[{read32(rdram, g + 0x2b0), index}];
                if (frame(rdram) / 300 != last)
                {
                    last = frame(rdram) / 300;
                    for (const auto &[mode, n] : modes)
                        std::printf("[tta:skinmode] frame %u: G+0x2b0 %x scbm %u x%u\n", frame(rdram), mode.first, mode.second, n);
                    modes.clear();
                }
            }
            if (!bones || !placement || fade == 0)
                return;
            uint32_t visible[4];
            for (int i = 0; i < 4; ++i)
                visible[i] = read32(rdram, g + 0x280 + i * 4);
            if (g_flatDebug)
            {
                static int n = 0;
                if (n++ < 6)
                    std::printf("[tta:t18] visible %08x %08x %08x %08x\n", visible[0], visible[1], visible[2], visible[3]);
            }
            float lighting[10][3];
            for (int k = 0; k < 10; ++k)
                for (int c = 0; c < 3; ++c)
                    lighting[k][c] = readFloat(rdram, g + k * 16 + c * 4);
            float w[16];
            for (int i = 0; i < 16; ++i)
                w[i] = readFloat(rdram, placement + i * 4);
            const uint32_t rc = read32(rdram, read32(rdram, addr::render_context));
            float clip[16], viewport[16] = {}, screen[16], matrix[16];
            for (int i = 0; i < 16; ++i)
                clip[i] = readFloat(rdram, rc + 0x260 + i * 4);
            for (int r = 0; r < 3; ++r)
            {
                viewport[r * 4 + r] = readFloat(rdram, rc + 0x440 + r * 4);
                viewport[12 + r] = readFloat(rdram, rc + 0x450 + r * 4);
            }
            viewport[15] = 1.0f;
            multiply(viewport, clip, screen);
            if (env("TTA_SHADOW_ORDER"))
                std::printf("[tta:shadowz] frame %u pass18 %d G %x viewport z %.9g + %.9g clip z %.9g %.9g %.9g %.9g w %.9g %.9g %.9g %.9g\n",
                            frame(rdram), g_shadowPass ? 1 : 0, g, viewport[10], viewport[14], clip[2], clip[6], clip[10], clip[14],
                            clip[3], clip[7], clip[11], clip[15]);
            // G is set only by the VisualEntity draw 0x1b1b18 (through 0x225920): a skinned node drawn by another path
            // (the scene 0x1a7108, 0x1b24a8) runs with the last character's G. Fresh, RC+0x20 is the root bone
            // (bones[E+0x1c6], E = G - 0x1d0) placed by W; otherwise the node's own matrix is RC+0x20, in bind pose.
            float object[16], expected[16], root[16];
            for (int i = 0; i < 16; ++i)
                object[i] = readFloat(rdram, rc + 0x20 + i * 4);
            // A skeleton with no root bone (E+0x1c6 = 0xffff: props such as the book of Moria, whose cover and clasp
            // bones open it in its cinematic, issue #16) is placed by W alone. Reading bone 65535 instead found garbage,
            // the check failed every frame and such skins were drawn in bind pose. TTA_SKIN_ROOT_FFFF=1 for the old way.
            const uint32_t rootBone = read16(rdram, g - 0x1d0 + 0x1c6);
            static const bool oldRoot = env("TTA_SKIN_ROOT_FFFF") != nullptr;
            for (int i = 0; i < 16; ++i)
                root[i] = rootBone == 0xffffu && !oldRoot ? (i % 5 == 0 ? 1.0f : 0.0f) : readFloat(rdram, bones + rootBone * 64 + i * 4);
            multiply(w, root, expected);
            bool fresh = true;
            for (int i = 0; i < 16 && fresh; ++i)
                fresh = std::fabs(expected[i] - object[i]) <= 1e-3f * (1.0f + std::fabs(object[i]));
            if (static const bool traceShadowNodes = env("TTA_SHADOW_NODES") != nullptr; traceShadowNodes && g_shadowPass)
            {
                size_t shadowVertices = 0;
                for (const Batch &b : it->second.batches)
                    if (b.prim & 0x8000u)
                        shadowVertices += b.vertices.size();
                if (shadowVertices)
                    std::printf("[tta:shadownode] frame %u %s %u +%x G %x fresh %d root %u fade %u, %zu shadow vertices, W pos %.2f %.2f %.2f\n",
                                frame(rdram), type.c_str(), index, offset, g, fresh ? 1 : 0, rootBone, fade, shadowVertices,
                                (fresh ? w : object)[12], (fresh ? w : object)[13], (fresh ? w : object)[14]);
            }
            if (!fresh)
                std::memcpy(w, object, sizeof(w));
            multiply(screen, w, matrix);
            // The bone matrices this draw reads, by bone index (a flat table: four lookups a vertex, a hash map's cost
            // showed in a crowded battle's profile). An entry is this draw's when its stamp is.
            static std::array<std::array<float, 16>, 256> boneCache;
            static std::array<uint32_t, 256> boneStamp{};
            static uint32_t stamp = 0;
            if (++stamp == 0)
            {
                boneStamp.fill(0);
                stamp = 1;
            }
            static const std::array<float, 16> identity = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            const auto bone = [&](uint8_t b) -> const std::array<float, 16> &
            {
                if (!fresh)
                    return identity;
                if (boneStamp[b] != stamp)
                {
                    boneStamp[b] = stamp;
                    std::memcpy(boneCache[b].data(), rdram + ((bones + b * 64u) & kMask), 64);
                }
                return boneCache[b];
            };
            if (env("TTA_SKIN_PROBE2") && frame(rdram) >= static_cast<uint32_t>(std::atoi(env("TTA_SKIN_PROBE2"))) && frame(rdram) < static_cast<uint32_t>(std::atoi(env("TTA_SKIN_PROBE2"))) + 2)
            {
                const uint32_t e = g - 0x1d0;
                const float sx = std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]), sy = std::sqrt(w[4] * w[4] + w[5] * w[5] + w[6] * w[6]);
                std::printf("[tta:skin2] %s %u +%x fresh %d E %x scale474 %.4g Wscale %.3g/%.3g Wpos %.4g %.4g %.4g bone0 %.4g %.4g %.4g t %.4g %.4g %.4g RC20pos %.4g %.4g %.4g root %u\n",
                            type.c_str(), index, offset, fresh ? 1 : 0, e, readFloat(rdram, e + 0x474), sx, sy, w[12], w[13], w[14],
                            readFloat(rdram, bones), readFloat(rdram, bones + 20), readFloat(rdram, bones + 40),
                            readFloat(rdram, bones + 48), readFloat(rdram, bones + 52), readFloat(rdram, bones + 56),
                            object[12], object[13], object[14], rootBone);
            }
            if (env("TTA_SKIN_PROBE3") && frame(rdram) >= static_cast<uint32_t>(std::atoi(env("TTA_SKIN_PROBE3"))) &&
                frame(rdram) < static_cast<uint32_t>(std::atoi(env("TTA_SKIN_PROBE3"))) + 1 && !it->second.batches.empty())
            {
                const Batch &b0 = it->second.batches[0];
                std::printf("[tta:skin3] %s %u fresh %d Wpos %.3g %.3g %.3g\n", type.c_str(), index, fresh ? 1 : 0, w[12], w[13], w[14]);
                for (size_t v = 0; v < b0.vertices.size() && v < 2; ++v)
                {
                    const uint8_t bi = b0.bones[v][0];
                    const auto &m = bone(bi);
                    const float in[3] = {b0.vertices[v].x, b0.vertices[v].y, b0.vertices[v].z};
                    float bp[3], wp[3];
                    transformPoint(m.data(), in, 1.0f, bp);
                    transformPoint(w, bp, 1.0f, wp);
                    std::printf("[tta:skin3]  v%zu (%.3g %.3g %.3g) bone %u [%.3g %.3g %.3g | %.3g %.3g %.3g | %.3g %.3g %.3g | t %.3g %.3g %.3g] -> model %.3g %.3g %.3g world %.4g %.4g %.4g\n",
                                v, in[0], in[1], in[2], bi, m[0], m[1], m[2], m[4], m[5], m[6], m[8], m[9], m[10], m[12], m[13], m[14],
                                bp[0], bp[1], bp[2], wp[0], wp[1], wp[2]);
                }
            }
            if (env("TTA_SKIN_PROBE4") && frame(rdram) == static_cast<uint32_t>(std::atoi(env("TTA_SKIN_PROBE4"))))
            {
                std::map<int, std::pair<int, float>> farBones; // bone -> (vertices, worst distance)
                size_t total = 0;
                for (const Batch &b : it->second.batches)
                    for (size_t v = 0; v < b.vertices.size(); ++v)
                    {
                        ++total;
                        const float in[3] = {b.vertices[v].x, b.vertices[v].y, b.vertices[v].z};
                        float p[3] = {};
                        for (int k = 0; k < 4; ++k)
                        {
                            if (b.weights[v][k] == 0.0f)
                                continue;
                            float bp[3];
                            transformPoint(bone(b.bones[v][k]).data(), in, 1.0f, bp);
                            for (int c = 0; c < 3; ++c)
                                p[c] += b.weights[v][k] * bp[c];
                        }
                        const float d = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
                        if (d > 3.0f)
                        {
                            auto &e = farBones[b.bones[v][0]];
                            ++e.first;
                            e.second = std::fmax(e.second, d);
                        }
                    }
                std::printf("[tta:skin4] %s %u: %zu vertices, bones used far (model space, > 3 units):", type.c_str(), index, total);
                for (const auto &[bi, e] : farBones)
                {
                    const auto &m = bone(static_cast<uint8_t>(bi));
                    std::printf(" b%d x%d max %.3g [t %.3g %.3g %.3g s %.3g]", bi, e.first, e.second, m[12], m[13], m[14], m[0]);
                }
                std::printf("\n");
            }
            if (env("TTA_SKIN_PROBE5") && frame(rdram) == static_cast<uint32_t>(std::atoi(env("TTA_SKIN_PROBE5"))))
            {
                const uint32_t e = g - 0x1d0;
                const uint32_t cur = read32(rdram, e + 0xe0), base = read32(rdram, e + 0xe4), stamp = read32(rdram, e + 0xe8);
                std::printf("[tta:skin5] %s %u E %x G+0x290 %x E+0xe0 %x E+0xe4 %x E+0xe8 %x frameid %x\n", type.c_str(), index, e, bones,
                            cur, base, stamp, read32(rdram, addr::pose_frame_id));
                const uint32_t ptrs[3] = {cur, base, base + 64 * 64};
                for (uint32_t p : ptrs)
                {
                    std::printf("[tta:skin5]   at %x:", p);
                    for (int b = 0; b < 6; ++b)
                        std::printf(" b%d[s %.3g t %.3g %.3g %.3g]", b, readFloat(rdram, p + b * 64), readFloat(rdram, p + b * 64 + 48),
                                    readFloat(rdram, p + b * 64 + 52), readFloat(rdram, p + b * 64 + 56));
                    std::printf("\n");
                }
            }
            // TTA_BONE_DUMP=<frame>: each character drawn that frame: its W and bone matrices to build/bones_<scbm>.bin
            // (u32 index, u32 bone count, 16 f32 W, then the bones, 16 f32 each), for checking the skin offline.
            if (env("TTA_BONE_DUMP") && frame(rdram) == static_cast<uint32_t>(std::atoi(env("TTA_BONE_DUMP"))))
            {
                const uint32_t e = g - 0x1d0, e4 = read32(rdram, e + 4);
                int16_t which = 0;
                std::memcpy(&which, rdram + ((e + 8) & kMask), 2);
                const uint32_t rec = e4 ? read32(rdram, e4 + 0x1c) + static_cast<uint32_t>(which) * 0x18 : 0;
                const uint32_t count = rec ? read32(rdram, rec) : 0;
                char path[96];
                std::snprintf(path, sizeof(path), "D:/TLOTR_TTA_Recomp/build/bones_%u.bin", index);
                if (FILE *f = std::fopen(path, "wb"))
                {
                    std::fwrite(&index, 4, 1, f);
                    std::fwrite(&count, 4, 1, f);
                    std::fwrite(w, 4, 16, f);
                    std::fwrite(rdram + (bones & kMask), 64, count, f);
                    std::fclose(f);
                }
            }
            static int skinProbes = 0;
            if (env("TTA_SKIN_PROBE") && skinProbes < 4 && !it->second.batches.empty() &&
                !it->second.batches[0].vertices.empty())
            {
                ++skinProbes;
                const Batch &b0 = it->second.batches[0];
                std::printf("[tta:skin] %s %u +%x G %x bones %x W %x fade %u\n", type.c_str(), index, offset, g, bones,
                            placement, fade, fresh ? 1 : 0);
                std::printf("[tta:skin] W:");
                for (float f : w)
                    std::printf(" %.4g", f);
                std::printf("\n");
                for (int v = 0; v < 3 && v < static_cast<int>(b0.vertices.size()); ++v)
                {
                    std::printf("[tta:skin] v%d %.4g %.4g %.4g bones %u %u %u %u w %.3f %.3f %.3f %.3f\n", v, b0.vertices[v].x,
                                b0.vertices[v].y, b0.vertices[v].z, b0.bones[v][0], b0.bones[v][1], b0.bones[v][2],
                                b0.bones[v][3], b0.weights[v][0], b0.weights[v][1], b0.weights[v][2], b0.weights[v][3]);
                    const auto &m = bone(b0.bones[v][0]);
                    std::printf("[tta:skin]   bone %u:", b0.bones[v][0]);
                    for (float f : m)
                        std::printf(" %.4g", f);
                    std::printf("\n");
                }
                const auto &m = bone(b0.bones[0][0]);
                const float in[3] = {b0.vertices[0].x, b0.vertices[0].y, b0.vertices[0].z};
                float bp[3];
                transformPoint(m.data(), in, 1.0f, bp);
                float wp[4];
                for (int r = 0; r < 4; ++r)
                    wp[r] = w[r] * bp[0] + w[4 + r] * bp[1] + w[8 + r] * bp[2] + w[12 + r];
                float sp[4];
                for (int r = 0; r < 4; ++r)
                    sp[r] = matrix[r] * bp[0] + matrix[4 + r] * bp[1] + matrix[8 + r] * bp[2] + matrix[12 + r];
                std::printf("[tta:skin] model %.4g %.4g %.4g world %.4g %.4g %.4g screen %.4g %.4g (w %.4g)\n", bp[0], bp[1],
                            bp[2], wp[0], wp[1], wp[2], sp[0] / sp[3], sp[1] / sp[3], sp[3]);
            }
            // A character drawn after EA Apt's draws of the frame: the menus' model (Equip, Stats), rendered between the
            // menu's backdrop layers and its panels. In the overlay those layers covered him: the equip screen's left
            // half stayed empty. What Apt drew so far goes into the 3D frame's list under him, as for the battles'
            // opening glows (tta_2d.cpp, hudIntoFrame); the panels after him stay the overlay. TTA_MENU_MODEL_UNDER=1
            // for the old way.
            static const bool modelUnder = env("TTA_MENU_MODEL_UNDER") != nullptr;
            if (g_overlayHeld && !modelUnder)
                hudIntoFrame();
            // Kept between calls (the game thread only): their storage is reused, not allocated per draw.
            static std::vector<bozo::render::Vertex> skinned, triangles;
            float extentMin[3] = {1e30f, 1e30f, 1e30f}, extentMax[3] = {-1e30f, -1e30f, -1e30f};
            // A character fading in or out (issue #4): 0x1b1b18 sets G+0x2b0 |= 0x2000 and the template 0x377cd0 blends
            // with ALPHA 0x64 = (Cs - Cd) FIX + Cd, FIX = the fade. Its TEST and ZBUF stay the default's: the opaque
            // texels still write Z, and the vertex alpha is not scaled. Scaled and drawn without Z, the far side of a
            // head showed through the near one (the face over the hair) for the second the party fades in.
            const uint32_t drawMode = read32(rdram, g + 0x2b0);
            const bool fixFade = fade < 0x80 && (drawMode & 0x2000u) && !(drawMode & 0x81200u) && !env("TTA_SKIN_FADE_ALPHA");
            // The batches' skinning is the draw queue's job (buildSkinBatch), on its inputs copied now; the debug
            // switches below that look at the skinned vertices keep it here.
            static const bool skinDebug = env("TTA_SKIN_STATS") || env("TTA_SKIN_MODES_LOG") || env("TTA_SKIN_EXTENT");
            const bool skinHere = skinDebug || g_flatDebug;
            size_t inputs = 0;
            if (!skinHere)
            {
                const Node &skinNode = it->second;
                if (skinNode.maxBone < 0)
                {
                    int top = 0;
                    for (const Batch &b : skinNode.batches)
                        for (const auto &four : b.bones)
                            for (uint8_t bi : four)
                                top = std::max(top, static_cast<int>(bi));
                    skinNode.maxBone = top;
                }
                DrawQueue &q = drawQueue();
                inputs = q.pushSkinInputs();
                SkinInputs &in = q.skinInputs(inputs);
                in.fresh = fresh;
                in.bones.resize(fresh ? static_cast<size_t>(skinNode.maxBone) + 1u : 0u);
                for (size_t b = 0; b < in.bones.size(); ++b)
                    std::memcpy(in.bones[b].data(), rdram + ((bones + static_cast<uint32_t>(b) * 64u) & kMask), 64);
                std::memcpy(in.w, w, sizeof(in.w));
                std::memcpy(in.lighting, lighting, sizeof(in.lighting));
                in.fade = fixFade ? 0x80u : fade;
            }
            for (const Batch &batch : it->second.batches)
            {
                if (batch.section < 128 && !(visible[batch.section / 32] & (1u << (batch.section % 32))))
                    continue;
                const uint32_t type = batch.prim & 7u;
                if (type < 3 || type > 5 || batch.vertices.size() < 3)
                    continue;
                // A shadow-volume mesh outside the type-18 pass draws nothing.
                if ((batch.prim & 0x8000u) && !(g_shadowPass && type == 3))
                    continue;
                if (!skinHere && !(batch.prim & 0x8000u))
                {
                    if (batch.textureKnown != textureEpoch())
                    {
                        batch.textureCache = batch.texture ? textureById(batch.texture) : nullptr;
                        batch.textureKnown = textureEpoch();
                    }
                    const std::shared_ptr<const bozo::render::Texture> &texture = batch.textureCache;
                    bozo::render::Material material;
                    material.depthTest = true;
                    material.depthWrite = fade >= 0x80;
                    material.blend = fade < 0x80 ? bozo::render::Material::Blend::Alpha : bozo::render::Material::Blend::Opaque;
                    material.textured = texture != nullptr;
                    if (texture)
                        material.tex0 = texture->key;
                    skinEdgeClamp(batch, material);
                    const uint32_t mode = read32(rdram, g + 0x2b0);
                    DrawQueue &q = drawQueue();
                    const auto job = [&](const bozo::render::Material &m, std::shared_ptr<const bozo::render::Texture> tex) -> Deferred &
                    {
                        Deferred &d = q.push(true);
                        d.material = m;
                        std::memcpy(d.matrix, matrix, sizeof(d.matrix));
                        d.texture = std::move(tex);
                        d.skin = &batch;
                        d.skinInputs = inputs;
                        return d;
                    };
                    // The same passes as below (see there).
                    if ((mode & 0x80000u) && !env("TTA_SKIN_SILHOUETTE_TEXTURED"))
                    {
                        material.textured = false;
                        material.blend = bozo::render::Material::Blend::Alpha;
                        const uint32_t fbmsk = read32(rdram, read32(rdram, addr::draw_state) + 0x154);
                        uint8_t mask = 0;
                        for (uint32_t c = 0; c < 4; ++c)
                            if (((fbmsk >> (c * 8)) & 0xffu) != 0xffu)
                                mask |= static_cast<uint8_t>(1u << c);
                        if (env("TTA_HIGHLIGHT_TRACE"))
                            std::printf("[tta:mask] frame %u highlight (deferred) FBMSK %08x fade %u%c", frame(rdram), fbmsk, fade, 10);
                        if (!env("TTA_SKIN_SILHOUETTE_NO_FBMSK"))
                        {
                            if ((mask & 7u) == 0)
                            {
                                // Alpha alone: the screen filter's mask, drawn into the highlight image instead.
                                if (highlightMaskWanted())
                                {
                                    Deferred &d = job(highlightMaskMaterial(material), nullptr);
                                    d.silhouette = true;
                                    d.silhouetteColour = 0;
                                }
                                continue;
                            }
                            material.colourMask = mask;
                        }
                        Deferred &d = job(material, nullptr);
                        d.silhouette = true;
                        d.silhouetteColour = read32(rdram, read32(rdram, addr::draw_state) + 0x720) & 0xffffffu;
                        continue;
                    }
                    if (mode & 0x1200u)
                    {
                        material.gsBlend = true;
                        material.blendA = (mode & 0x200u) ? 0 : 2;
                        material.blendB = (mode & 0x200u) ? 2 : 0;
                        material.blendC = 2;
                        material.blendD = 1;
                        material.blendFix = static_cast<uint8_t>(std::min<uint32_t>(fade, 0x80u));
                        material.depthWrite = false;
                    }
                    else if (fixFade)
                    {
                        material.gsBlend = true;
                        material.blendA = 0; // Cs
                        material.blendB = 1; // Cd
                        material.blendC = 2; // FIX
                        material.blendD = 1; // Cd
                        material.blendFix = static_cast<uint8_t>(fade);
                        material.depthWrite = true;
                    }
                    if (!(mode & 0x1200u) && texture && (fade >= 0x80 || fixFade) && !env("TTA_SKIN_NO_AFAIL"))
                    {
                        if (!fixFade)
                            material.blend = bozo::render::Material::Blend::Alpha;
                        material.alphaTest = true;
                        material.alphaFunc = bozo::render::Material::AlphaFunc::GreaterEqual;
                        material.alphaRef = 0x80;
                        const long first = q.index(job(material, texture));
                        material.alphaFunc = bozo::render::Material::AlphaFunc::Less;
                        material.depthWrite = false;
                        Deferred &second = q.push(false);
                        second.material = material;
                        std::memcpy(second.matrix, matrix, sizeof(second.matrix));
                        second.texture = texture;
                        second.copyFrom = first;
                        continue;
                    }
                    job(material, texture);
                    continue;
                }
                // A shadow-volume mesh in the type-18 pass needs its positions only, in world space: no normal, no lighting
                // (the full path below transformed and lit every shadow vertex, then threw the colour away). The debug
                // switches that look at the skinned vertices keep the full path.
                static const bool fullShadowSkin = env("TTA_SHADOW_FULL_SKIN") != nullptr;
                if ((batch.prim & 0x8000u) && g_shadowPass && type == 3 && !skinHere && !fullShadowSkin)
                {
                    std::memcpy(g_shadowScreen, screen, sizeof(g_shadowScreen));
                    const size_t whole = batch.vertices.size() / 3 * 3;
                    for (size_t v = 0; v < whole; ++v)
                    {
                        float p[3] = {};
                        const float in[3] = {batch.vertices[v].x, batch.vertices[v].y, batch.vertices[v].z};
                        for (int k = 0; k < 4; ++k)
                        {
                            const float weight = batch.weights[v][k];
                            if (weight == 0.0f)
                                continue;
                            float bp[3];
                            transformPoint(bone(batch.bones[v][k]).data(), in, 1.0f, bp);
                            for (int c = 0; c < 3; ++c)
                                p[c] += weight * bp[c];
                        }
                        std::array<float, 3> out;
                        transformPoint(w, p, 1.0f, out.data());
                        g_shadowWorld.push_back(out);
                    }
                    continue;
                }
                skinned = batch.vertices;
                for (size_t v = 0; v < skinned.size(); ++v)
                {
                    float p[3] = {}, n[3] = {};
                    const float in[3] = {batch.vertices[v].x, batch.vertices[v].y, batch.vertices[v].z};
                    for (int k = 0; k < 4; ++k)
                    {
                        const float weight = batch.weights[v][k];
                        if (weight == 0.0f)
                            continue;
                        const auto &m = bone(batch.bones[v][k]);
                        float bp[3], bn[3];
                        transformPoint(m.data(), in, 1.0f, bp);
                        transformPoint(m.data(), batch.normals[v].data(), 0.0f, bn);
                        for (int c = 0; c < 3; ++c)
                        {
                            p[c] += weight * bp[c];
                            n[c] += weight * bn[c];
                        }
                    }
                    for (int c = 0; c < 3; ++c)
                    {
                        // Comparisons, not std::fmin / fmax: those are C library calls here (a dozen a vertex).
                        extentMin[c] = p[c] < extentMin[c] ? p[c] : extentMin[c];
                        extentMax[c] = p[c] > extentMax[c] ? p[c] : extentMax[c];
                    }
                    skinned[v].x = p[0];
                    skinned[v].y = p[1];
                    skinned[v].z = p[2];
                    // The lighting, on the world-space normal (W's rotation), normalised.
                    float wn[3];
                    transformPoint(w, n, 0.0f, wn);
                    const float len = std::sqrt(wn[0] * wn[0] + wn[1] * wn[1] + wn[2] * wn[2]);
                    if (len > 0.0f)
                        for (float &c : wn)
                            c /= len;
                    const float terms[10] = {1.0f, wn[0] * wn[0], wn[1] * wn[1], wn[2] * wn[2], wn[0] * wn[1],
                                             wn[0] * wn[2], wn[1] * wn[2], wn[0], wn[1], wn[2]};
                    uint32_t rgba = 0;
                    for (int c = 0; c < 3; ++c)
                    {
                        float light = 0.0f;
                        for (int k = 0; k < 10; ++k)
                            light += lighting[k][c] * terms[k];
                        const float value = static_cast<float>((batch.colours[v] >> (c * 8)) & 0xffu) * (light > 0.0f ? light : 0.0f);
                        rgba |= static_cast<uint32_t>(value < 255.0f ? value : 255.0f) << (c * 8);
                    }
                    static const bool noLight = env("TTA_SKIN_NOLIGHT") != nullptr;
                    if (noLight)
                        rgba = batch.colours[v] & 0xffffffu;
                    const uint32_t alpha = ((batch.colours[v] >> 24) & 0xffu) * fade / 0x80u;
                    skinned[v].rgba = rgba | std::min<uint32_t>(alpha, 0xffu) << 24;
                }
                // TTA_SKIN_STATS=<game frame>: each drawn skin batch's mean lit and vertex colour (the console's context-2
                // draws average ~34-53 per channel in the intro).
                if (const char *stats = env("TTA_SKIN_STATS"); stats && frame(rdram) == static_cast<uint32_t>(std::atoi(stats)) && batch.prim != 0x8003u)
                {
                    double sum[3] = {}, raw[3] = {};
                    for (size_t v = 0; v < batch.vertices.size(); ++v)
                        for (int c = 0; c < 3; ++c)
                        {
                            sum[c] += (skinned[v].rgba >> (c * 8)) & 0xffu;
                            raw[c] += (batch.colours[v] >> (c * 8)) & 0xffu;
                        }
                    const double n = batch.vertices.empty() ? 1.0 : static_cast<double>(batch.vertices.size());
                    std::printf("[tta:skinstats] G %x prim %x batch %zu verts: lit %.1f %.1f %.1f  vertex %.1f %.1f %.1f  C0 %.3f %.3f %.3f\n", g,
                                batch.prim, batch.vertices.size(), sum[0] / n, sum[1] / n, sum[2] / n, raw[0] / n, raw[1] / n, raw[2] / n,
                                lighting[0][0], lighting[0][1], lighting[0][2]);
                }
                // A shadow-volume mesh (prim 0x8003, the part layout of set 5's program 0x178): never a surface; in the
                // type-18 pass its triangles go to the volume, in world space (W).
                if (batch.prim & 0x8000u)
                {
                    if (g_shadowPass && type == 3)
                    {
                        std::memcpy(g_shadowScreen, screen, sizeof(g_shadowScreen));
                        for (size_t v = 0; v + 2 < skinned.size(); v += 3)
                            for (size_t k = 0; k < 3; ++k)
                            {
                                const float in[3] = {skinned[v + k].x, skinned[v + k].y, skinned[v + k].z};
                                std::array<float, 3> out;
                                transformPoint(w, in, 1.0f, out.data());
                                g_shadowWorld.push_back(out);
                            }
                    }
                    continue;
                }
                triangles.clear();
                for (size_t i = 2; i < skinned.size(); ++i)
                {
                    if (batch.adc[i])
                        continue;
                    if (type == 3)
                    {
                        if (i % 3 == 2)
                            triangles.insert(triangles.end(), {skinned[i - 2], skinned[i - 1], skinned[i]});
                    }
                    else if (type == 4)
                        triangles.insert(triangles.end(), {skinned[i - 2], skinned[i - 1], skinned[i]});
                    else
                        triangles.insert(triangles.end(), {skinned[0], skinned[i - 1], skinned[i]});
                }
                if (triangles.empty())
                    continue;
                bozo::render::Material material;
                material.depthTest = true;
                material.depthWrite = fade >= 0x80;
                material.blend = fade < 0x80 ? bozo::render::Material::Blend::Alpha : bozo::render::Material::Blend::Opaque;
                std::shared_ptr<const bozo::render::Texture> texture = batch.texture ? textureById(batch.texture) : nullptr;
                material.textured = texture != nullptr;
                skinEdgeClamp(batch, material);
                if (g_flatDebug)
                {
                    material.textured = false;
                    for (auto &v : triangles)
                        v.rgba = 0x80ff00ffu;
                }
                if (texture)
                    material.tex0 = texture->key;
                clipToDepthRange(triangles, matrix);
                if (triangles.empty())
                    continue;
                // The default material template (0x377aa0): ALPHA_1 0x44 = (Cs - Cd) As + Cd and TEST_1 0x5180b = alpha
                // >= 0x80, a failing texel still written in colour but not in Z (AFAIL FB_ONLY), Z GEQUAL. Hair and
                // cloak edges blend over what is behind them, the opaque texels own the depth. The renderer has no
                // AFAIL: two passes, the passing texels with Z writes, then the others blended without.
                // The layer passes (0x1b1b18 draws a character's layers "01".."04" one after the other, G+0x2b0 set per
                // layer): 0x200 (layer 03) ALPHA 0x68 = Cs FIX + Cd, 0x1000 (layer 04) 0x62 = Cd - Cs FIX, FIX = the
                // fade; both without Z writes or alpha test (templates 0x377bf0 / 0x377c60).
                const uint32_t mode = read32(rdram, g + 0x2b0);
                // 0x80000 (the screaming Nazgul's coincident copy): 0x225fb0 writes PRMODE 0x68 (Gouraud, fog, blended,
                // no texture) and its template 0x377d40 sets nothing else; skins send F = 0, so every vertex takes
                // FOGCOL (DS+0x720): a flat silhouette in the fog colour, blended by the vertex alpha.
                // TTA_SKIN_MODES_LOG=1: each special pass (mode != 0) once per model and mode, then a count per minute: the
                // fade, the visible sections, the batch's mean lit colour and alpha, its texture, the scene's ALPHA / ZBUF.
                if (mode != 0 && mode != 0x80000000u && env("TTA_SKIN_MODES_LOG"))
                {
                    static std::map<std::tuple<uint32_t, uint32_t, uint64_t>, uint32_t> seen;
                    const uint32_t n = ++seen[{index, mode, batch.texture}];
                    if (n == 1 || n % 3600 == 0)
                    {
                        double sum[4] = {};
                        for (const auto &v : triangles)
                            for (int c = 0; c < 4; ++c)
                                sum[c] += (v.rgba >> (c * 8)) & 0xffu;
                        const double k = triangles.empty() ? 1.0 : static_cast<double>(triangles.size());
                        const uint32_t ds = read32(rdram, addr::draw_state);
                        std::printf("[tta:skinmode] frame %u scbm %u mode %x (x%u) fade %u sections %08x %08x tex %llx %ux%u "
                                    "lit %.0f %.0f %.0f a %.0f, %zu tris, ALPHA %llx ZBUF %llx FOGCOL %06x\n",
                                    frame(rdram), index, mode, n, fade, read32(rdram, g + 0x280), read32(rdram, g + 0x284),
                                    static_cast<unsigned long long>(batch.texture), texture ? texture->width : 0u,
                                    texture ? texture->height : 0u, sum[0] / k, sum[1] / k, sum[2] / k, sum[3] / k, triangles.size() / 3,
                                    static_cast<unsigned long long>(read64(rdram, ds + 0x100)),
                                    static_cast<unsigned long long>(read64(rdram, ds + 0x120)), read32(rdram, ds + 0x720) & 0xffffffu);
                        std::fflush(stdout);
                    }
                }
                if ((mode & 0x80000u) && !env("TTA_SKIN_SILHOUETTE_TEXTURED"))
                {
                    const uint32_t fogColour = read32(rdram, read32(rdram, addr::draw_state) + 0x720) & 0xffffffu;
                    for (auto &v : triangles)
                        v.rgba = (v.rgba & 0xff000000u) | fogColour;
                    material.textured = false;
                    material.blend = bozo::render::Material::Blend::Alpha;
                    // The frame's write mask (FRAME_1 FBMSK, DS+0x154): in battle the highlight 0x80000 runs with
                    // 0x00ffffff, colour masked, only the frame's alpha written (a mask for a later pass): drawn in
                    // colour it turned the party white wherever the fog colour is white (Company Might's targets,
                    // the selected character in the sunny forest).
                    const uint32_t fbmsk = read32(rdram, read32(rdram, addr::draw_state) + 0x154);
                    uint8_t mask = 0;
                    for (uint32_t c = 0; c < 4; ++c)
                        if (((fbmsk >> (c * 8)) & 0xffu) != 0xffu)
                            mask |= static_cast<uint8_t>(1u << c);
                    if (env("TTA_HIGHLIGHT_TRACE"))
                        std::printf("[tta:mask] frame %u highlight FBMSK %08x fade %u, %zu triangles%c", frame(rdram), fbmsk, fade,
                                    triangles.size() / 3, 10);
                    if (!env("TTA_SKIN_SILHOUETTE_NO_FBMSK"))
                    {
                        if ((mask & 7u) == 0)
                        {
                            // Nothing of the picture written: the frame's alpha alone, the screen filter's mask.
                            if (highlightMaskWanted())
                                queueDraw(highlightMaskMaterial(material), matrix, triangles.data(),
                                          static_cast<uint32_t>(triangles.size()), nullptr);
                            continue;
                        }
                        material.colourMask = mask;
                    }
                    queueDraw(material, matrix, triangles.data(), static_cast<uint32_t>(triangles.size()), nullptr);
                    continue;
                }
                if (mode & 0x1200u)
                {
                    material.gsBlend = true;
                    material.blendA = (mode & 0x200u) ? 0 : 2;
                    material.blendB = (mode & 0x200u) ? 2 : 0;
                    material.blendC = 2;
                    material.blendD = 1;
                    material.blendFix = static_cast<uint8_t>(std::min<uint32_t>(fade, 0x80u));
                    material.depthWrite = false;
                }
                else if (texture && fade >= 0x80 && !env("TTA_SKIN_NO_AFAIL"))
                {
                    material.blend = bozo::render::Material::Blend::Alpha;
                    material.alphaTest = true;
                    material.alphaFunc = bozo::render::Material::AlphaFunc::GreaterEqual;
                    material.alphaRef = 0x80;
                    queueDraw(material, matrix, triangles.data(), static_cast<uint32_t>(triangles.size()), texture);
                    material.alphaFunc = bozo::render::Material::AlphaFunc::Less;
                    material.depthWrite = false;
                }
                queueDraw(material, matrix, triangles.data(), static_cast<uint32_t>(triangles.size()), texture);
            }
            ++g_skinsDrawn;
            if (env("TTA_SKIN_EXTENT") && frame(rdram) == static_cast<uint32_t>(std::atoi(env("TTA_SKIN_EXTENT"))))
                std::printf("[tta:extent] %s %u: model x %.3g..%.3g y %.3g..%.3g z %.3g..%.3g; W pos %.4g %.4g %.4g scale %.3g\n",
                            type.c_str(), index, extentMin[0], extentMax[0], extentMin[1], extentMax[1], extentMin[2], extentMax[2],
                            w[12], w[13], w[14], std::sqrt(w[0] * w[0] + w[1] * w[1] + w[2] * w[2]));
        }

        // The VisualEntity draw 0x1b1b18(E, W, ...): the only one that sets G (0x225920) for its skinned nodes.
        int g_inVisualEntity = 0;
        uint32_t g_skinInside = 0, g_skinOutside = 0;

        void visualEntity(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            ++g_inVisualEntity;
            orig::visual_entity_draw(rdram, ctx, rt);
            --g_inVisualEntity;
            ctx->pc = ra;
        }

        std::map<uint32_t, uint32_t> g_setters;

        uint32_t g_samplerCalls = 0, g_samplerZero = 0, g_deferred = 0;

        // Discovery: the per-frame animation update 0x137800(E, f12 = dt) (skin_spec 7).
        void animate(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], e = ctx->r[4].uw[0];
            const float dt = ctx->f[12];
            static uint32_t calls = 0, lastFrame = 0, printed = 0;
            ++calls;
            const char *probe = env("TTA_ANIM_PROBE");
            if (probe && frame(rdram) >= static_cast<uint32_t>(std::atoi(probe)) && printed < 12)
            {
                ++printed;
                int16_t e8;
                std::memcpy(&e8, rdram + ((e + 8) & kMask), 2);
                const uint32_t e4 = read32(rdram, e + 4);
                std::printf("[tta:anim] frame %u from %x E %x *E %x E+4 %x (+0x1c %x) E+8 %d E+0xc %x dt %.4g calls %u\n", frame(rdram), ra,
                            e, read32(rdram, e), e4, e4 ? read32(rdram, e4 + 0x1c) : 0, e8, read32(rdram, e + 0xc), dt, calls);
            }
            if (frame(rdram) != lastFrame)
            {
                if (probe && frame(rdram) % 600 == 0)
                    std::printf("[tta:anim] frame %u: %u updates, %u samplings (%u gave 0), %u stopped inside\n", frame(rdram), calls, g_samplerCalls, g_samplerZero, g_deferred);
                lastFrame = frame(rdram);
            }
            orig::anim_update(rdram, ctx, rt);
            if (rt->stopDeferred || ctx->pc != ra)
                ++g_deferred;
            ctx->pc = ra;
        }

        // Discovery: the animation sampler 0x13ea30(E): the pose buffer, 0 when nothing samples (skin_spec 7).
        void sample(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], e = ctx->r[4].uw[0];
            orig::anim_sample(rdram, ctx, rt);
            ctx->pc = ra;
            ++g_samplerCalls;
            if (ctx->r[2].uw[0] == 0)
                ++g_samplerZero;
            static uint32_t printed = 0;
            const char *probe = env("TTA_ANIM_PROBE");
            if (probe && frame(rdram) >= static_cast<uint32_t>(std::atoi(probe)) && printed < 8)
            {
                ++printed;
                const uint32_t anim = read32(rdram, e + 0xc);
                std::printf("[tta:anim] sampler(E %x) from %x -> %x; anim %x: %x %x %x %x %x %x %x %x\n", e, ra, ctx->r[2].uw[0], anim,
                            read32(rdram, anim), read32(rdram, anim + 4), read32(rdram, anim + 8), read32(rdram, anim + 12),
                            read32(rdram, anim + 16), read32(rdram, anim + 20), read32(rdram, anim + 24), read32(rdram, anim + 28));
            }
        }

        // Discovery: the skeleton record 0x13a260(E) (skin_spec 7).
        void skeletonRecord(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], e = ctx->r[4].uw[0];
            orig::skeleton_record(rdram, ctx, rt);
            ctx->pc = ra;
            static uint32_t printed = 0;
            const char *probe = env("TTA_ANIM_PROBE");
            if (probe && frame(rdram) >= static_cast<uint32_t>(std::atoi(probe)) && printed++ < 8)
            {
                const uint32_t e4 = read32(rdram, e + 4), rec = ctx->r[2].uw[0];
                std::printf("[tta:anim] skeleton(E %x) from %x -> %x (N %u); E+4 %x, *(E+4)+0x1c %x, *that %x\n", e, ra, rec,
                            rec ? read32(rdram, rec) : 0, e4, e4 ? read32(rdram, e4 + 0x1c) : 0,
                            e4 ? read32(rdram, read32(rdram, e4 + 0x1c)) : 0);
            }
        }

        // Discovery: the pose builder 0x133298(E, localPose, 1) (skin_spec 6).
        uint32_t g_poseCalls = 0;
        void buildPose(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], e = ctx->r[4].uw[0];
            orig::pose_build(rdram, ctx, rt);
            ctx->pc = ra;
            ++g_poseCalls;
            static uint32_t posePrinted = 0;
            if (env("TTA_POSE_PROBE") && frame(rdram) >= static_cast<uint32_t>(std::atoi(env("TTA_POSE_PROBE"))) && posePrinted++ < 6)
            {
                const uint32_t cur = read32(rdram, e + 0xe0);
                std::printf("[tta:pose] E %x (calls so far %u) from %x: E+0xe0 %x E+0x474 %.3g:", e, g_poseCalls, ra, cur,
                            readFloat(rdram, e + 0x474));
                for (int b = 0; b < 5; ++b)
                    std::printf(" b%d[%.3g %.3g %.3g | t %.3g %.3g %.3g]", b, readFloat(rdram, cur + b * 64),
                                readFloat(rdram, cur + b * 64 + 20), readFloat(rdram, cur + b * 64 + 40),
                                readFloat(rdram, cur + b * 64 + 48), readFloat(rdram, cur + b * 64 + 52), readFloat(rdram, cur + b * 64 + 56));
                std::printf("\n");
            }
        }

        // TTA_CHAR_PROBE=<frame>: each character a G setter installs that frame: its pose stamp (E+0xe8) against the
        // frame id, its pose buffer, its animation and skeleton.
        int g_lastSetter = 0; // 1: 0x225920 (VisualEntity), 2: 0x2251b0 (ChrCntl)

        void noteCharacter(const uint8_t *rdram, uint32_t e, uint32_t from, const char *setter)
        {
            g_lastSetter = setter[7] == '9' ? 1 : 2;
            const char *probe = env("TTA_CHAR_PROBE");
            if (!probe || frame(rdram) != static_cast<uint32_t>(std::atoi(probe)))
                return;
            int16_t stamp, id, which;
            std::memcpy(&stamp, rdram + ((e + 0xe8) & kMask), 2);
            std::memcpy(&id, rdram + addr::pose_frame_id, 2);
            std::memcpy(&which, rdram + ((e + 8) & kMask), 2);
            std::printf("[tta:char] %s from %x: E %x *E %x stamp %d (frame id %d) E+0xe0 %x E+0xe4 %x E+4 %x E+8 %d E+0xc %x "
                        "E+0x474 %.3g E+0x460 %x\n",
                        setter, from, e, read32(rdram, e), stamp, id, read32(rdram, e + 0xe0), read32(rdram, e + 0xe4),
                        read32(rdram, e + 4), which, read32(rdram, e + 0xc), readFloat(rdram, e + 0x474), read32(rdram, e + 0x460));
        }

        void setSkinContext(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            if (traceLevel() >= 1)
            {
                ++g_setters[ra];
                static bool printed = false;
                if (frame(rdram) >= 5000 && !printed && (printed = true))
                {
                    for (const auto &[at, n] : g_setters)
                        std::printf("[tta:3d] G set from %x: %u\n", at, n);
                    g_setters.clear();
                }
            }
            noteCharacter(rdram, ctx->r[4].uw[0], ra, "0x225920");
            orig::skin_context_set(rdram, ctx, rt);
            ctx->pc = ra;
        }

        // 0x2251b0(G): the ChrCntl character draw's G setter (0x11ab40); G = E + 0x1d0.
        void setSkinContextChr(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            noteCharacter(rdram, ctx->r[4].uw[0] - 0x1d0, ra, "0x2251b0");
            orig::skin_context_set_chr(rdram, ctx, rt);
            ctx->pc = ra;
        }

        // TTA_SHADOW_PROBE=<game frame>: the 14-qword VU block 0x21d438 uploads (VU 0..13) in that frame, by caller.
        void vuBlock(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            if (const char *f = env("TTA_SHADOW_PROBE"); f && frame(rdram) == static_cast<uint32_t>(std::atoi(f)))
            {
                const uint32_t block = ctx->r[5].uw[0], g = read32(rdram, addr::skin_context);
                std::printf("[tta:vublock] from %x G %x G+298 %x G+2b4 %x:\n", ra, g, read32(rdram, g + 0x298), read32(rdram, g + 0x2b4));
                for (int q = 0; q < 14; ++q)
                    std::printf("  %2d: %g %g %g %g\n", q, readFloat(rdram, block + q * 16), readFloat(rdram, block + q * 16 + 4),
                                readFloat(rdram, block + q * 16 + 8), readFloat(rdram, block + q * 16 + 12));
            }
            orig::vu_block_upload(rdram, ctx, rt);
            ctx->pc = ra;
        }

        // The shadow volume: each triangle of the shadow mesh swept along the light (G+0x298: the light's direction, the
        // default 0x377990 = (2, -2, 0); y is down) into a closed prism, its faces counted into the stencil (z-pass: up for
        // one screen winding, down for the other; a pixel whose surface lies inside the swept body keeps a count), then the
        // frame darkened where the count is not 0. The game does the same with set 5's program 0x178 (the silhouette edges
        // and caps, +/-) and its full-screen pass (0x21ae10: the frame x (1 - TA0/128) where the count is not 0; checked in a PCSX2 GS dump).
        // The sweep is the game's: program 0x178 puts the far cap at clip(v) + clip(L), L = VU row 8 = the light in the
        // character's object space (W's rotation transposed times G+0x298: (1.99999, -2, 0.00623) for (2, -2, 0) in the
        // first battle), and the near cap and the silhouette's near ends at + 0 (factors VU row 11 .y = 0, .z = 1). W is
        // rigid, so in world space every vertex moves by the light vector itself, unnormalised: 2.83 units for the
        // default light, about 1.5 x a character's height. TTA_NO_SHADOWS=1 turns it off; TTA_SHADOW_REACH scales the
        // sweep (1 by default) and TTA_SHADOW_ALPHA (0..0x80) the strength.
        void drawShadowVolume(const uint8_t *rdram)
        {
            if (g_shadowWorld.size() < 3)
                return;
            const uint32_t g = read32(rdram, addr::skin_context), lightAt = read32(rdram, g + 0x298);
            const uint32_t light = lightAt ? lightAt : addr::shadow_default_light;
            float d[3] = {readFloat(rdram, light), readFloat(rdram, light + 4), readFloat(rdram, light + 8)};
            const float dl = std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
            if (!(dl > 0.0f))
                return;
            if (env("TTA_SHADOW_ORDER"))
            {
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
                for (const auto &p : g_shadowWorld)
                    for (int c = 0; c < 3; ++c)
                    {
                        lo[c] = std::fmin(lo[c], p[c]);
                        hi[c] = std::fmax(hi[c], p[c]);
                    }
                std::printf("[tta:shadow] light %x (%.3g %.3g %.3g) world x %.4g..%.4g y %.4g..%.4g z %.4g..%.4g, %zu triangles\n", light,
                            d[0], d[1], d[2], lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], g_shadowWorld.size() / 3);
            }
            static const float scale = env("TTA_SHADOW_REACH") ? static_cast<float>(std::atof(env("TTA_SHADOW_REACH"))) : 1.0f;
            const float reach = dl * scale;
            for (float &c : d)
                c *= scale;
            const float *m = g_shadowScreen;
            const auto vertex = [](const std::array<float, 3> &p)
            {
                bozo::render::Vertex v;
                v.x = p[0];
                v.y = p[1];
                v.z = p[2];
                v.rgba = 0x80808080u;
                return v;
            };
            // Built straight into this frame's next queue entry, whose storage is reused between frames (a character's
            // volume is a few thousand faces each frame).
            if (g_shadowQueueFrame != frame(rdram))
            {
                g_shadowCount = 0;
                g_shadowQueueFrame = frame(rdram);
            }
            if (g_shadowCount == g_shadowQueue.size())
                g_shadowQueue.emplace_back();
            QueuedShadow &q = g_shadowQueue[g_shadowCount++];
            std::vector<bozo::render::Vertex> &up = q.up, &down = q.down;
            static std::vector<bozo::render::Vertex> face;
            up.clear();
            down.clear();
            up.reserve(g_shadowWorld.size() * 8);
            down.reserve(g_shadowWorld.size() * 8);
            constexpr float kWMin = 1.0e-3f;
            // A prism corner, projected once: each corner is in up to six of the prism's eight faces (projected per
            // face, the sweep was a tenth of the main thread in Helm's Deep's crowded battle).
            struct Corner
            {
                std::array<float, 3> p;
                float sx, sy;
                bool inside; // in front of the camera and inside the Z range
            };
            const auto corner = [&](const std::array<float, 3> &q)
            {
                Corner k{q, 0.0f, 0.0f, false};
                const float w = m[3] * q[0] + m[7] * q[1] + m[11] * q[2] + m[15];
                const float z = m[2] * q[0] + m[6] * q[1] + m[10] * q[2] + m[14];
                k.inside = w > kWMin && z >= 0.0f && z <= kDepthClip * w;
                if (k.inside)
                {
                    k.sx = (m[0] * q[0] + m[4] * q[1] + m[8] * q[2] + m[12]) / w;
                    k.sy = (m[1] * q[0] + m[5] * q[1] + m[9] * q[2] + m[13]) / w;
                }
                return k;
            };
            // A prism: its six corners (the triangle's, then swept along the light) and its eight faces, each turned
            // outward (away from the prism's centre) and sorted into the count's lists.
            struct Face
            {
                uint8_t a, b, c; // corners, in the drawn order
                int8_t list;     // 0: up, 1: down (both unclipped), 2: clipped to the Z range first, -1: none (edge-on)
            };
            struct Prism
            {
                Corner k[6];
                Face f[8];
                bool sideDropped[3] = {false, false, false};
            };
            // Outward faces: kFaces as listed are outward when the triangle's normal points along the sweep (n . d > 0)
            // but for the near cap (face 0); the other way, every face but the near cap turns. Taken face by face from
            // the prism's centre, a prism of a triangle nearly edge-on to the light (the flat blade of Berethor's sword)
            // had its centre almost on every face: some faces turned the wrong way, the count no longer closed, and the
            // blade's shadow came out as a long dark strip for single frames (seen on issue #5's slope).
            const auto classify = [](const Corner (&k)[6], uint8_t ia, uint8_t ib0, uint8_t ic0, bool flip)
            {
                const Corner &ka = k[ia];
                const uint8_t ib = flip ? ic0 : ib0, ic = flip ? ib0 : ic0;
                const Corner &kb = k[ib], &kc = k[ic];
                // The common case: all three in front of the camera and inside the Z range: no clipping, the screen
                // winding from the projected points directly.
                if (ka.inside && kb.inside && kc.inside)
                {
                    const float area = (kb.sx - ka.sx) * (kc.sy - ka.sy) - (kb.sy - ka.sy) * (kc.sx - ka.sx);
                    return Face{ia, ib, ic, static_cast<int8_t>(area > 0.0f ? 0 : 1)};
                }
                return Face{ia, ib, ic, 2};
            };
            const auto emit = [&](const Corner (&k)[6], const Face &f)
            {
                if (f.list < 0)
                    return;
                const std::array<float, 3> &a = k[f.a].p, &b = k[f.b].p, &c = k[f.c].p;
                if (f.list < 2)
                {
                    auto &into = f.list == 0 ? up : down;
                    into.push_back(vertex(a));
                    into.push_back(vertex(b));
                    into.push_back(vertex(c));
                    return;
                }
                face = {vertex(a), vertex(b), vertex(c)};
                clipToDepthRange(face, m);
                for (size_t i = 0; i + 2 < face.size(); i += 3)
                {
                    float sx[3], sy[3];
                    for (int j = 0; j < 3; ++j)
                    {
                        const auto &v = face[i + j];
                        const float w = m[3] * v.x + m[7] * v.y + m[11] * v.z + m[15];
                        sx[j] = (m[0] * v.x + m[4] * v.y + m[8] * v.z + m[12]) / w;
                        sy[j] = (m[1] * v.x + m[5] * v.y + m[9] * v.z + m[13]) / w;
                    }
                    const float area = (sx[1] - sx[0]) * (sy[2] - sy[0]) - (sy[1] - sy[0]) * (sx[2] - sx[0]);
                    auto &into = area > 0.0f ? up : down;
                    into.insert(into.end(), face.begin() + static_cast<std::ptrdiff_t>(i),
                                face.begin() + static_cast<std::ptrdiff_t>(i) + 3);
                }
            };
            // The faces, in the order they were always drawn: the two caps, then each edge's side (two faces).
            static constexpr uint8_t kFaces[8][3] = {{0, 1, 2}, {3, 4, 5}, {0, 1, 4}, {0, 4, 3},
                                                     {1, 2, 5}, {1, 5, 4}, {2, 0, 3}, {2, 3, 5}};
            static std::vector<Prism> prisms;
            prisms.clear();
            for (size_t i = 0; i + 2 < g_shadowWorld.size(); i += 3)
            {
                const auto &a = g_shadowWorld[i], &b = g_shadowWorld[i + 1], &c = g_shadowWorld[i + 2];
                std::array<float, 3> a2, b2, c2;
                for (int k = 0; k < 3; ++k)
                {
                    a2[k] = a[k] + d[k];
                    b2[k] = b[k] + d[k];
                    c2[k] = c[k] + d[k];
                }
                // A triangle edge-on to the light sweeps no volume.
                const float u[3] = {b[0] - a[0], b[1] - a[1], b[2] - a[2]}, t[3] = {c[0] - a[0], c[1] - a[1], c[2] - a[2]};
                const float n[3] = {u[1] * t[2] - u[2] * t[1], u[2] * t[0] - u[0] * t[2], u[0] * t[1] - u[1] * t[0]};
                const float nl = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                const float facing = n[0] * d[0] + n[1] * d[1] + n[2] * d[2];
                if (!(nl > 0.0f) || std::fabs(facing) < 1e-4f * nl * reach)
                    continue;
                Prism &p = prisms.emplace_back();
                p.k[0] = corner(a);
                p.k[1] = corner(b);
                p.k[2] = corner(c);
                p.k[3] = corner(a2);
                p.k[4] = corner(b2);
                p.k[5] = corner(c2);
                for (int f = 0; f < 8; ++f)
                    p.f[f] = classify(p.k, kFaces[f][0], kFaces[f][1], kFaces[f][2], (f == 0) != (facing < 0.0f));
            }
            // Two neighbours' sides along a shared edge are the same flat quad (the edge swept along the light). When
            // both are unclipped and land in opposite lists, one adds 1 and the other takes 1 from the same pixels:
            // the counts wrap, so the pair changes nothing and is left out (most of a character's sides: what stays is
            // its outline as the light sees it). TTA_SHADOW_ALL_SIDES=1: every side drawn, as before.
            static const bool allSides = env("TTA_SHADOW_ALL_SIDES") != nullptr;
            if (!allSides)
            {
                struct Slot
                {
                    uint32_t key[6];
                    uint32_t gen = 0;
                    uint32_t side = 0; // prism * 3 + edge, waiting for its neighbour (UINT32_MAX: none)
                };
                static std::vector<Slot> table;
                static uint32_t gen = 0;
                size_t size = 64;
                while (size < prisms.size() * 6)
                    size *= 2;
                if (table.size() < size)
                {
                    table.assign(size, Slot{});
                    gen = 0;
                }
                size = table.size();
                ++gen;
                for (uint32_t pi = 0; pi < prisms.size(); ++pi)
                {
                    Prism &p = prisms[pi];
                    for (uint32_t e = 0; e < 3; ++e)
                    {
                        const Face &f0 = p.f[2 + 2 * e], &f1 = p.f[3 + 2 * e];
                        if (f0.list < 0 || f0.list > 1 || f1.list != f0.list)
                            continue; // clipped or edge-on: drawn
                        // The edge's two ends by their bits, the lower first, so both neighbours find the same key.
                        uint32_t s[3], r[3];
                        std::memcpy(s, p.k[e].p.data(), sizeof(s));
                        std::memcpy(r, p.k[(e + 1) % 3].p.data(), sizeof(r));
                        uint32_t key[6];
                        const bool swap = std::lexicographical_compare(r, r + 3, s, s + 3);
                        std::memcpy(key, swap ? r : s, sizeof(s));
                        std::memcpy(key + 3, swap ? s : r, sizeof(s));
                        uint64_t h = 0x9e3779b97f4a7c15ull;
                        for (uint32_t w : key)
                            h = (h ^ w) * 0xff51afd7ed558ccdull;
                        size_t at = static_cast<size_t>(h ^ (h >> 29)) & (size - 1);
                        while (table[at].gen == gen && std::memcmp(table[at].key, key, sizeof(key)) != 0)
                            at = (at + 1) & (size - 1);
                        Slot &slot = table[at];
                        const uint32_t side = pi * 3 + e;
                        if (slot.gen != gen)
                        {
                            std::memcpy(slot.key, key, sizeof(key));
                            slot.gen = gen;
                            slot.side = side;
                            continue;
                        }
                        if (slot.side != UINT32_MAX)
                        {
                            Prism &o = prisms[slot.side / 3];
                            if (o.f[2 + 2 * (slot.side % 3)].list != f0.list)
                            {
                                o.sideDropped[slot.side % 3] = true;
                                p.sideDropped[e] = true;
                                slot.side = UINT32_MAX;
                                continue;
                            }
                        }
                        slot.side = side;
                    }
                }
            }
            for (const Prism &p : prisms)
                for (int f = 0; f < 8; ++f)
                    if (f < 2 || !p.sideDropped[(f - 2) / 2])
                        emit(p.k, p.f[f]);
            // TTA_SHADOW_SHOW=1: the volume's faces drawn in colour instead (red one winding, blue the other).
            if (env("TTA_SHADOW_SHOW"))
            {
                bozo::render::Material show;
                show.textured = false;
                show.blend = bozo::render::Material::Blend::Alpha;
                show.depthTest = true;
                show.depthWrite = false;
                for (auto &v : up)
                    v.rgba = 0x300000ffu;
                for (auto &v : down)
                    v.rgba = 0x30ff0000u;
                if (!up.empty())
                    queueDraw(show, m, up.data(), static_cast<uint32_t>(up.size()));
                if (!down.empty())
                    queueDraw(show, m, down.data(), static_cast<uint32_t>(down.size()));
                --g_shadowCount; // drawn already, not queued
                return;
            }
            // Queued, drawn at the game's shadow layer (flushShadows at 0x21ae10): after the whole scene, as the
            // console's layer 4 is, so the ground's depth is there to count against. Drawn here, in the scene's
            // traversal, the ground came later: closed volumes counted nothing (only the near plane's cuts, the
            // straight-edged wedges by the camera).
            const char *alpha = env("TTA_SHADOW_ALPHA");
            const uint32_t gameStrength = (lightAt ? read32(rdram, g + 0x2b4) : read32(rdram, addr::shadow_strength)) & 0xffu;
            const uint32_t strength = alpha ? static_cast<uint32_t>(std::strtoul(alpha, nullptr, 0)) : gameStrength;
            std::memcpy(q.matrix, m, sizeof(q.matrix));
            q.strength = strength;
            q.key = instanceKey(rdram, (3ull << 40) ^ (static_cast<uint64_t>(g) * 0x9e3779b97f4a7c15ull));
            if (env("TTA_SHADOW_IMMEDIATE"))
                flushShadows(rdram);
        }

        // Whether a volume still counts right under the cameras between the last game frame's and this one's (the window's
        // frame rate above the game's). Its faces are cut to the depth range and sorted by winding for this frame's
        // camera: under one in between, a cut corner's Z can pass the range (it wraps, near to far) and a face can turn,
        // and the count no longer closes: dark strips by the boots for single pictures (issue #58).
        bool shadowHoldsBetween(const QueuedShadow &q, const std::array<float, 16> &last)
        {
            // w and z change linearly from one camera to the other and hold under this frame's, so the last frame's tells
            // for all between; the winding is looked at there and halfway.
            for (const float t : {0.0f, 0.5f})
            {
                float m[16];
                for (int i = 0; i < 16; ++i)
                    m[i] = last[i] + (q.matrix[i] - last[i]) * t;
                for (const auto *list : {&q.up, &q.down})
                    for (size_t i = 0; i + 2 < list->size(); i += 3)
                    {
                        float x[3], y[3];
                        for (size_t k = 0; k < 3; ++k)
                        {
                            const auto &v = (*list)[i + k];
                            const float w = m[3] * v.x + m[7] * v.y + m[11] * v.z + m[15];
                            const float z = m[2] * v.x + m[6] * v.y + m[10] * v.z + m[14];
                            if (!(w > 0.0f && z >= 0.0f && z < 16777216.0f * w))
                                return false;
                            x[k] = (m[0] * v.x + m[4] * v.y + m[8] * v.z + m[12]) / w;
                            y[k] = (m[1] * v.x + m[5] * v.y + m[9] * v.z + m[13]) / w;
                        }
                        // Up faces have a positive area. A turned one smaller than 8 pixels does not show.
                        const float area = (x[1] - x[0]) * (y[2] - y[0]) - (y[1] - y[0]) * (x[2] - x[0]);
                        if ((list == &q.up ? area : -area) < -16.0f)
                            return false;
                    }
            }
            return true;
        }

        // The shadow layer (0x21ae10, the console's darkening): this frame's queued volumes counted into the stencil where
        // the depth test fails (z-fail, as the console's GREATER test against its inverted Z counts the faces behind the
        // scene), then the frame darkened once where a count is left.
        void flushShadows(const uint8_t *rdram)
        {
            if (g_shadowCount == 0 || g_shadowQueueFrame != frame(rdram))
            {
                g_shadowCount = 0;
                return;
            }
            const std::span<QueuedShadow> queued(g_shadowQueue.data(), g_shadowCount);
            static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            // The whole GS window (TTA draws to 1792..2304 x kScreenTop..kScreenBottom).
            const auto wholeScreen = [&](const bozo::render::Material &material, uint32_t rgba)
            {
                bozo::render::Vertex q[6];
                const float corners[6][2] = {{0, 0}, {1, 0}, {0, 1}, {1, 0}, {1, 1}, {0, 1}};
                for (int k = 0; k < 6; ++k)
                {
                    q[k].x = 1792.0f + corners[k][0] * 512.0f;
                    q[k].y = kScreenTop + corners[k][1] * kScreenHeight;
                    q[k].z = 0.0f;
                    q[k].rgba = rgba;
                }
                queueDraw(material, identity, q, 6u);
                drawQueue().lastEntry().fullWidth = true; // else the sides' shadows end at the 4:3 edges (issue #58)
            };
            // TTA_SHADOW_SHOW_LATE=1: the queued faces drawn in colour at the shadow layer, depth tested (debugging).
            if (env("TTA_SHADOW_SHOW_LATE"))
            {
                bozo::render::Material show;
                show.textured = false;
                show.blend = bozo::render::Material::Blend::Alpha;
                show.depthTest = true;
                show.depthWrite = false;
                for (QueuedShadow &q : queued)
                {
                    for (auto &v : q.up)
                        v.rgba = 0x600000ffu;
                    for (auto &v : q.down)
                        v.rgba = 0x60ff0000u;
                    if (!q.up.empty())
                        queueDraw(show, q.matrix, q.up.data(), static_cast<uint32_t>(q.up.size()));
                    if (!q.down.empty())
                        queueDraw(show, q.matrix, q.down.data(), static_cast<uint32_t>(q.down.size()));
                }
                g_shadowCount = 0;
                return;
            }
            // TTA_SHADOW_STATS=1: the volumes queued and their vertices, every 60th game frame.
            if (env("TTA_SHADOW_STATS") && frame(rdram) % 60u == 0u)
            {
                size_t up = 0, down = 0;
                for (const QueuedShadow &q : queued)
                {
                    up += q.up.size();
                    down += q.down.size();
                }
                std::printf("[tta:shadow] frame %u: %zu volumes, %zu + %zu vertices\n", frame(rdram), g_shadowCount, up, down);
            }
            bozo::render::Material volume;
            volume.textured = false;
            volume.blend = bozo::render::Material::Blend::Opaque;
            volume.depthTest = false;
            volume.depthWrite = false;
            volume.colourMask = 0u;
            volume.stencilClear = true;
            wholeScreen(volume, 0u);
            volume.stencilClear = false;
            volume.depthTest = true;
            // Counted where the depth test fails (z-fail): the prisms are closed, so a volume the camera is in, or one
            // the near plane cuts (a character right by the camera in a battle), counts right; counted where it passed
            // (z-pass, TTA_SHADOW_ZPASS=1) such a volume darkened a large straight-edged wedge of the ground.
            const bool zFail = !env("TTA_SHADOW_ZPASS");
            volume.stencilDepthFail = zFail;
            // Moved between the game's frames only where the count holds; else shown as the newest frame has it.
            static std::unordered_map<uint64_t, std::array<float, 16>> last, now;
            static uint32_t lastFrame = 0;
            const bool interpolating = bozo::render::Renderer::instance().interpolating();
            last.swap(now);
            now.clear();
            if (!interpolating || lastFrame + 1u != frame(rdram))
                last.clear();
            lastFrame = frame(rdram);
            for (const QueuedShadow &q : queued)
            {
                uint64_t key = q.key;
                if (interpolating)
                {
                    std::memcpy(now[q.key].data(), q.matrix, sizeof(q.matrix));
                    if (const auto it = last.find(q.key); it != last.end() && !shadowHoldsBetween(q, it->second))
                        key = 0;
                }
                drawQueue().setKey(key);
                volume.stencilOp = bozo::render::Material::StencilOp::IncrementWrap;
                if (!q.up.empty())
                    queueDraw(volume, q.matrix, q.up.data(), static_cast<uint32_t>(q.up.size()));
                volume.stencilOp = bozo::render::Material::StencilOp::DecrementWrap;
                if (!q.down.empty() && !env("TTA_SHADOW_UP_ONLY"))
                    queueDraw(volume, q.matrix, q.down.data(), static_cast<uint32_t>(q.down.size()));
            }
            drawQueue().setKey(0);
            bozo::render::Material darken;
            darken.textured = false;
            darken.blend = bozo::render::Material::Blend::Alpha;
            darken.depthTest = false;
            darken.depthWrite = false;
            darken.stencilNotZero = !env("TTA_SHADOW_NO_STENCIL");
            darken.colourMask = 7u;
            // The game's strength (0x21ae10's TEXA.TA0 = *(0x3779a0), set by 0x225218 from G+0x2b4 when the character has
            // its own light at G+0x298): the frame times 1 - TA0 / 128 where a volume counted (0x13..0x20 seen: -15..25%).
            uint32_t strength = 0;
            for (const QueuedShadow &q : queued)
                strength = std::max(strength, q.strength);
            wholeScreen(darken, std::min<uint32_t>(strength, 0x80u) << 24);
            g_shadowCount = 0;
        }

        // 0x21ae10, the shadow layer's darkening pass: the game's own (its GS work does nothing natively), then the queued
        // volumes (flushShadows).
        void shadowLayer(uint8_t *rdram, R5900Context *ctx, Runtime *rt);

        // TTA_POST_DUMP=<game frame>: a discovery probe (not a render path): the packet bytes the post passes build in
        // that frame (the packet pointer *(0x3b5bf8) before and after each call) to build/post_<function>_<n>.bin, with the
        // draw state (FRAME_1, TEST, ALPHA, ZBUF) printed, for decoding offline.
        template <uint32_t Address, void (*Original)(uint8_t *, R5900Context *, Runtime *)>
        void postProbe(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            const char *dump = env("TTA_POST_DUMP");
            const bool on = dump && frame(rdram) >= static_cast<uint32_t>(std::atoi(dump)) &&
                            frame(rdram) < static_cast<uint32_t>(std::atoi(dump)) + 2;
            const uint32_t a0 = ctx->r[4].uw[0], before = read32(rdram, addr::packet_pointer);
            Original(rdram, ctx, rt);
            if (on)
            {
                static int n = 0;
                const uint32_t after = read32(rdram, addr::packet_pointer);
                char path[128];
                std::snprintf(path, sizeof(path), "D:/TLOTR_TTA_Recomp/build/post_%x_%d.bin", Address, n++);
                if (after > before && after - before < 0x100000)
                    if (FILE *f = std::fopen(path, "wb"))
                    {
                        std::fwrite(rdram + (before & kMask), 1, after - before, f);
                        std::fclose(f);
                    }
                const uint32_t ds = read32(rdram, addr::draw_state);
                std::printf("[tta:post] frame %u %x(a0 %x): %u bytes at %x -> %s; FRAME_1 %llx TEST %llx ALPHA %llx ZBUF %llx\n",
                            frame(rdram), Address, a0, after - before, before, path,
                            static_cast<unsigned long long>(read64(rdram, ds + 0x150)),
                            static_cast<unsigned long long>(read64(rdram, ds + 0x140)),
                            static_cast<unsigned long long>(read64(rdram, ds + 0x100)),
                            static_cast<unsigned long long>(read64(rdram, ds + 0x120)));
            }
            ctx->pc = ra;
        }

        // ---- Shader type 11's rings: 0x21e270(list, layer, ..) ---------------------------------------------------------------
        // Type 11's effect render 0x21e6b8 selects VU program 0x13 (microcode set 2: the program at 0x48 after the set-up
        // at 0) and calls 0x21e270 with its list (*(instance + 4)), the layer (instance + 8 == 0) and a third word. The
        // list: up to 160 entries of 0x30 bytes, their count at +0x1e00. An entry: +0 the world position (w 1), +0x10 /
        // +0x14 two RGBA colours, +0x18 / +0x1c two radii, +0x20 an angle, +0x2c the layer (drawn only by that call),
        // +0x2d the shape. VU0's vf1-vf4 (the camera's world -> view matrix) put the centre in view space; a centre with
        // view z <= 0 is skipped. Each entry sends five qwords (the centre, the rotation (cos, sin) / (-sin, cos), the
        // radii, the colours as V4-8) and a precompiled strip from the table 0x403718 {address, qwords}: a VIF unpack, a
        // GIF tag (PRIM 0x4c: a Gouraud, blended triangle strip of NLOOP vertices) and unit-circle vertices (x, y, 0,
        // flags): flags bit 0 takes radius 0 / colour 0, else radius 1 / colour 1; bit 1 (the first two) does not draw.
        // The program puts each vertex at centre + radius (x cos - y sin, x sin + y cos) in the view plane and projects
        // it: rings and discs facing the camera, blended by the scene's ALPHA_1 (0x48: Cs As + Cd), Z as TEST_1 says.
        // Shapes: +0x2d < 0x80 is the strip of that index with the two radii; with bit 7, up to three: (bits 0-1 = k) a
        // disc of radius 0.5 k r (strip 3), (bits 2-4 = k) a ring r .. 1.5 r (strip 3 + k), (bits 5-6 = k) a thin ring at
        // 0.4 k r, 1/64 wide on both sides (strip 3, twice); r = +0x18. In the first battle they are the Nazgul Scream's
        // lens flare: 39 discs strung from the light on the blade through the screen's middle, alpha rising to ~14.
        // Natively the same strips are built in view space, taken back to the world (the inverse of vf1-vf4) and drawn
        // through the scene's world -> screen RC+0x1a0. TTA_NO_RINGS=1 turns them off; TTA_SPRITE_PROBE=1 prints the lists.
        void rings(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            const uint32_t list = ctx->r[4].uw[0], layer = ctx->r[6].uw[0];
            static const bool probe = env("TTA_SPRITE_PROBE") != nullptr, off = env("TTA_NO_RINGS") != nullptr;
            float m[16];
            for (int c = 0; c < 4; ++c)
                for (int r = 0; r < 4; ++r)
                    m[c * 4 + r] = ctx->vu0_vf[1 + c].f[r];
            const uint32_t n = std::min<uint32_t>(read32(rdram, list + 0x1e00), 160u);
            if (probe)
            {
                static uint32_t lastFrame = 0, shown = 0;
                if (frame(rdram) / 30 != lastFrame)
                    lastFrame = frame(rdram) / 30, shown = 0;
                if (shown++ < 2)
                {
                    const uint32_t ds = read32(rdram, addr::draw_state);
                    std::printf("[tta:rings] frame %u list %x layer %u n %u ALPHA %llx TEST %llx ZBUF %llx\n", frame(rdram), list,
                                layer, n, (unsigned long long)read64(rdram, ds + 0x100), (unsigned long long)read64(rdram, ds + 0x140),
                                (unsigned long long)read64(rdram, ds + 0x120));
                    for (uint32_t i = 0; i < n && i < 4; ++i)
                    {
                        const uint32_t e = list + i * 0x30;
                        std::printf("[tta:rings]   [%u] at %.4g %.4g %.4g colours %08x %08x radii %.4g %.4g angle %.3g layer %u shape %02x\n",
                                    i, readFloat(rdram, e), readFloat(rdram, e + 4), readFloat(rdram, e + 8), read32(rdram, e + 0x10),
                                    read32(rdram, e + 0x14), readFloat(rdram, e + 0x18), readFloat(rdram, e + 0x1c),
                                    readFloat(rdram, e + 0x20), rdram[(e + 0x2c) & kMask], rdram[(e + 0x2d) & kMask]);
                    }
                    std::fflush(stdout);
                }
            }
            orig::rings_draw(rdram, ctx, rt);
            ctx->pc = ra;
            if (off || n == 0)
                return;
            const uint32_t ds = read32(rdram, addr::draw_state);
            {
                const uint32_t fbp = read32(rdram, ds + 0x150) & 0x1ffu;
                if (!isFrameBuffer(fbp))
                    return;
            }
            // view -> world: the inverse of the (affine) camera matrix (column-major, translation in m[12..14]).
            const float a = m[0], b = m[4], c = m[8], d = m[1], e = m[5], f = m[9], g = m[2], h = m[6], k = m[10];
            const float det = a * (e * k - f * h) - b * (d * k - f * g) + c * (d * h - e * g);
            if (std::fabs(det) < 1e-12f)
                return;
            float inv[16] = {};
            inv[0] = (e * k - f * h) / det;
            inv[4] = -(b * k - c * h) / det;
            inv[8] = (b * f - c * e) / det;
            inv[1] = -(d * k - f * g) / det;
            inv[5] = (a * k - c * g) / det;
            inv[9] = -(a * f - c * d) / det;
            inv[2] = (d * h - e * g) / det;
            inv[6] = -(a * h - b * g) / det;
            inv[10] = (a * e - b * d) / det;
            for (int r = 0; r < 3; ++r)
                inv[12 + r] = -(inv[r] * m[12] + inv[4 + r] * m[13] + inv[8 + r] * m[14]);
            inv[15] = 1.0f;
            const uint32_t rc = read32(rdram, read32(rdram, addr::render_context));
            float screen[16];
            for (int i = 0; i < 16; ++i)
                screen[i] = readFloat(rdram, rc + 0x1a0 + i * 4);
            std::vector<bozo::render::Vertex> triangles;
            const auto strip = [&](const float centre[3], float cs, float sn, float r0, float r1, uint32_t c0, uint32_t c1,
                                   uint32_t shape)
            {
                if (shape >= 13)
                    return;
                const uint32_t at = read32(rdram, addr::ring_strips + shape * 8), qwords = read32(rdram, addr::ring_strips + shape * 8 + 4);
                if (at < 0x100000u || at >= 0x2000000u || qwords < 2)
                    return;
                const uint32_t count = std::min<uint32_t>(read32(rdram, at + 4) & 0x7fffu, qwords - 2);
                bozo::render::Vertex prev[2];
                for (uint32_t i = 0; i < count; ++i)
                {
                    const uint32_t v = at + 4 + 16 * (i + 1);
                    const float x = readFloat(rdram, v), y = readFloat(rdram, v + 4);
                    const uint32_t flags = read32(rdram, v + 12);
                    const float radius = (flags & 1u) ? r0 : r1;
                    const float vx = centre[0] + radius * (x * cs - y * sn), vy = centre[1] + radius * (x * sn + y * cs),
                                vz = centre[2];
                    bozo::render::Vertex out{};
                    out.x = inv[0] * vx + inv[4] * vy + inv[8] * vz + inv[12];
                    out.y = inv[1] * vx + inv[5] * vy + inv[9] * vz + inv[13];
                    out.z = inv[2] * vx + inv[6] * vy + inv[10] * vz + inv[14];
                    out.q = 1.0f;
                    out.rgba = (flags & 1u) ? c0 : c1;
                    if (i >= 2 && !(flags & 2u))
                        triangles.insert(triangles.end(), {prev[0], prev[1], out});
                    prev[0] = prev[1];
                    prev[1] = out;
                }
            };
            for (uint32_t i = 0; i < n; ++i)
            {
                const uint32_t en = list + i * 0x30;
                if (rdram[(en + 0x2c) & kMask] != layer)
                    continue;
                const float p[3] = {readFloat(rdram, en), readFloat(rdram, en + 4), readFloat(rdram, en + 8)};
                float centre[3];
                for (int r = 0; r < 3; ++r)
                    centre[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
                if (!(centre[2] > 0.0f))
                    continue;
                const float angle = readFloat(rdram, en + 0x20);
                const float sn = angle == 0.0f ? 0.0f : std::sin(angle), cs = angle == 0.0f ? 1.0f : std::cos(angle);
                const uint32_t c0 = read32(rdram, en + 0x10), c1 = read32(rdram, en + 0x14);
                const float size = readFloat(rdram, en + 0x18), size1 = readFloat(rdram, en + 0x1c);
                const uint32_t shape = rdram[(en + 0x2d) & kMask];
                if (!(shape & 0x80u))
                {
                    strip(centre, cs, sn, size, size1, c0, c1, shape);
                    continue;
                }
                if (const uint32_t q = shape & 3u)
                    strip(centre, cs, sn, 0.0f, size * static_cast<float>(q) * 0.5f, c0, c1, 3);
                if (const uint32_t q = (shape >> 2) & 7u)
                    strip(centre, cs, sn, size, size * 1.5f, c0, c1, 3 + q);
                if (const uint32_t q = (shape >> 5) & 3u)
                {
                    const float r = size * static_cast<float>(q) * 0.4f;
                    strip(centre, cs, sn, r, r + 0.015625f, c0, c1, 3);
                    strip(centre, cs, sn, r, r - 0.015625f, c0, c1, 3);
                }
            }
            if (triangles.empty())
                return;
            const uint64_t alpha = read64(rdram, ds + 0x100), test = read64(rdram, ds + 0x140), zbuf = read64(rdram, ds + 0x120);
            bozo::render::Material material;
            material.textured = false;
            material.gsBlend = true;
            material.blendA = static_cast<uint8_t>(alpha & 3u);
            material.blendB = static_cast<uint8_t>((alpha >> 2) & 3u);
            material.blendC = static_cast<uint8_t>((alpha >> 4) & 3u);
            material.blendD = static_cast<uint8_t>((alpha >> 6) & 3u);
            material.blendFix = static_cast<uint8_t>((alpha >> 32) & 0xffu);
            material.depthTest = ((test >> 16) & 1u) && ((test >> 17) & 3u) >= 2u;
            material.depthWrite = ((zbuf >> 32) & 1u) == 0;
            drawQueue().setKey(instanceKey(rdram, (4ull << 40) | (static_cast<uint64_t>(layer) << 32) | list)); // world-space strips
            queueDraw(material, screen, triangles.data(), static_cast<uint32_t>(triangles.size()));
            drawQueue().setKey(0);
            if (probe)
            {
                double sum = 0;
                for (const auto &v : triangles)
                    sum += v.rgba >> 24;
                std::printf("[tta:rings] frame %u: %zu triangles, mean alpha %.1f\n", frame(rdram), triangles.size() / 3,
                            sum / static_cast<double>(triangles.size()));
            }
        }

        // ---- The Glows (shader types 9 / 20, ShaderObject_Glows_Ps2.c): particle billboards -------------------------------
        // The render 0x21f980 chains, per glow, the blocks of 16 particles it keeps at S+0x230 (S = *(instance + 4)), 48 qwords
        // each, laid out by 0x21ea28 for VU1 microcode 0x620 (the 422-qword image at 0x350690):
        //   +4 the range: first and end particle (bytes); +0xc three 16-float columns: A the age, B the size at birth, C the
        //   alpha's rate; +0xd0 16 x {position xyz + angle w, velocity xyz + spin w}; +0x2d4 16 tints, RGBA5551 (0x10 is 1.0;
        //   the top bit mirrors the texture across U).
        // The constants are the 12-qword packet at *(S+0x138): +0x10 gravity g (w: the atlas jitter), +0x20 the colour's
        // rate, +0x30 / +0x40 the colour's floor / ceiling, +0x50 the colour at birth, +0x60 (anchor x y, the spin's age cap,
        // its damping), +0x70 (drag, size cap, growth, the velocity's reach), +0x80 (atlas rate x y, the alpha cap's rate,
        // the alpha cap), +0x90 (atlas count x y, a frame's width and height). The matrix is RC+0x2e0 as 0x21f090 leaves
        // it (0x210d10), the focal length RC+0x524 and the aspect RC+0x5e4.
        // Per particle (A the age): position + d (1 - 1 / (1 + drag A)^4) + g A, d = (velocity - g) x reach; angle + spin
        // (1 - damping t) t, t = min(A, cap); half size (B + growth A, 0..cap) x focal / w, y by the aspect; colour
        // (birth + rate A) x tint, alpha min(birth + C A, cap + capRate A), both clamped to floor..ceiling; a screen-space
        // quad, two triangles. The draw state is the game's (TEX0_1, ALPHA_1, TEST_1, ZBUF_1 in the draw state at
        // *0x36f850): additive or blended, Z tested, no Z writes. TTA_NO_GLOWS=1 turns them off.
        // TTA_GLOW_DUMP=<game frame>: each glow's DMA blocks and records to build/glow_<n>_<k>.bin (a discovery probe).
        bool g_inGlow = false, g_glowDump = false;
        int g_glowIndex = -1, g_glowTag = 0;
        std::vector<uint32_t> g_glowBlocks;
        // The ZBUF_1 the glow's own packet sets for its particles (A+D, before the last block restores the scene's):
        // 0x131000100 on the console, Z tested but not written (a PCSX2 GS dump of the forest). DS+0x120 still holds
        // the scene's (writes on) when the render returns. 0 = none seen.
        uint64_t g_glowZbuf = 0;
        // Likewise its ALPHA_1, TEST_1 and TEX0_1 (TCC / TFX): the packet's own A+D, before the scene's come back.
        uint64_t g_glowAlpha = 0, g_glowTest = 0, g_glowTex0 = 0;
        bool g_glowHasAlpha = false, g_glowHasTest = false, g_glowHasTex0 = false;
        uint32_t g_glowsDrawn = 0, g_glowParticles = 0, g_glowCalls = 0, g_glowNoBlocks = 0, g_glowOtherFbp = 0;

        // An effect's texture: by its group record (the 64-bit id first) when it has one, else what was sent to TEX0's
        // place. The place alone is no key: the UI's text canvas shares TBP0 0x3013 with the forest's mist texture.
        std::shared_ptr<const bozo::render::Texture> effectTexture(const uint8_t *rdram, uint32_t record, uint64_t tex0)
        {
            if (record)
                if (auto texture = textureById(read64(rdram, record)))
                    return texture;
            return textureAtPlace(static_cast<uint32_t>(tex0 & 0x3fffu), static_cast<uint32_t>((tex0 >> 20) & 0x3fu));
        }

        void drawGlow(const uint8_t *rdram, uint32_t s)
        {
            const uint32_t packet = read32(rdram, s + 0x138);
            ++g_glowCalls;
            if (!packet || g_glowBlocks.empty())
            {
                ++g_glowNoBlocks;
                return;
            }
            const auto c = [&](int q, int i) { return readFloat(rdram, packet + 0x10u + static_cast<uint32_t>(q - 24) * 16u + i * 4u); };
            const uint32_t ds = read32(rdram, addr::draw_state);
            const uint32_t fbp = read32(rdram, ds + 0x150) & 0x1ffu;
            if (!isFrameBuffer(fbp))
            {
                ++g_glowOtherFbp;
                return;
            }
            const uint32_t rc = read32(rdram, read32(rdram, addr::render_context));
            float m[16];
            for (int i = 0; i < 16; ++i)
                m[i] = readFloat(rdram, rc + 0x2e0 + i * 4);
            const float focal = readFloat(rdram, rc + 0x524), aspect = readFloat(rdram, rc + 0x5e4);
            // The glow's strength (0x21f980, F20): S+0xa4 times a ramp of *(*(S+0x8c)+0xa8) between the glow mesh's
            // *(S+0x134)+0xe0 and +0xe4. Below 0.005 the game draws nothing (no blocks reach here); below 0.99 it sends
            // c27 again with its w (the alpha cap) times the strength (UNPACK 0x6c01001b). Without it the encounter
            // palantir showed at full strength as soon as it appeared instead of fading in (issue #6).
            float strength = 1.0f;
            if (const uint32_t mesh = read32(rdram, s + 0x134), owner = read32(rdram, s + 0x8c); mesh && owner && !env("TTA_GLOW_NO_STRENGTH"))
            {
                const float lo = readFloat(rdram, mesh + 0xe0), hi = readFloat(rdram, mesh + 0xe4), at = readFloat(rdram, owner + 0xa8);
                const float ramp = at <= lo ? 0.0f : hi <= at ? 1.0f : (at - lo) / (hi - lo);
                strength = readFloat(rdram, s + 0xa4) * ramp;
            }
            const float alphaCap = strength < 0.99f ? c(27, 3) * strength : c(27, 3);
            if (g_glowDump)
                std::printf("[tta:glow]   matrix z %g %g %g %g w %g %g %g %g; last mesh z %g %g %g %g w %g %g %g %g%c", m[2], m[6],
                            m[10], m[14], m[3], m[7], m[11], m[15], g_lastMeshScreen[2], g_lastMeshScreen[6], g_lastMeshScreen[10],
                            g_lastMeshScreen[14], g_lastMeshScreen[3], g_lastMeshScreen[7], g_lastMeshScreen[11], g_lastMeshScreen[15], 10);
            const bool own = !env("TTA_GLOW_DS_STATE");
            const uint64_t tex0 = own && g_glowHasTex0 ? g_glowTex0 : read64(rdram, ds + 0x1a0);
            const uint64_t alpha = own && g_glowHasAlpha ? g_glowAlpha : read64(rdram, ds + 0x100);
            const uint64_t test = own && g_glowHasTest ? g_glowTest : read64(rdram, ds + 0x140);
            // The glow's own texture record (S+0xc8, a group record: the 64-bit id first, TBP0 at +0x10).
            const uint32_t record = read32(rdram, s + 0xc8);
            const auto texture = effectTexture(rdram, record, tex0);
            if (g_glowDump)
                std::printf("[tta:glow]   record %x: id %016llx TBP0 %x (TEX0 %llx) -> %s\n", record,
                            static_cast<unsigned long long>(record ? read64(rdram, record) : 0), record ? read16(rdram, record + 0x10) : 0u,
                            static_cast<unsigned long long>(tex0 & 0x3fffu), texture ? "texture" : "none");
            static std::vector<bozo::render::Vertex> triangles;
            static std::vector<uint64_t> ids; // per triangle: the system, the ring's slot, the particle's birth data
            triangles.clear();
            ids.clear();
            // The particles are a ring over the blocks at S+0x230 (S+0xc0 of them, twice when S+0xa0 bit 0x80 double-buffers
            // them). The live run ending in the block it started in gives that block a second range at +6 / +7 (0x21f980
            // at 0x21fc48; 0, 0 without one), drawn after its first.
            const uint32_t ringBlocks = std::max<uint32_t>(read16(rdram, s + 0xc0), 1u);
            for (const uint32_t block : g_glowBlocks)
            {
                uint64_t ringBlock = 0;
                while (ringBlock < 2u * ringBlocks && read32(rdram, s + 0x230u + static_cast<uint32_t>(ringBlock) * 4u) != block)
                    ++ringBlock;
                ringBlock %= ringBlocks; // the same in both buffers
                const auto bound = [&](uint32_t at) { return std::clamp<int>(static_cast<int8_t>(rdram[(block + at) & kMask]), 0, 16); };
                const int first = bound(4), firstCount = std::max(bound(5) - first, 0);
                const int second = bound(6), secondCount = std::max(bound(7) - second, 0);
                for (int n = 0; n < firstCount + secondCount; ++n)
                {
                    const int i = n < firstCount ? first + n : second + n - firstCount;
                    const float age = readFloat(rdram, block + 0xc + i * 4), birthSize = readFloat(rdram, block + 0x4c + i * 4);
                    const float alphaRate = readFloat(rdram, block + 0x8c + i * 4);
                    const uint32_t p = block + 0xd0 + i * 32;
                    const auto f = [&](uint32_t o) { return readFloat(rdram, p + o); };
                    const uint16_t tint = read16(rdram, block + 0x2d4 + i * 2);
                    // Spin, damped, over the capped age.
                    const float t = std::min(c(29, 2), age);
                    float angle = f(0xc) + f(0x1c) * (1.0f - c(29, 3) * t) * t;
                    angle -= 6.2831853f * std::nearbyint(angle / 6.2831853f);
                    // Motion: the velocity fades by the drag, gravity adds up.
                    const float drag = 1.0f + c(30, 0) * age, fade = 1.0f / (drag * drag * drag * drag);
                    float world[3];
                    for (int k = 0; k < 3; ++k)
                    {
                        const float d = (f(0x10 + k * 4) - c(24, k)) * c(30, 3);
                        world[k] = f(k * 4) + d * (1.0f - fade) + c(24, k) * age;
                    }
                    const float cx = m[0] * world[0] + m[4] * world[1] + m[8] * world[2] + m[12];
                    const float cy = m[1] * world[0] + m[5] * world[1] + m[9] * world[2] + m[13];
                    const float cz = m[2] * world[0] + m[6] * world[1] + m[10] * world[2] + m[14];
                    const float cw = m[3] * world[0] + m[7] * world[1] + m[11] * world[2] + m[15];
                    if (!(cw > 1.0e-4f))
                        continue;
                    // The GS Z is z / w, the scale of the scene's meshes and skins. The microcode's FTOI4 on Z (0xae0 ..
                    // 0xaf8) suggests 16 z / w, but the console's GS dumps give Z x w ~1.2e6 (1.68e6 in the other shot)
                    // for the glows and the scene alike (2026-11-23, issue #3): 16 z / w hazed every scene.
                    const float q = 1.0f / cw, sx = cx * q, sy = cy * q, sz = cz * q;
                    if (sz < 0.0f || sz > 16777215.0f)
                        continue;
                    const float size = std::min(std::max(birthSize + c(30, 2) * age, 0.0f), c(30, 1)) * focal * q;
                    const float cs = std::cos(angle) * size, sn = std::sin(angle) * size;
                    const float ax = cs, ay = sn * aspect, bx = -sn, by = cs * aspect;
                    // The texture atlas: a frame from the age, jittered per particle by VU1's random seeded from the position.
                    uint32_t bits = 0;
                    const float px = f(0);
                    std::memcpy(&bits, &px, 4);
                    const float random = 1.0f + static_cast<float>(bits & 0x7fffffu) / 8388608.0f;
                    // The microcode rounds by adding and taking away 1.5 x 2^23 (0x0f2 .. 0x0f5, 0x0fe .. 0x108). VU1 rounds every
                    // result toward zero, so that gives floor, not the nearest: rounded to the nearest, each row of frames
                    // started halfway through its third and played 3, 4, 1, 2, the swirl in the Scenes menu's palantir
                    // jumping back once a row and its frames' bright bands flashing across the ball (issue #25).
                    const float jitter = std::floor(random * 2048.0f) - random * 2048.0f;
                    const float atlasAge = age - jitter * c(24, 3);
                    float u0 = 0.0f, v0 = 0.0f;
                    for (int k = 0; k < 2; ++k)
                    {
                        const float x = c(31, k) * atlasAge, frac = std::floor(x) - x;
                        (k ? v0 : u0) = std::floor(-c(32, k) * frac) * c(32, 2 + k);
                    }
                    float du = c(32, 2);
                    const float dv = c(32, 3);
                    if (tint & 0x8000u)
                    {
                        u0 = -u0;
                        du = -du;
                    }
                    // Colour: (birth + rate x age) x the tint, alpha by its own rate and cap; clamped.
                    uint32_t rgba = 0;
                    for (int k = 0; k < 4; ++k)
                    {
                        float v;
                        if (k < 3)
                            v = (c(28, k) + c(25, k) * age) * static_cast<float>(((tint >> (k * 5)) & 31u) << 3) / 128.0f;
                        else
                            v = std::min(c(28, 3) + alphaRate * age, c(31, 3) + c(31, 2) * age);
                        v = std::min(std::max(v, c(26, k)), k == 3 ? alphaCap : c(27, k));
                        rgba |= static_cast<uint32_t>(std::clamp(v, 0.0f, 255.0f)) << (k * 8);
                    }
                    if (g_glowDump)
                        std::printf("[tta:glow]     particle %x/%d: age %g size %g rgba %08x tint %04x at %g,%g,%g q %g\n", block, i,
                                    age, size, rgba, tint, sx, sy, sz, q);
                    // The quad: the anchor (c29.xy) at the particle, corners P + a (2i - anchor x) + b (2j - anchor y).
                    bozo::render::Vertex corner[4];
                    bool inside = true;
                    for (int j = 0; j < 2; ++j)
                        for (int i = 0; i < 2; ++i)
                        {
                            const float ka = 2.0f * static_cast<float>(i) - c(29, 0), kb = 2.0f * static_cast<float>(j) - c(29, 1);
                            bozo::render::Vertex &v = corner[j * 2 + i];
                            v.x = sx + ax * ka + bx * kb;
                            v.y = sy + ay * ka + by * kb;
                            v.z = sz;
                            v.u = u0 + du * static_cast<float>(i);
                            v.v = v0 + dv * static_cast<float>(j);
                            v.q = q;
                            v.rgba = rgba;
                            // Corners past the GS's coordinate range are skipped. The microcode CLIPs against c12 = (2048,
                            // 2048, .., 2000), but the console's GS dump has veils drawn with corners at +-2046, so the
                            // 2000 is not a cull on screen coordinates (TTA_GLOW_GUARD=<pixels> to try another).
                            static const float guard = env("TTA_GLOW_GUARD") ? static_cast<float>(std::atof(env("TTA_GLOW_GUARD"))) : 2048.0f;
                            inside = inside && std::fabs(v.x - 2048.0f) <= guard && std::fabs(v.y - 2048.0f) <= guard;
                        }
                    if (!inside)
                        continue;
                    triangles.insert(triangles.end(), {corner[0], corner[1], corner[2], corner[1], corner[3], corner[2]});
                    // The birth data tells a slot's new particle from the one that died in it: matched to it, the frames
                    // between the game's drew it on its way from the old one's place (issue #59).
                    uint64_t particle = (static_cast<uint64_t>(s) << 32) ^ (ringBlock << 4) ^ static_cast<uint64_t>(i);
                    const auto mix = [&](uint32_t word)
                    {
                        particle = (particle ^ word) * 0x9e3779b97f4a7c15ull;
                        particle ^= particle >> 29;
                    };
                    mix(read32(rdram, block + 0x4c + static_cast<uint32_t>(i) * 4u));
                    for (uint32_t o = 0; o < 32u; o += 4u)
                        mix(read32(rdram, p + o));
                    particle &= ~3ull;
                    ids.insert(ids.end(), {particle | 1u, particle | 2u});
                    ++g_glowParticles;
                }
            }
            if (triangles.empty())
                return;
            bozo::render::Material material;
            material.useQ = true;
            material.textured = texture != nullptr;
            if (texture)
                material.tex0 = texture->key;
            material.textureAlpha = ((tex0 >> 34) & 1u) != 0;
            material.textureFunction = static_cast<bozo::render::Material::TextureFunction>((tex0 >> 35) & 3u);
            material.gsBlend = true;
            material.blendA = static_cast<uint8_t>(alpha & 3u);
            material.blendB = static_cast<uint8_t>((alpha >> 2) & 3u);
            material.blendC = static_cast<uint8_t>((alpha >> 4) & 3u);
            material.blendD = static_cast<uint8_t>((alpha >> 6) & 3u);
            material.blendFix = static_cast<uint8_t>((alpha >> 32) & 0xffu);
            material.depthTest = ((test >> 17) & 3u) >= 2u;
            // The encounter palantir (issue #3): three camera-attached systems held ~21 units ahead in the screen's top
            // left, by their texture records. Their packets ask for Z GEQUAL, which the console's GS dumps show for every
            // glow, and natively trees and the party nearer than 21 units hide them; on the console the palantir stays
            // in front (the user). Where the console's draw differs was not found (docs, "Issue #3"), so these three
            // draw without the depth test. TTA_PALANTIR_DEPTH=1 keeps the packet's test.
            if (record)
                if (const uint64_t id = read64(rdram, record);
                    (id == 0x56ea8870full || id == 0xada699faull || id == 0x4602d5full))
                {
                    if (!env("TTA_PALANTIR_DEPTH"))
                        material.depthTest = false;
                    if (static const bool trace = env("TTA_PALANTIR_TRACE") != nullptr; trace)
                    {
                        double sum[4] = {};
                        for (const auto &v : triangles)
                            for (int k = 0; k < 4; ++k)
                                sum[k] += (v.rgba >> (k * 8)) & 0xffu;
                        const double n = static_cast<double>(triangles.size());
                        std::printf("[tta:palantir] frame %u S %x id %llx: %zu quads, rgba %.0f %.0f %.0f %.0f, strength %.3f (+a4 %g)",
                                    frame(rdram), s, static_cast<unsigned long long>(id), triangles.size() / 6, sum[0] / n, sum[1] / n,
                                    sum[2] / n, sum[3] / n, strength, readFloat(rdram, s + 0xa4));
                        for (size_t t = 0; t + 5 < triangles.size(); t += 6)
                            std::printf(" | uv %.4f,%.4f y %.1f-%.1f", triangles[t].u, triangles[t].v, triangles[t].y, triangles[t + 2].y);
                        std::printf("\n");
                    }
                }
            material.depthWrite = (((g_glowZbuf ? g_glowZbuf : read64(rdram, ds + 0x120)) >> 32) & 1u) == 0;
            if (test & 1u)
            {
                material.alphaTest = true;
                material.alphaFunc = static_cast<bozo::render::Material::AlphaFunc>((test >> 1) & 7u);
                material.alphaRef = static_cast<uint8_t>((test >> 4) & 0xffu);
            }
            static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            // A glow with no depth test (Z ALWAYS) rendered after the HUD: the battles' opening transitions (the Eye of
            // Sauron, the swirl), which cover the HUD on the console (issue #14; tta_2d.cpp, hudIntoFrame). The menus'
            // glows, rendered between their EA Apt layers, are depth-tested and leave the HUD the overlay.
            // A depth-tested glow attached to an object (S+0x84 bit 2: the object matrix at S+0x94) after the overlay's
            // draws is one EA Apt's menus place on their layers: the Evil Mode map's chapter lights
            // (isfx.UI_liteBigBlue / Red, TEST 0x5000a), which the map covered natively (issue #17). It joins the
            // overlay in its place, over the map and under what Apt draws after it. Free glows after the overlay (the
            // menus' veils, bit 2 clear) stay in the 3D frame, under the panels. TTA_HUD_OVER_ATTACHED_GLOWS=1 for the
            // old way.
            static const bool attachedUnder = env("TTA_HUD_OVER_ATTACHED_GLOWS") != nullptr;
            const bool alwaysZ = ((test >> 17) & 3u) == 1u;
            if (g_overlayHeld && !alwaysZ && !attachedUnder && (read32(rdram, s + 0x84) & 4u) != 0)
            {
                glowIntoOverlay(material, triangles.data(), static_cast<uint32_t>(triangles.size()), texture);
                ++g_glowsDrawn;
                return;
            }
            if (g_overlayHeld && alwaysZ)
                hudIntoFrame();
            queueDraw(material, identity, triangles.data(), static_cast<uint32_t>(triangles.size()),
                                                    texture);
            // Frames between the game's: each particle's two triangles tracked (drawTracked moves their corners).
            if (ids.size() * 3 == triangles.size())
                drawQueue().lastEntry().ids = ids;
            if (reporting(rdram))
            {
                double rgb[4] = {};
                for (const auto &v : triangles)
                    for (int c = 0; c < 4; ++c)
                        rgb[c] += (v.rgba >> (c * 8)) & 0xffu;
                const double k = triangles.empty() ? 1.0 : static_cast<double>(triangles.size());
                std::printf("[tta:report] glow system %x record %x texture %d ALPHA %llx TEST %llx FBMSK %08x, %zu triangles, "
                            "mean rgba %.0f %.0f %.0f %.0f\n",
                            s, record, texture ? 1 : 0, static_cast<unsigned long long>(alpha), static_cast<unsigned long long>(test),
                            read32(rdram, ds + 0x154), triangles.size() / 3, rgb[0] / k, rgb[1] / k, rgb[2] / k, rgb[3] / k);
            }
            ++g_glowsDrawn;
            if (g_glowDump && texture)
            {
                uint64_t sum = 0;
                uint32_t top = 0;
                for (const uint32_t texel : texture->rgba)
                {
                    sum += texel >> 24;
                    top = std::max(top, texel >> 24);
                }
                std::printf("[tta:glow]   texture %llx %ux%u (TEX0 %llx): alpha mean %.1f max %u, first texel %08x\n",
                            static_cast<unsigned long long>(texture->key), texture->width, texture->height,
                            static_cast<unsigned long long>(tex0), texture->rgba.empty() ? 0.0 : double(sum) / texture->rgba.size(),
                            top, texture->rgba.empty() ? 0u : texture->rgba[texture->rgba.size() / 2]);
            }
            if (g_glowDump)
                std::printf("[tta:glow]   drawn: %zu particles, texture %s, ALPHA %llx TEST %llx ZBUF %llx, focal %g aspect %g\n",
                            triangles.size() / 6, texture ? "found" : "missing", static_cast<unsigned long long>(alpha),
                            static_cast<unsigned long long>(test), static_cast<unsigned long long>(read64(rdram, ds + 0x120)), focal,
                            aspect);
            if (g_glowDump)
            {
                // Coverage on screen (the frame at 1792, kScreenTop): each triangle clipped to it, in screens.
                double area = 0.0;
                for (size_t t = 0; t + 2 < triangles.size(); t += 3)
                {
                    std::vector<std::pair<float, float>> poly = {{triangles[t].x, triangles[t].y},
                                                                 {triangles[t + 1].x, triangles[t + 1].y},
                                                                 {triangles[t + 2].x, triangles[t + 2].y}};
                    const float lims[4] = {1792.0f, 2304.0f, kScreenTop, kScreenBottom};
                    for (int e = 0; e < 4 && !poly.empty(); ++e)
                    {
                        const int k = e / 2;
                        const float lim = lims[e], keep = (e % 2) ? -1.0f : 1.0f;
                        std::vector<std::pair<float, float>> out;
                        for (size_t i = 0; i < poly.size(); ++i)
                        {
                            const auto p = poly[(i + poly.size() - 1) % poly.size()], q = poly[i];
                            const float pv = k ? p.second : p.first, qv = k ? q.second : q.first;
                            const bool pin = (pv - lim) * keep >= 0.0f, qin = (qv - lim) * keep >= 0.0f;
                            const auto cut = [&]
                            {
                                const float u = (lim - pv) / (qv - pv);
                                return std::make_pair(p.first + u * (q.first - p.first), p.second + u * (q.second - p.second));
                            };
                            if (qin)
                            {
                                if (!pin)
                                    out.push_back(cut());
                                out.push_back(q);
                            }
                            else if (pin)
                                out.push_back(cut());
                        }
                        poly = out;
                    }
                    double a = 0.0;
                    for (size_t i = 0; i < poly.size(); ++i)
                    {
                        const auto p = poly[(i + poly.size() - 1) % poly.size()], q = poly[i];
                        a += static_cast<double>(p.first) * q.second - static_cast<double>(q.first) * p.second;
                    }
                    area += std::fabs(a) / 2.0;
                }
                std::printf("[tta:glow]   coverage %.2f screens\n", area / (512.0 * kScreenHeight));
            }
        }

        void glowRender(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            const uint32_t s = read32(rdram, ctx->r[4].uw[0] + 4);
            const char *dump = env("TTA_GLOW_DUMP");
            // TTA_GLOW_DUMP=<game frame>[+<count>]: that frame, or count frames from it.
            if (dump)
            {
                const uint32_t from = static_cast<uint32_t>(std::atoi(dump));
                const char *plus = std::strchr(dump, '+');
                const uint32_t count = plus ? static_cast<uint32_t>(std::atoi(plus + 1)) : 1u;
                g_glowDump = frame(rdram) >= from && frame(rdram) < from + count;
            }
            else
                g_glowDump = false;
            if (static uint32_t scanned = 0; (g_glowDump || (env("TTA_GLOW_SCAN") && frame(rdram) % 60u == 0u)) && scanned != frame(rdram))
            {
                // Every glow system in RAM (S+0xa0 0xb0, +0xa4 1.0, +0xc8 a texture record with a mist id), as the console's
                // save state is scanned (docs: the forest's haze). TTA_GLOW_SCAN=1: the count every 60 game frames.
                scanned = frame(rdram);
                uint32_t systems = 0;
                for (uint32_t s2 = 0x100000; s2 + 0x240 < 0x2000000; s2 += 4)
                {
                    if (read32(rdram, s2 + 0xa0) != 0xb0u || read32(rdram, s2 + 0xa4) != 0x3f800000u)
                        continue;
                    const uint32_t rec = read32(rdram, s2 + 0xc8);
                    if (rec < 0x100000u || rec >= 0x2000000u)
                        continue;
                    const uint64_t id = read64(rdram, rec);
                    if (id != 0xabb46ddbull && id != 0x1c33bb7793ull)
                        continue;
                    ++systems;
                    if (g_glowDump)
                        std::printf("[tta:glowscan] S %x +88 %g +8c %x +134 %x\n", s2, readFloat(rdram, s2 + 0x88), read32(rdram, s2 + 0x8c),
                                read32(rdram, s2 + 0x134));
                }
                std::printf("[tta:glowscan] frame %u: %u glow systems in RAM\n", frame(rdram), systems);
            }
            if (g_glowDump)
            {
                static int n = 0;
                g_glowIndex = n++;
                g_glowTag = 0;
                std::printf("[tta:glow] #%d instance %x S %x: +88 %g +8c %x +a0 %x +a4 %g +c8 %x +134 %x +138 %x\n", g_glowIndex,
                            ctx->r[4].uw[0], s, readFloat(rdram, s + 0x88), read32(rdram, s + 0x8c), read32(rdram, s + 0xa0),
                            readFloat(rdram, s + 0xa4), read32(rdram, s + 0xc8), read32(rdram, s + 0x134), read32(rdram, s + 0x138));
                const uint32_t packet = read32(rdram, s + 0x138);
                std::printf("[tta:glow]   +84 %x +94 %x; packet", read32(rdram, s + 0x84), read32(rdram, s + 0x94));
                for (uint32_t q = 0; packet && q < 12u; ++q)
                    std::printf(" | %g %g %g %g", readFloat(rdram, packet + q * 16u), readFloat(rdram, packet + q * 16u + 4u),
                                readFloat(rdram, packet + q * 16u + 8u), readFloat(rdram, packet + q * 16u + 12u));
                std::printf("%c", 10);
            }
            if (static const bool traceStrength = env("TTA_GLOW_STRENGTH") != nullptr; traceStrength)
            {
                const uint32_t mesh = read32(rdram, s + 0x134), owner = read32(rdram, s + 0x8c), rec = read32(rdram, s + 0xc8);
                if (mesh && owner)
                    std::printf("[tta:glowstrength] frame %u S %x id %llx owner %x: +a4 %g, at %g between %g and %g\n", frame(rdram), s,
                                static_cast<unsigned long long>(rec ? read64(rdram, rec) : 0), owner, readFloat(rdram, s + 0xa4),
                                readFloat(rdram, owner + 0xa8), readFloat(rdram, mesh + 0xe0), readFloat(rdram, mesh + 0xe4));
            }
            g_glowBlocks.clear();
            g_glowZbuf = 0;
            g_glowHasAlpha = g_glowHasTest = g_glowHasTex0 = false;
            g_inGlow = true;
            orig::glows_render(rdram, ctx, rt);
            g_inGlow = false;
            if (!env("TTA_NO_GLOWS"))
                drawGlow(rdram, s);
            g_glowDump = false;
            if (traceLevel() >= 1)
            {
                static uint32_t second = 0;
                if (frame(rdram) / 60 != second)
                {
                    std::printf("[tta:glow] frame %u: %u glows drawn, %u particles in the last second (%u renders, %u without blocks, "
                                "%u off-frame)\n", frame(rdram), g_glowsDrawn, g_glowParticles, g_glowCalls, g_glowNoBlocks,
                                g_glowOtherFbp);
                    second = frame(rdram) / 60;
                    g_glowsDrawn = g_glowParticles = g_glowCalls = g_glowNoBlocks = g_glowOtherFbp = 0;
                }
            }
            ctx->pc = ra;
        }

        // TTA_CHAIN_AUDIT: the effect component (ears_rt_sfx) whose render is running, so the chain's producers can be
        // told apart by component: the type descriptors at 0x3782c0.. (name, 0.05, .., the render at +0x38).
        uint32_t g_sfxRender = 0;

        template <uint32_t Address, void (*Original)(uint8_t *, R5900Context *, Runtime *)>
        void sfxRender(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0], outer = g_sfxRender;
            g_sfxRender = Address;
            Original(rdram, ctx, rt);
            g_sfxRender = outer;
            ctx->pc = ra;
        }

        void dmaTag(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            // TTA_CHAIN_AUDIT=1: every 600 game frames, who appended to the frame's chain (by return address) and how
            // much: the producers a native draw hook may still be missing.
            static const bool audit = env("TTA_CHAIN_AUDIT") != nullptr;
            if (audit)
            {
                static std::map<uint64_t, std::pair<uint32_t, uint32_t>> calls;
                static uint32_t last = 0;
                auto &c = calls[(static_cast<uint64_t>(g_sfxRender) << 32) | ra];
                // TTA_CHAIN_DUMP=<ra hex>: that caller's first three blocks, qword by qword.
                static const uint32_t dumpRa = env("TTA_CHAIN_DUMP") ? std::strtoul(env("TTA_CHAIN_DUMP"), nullptr, 16) : 0;
                if (ra == dumpRa && c.first < 3)
                {
                    const uint32_t at = ctx->r[4].uw[0];
                    const uint32_t ds = read32(rdram, addr::draw_state);
                    std::printf("[tta:chaindump] frame %u ra %x block %u: %u qwords at %x; FRAME %llx ALPHA %llx TEST %llx TEX0 %llx\n",
                                frame(rdram), ra, c.first, ctx->r[5].uw[0], at,
                                (unsigned long long)read64(rdram, ds + 0x150), (unsigned long long)read64(rdram, ds + 0x100),
                                (unsigned long long)read64(rdram, ds + 0x140), (unsigned long long)read64(rdram, ds + 0x1a0));
                    for (uint32_t q = 0; q < ctx->r[5].uw[0] && q < 48; ++q)
                        std::printf("[tta:chaindump]   %08x %08x %08x %08x\n", read32(rdram, at + q * 16), read32(rdram, at + q * 16 + 4),
                                    read32(rdram, at + q * 16 + 8), read32(rdram, at + q * 16 + 12));
                }
                ++c.first;
                c.second += ctx->r[5].uw[0];
                if (frame(rdram) / 600 != last)
                {
                    last = frame(rdram) / 600;
                    for (const auto &[at, n] : calls)
                        std::printf("[tta:chain] frame %u: component %x ra %x x%u, %u qwords\n", frame(rdram),
                                    static_cast<uint32_t>(at >> 32), static_cast<uint32_t>(at), n.first, n.second);
                    std::fflush(stdout);
                    calls.clear();
                }
            }
            if (g_inGlow)
            {
                const uint32_t address = ctx->r[4].uw[0], qwords = ctx->r[5].uw[0];
                if (qwords == 48 && read32(rdram, address) == 0x6e018000u)
                    g_glowBlocks.push_back(address);
                else if (qwords < 64)
                    for (uint32_t q = 0; q < qwords; ++q)
                    {
                        const uint64_t reg = read64(rdram, address + q * 16u + 8u), value = read64(rdram, address + q * 16u);
                        if (reg == 0x4eu && !g_glowZbuf) // A+D ZBUF_1
                            g_glowZbuf = value;
                        else if (reg == 0x42u && !g_glowHasAlpha) // ALPHA_1
                            g_glowAlpha = value, g_glowHasAlpha = true;
                        else if (reg == 0x47u && !g_glowHasTest) // TEST_1
                            g_glowTest = value, g_glowHasTest = true;
                        else if (reg == 0x06u && !g_glowHasTex0) // TEX0_1
                            g_glowTex0 = value, g_glowHasTex0 = true;
                    }
                if (g_glowDump)
                {
                    std::printf("[tta:glow]   tag %x: %u qwords at %x (a2 %x)\n", ctx->r[7].uw[0], qwords, address, ctx->r[6].uw[0]);
                    char path[128];
                    std::snprintf(path, sizeof(path), "D:/TLOTR_TTA_Recomp/build/glow_%d_%d.bin", g_glowIndex, g_glowTag++);
                    if (qwords && qwords < 0x10000)
                        if (FILE *f = std::fopen(path, "wb"))
                        {
                            std::fwrite(rdram + (address & kMask), 16, qwords, f);
                            std::fclose(f);
                        }
                }
            }
            orig::chain_append(rdram, ctx, rt);
            ctx->pc = ra;
        }

        // ---- Mist banks: the type-19 module's animator 0x2236a0 (the forest's haze) ---------------------------------------
        // 0x2236a0(output buffer a0, object a1 (the geometry below), time a2, mask a3, interpolated ST t0, .., second layer t2, ..; f12 / f13 the
        // texture's scroll, f14 a scale), called by the driver 0x2246e8 per layer once it has set the layer's texture
        // (TEX0_1 at DS+0x1a0, uploaded by 0x219ca8). Geometry: +8 u8 ?, +9 u8 subdivisions n, +0xe u16 wave amplitude
        // (x 0.001), +0x14 u16 edge count, +0x18 the edges, +0x1c a record (+0x30 / +0x32: the world-mapped ST's offsets).
        // An edge is two 60-byte vertices {x y z, s t, R G B A bytes, dx dy dz, ds dt, dR dG dB dA}: n + 1 rows from the
        // vertex to vertex + d, each a pair of the strip, everything interpolated; y moves by amplitude x 0.001 x a sine
        // of the 32-entry quarter-wave table 0x403788 at ((x + y + z) x 16 + time) mod 124; ST scrolls by f12 / f13. The
        // mask pass (a3 != 0: flat colours, alpha 0x80) is not drawn. TTA_NO_MIST=1 turns the native mist off.
        float mistSine(const uint8_t *rdram, float x, float y, float z, uint32_t time)
        {
            const uint32_t at = (static_cast<uint32_t>(static_cast<int32_t>((x + y + z) * 16.0f)) + time) % 124u;
            uint32_t i = at;
            float sign = 1.0f;
            if (at < 62u)
                i = at < 31u ? at : 62u - at;
            else
            {
                sign = -1.0f;
                i = at - 62u;
                if (at >= 93u)
                    i = 124u - at;
            }
            return sign * readFloat(rdram, addr::water_sine + i * 4u);
        }

        // The animator's own output (a VIF stream for the mist's VU1 program: per edge a GIF tag, the strip's positions as
        // V4-32, its ST as V2-16, its colours as V4-8, then MSCNT) holds the colours the console draws: the native
        // re-derivation below gives the positions and texture coordinates; the colours come from the stream (one V4-8
        // word per vertex, in the same order), its second layer's alpha 0 included.
        struct MistStreamVertex
        {
            float x, y, z;
            uint32_t rgba;
            float u = 0.0f, v = 0.0f; // V2-16 signed, / 4096 (ITOF12)
            uint32_t strip = 0;       // the UNPACK block (one GIF strip) it came in
            bool st = false;          // u, v read from the stream
        };

        std::vector<uint32_t> mistPacketColours(const uint8_t *rdram, uint32_t begin, uint32_t end,
                                                std::vector<MistStreamVertex> *vertices = nullptr)
        {
            std::vector<uint32_t> colours;
            std::vector<MistStreamVertex> positions;
            if (end <= begin || end - begin > 0x100000u)
                return colours;
            uint32_t at = begin, strips = 0;
            while (at + 4 <= end)
            {
                const uint32_t code = read32(rdram, at);
                at += 4;
                const uint32_t cmd = (code >> 24) & 0x7fu, num = (code >> 16) & 0xffu;
                if (cmd == 0x20) // STMASK
                    at += 4;
                else if (cmd == 0x30 || cmd == 0x31) // STROW / STCOL
                    at += 16;
                else if (cmd == 0x50 || cmd == 0x51) // DIRECT / DIRECTHL
                    at += (code & 0xffffu) * 16u;
                else if ((cmd & 0x60u) == 0x60u) // UNPACK
                {
                    const uint32_t vn = (cmd >> 2) & 3u, vl = cmd & 3u, count = num ? num : 256u;
                    const uint32_t bytes = ((count * (vn + 1u) * (32u >> vl) / 8u) + 3u) & ~3u;
                    if (vn == 3 && vl == 2) // V4-8: the colours
                        for (uint32_t i = 0; i < count; ++i)
                        {
                            colours.push_back(read32(rdram, at + i * 4u));
                            if (vertices && colours.size() <= positions.size())
                            {
                                MistStreamVertex v = positions[colours.size() - 1];
                                v.rgba = colours.back();
                                vertices->push_back(v);
                            }
                        }
                    else if (vn == 3 && vl == 0 && count > 1) // V4-32: the positions (one-word GIF tags aside)
                    {
                        ++strips;
                        for (uint32_t i = 0; i < count; ++i)
                        {
                            MistStreamVertex p{readFloat(rdram, at + i * 16u), readFloat(rdram, at + i * 16u + 4u),
                                               readFloat(rdram, at + i * 16u + 8u), 0u};
                            p.strip = strips;
                            positions.push_back(p);
                        }
                    }
                    else if (vn == 1 && vl == 1 && count <= positions.size()) // V2-16: the last strip's ST, signed / 4096
                        for (uint32_t i = 0; i < count; ++i)
                        {
                            MistStreamVertex &p = positions[positions.size() - count + i];
                            int16_t s, t;
                            std::memcpy(&s, rdram + ((at + i * 4u) & kMask), 2);
                            std::memcpy(&t, rdram + ((at + i * 4u + 2u) & kMask), 2);
                            p.u = static_cast<float>(s) / 4096.0f;
                            p.v = static_cast<float>(t) / 4096.0f;
                            p.st = true;
                        }
                    at += bytes;
                }
            }
            return colours;
        }

        void drawMist(const uint8_t *rdram, uint32_t geometry, uint32_t time, bool interpolatedSt, float scrollS, float scrollT,
                      float fade, const std::vector<MistStreamVertex> *stream = nullptr)
        {
            const uint32_t subdivisions = rdram[(geometry + 9) & kMask];
            const uint32_t edges = read32(rdram, geometry + 0x18), count = read16(rdram, geometry + 0x14);
            const uint32_t record = read32(rdram, geometry + 0x1c);
            const float amplitude = static_cast<float>(read16(rdram, geometry + 0xe)) * 0.001f;
            if (!subdivisions || !count || count > 4096 || !edges)
                return;
            const uint32_t ds = read32(rdram, addr::draw_state);
            const uint64_t tex0 = read64(rdram, ds + 0x1a0);
            const auto texture = effectTexture(rdram, record, tex0);
            // A layer textured with one of the screen filters' targets (TBP0 0x3800: the blurred copy of the frame) is a
            // sheen laid over a floor, Minas Tirith's throne room's (its type-19 bank, alpha 0x6c, colour 0x404040).
            // Natively it has no texture, and drawn untextured it covered the marble with flat grey (issue #45): such a
            // layer is left out until the target can be mapped onto it. TTA_MIST_TARGET_GREY=1 for the old way.
            if (!texture && isRenderTarget(static_cast<uint32_t>(tex0 & 0x3fffu)) && !env("TTA_MIST_TARGET_GREY"))
                return;
            const uint32_t rc = read32(rdram, read32(rdram, addr::render_context));
            float matrix[16];
            for (int i = 0; i < 16; ++i)
                matrix[i] = readFloat(rdram, rc + 0x2e0 + i * 4);
            const float step = 1.0f / static_cast<float>(subdivisions);
            const float offsetS = record ? static_cast<float>(static_cast<int16_t>(read16(rdram, record + 0x30))) : 0.0f;
            const float offsetT = record ? static_cast<float>(static_cast<int16_t>(read16(rdram, record + 0x32))) : 0.0f;
            std::vector<bozo::render::Vertex> strip, triangles;
            const bool gameColours = stream && !stream->empty() && !env("TTA_MIST_OWN_COLOURS");
            uint32_t matched = 0, total = 0;
            for (uint32_t e = 0; e < count; ++e)
            {
                const uint32_t edge = edges + e * 0x78u;
                strip.clear();
                // Rows run along the edge, A (+0) to B (+0x3c) in n steps; each row pairs the base point with the extruded one
                // (the vertex + its d), both lines interpolated A -> B (0x223ac0..0x223d28, 0x223f28).
                const auto f = [&](uint32_t side, uint32_t o) { return readFloat(rdram, edge + side * 0x3cu + o); };
                const auto byte = [&](uint32_t side, int c)
                { return static_cast<float>(rdram[(edge + side * 0x3cu + 0x14u + static_cast<uint32_t>(c)) & kMask]); };
                for (uint32_t row = 0; row <= subdivisions; ++row)
                {
                    const float t = static_cast<float>(row) * step;
                    for (uint32_t extruded = 0; extruded < 2; ++extruded)
                    {
                        const auto at = [&](uint32_t o, uint32_t d)
                        {
                            const float a = f(0, o) + (extruded ? f(0, d) : 0.0f), b = f(1, o) + (extruded ? f(1, d) : 0.0f);
                            return a + (b - a) * t;
                        };
                        const float x = at(0x00, 0x18), y = at(0x04, 0x1c), z = at(0x08, 0x20);
                        bozo::render::Vertex out;
                        out.x = x;
                        out.y = y + amplitude * mistSine(rdram, x, y, z, time);
                        out.z = z;
                        if (interpolatedSt)
                        {
                            out.u = at(0x0c, 0x24) + scrollS;
                            out.v = at(0x10, 0x28) + scrollT;
                        }
                        else
                        {
                            out.u = x * 0.1f - offsetS;
                            out.v = z * 0.1f - offsetT;
                        }
                        uint32_t rgba = 0;
                        for (int c = 0; c < 4; ++c)
                        {
                            const float a = byte(0, c) + (extruded ? f(0, 0x2cu + static_cast<uint32_t>(c) * 4u) : 0.0f);
                            const float b = byte(1, c) + (extruded ? f(1, 0x2cu + static_cast<uint32_t>(c) * 4u) : 0.0f);
                            float value = a + (b - a) * t;
                            if (c == 3)
                                value *= fade;
                            rgba |= static_cast<uint32_t>(std::clamp(value, 0.0f, 255.0f)) << (c * 8);
                        }
                        out.rgba = rgba;
                        if (gameColours)
                        {
                            // The stream's vertex at this place (the same rows, the same wave): its colour.
                            float best = 1.0f;
                            for (const MistStreamVertex &g : *stream)
                            {
                                const float dx = g.x - out.x, dy = g.y - out.y, dz = g.z - out.z, d = dx * dx + dy * dy + dz * dz;
                                if (d < best)
                                {
                                    best = d;
                                    out.rgba = g.rgba;
                                }
                            }
                            matched += best < 1.0f ? 1u : 0u;
                        }
                        ++total;
                        strip.push_back(out);
                    }
                }
                for (size_t i = 2; i < strip.size(); ++i)
                    triangles.insert(triangles.end(), {strip[i - 2], strip[i - 1], strip[i]});
            }
            // The game's own strips, when its stream is whole (every vertex with its ST and colour): the VU program draws
            // them as sent. Rebuilt from the edges, a lake's surface came out one column of strips per edge where the
            // stream has n (Eregion's lake by the gate: half the surface, the rest open onto the reflection, issue #8).
            // TTA_MIST_NATIVE=1 keeps the rebuild.
            static const bool nativeOnly = env("TTA_MIST_NATIVE") != nullptr;
            if (!nativeOnly && stream && !stream->empty() &&
                std::all_of(stream->begin(), stream->end(), [](const MistStreamVertex &v) { return v.st; }))
            {
                triangles.clear();
                const auto vertexOf = [&](const MistStreamVertex &g)
                {
                    bozo::render::Vertex out;
                    out.x = g.x;
                    out.y = g.y;
                    out.z = g.z;
                    out.u = g.u;
                    out.v = g.v;
                    const float alpha = std::clamp(static_cast<float>(g.rgba >> 24) * fade, 0.0f, 255.0f);
                    out.rgba = (g.rgba & 0xffffffu) | static_cast<uint32_t>(alpha) << 24;
                    return out;
                };
                for (size_t i = 2; i < stream->size(); ++i)
                    if ((*stream)[i].strip == (*stream)[i - 2].strip)
                        triangles.insert(triangles.end(), {vertexOf((*stream)[i - 2]), vertexOf((*stream)[i - 1]), vertexOf((*stream)[i])});
            }
            if (triangles.empty())
                return;
            bozo::render::Material material;
            material.depthTest = true;
            material.depthWrite = ((read64(rdram, ds + 0x120) >> 32) & 1u) == 0;
            material.blend = bozo::render::Material::Blend::Alpha;
            material.alphaTest = true;
            material.alphaFunc = bozo::render::Material::AlphaFunc::Greater;
            material.alphaRef = 0;
            material.textured = texture != nullptr;
            if (texture)
                material.tex0 = texture->key;
            if (env("TTA_MIST_NODEPTH"))
                material.depthTest = material.depthWrite = false;
            // TTA_MIST_TRACE=1: every 120 frames; =all: every frame.
            if (const char *mistTrace = env("TTA_MIST_TRACE"); mistTrace && (frame(rdram) % 120 == 0 || !std::strcmp(mistTrace, "all")))
            {
                uint32_t lo = 255, hi = 0;
                for (const auto &v : triangles)
                {
                    lo = std::min(lo, v.rgba >> 24);
                    hi = std::max(hi, v.rgba >> 24);
                }
                float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;
                for (const auto &v : triangles)
                {
                    const float w = matrix[3] * v.x + matrix[7] * v.y + matrix[11] * v.z + matrix[15];
                    if (w <= 0.0f)
                        continue;
                    const float sx = (matrix[0] * v.x + matrix[4] * v.y + matrix[8] * v.z + matrix[12]) / w;
                    const float sy = (matrix[1] * v.x + matrix[5] * v.y + matrix[9] * v.z + matrix[13]) / w;
                    x0 = std::min(x0, sx), x1 = std::max(x1, sx), y0 = std::min(y0, sy), y1 = std::max(y1, sy);
                }
                std::printf("[tta:mist] colours: %s, %u of %u vertices found in the stream (%zu)\n", gameColours ? "game" : "own",
                            matched, total, stream ? stream->size() : static_cast<size_t>(0));
                std::printf("[tta:mist] geometry %x record %x id %llx tex0 %llx alpha %llx screen (%.0f,%.0f)-(%.0f,%.0f) st %d\n",
                            geometry, record, record ? static_cast<unsigned long long>(read64(rdram, record)) : 0ull,
                            static_cast<unsigned long long>(tex0), static_cast<unsigned long long>(read64(rdram, ds + 0x100)), x0, y0,
                            x1, y1, interpolatedSt ? 1 : 0);
                std::printf("[tta:mist] frame %u: alpha %u..%u, first rgba %08x uv %g %g, texture %s %ux%u\n", frame(rdram), lo, hi,
                            triangles.empty() ? 0u : triangles[0].rgba, triangles.empty() ? 0.0f : triangles[0].u,
                            triangles.empty() ? 0.0f : triangles[0].v, texture ? "found" : "missing", texture ? texture->width : 0u,
                            texture ? texture->height : 0u);
                std::printf("[tta:mist]   TEST_1 %llx FRAME_1 %llx, texture key %llx by id %d, rgba",
                            static_cast<unsigned long long>(read64(rdram, ds + 0x140)), static_cast<unsigned long long>(read64(rdram, ds + 0x150)),
                            texture ? static_cast<unsigned long long>(texture->key) : 0ull, record && textureById(read64(rdram, record)) ? 1 : 0);
                for (const auto &v : triangles)
                    std::printf(" %08x", v.rgba);
                std::printf("\n");
                // The texture as an RGBA .pam in the scratch folder (once per key).
                static std::set<uint64_t> dumped;
                if (texture && !texture->rgba.empty() && dumped.insert(texture->key).second)
                {
                    char name[96];
                    std::snprintf(name, sizeof(name), "build/scratch/mist_%016llx.pam", static_cast<unsigned long long>(texture->key));
                    if (FILE *out = std::fopen(name, "wb"))
                    {
                        std::fprintf(out, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n", texture->width,
                                     texture->height);
                        std::fwrite(texture->rgba.data(), 4, texture->rgba.size(), out);
                        std::fclose(out);
                    }
                }
            }
            static uint32_t extentCalls = 0;
            if (static const bool extent = env("TTA_MIST_EXTENT") != nullptr; extent && extentCalls++ % 120 < 4)
            {
                // Debugging: the native sheet's bounds against the game's own stream's (positions as sent to VU1).
                float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f}, slo[3] = {1e30f, 1e30f, 1e30f},
                      shi[3] = {-1e30f, -1e30f, -1e30f};
                for (const auto &v : triangles)
                {
                    const float p[3] = {v.x, v.y, v.z};
                    for (int c = 0; c < 3; ++c)
                        lo[c] = std::fmin(lo[c], p[c]), hi[c] = std::fmax(hi[c], p[c]);
                }
                if (stream)
                    for (const auto &v : *stream)
                    {
                        const float p[3] = {v.x, v.y, v.z};
                        for (int c = 0; c < 3; ++c)
                            slo[c] = std::fmin(slo[c], p[c]), shi[c] = std::fmax(shi[c], p[c]);
                    }
                if (stream && extentCalls == 1)
                    for (size_t i = 0; i < stream->size(); ++i)
                        std::printf("[tta:miststream] %zu: %.2f %.2f %.2f rgba %08x\n", i, (*stream)[i].x, (*stream)[i].y, (*stream)[i].z,
                                    (*stream)[i].rgba);
                std::printf("[tta:mistextent] frame %u geometry %x: native %.1f..%.1f %.1f..%.1f %.1f..%.1f (%zu verts), stream %.1f..%.1f "
                            "%.1f..%.1f %.1f..%.1f (%zu)\n",
                            frame(rdram), geometry, lo[0], hi[0], lo[1], hi[1], lo[2], hi[2], triangles.size(), slo[0], shi[0], slo[1],
                            shi[1], slo[2], shi[2], stream ? stream->size() : static_cast<size_t>(0));
            }
            if (env("TTA_MIST_SHOW")) // debugging: the sheets in flat magenta over everything
            {
                material.textured = false;
                material.depthTest = false;
                for (auto &v : triangles)
                    v.rgba = 0x80ff00ffu;
            }
            const size_t beforeClip = triangles.size();
            clipToDepthRange(triangles, matrix);
            if (static const bool extent2 = env("TTA_MIST_EXTENT") != nullptr; extent2 && extentCalls % 120 < 4)
                std::printf("[tta:mistextent] geometry %x: %zu vertices before the depth clip, %zu after; material blend %d depth %d/%d textured %d\n",
                            geometry, beforeClip, triangles.size(), static_cast<int>(material.blend), material.depthTest ? 1 : 0,
                            material.depthWrite ? 1 : 0, material.textured ? 1 : 0);
            if (!triangles.empty())
            {
                drawQueue().setKey(instanceKey(rdram, (5ull << 40) | geometry)); // the bank's geometry (frames between)
                queueDraw(material, matrix, triangles.data(), static_cast<uint32_t>(triangles.size()),
                          material.textured ? texture : nullptr);
                drawQueue().setKey(0);
            }
            if (traceLevel() >= 2)
            {
                static uint32_t last = 0;
                if (frame(rdram) / 60 != last / 60)
                    std::printf("[tta:mist] frame %u: geometry %x, %u edges x %u rows, texture %s, %zu triangles\n", frame(rdram),
                                geometry, count, subdivisions + 1, texture ? "found" : "missing", triangles.size() / 3);
                last = frame(rdram);
            }
        }

        void mistAnimator(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            // a0 is the layer's output buffer; the mist's geometry is on the object (a1).
            const uint32_t geometry = ctx->r[5].uw[0], time = ctx->r[6].uw[0], mask = ctx->r[7].uw[0];
            const bool interpolatedSt = ctx->r[8].uw[0] != 0;
            const float scrollS = ctx->f[12], scrollT = ctx->f[13], scale = ctx->f[14];
            if (traceLevel() >= 2)
            {
                static int calls = 0;
                if (calls++ < 12)
                    std::printf("[tta:mist] animator frame %u: geometry %x object %x time %u mask %u st %d layer2 %u scroll %g %g scale %g"
                                " (n %u, %u edges)\n",
                                frame(rdram), geometry, ctx->r[5].uw[0], time, mask, interpolatedSt ? 1 : 0, ctx->r[10].uw[0], scrollS,
                                scrollT, scale, geometry ? rdram[(geometry + 9) & kMask] : 0u, geometry ? read16(rdram, geometry + 0x14) : 0u);
            }
            g_dumpFrame = frame(rdram);
            const uint32_t outBuffer = ctx->r[4].uw[0], layer2 = ctx->r[10].uw[0];
            orig::mist_animator(rdram, ctx, rt);
            if (!env("TTA_NO_MIST") && mask == 0 && geometry)
            {
                const uint32_t ds = read32(rdram, addr::draw_state), fbp = read32(rdram, ds + 0x150) & 0x1ffu;
                if (isFrameBuffer(fbp))
                {
                    std::vector<MistStreamVertex> stream;
                    mistPacketColours(rdram, outBuffer, ctx->r[2].uw[0], &stream);
                    drawMist(rdram, geometry, time, interpolatedSt, scrollS, scrollT, scale > 0.0f ? std::fmin(scale, 1.0f) : 1.0f,
                             &stream);
                }
            }
            if (env("TTA_MIST_PACKET") && frame(rdram) == static_cast<uint32_t>(std::atoi(env("TTA_MIST_PACKET"))))
            {
                std::printf("[tta:mistpkt] geometry %x layer2 %u mask %u buffer %x -> v0 %x:", geometry, layer2, mask, outBuffer, ctx->r[2].uw[0]);
                for (uint32_t i = 0; i < 0x180; i += 4)
                    std::printf("%s%08x", (i % 16) ? " " : "\n  ", read32(rdram, outBuffer + i));
                std::printf("\n");
            }
            ctx->pc = ra;
        }

        // 0x2255d0: the type-18 render (PRMODE 0x40 flat untextured, template 0x377a10) on a skinned node.
        void type18(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            if (env("TTA_TYPE18_DEBUG"))
            {
                static uint32_t n = 0;
                if (n++ < 40)
                {
                    const uint32_t ds = read32(rdram, addr::draw_state);
                    {
                        std::string type;
                        uint32_t index = 0, offset = 0, size = 0;
                        const uint32_t rec = read32(rdram, ctx->r[4].uw[0] - 0x28);
                        const bool ok = resourceAt(rec, type, index, offset, size);
                        const auto mesh = ok ? meshFor(rdram, type, index, size, rec, offset) : nullptr;
                        const auto it = mesh ? mesh->byOffset.find(offset) : decltype(mesh->byOffset)::const_iterator{};
                        const uint32_t g = read32(rdram, addr::skin_context);
                        std::printf("[tta:t18] node %s %u +%x mesh %d kind %d G %x fade %x bones %x W %x\n", type.c_str(), index, offset,
                                    mesh != nullptr, mesh && it != mesh->byOffset.end() ? it->second.kind : -1, g,
                                    read32(rdram, g + 0x2bc), read32(rdram, g + 0x290), read32(rdram, g + 0x294));
                    }
                    std::printf("[tta:t18] frame %u FRAME_1 %llx ZBUF_1 %llx SCISSOR %llx XYOFF %llx\n", frame(rdram),
                                static_cast<unsigned long long>(read64(rdram, ds + 0x150)),
                                static_cast<unsigned long long>(read64(rdram, ds + 0x120)),
                                static_cast<unsigned long long>(read64(rdram, ds + 0x110)),
                                static_cast<unsigned long long>(read64(rdram, ds + 0x100)));
                }
                g_flatDebug = true;
                drawSkin(rdram, ctx->r[4].uw[0] - 0x28);
                g_flatDebug = false;
            }
            if (env("TTA_SHADOW_ORDER"))
                std::printf("[tta:shadow] frame %u: type-18 pass after %u nodes drawn\n", frame(rdram), g_drawn);
            if (!env("TTA_NO_SHADOWS"))
            {
                g_shadowWorld.clear();
                g_shadowPass = true;
                drawSkin(rdram, ctx->r[4].uw[0] - 0x28);
                g_shadowPass = false;
                drawShadowVolume(rdram);
            }
            orig::type18_render(rdram, ctx, rt);
            ctx->pc = ra;
        }

        void skin(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            ++(g_inVisualEntity ? g_skinInside : g_skinOutside);
            if (traceLevel() >= 1 && frame(rdram) % 120 == 0 && (g_skinInside + g_skinOutside) % 50 == 1)
                std::printf("[tta:3d] skins drawn inside VisualEntity %u, outside %u\n", g_skinInside, g_skinOutside);
            const uint32_t ra = ctx->r[31].uw[0];
            const char *only = env("TTA_SKIN_ONLY");
            if (!env("TTA_NO_SKIN") && (!only || std::atoi(only) == g_lastSetter))
                drawSkin(rdram, ctx->r[4].uw[0] - 0x28);
            orig::skin_render(rdram, ctx, rt);
            ctx->pc = ra;
        }
    }

    namespace
    {
        void shadowLayer(uint8_t *rdram, R5900Context *ctx, Runtime *rt)
        {
            const uint32_t ra = ctx->r[31].uw[0];
            postProbe<addr::shadow_darken, orig::shadow_darken>(rdram, ctx, rt);
            ctx->pc = ra;
            if (!env("TTA_SHADOW_IMMEDIATE"))
                flushShadows(rdram);
        }
    }

    void flushDraws() { drawQueue().flush(); }

    void installThreeD(bozo::port::Registry &registry)
    {
        registry.registerFunction(addr::skin_render, skin);
        registry.registerFunction(addr::vu_block_upload, vuBlock);
        registry.registerFunction(addr::visual_entity_draw, visualEntity);
        registry.registerFunction(addr::skin_context_set, setSkinContext);
        registry.registerFunction(addr::skin_context_set_chr, setSkinContextChr);
        registry.registerFunction(addr::anim_update, animate);
        registry.registerFunction(addr::anim_sample, sample);
        registry.registerFunction(addr::skeleton_record, skeletonRecord);
        registry.registerFunction(addr::shader_cb_2204f0, staticRender<addr::shader_cb_2204f0, orig::shader_cb_2204f0>);
        registry.registerFunction(addr::shader_cb_21fd30, staticRender<addr::shader_cb_21fd30, orig::shader_cb_21fd30>);
        registry.registerFunction(addr::type4_setup, staticRender<addr::type4_setup, orig::type4_setup>);
        registry.registerFunction(addr::type5_setup, staticRender<addr::type5_setup, orig::type5_setup>);
        registry.registerFunction(addr::type5_render, staticRender<addr::type5_render, orig::type5_render>);
        registry.registerFunction(addr::glows_entry13, postProbe<addr::glows_entry13, orig::glows_entry13>);
        registry.registerFunction(addr::glows_entry14, staticRender<addr::glows_entry14, orig::glows_entry14>);
        registry.registerFunction(addr::glows_render, glowRender);
        registry.registerFunction(addr::chain_append, dmaTag);
        if (env("TTA_CHAIN_AUDIT"))
        {
            registry.registerFunction(addr::sfx_particles, sfxRender<addr::sfx_particles, orig::sfx_particles>);
            registry.registerFunction(addr::sfx_visual_object, sfxRender<addr::sfx_visual_object, orig::sfx_visual_object>);
            registry.registerFunction(addr::sfx_241290, sfxRender<addr::sfx_241290, orig::sfx_241290>);
            registry.registerFunction(addr::sfx_239918, sfxRender<addr::sfx_239918, orig::sfx_239918>);
            registry.registerFunction(addr::sfx_screen, sfxRender<addr::sfx_screen, orig::sfx_screen>);
            registry.registerFunction(addr::sfx_233a90, sfxRender<addr::sfx_233a90, orig::sfx_233a90>);
            registry.registerFunction(addr::sfx_flare, sfxRender<addr::sfx_flare, orig::sfx_flare>);
            registry.registerFunction(addr::sfx_light_beam, sfxRender<addr::sfx_light_beam, orig::sfx_light_beam>);
            registry.registerFunction(addr::sfx_245008, sfxRender<addr::sfx_245008, orig::sfx_245008>);
        }
        registry.registerFunction(addr::rings_draw, rings);
        registry.registerFunction(addr::glows_entry16, staticRender<addr::glows_entry16, orig::glows_entry16>);
        registry.registerFunction(addr::water_ripple_helper, postProbe<addr::water_ripple_helper, orig::water_ripple_helper>);
        registry.registerFunction(addr::water_ripple, postProbe<addr::water_ripple, orig::water_ripple>);
        registry.registerFunction(addr::type0_render, staticRender<addr::type0_render, orig::type0_render>);
        registry.registerFunction(addr::shader_cb_21ffe8, staticRender<addr::shader_cb_21ffe8, orig::shader_cb_21ffe8>);
        registry.registerFunction(addr::shader_cb_2205c0, staticRender<addr::shader_cb_2205c0, orig::shader_cb_2205c0>);
        registry.registerFunction(addr::shader_cb_21fe00, staticRender<addr::shader_cb_21fe00, orig::shader_cb_21fe00>);
        registry.registerFunction(addr::type4_render, staticRender<addr::type4_render, orig::type4_render>);
        registry.registerFunction(addr::shader_cb_21ea08, staticRender<addr::shader_cb_21ea08, orig::shader_cb_21ea08>);
        registry.registerFunction(addr::shader_cb_21ea10, staticRender<addr::shader_cb_21ea10, orig::shader_cb_21ea10>);
        registry.registerFunction(addr::glows_around_a, staticRender<addr::glows_around_a, orig::glows_around_a>);
        registry.registerFunction(addr::glows_around_b, staticRender<addr::glows_around_b, orig::glows_around_b>);
        registry.registerFunction(addr::type11_entry0, staticRender<addr::type11_entry0, orig::type11_entry0>);
        registry.registerFunction(addr::type11_entry1, staticRender<addr::type11_entry1, orig::type11_entry1>);
        registry.registerFunction(addr::water_module_init, staticRender<addr::water_module_init, orig::water_module_init>);
        registry.registerFunction(addr::water_cb_221a10, staticRender<addr::water_cb_221a10, orig::water_cb_221a10>);
        registry.registerFunction(addr::water_cb_221a18, staticRender<addr::water_cb_221a18, orig::water_cb_221a18>);
        registry.registerFunction(addr::type18_render, type18);
        registry.registerFunction(addr::shadow_invert_z, postProbe<addr::shadow_invert_z, orig::shadow_invert_z>);
        registry.registerFunction(addr::shadow_clear_count, postProbe<addr::shadow_clear_count, orig::shadow_clear_count>);
        registry.registerFunction(addr::shadow_darken, shadowLayer);
        registry.registerFunction(addr::shadow_restore_z, postProbe<addr::shadow_restore_z, orig::shadow_restore_z>);
        registry.registerFunction(addr::probe_211b10, postProbe<addr::probe_211b10, orig::probe_211b10>);
        registry.registerFunction(addr::render_target_select, staticRender<addr::render_target_select, orig::render_target_select>);
        registry.registerFunction(addr::skin_stream_build, staticRender<addr::skin_stream_build, orig::skin_stream_build>);
        registry.registerFunction(addr::llobj_render, render);
        registry.registerFunction(addr::type21_render, terrain);
        registry.registerFunction(addr::camera_setup, cameraSetup);
        registry.registerFunction(addr::water_render, water);
        registry.registerFunction(addr::mist_animator, mistAnimator);
    }

    void requestFrameReport() { g_reportAsked = true; }
    bool frameReportActive(const uint8_t *rdram) { return reporting(rdram); }
}
