// BF1 Pro Bot — 4-Layer Infantry Tiled Recast/Detour NavMesh Baker
// Architecture per spec:
//   Layer 1 (NavMesh_Walkable)    : Baked EXCLUDING Destructible (Terrain + StaticSolid only),
//                                   includes BOTH outdoor & indoor as one unbroken base walkable floor.
//   Layer 2 (NavMesh_Indoor)      : Overhead-roofed (1.8m..14.0m) subset of Layer 1.
//   Layer 3 (NavMesh_Destructible): Footprint of Layer 1 blocked/eroded when Destructible objects are present.
//   Layer 4 (NavMesh_Climb)       : Continuous climbable surface (0.55m..1.65m wall tops, trench rims, sandbags).
// Outputs:
//   - Unified Detour tiled .navmesh (areas: 1=Outdoor, 2=Indoor, 3=Destructible, 4=Climb)
//   - 4-group Blender visualization .obj where every layer is clean & independently toggleable!

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cstdint>
#include <vector>
#include <string>
#include <thread>
#include <atomic>
#include <algorithm>
#include <chrono>

#include "Recast.h"
#include "DetourNavMesh.h"
#include "DetourNavMeshBuilder.h"

enum Bf1NavArea : unsigned char {
    BF1_AREA_OUTDOOR      = 1,
    BF1_AREA_INDOOR       = 2,
    BF1_AREA_DESTRUCTIBLE = 3,
    BF1_AREA_CLIMB        = 4
};

enum Bf1NavFlag : unsigned short {
    BF1_FLAG_WALK         = 0x01,
    BF1_FLAG_INDOOR       = 0x02,
    BF1_FLAG_DESTRUCTIBLE = 0x04,
    BF1_FLAG_CLIMB        = 0x08
};

enum TriGroup : unsigned char {
    TRI_TERRAIN      = 0,
    TRI_STATIC       = 1,
    TRI_DESTRUCTIBLE = 2
};

struct NavMeshSetHeader {
    int magic;
    int version;
    int numTiles;
    dtNavMeshParams params;
};

struct NavMeshTileHeader {
    dtTileRef tileRef;
    int dataSize;
};

struct VisTri {
    float v[9];
};

struct TileResult {
    unsigned char *detour_data = nullptr;
    int            detour_size = 0;
    std::vector<VisTri> vis_walkable;     // Layer 1: full walkable (no destructible, incl. indoor)
    std::vector<VisTri> vis_indoor;       // Layer 2: indoor only
    std::vector<VisTri> vis_destructible; // Layer 3: destructible-occupied
    std::vector<VisTri> vis_climb;        // Layer 4: continuous climbable surface
};

static const int NAVMESHSET_MAGIC   = 'M' << 24 | 'S' << 16 | 'E' << 8 | 'T';
static const int NAVMESHSET_VERSION = 1;

static bool load_obj_layered(const char *path,
                             bool use_crop, const float crop_min[3], const float crop_max[3],
                             std::vector<float> &verts, std::vector<int> &tris,
                             std::vector<unsigned char> &tri_groups,
                             float bmin[3], float bmax[3],
                             long long &n_terr, long long &n_stat, long long &n_dest) {
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        fprintf(stderr, "[ERROR] Cannot open OBJ: %s\n", path);
        return false;
    }
    static char io_buf[1 << 20];
    setvbuf(fp, io_buf, _IOFBF, sizeof(io_buf));

    bmin[0] = bmin[1] = bmin[2] =  1e30f;
    bmax[0] = bmax[1] = bmax[2] = -1e30f;
    n_terr = n_stat = n_dest = 0;

    std::vector<int> remap;
    remap.reserve(8000000);
    remap.push_back(-1);

    verts.reserve(5000000 * 3);
    tris.reserve(10000000 * 3);
    tri_groups.reserve(10000000);

    unsigned char cur_group = TRI_STATIC;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        if (line[0] == 'g' && line[1] == ' ') {
            if (strstr(line, "Terrain")) cur_group = TRI_TERRAIN;
            else if (strstr(line, "Destructible")) cur_group = TRI_DESTRUCTIBLE;
            else cur_group = TRI_STATIC;
        } else if (line[0] == 'v' && line[1] == ' ') {
            char *p = line + 2;
            float x = strtof(p, &p);
            float y = strtof(p, &p);
            float z = strtof(p, &p);
            if (!use_crop || (x >= crop_min[0] && x <= crop_max[0] &&
                              y >= crop_min[1] && y <= crop_max[1] &&
                              z >= crop_min[2] && z <= crop_max[2])) {
                int nid = (int)(verts.size() / 3);
                verts.push_back(x);
                verts.push_back(y);
                verts.push_back(z);
                remap.push_back(nid);
                if (x < bmin[0]) bmin[0] = x;
                if (y < bmin[1]) bmin[1] = y;
                if (z < bmin[2]) bmin[2] = z;
                if (x > bmax[0]) bmax[0] = x;
                if (y > bmax[1]) bmax[1] = y;
                if (z > bmax[2]) bmax[2] = z;
            } else {
                remap.push_back(-1);
            }
        } else if (line[0] == 'f' && line[1] == ' ') {
            int idx[4];
            int n = 0;
            char *p = line + 2;
            while (*p && n < 4) {
                while (*p == ' ' || *p == '\t') ++p;
                if (*p == '\0' || *p == '\r' || *p == '\n') break;
                long v = strtol(p, &p, 10);
                while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') ++p;
                if (v > 0 && (size_t)v < remap.size()) idx[n++] = remap[(size_t)v];
                else idx[n++] = -1;
            }
            if (n >= 3 && idx[0] >= 0 && idx[1] >= 0 && idx[2] >= 0) {
                tris.push_back(idx[0]);
                tris.push_back(idx[1]);
                tris.push_back(idx[2]);
                tri_groups.push_back(cur_group);
                if (cur_group == TRI_TERRAIN) n_terr++;
                else if (cur_group == TRI_DESTRUCTIBLE) n_dest++;
                else n_stat++;
                if (n == 4 && idx[3] >= 0) {
                    tris.push_back(idx[0]);
                    tris.push_back(idx[2]);
                    tris.push_back(idx[3]);
                    tri_groups.push_back(cur_group);
                    if (cur_group == TRI_TERRAIN) n_terr++;
                    else if (cur_group == TRI_DESTRUCTIBLE) n_dest++;
                    else n_stat++;
                }
            }
        }
    }
    fclose(fp);
    return !verts.empty() && !tris.empty();
}

static int find_walkable_span(const rcCompactHeightfield &chf, int x, int z, float ref_y, float max_dy, float &out_y) {
    if (x < 0 || x >= chf.width || z < 0 || z >= chf.height) return -1;
    const rcCompactCell &c = chf.cells[x + z * chf.width];
    int best = -1;
    float best_d = max_dy;
    for (int i = (int)c.index, ni = (int)(c.index + c.count); i < ni; ++i) {
        if (chf.areas[i] == RC_NULL_AREA) continue;
        float sy = chf.bmin[1] + chf.spans[i].y * chf.ch;
        float dy = fabsf(sy - ref_y);
        if (dy < best_d) {
            best_d = dy;
            best = i;
            out_y = sy;
        }
    }
    return best;
}

static bool build_compact_hf(rcContext &ctx, const rcConfig &cfg,
                             const std::vector<float> &verts,
                             const std::vector<int> &local_tris,
                             rcHeightfield *&out_solid,
                             rcCompactHeightfield *&out_chf) {
    out_solid = rcAllocHeightfield();
    if (!out_solid || !rcCreateHeightfield(&ctx, *out_solid, cfg.width, cfg.height,
                                           cfg.bmin, cfg.bmax, cfg.cs, cfg.ch)) {
        rcFreeHeightField(out_solid);
        out_solid = nullptr;
        return false;
    }

    int nt = (int)(local_tris.size() / 3);
    if (nt > 0) {
        std::vector<unsigned char> tri_areas((size_t)nt, 0);
        rcMarkWalkableTriangles(&ctx, cfg.walkableSlopeAngle,
                                verts.data(), (int)(verts.size() / 3),
                                local_tris.data(), nt, tri_areas.data());
        if (!rcRasterizeTriangles(&ctx, verts.data(), (int)(verts.size() / 3),
                                  local_tris.data(), tri_areas.data(), nt,
                                  *out_solid, cfg.walkableClimb)) {
            rcFreeHeightField(out_solid);
            out_solid = nullptr;
            return false;
        }
    }

    rcFilterLowHangingWalkableObstacles(&ctx, cfg.walkableClimb, *out_solid);
    rcFilterLedgeSpans(&ctx, cfg.walkableHeight, cfg.walkableClimb, *out_solid);
    rcFilterWalkableLowHeightSpans(&ctx, cfg.walkableHeight, *out_solid);

    out_chf = rcAllocCompactHeightfield();
    if (!out_chf || !rcBuildCompactHeightfield(&ctx, cfg.walkableHeight, cfg.walkableClimb, *out_solid, *out_chf)) {
        rcFreeHeightField(out_solid);
        rcFreeCompactHeightfield(out_chf);
        out_solid = nullptr;
        out_chf = nullptr;
        return false;
    }

    if (!rcErodeWalkableArea(&ctx, cfg.walkableRadius, *out_chf)) {
        rcFreeHeightField(out_solid);
        rcFreeCompactHeightfield(out_chf);
        out_solid = nullptr;
        out_chf = nullptr;
        return false;
    }
    return true;
}

// Helper: extract detail triangles from a compact heightfield into out_tris (for clean independent layer vis)
static bool polygonize_chf_to_vis(rcContext &ctx, const rcConfig &cfg,
                                    rcCompactHeightfield &chf, float y_lift,
                                    std::vector<VisTri> &out_tris) {
    if (!rcBuildDistanceField(&ctx, chf) ||
        !rcBuildRegions(&ctx, chf, cfg.borderSize, cfg.minRegionArea, cfg.mergeRegionArea)) {
        return false;
    }
    rcContourSet *cset = rcAllocContourSet();
    if (!cset || !rcBuildContours(&ctx, chf, cfg.maxSimplificationError, cfg.maxEdgeLen, *cset)) {
        rcFreeContourSet(cset);
        return false;
    }
    rcPolyMesh *pmesh = rcAllocPolyMesh();
    if (!pmesh || !rcBuildPolyMesh(&ctx, *cset, cfg.maxVertsPerPoly, *pmesh)) {
        rcFreeContourSet(cset);
        rcFreePolyMesh(pmesh);
        return false;
    }
    rcPolyMeshDetail *dmesh = rcAllocPolyMeshDetail();
    if (!dmesh || !rcBuildPolyMeshDetail(&ctx, *pmesh, chf,
                                         cfg.detailSampleDist, cfg.detailSampleMaxError, *dmesh)) {
        rcFreeContourSet(cset);
        rcFreePolyMesh(pmesh);
        rcFreePolyMeshDetail(dmesh);
        return false;
    }
    rcFreeContourSet(cset);

    const float cs = pmesh->cs;
    const float ch = pmesh->ch;
    const float *orig = pmesh->bmin;

    // Export clean convex pmesh polygons (triangulated fan) instead of noisy detail-mesh slivers
    for (int p = 0; p < pmesh->npolys; ++p) {
        const unsigned short *poly = &pmesh->polys[p * 2 * pmesh->nvp];
        int nv = 0;
        for (int j = 0; j < pmesh->nvp; ++j) {
            if (poly[j] == RC_MESH_NULL_IDX) break;
            nv++;
        }
        if (nv < 3) continue;
        const unsigned short *p0 = &pmesh->verts[poly[0] * 3];
        for (int j = 1; j + 1 < nv; ++j) {
            const unsigned short *p1 = &pmesh->verts[poly[j] * 3];
            const unsigned short *p2 = &pmesh->verts[poly[j + 1] * 3];
            VisTri vt;
            vt.v[0] = orig[0] + p0[0] * cs; vt.v[1] = orig[1] + p0[1] * ch + y_lift; vt.v[2] = orig[2] + p0[2] * cs;
            vt.v[3] = orig[0] + p1[0] * cs; vt.v[4] = orig[1] + p1[1] * ch + y_lift; vt.v[5] = orig[2] + p1[2] * cs;
            vt.v[6] = orig[0] + p2[0] * cs; vt.v[7] = orig[1] + p2[1] * ch + y_lift; vt.v[8] = orig[2] + p2[2] * cs;
            out_tris.push_back(vt);
        }
    }

    rcFreePolyMesh(pmesh);
    rcFreePolyMeshDetail(dmesh);
    return true;
}

static void clone_chf_areas_filtered(const rcCompactHeightfield &src,
                                     rcCompactHeightfield &dst,
                                     unsigned char keep_area) {
    for (int i = 0; i < src.spanCount; ++i) {
        dst.areas[i] = (src.areas[i] == keep_area) ? keep_area : RC_NULL_AREA;
    }
}

static TileResult build_tile_4layers(int tx, int tz,
                                     const std::vector<float> &verts,
                                     const std::vector<int> &tris,
                                     const std::vector<unsigned char> &tri_groups,
                                     const std::vector<int> &tile_tris,
                                     const rcConfig &base_cfg,
                                     const float bmin[3], const float bmax[3]) {
    TileResult res;
    if (tile_tris.empty()) return res;

    rcConfig cfg = base_cfg;
    const float tcs = cfg.tileSize * cfg.cs;
    cfg.bmin[0] = bmin[0] + tx * tcs;
    cfg.bmin[1] = bmin[1];
    cfg.bmin[2] = bmin[2] + tz * tcs;
    cfg.bmax[0] = bmin[0] + (tx + 1) * tcs;
    cfg.bmax[1] = bmax[1];
    cfg.bmax[2] = bmin[2] + (tz + 1) * tcs;

    cfg.bmin[0] -= cfg.borderSize * cfg.cs;
    cfg.bmin[2] -= cfg.borderSize * cfg.cs;
    cfg.bmax[0] += cfg.borderSize * cfg.cs;
    cfg.bmax[2] += cfg.borderSize * cfg.cs;

    std::vector<int> nodest_tris; // Terrain + StaticSolid (NO Destructible)
    std::vector<int> all_tris;    // Terrain + StaticSolid + Destructible
    nodest_tris.reserve(tile_tris.size() * 3);
    all_tris.reserve(tile_tris.size() * 3);
    bool has_destructible = false;

    for (int ti : tile_tris) {
        int i0 = tris[(size_t)ti * 3 + 0];
        int i1 = tris[(size_t)ti * 3 + 1];
        int i2 = tris[(size_t)ti * 3 + 2];
        all_tris.push_back(i0);
        all_tris.push_back(i1);
        all_tris.push_back(i2);
        if (tri_groups[(size_t)ti] == TRI_DESTRUCTIBLE) {
            has_destructible = true;
        } else {
            nodest_tris.push_back(i0);
            nodest_tris.push_back(i1);
            nodest_tris.push_back(i2);
        }
    }

    rcContext ctx(false);

    // =========================================================================
    // LAYER 1: Walkable Floor (EXCLUDING Destructible — includes BOTH Outdoor + Indoor)
    // =========================================================================
    rcConfig cfg_walk = cfg;
    cfg_walk.walkableClimb = (int)floorf(0.55f / cfg.ch);

    rcHeightfield *solid_base = nullptr;
    rcCompactHeightfield *chf_base = nullptr;
    if (!build_compact_hf(ctx, cfg_walk, verts, nodest_tris, solid_base, chf_base)) {
        return res;
    }

    const int w = chf_base->width;
    const int h = chf_base->height;

    // Save clean copy of Layer 1 areas (all walkable = BF1_AREA_OUTDOOR) for Layer 1 vis
    std::vector<unsigned char> base_walk_areas(chf_base->areas, chf_base->areas + chf_base->spanCount);
    std::vector<unsigned char> indoor_areas((size_t)chf_base->spanCount, RC_NULL_AREA);
    std::vector<unsigned char> dest_areas((size_t)chf_base->spanCount, RC_NULL_AREA);

    // =========================================================================
    // LAYER 2: Indoor Detection (overhead static roof span 1.8m .. 14.0m)
    // =========================================================================
    bool any_indoor = false;
    for (int z = 0; z < h; ++z) {
        for (int x = 0; x < w; ++x) {
            const rcCompactCell &c = chf_base->cells[x + z * w];
            for (int i = (int)c.index, ni = (int)(c.index + c.count); i < ni; ++i) {
                if (base_walk_areas[(size_t)i] == RC_NULL_AREA) continue;
                float sy = chf_base->bmin[1] + chf_base->spans[i].y * chf_base->ch;
                for (const rcSpan *rs = solid_base->spans[x + z * w]; rs; rs = rs->next) {
                    float rmin = solid_base->bmin[1] + rs->smin * solid_base->ch;
                    float gap = rmin - sy;
                    if (gap >= 1.8f && gap <= 14.0f) {
                        indoor_areas[(size_t)i] = BF1_AREA_INDOOR;
                        any_indoor = true;
                        break;
                    }
                }
            }
        }
    }
    rcFreeHeightField(solid_base);
    solid_base = nullptr;

    // Polygonize Layer 1 (full unbroken walkable floor, including indoor)
    polygonize_chf_to_vis(ctx, cfg_walk, *chf_base, 0.12f, res.vis_walkable);

    // Polygonize Layer 2 (Indoor only, slightly lifted so it stacks cleanly in Blender)
    if (any_indoor) {
        memcpy(chf_base->areas, indoor_areas.data(), (size_t)chf_base->spanCount);
        polygonize_chf_to_vis(ctx, cfg_walk, *chf_base, 0.16f, res.vis_indoor);
    }

    // =========================================================================
    // LAYER 3: Destructible-Occupied Ground Footprint
    // Rasterize Destructible triangles into a raw solid heightfield and stamp every
    // Layer 1 ground span that has a Destructible obstacle standing on it ([by, by + 1.65m]),
    // keeping minRegionArea=1 so thin fences / walls / sandbags are never pruned!
    // =========================================================================
    bool any_dest = false;
    rcHeightfield *solid_dest = nullptr;
    if (has_destructible) {
        std::vector<int> dest_only_tris;
        dest_only_tris.reserve(tile_tris.size());
        for (int ti : tile_tris) {
            if (tri_groups[(size_t)ti] == TRI_DESTRUCTIBLE) {
                dest_only_tris.push_back(tris[(size_t)ti * 3 + 0]);
                dest_only_tris.push_back(tris[(size_t)ti * 3 + 1]);
                dest_only_tris.push_back(tris[(size_t)ti * 3 + 2]);
            }
        }
        if (!dest_only_tris.empty()) {
            solid_dest = rcAllocHeightfield();
            if (solid_dest && rcCreateHeightfield(&ctx, *solid_dest, cfg_walk.width, cfg_walk.height,
                                                  cfg_walk.bmin, cfg_walk.bmax, cfg_walk.cs, cfg_walk.ch)) {
                int ndt = (int)(dest_only_tris.size() / 3);
                std::vector<unsigned char> d_areas((size_t)ndt, RC_WALKABLE_AREA);
                rcRasterizeTriangles(&ctx, verts.data(), (int)(verts.size() / 3),
                                     dest_only_tris.data(), d_areas.data(), ndt,
                                     *solid_dest, cfg_walk.walkableClimb);

                // Mark Layer 1 ground spans directly occupied by (or 1-voxel adjacent to) a Destructible voxel at soldier height
                for (int z = 0; z < h; ++z) {
                    for (int x = 0; x < w; ++x) {
                        const rcCompactCell &cb = chf_base->cells[x + z * w];
                        for (int i = (int)cb.index, ni = (int)(cb.index + cb.count); i < ni; ++i) {
                            if (base_walk_areas[(size_t)i] == RC_NULL_AREA) continue;
                            float by = chf_base->bmin[1] + chf_base->spans[i].y * chf_base->ch;
                            float y_lo = by + 0.05f;
                            float y_hi = by + 1.65f;
                            bool hit = false;
                            for (int dz = -1; dz <= 1 && !hit; ++dz) {
                                int nz = z + dz;
                                if (nz < 0 || nz >= h) continue;
                                for (int dx = -1; dx <= 1 && !hit; ++dx) {
                                    int nx = x + dx;
                                    if (nx < 0 || nx >= w) continue;
                                    for (const rcSpan *ds = solid_dest->spans[nx + nz * w]; ds; ds = ds->next) {
                                        float smin = solid_dest->bmin[1] + ds->smin * solid_dest->ch;
                                        float smax = solid_dest->bmin[1] + ds->smax * solid_dest->ch;
                                        if (smax >= y_lo && smin <= y_hi) {
                                            hit = true;
                                            break;
                                        }
                                    }
                                }
                            }
                            if (hit) {
                                dest_areas[(size_t)i] = BF1_AREA_DESTRUCTIBLE;
                                any_dest = true;
                            }
                        }
                    }
                }
            }
            rcFreeHeightField(solid_dest);
            solid_dest = nullptr;
        }
        if (any_dest) {
            rcConfig cfg_dest = cfg_walk;
            cfg_dest.minRegionArea   = 1; // keep even thin fence/wall ground footprints
            cfg_dest.mergeRegionArea = 4;
            memcpy(chf_base->areas, dest_areas.data(), (size_t)chf_base->spanCount);
            polygonize_chf_to_vis(ctx, cfg_dest, *chf_base, 0.145f, res.vis_destructible);
        }
    }

    // Also build intact walkable compact heightfield for Layer 4 Climb reference
    rcHeightfield *solid_intact = nullptr;
    rcCompactHeightfield *chf_intact = nullptr;
    if (has_destructible && build_compact_hf(ctx, cfg_walk, verts, all_tris, solid_intact, chf_intact)) {
        rcFreeHeightField(solid_intact);
        solid_intact = nullptr;
    }

    // =========================================================================
    // LAYER 4: Widened Climbable Layer (walkableClimb = 2.25m, radius = 0.16m)
    //        + Auto-detected Off-Mesh Vault/Climb Links over high walls & indoor railings!
    // =========================================================================
    rcConfig cfg_climb = cfg;
    cfg_climb.walkableClimb      = (int)floorf(2.05f / cfg.ch);
    cfg_climb.walkableRadius     = std::max(1, (int)roundf(0.12f / cfg.cs)); // ~12cm: preserves thin railings & windowsills
    cfg_climb.walkableSlopeAngle = 60.0f;
    cfg_climb.minRegionArea      = std::max(4, (int)roundf(0.12f / (cfg.cs * cfg.cs))); // ~0.12 m^2
    cfg_climb.mergeRegionArea    = std::max(16, (int)roundf(0.50f / (cfg.cs * cfg.cs)));

    rcHeightfield *solid_climb = nullptr;
    rcCompactHeightfield *chf_climb = nullptr;
    const rcCompactHeightfield *ref_walk = chf_intact ? chf_intact : chf_base;

    if (build_compact_hf(ctx, cfg_climb, verts, all_tris, solid_climb, chf_climb)) {
        bool any_climb = false;
        std::vector<unsigned char> climb_only_areas((size_t)chf_climb->spanCount, RC_NULL_AREA);
        std::vector<unsigned char> unified_areas((size_t)chf_climb->spanCount, RC_NULL_AREA);

        // Restore chf_base areas to Outdoor/Indoor/Destructible for unified lookup
        for (int i = 0; i < chf_base->spanCount; ++i) {
            if (base_walk_areas[(size_t)i] == RC_NULL_AREA) {
                chf_base->areas[i] = RC_NULL_AREA;
            } else if (dest_areas[(size_t)i] == BF1_AREA_DESTRUCTIBLE) {
                chf_base->areas[i] = BF1_AREA_DESTRUCTIBLE;
            } else if (indoor_areas[(size_t)i] == BF1_AREA_INDOOR) {
                chf_base->areas[i] = BF1_AREA_INDOOR;
            } else {
                chf_base->areas[i] = BF1_AREA_OUTDOOR;
            }
        }

        for (int z = 0; z < h; ++z) {
            for (int x = 0; x < w; ++x) {
                const rcCompactCell &cc = chf_climb->cells[x + z * w];
                for (int i = (int)cc.index, ni = (int)(cc.index + cc.count); i < ni; ++i) {
                    if (chf_climb->areas[i] == RC_NULL_AREA) continue;
                    float cy = chf_climb->bmin[1] + chf_climb->spans[i].y * chf_climb->ch;

                    float match_y = 0.0f;
                    int ws = find_walkable_span(*ref_walk, x, z, cy, 0.35f, match_y);
                    bool is_climb = (ws < 0);
                    if (!is_climb) {
                        const rcCompactSpan &s = chf_climb->spans[i];
                        for (int dir = 0; dir < 4; ++dir) {
                            int con = rcGetCon(s, dir);
                            if (con == RC_NOT_CONNECTED) continue;
                            int nx = x + rcGetDirOffsetX(dir);
                            int nz = z + rcGetDirOffsetY(dir);
                            if (nx < 0 || nx >= w || nz < 0 || nz >= h) continue;
                            int nidx = (int)chf_climb->cells[nx + nz * w].index + con;
                            if (chf_climb->areas[nidx] == RC_NULL_AREA) continue;
                            float ny = chf_climb->bmin[1] + chf_climb->spans[nidx].y * chf_climb->ch;
                            float dy = fabsf(ny - cy);
                            if (dy > 0.55f && dy <= 2.05f) {
                                is_climb = true;
                                break;
                            }
                        }
                    }

                    if (is_climb) {
                        climb_only_areas[(size_t)i] = BF1_AREA_CLIMB;
                        unified_areas[(size_t)i]    = BF1_AREA_CLIMB;
                        any_climb = true;
                    } else {
                        int bs = find_walkable_span(*chf_base, x, z, cy, 0.40f, match_y);
                        unified_areas[(size_t)i] = (bs >= 0) ? chf_base->areas[bs] : BF1_AREA_OUTDOOR;
                    }
                }
            }
        }

        // Auto-generate Off-Mesh Vault/Climb Links across thin high walls (<=2.25m) & indoor railings!
        std::vector<float> om_verts;
        std::vector<float> om_rads;
        std::vector<unsigned char> om_dirs;
        std::vector<unsigned char> om_areas;
        std::vector<unsigned short> om_flags;
        std::vector<unsigned int> om_ids;

        const int bdr = cfg_climb.borderSize;
        const int max_links_per_tile = 160;
        const int vault_min_step = std::max(2, (int)ceilf(0.45f / cfg_climb.cs));
        const int vault_max_step = std::max(vault_min_step + 2, (int)ceilf(1.60f / cfg_climb.cs));
        const int vault_stride   = std::max(2, (int)roundf(0.32f / cfg_climb.cs));
        static const int kDirX[4] = { 1, -1, 0, 0 };
        static const int kDirZ[4] = { 0, 0, 1, -1 };

        auto check_column_obstacle = [&](int cx, int cz, float base_lo, float base_hi,
                                         float &out_top, bool &out_blocked_ceiling) -> bool {
            out_top = -1e9f;
            out_blocked_ceiling = false;
            bool found_obs = false;
            for (const rcSpan *rs = solid_climb->spans[cx + cz * w]; rs; rs = rs->next) {
                float smin = solid_climb->bmin[1] + rs->smin * solid_climb->ch;
                float smax = solid_climb->bmin[1] + rs->smax * solid_climb->ch;
                // Solid geometry rising above the floor into the vaultable band [base_lo+0.35 .. base_hi+2.28]
                if (smax > base_lo + 0.35f && smin < base_hi + 2.05f) {
                    if (smax > out_top) out_top = smax;
                    found_obs = true;
                }
            }
            if (!found_obs) return false;
            // Verify headroom >= 1.15m above obstacle top (reject full ceiling-height walls)
            for (const rcSpan *rs = solid_climb->spans[cx + cz * w]; rs; rs = rs->next) {
                float smin = solid_climb->bmin[1] + rs->smin * solid_climb->ch;
                float smax = solid_climb->bmin[1] + rs->smax * solid_climb->ch;
                if (smin > out_top + 0.05f && smin < out_top + 1.15f) {
                    out_blocked_ceiling = true;
                    break;
                }
                if (smax > out_top + 0.05f && smin <= out_top + 0.05f) {
                    // Single tall span extending way above 2.05m
                    if (smax > base_lo + 2.05f) {
                        out_blocked_ceiling = true;
                        break;
                    }
                }
            }
            return true;
        };

        for (int z = bdr + 1; z < h - bdr - 1 && (int)om_rads.size() < max_links_per_tile; z += vault_stride) {
            for (int x = bdr + 1; x < w - bdr - 1 && (int)om_rads.size() < max_links_per_tile; x += vault_stride) {
                const rcCompactCell &cb = chf_base->cells[x + z * w];
                for (int i = (int)cb.index, ni = (int)(cb.index + cb.count); i < ni; ++i) {
                    unsigned char a1 = chf_base->areas[i];
                    if (a1 == RC_NULL_AREA || a1 == BF1_AREA_DESTRUCTIBLE) continue;
                    float y1 = chf_base->bmin[1] + chf_base->spans[i].y * chf_base->ch;
                    float wx1 = chf_base->bmin[0] + (x + 0.5f) * chf_base->cs;
                    float wz1 = chf_base->bmin[2] + (z + 0.5f) * chf_base->cs;

                    for (int d = 0; d < 4; ++d) {
                        // Only probe across directions that are NOT directly walkable on step 1
                        int nx1 = x + kDirX[d], nz1 = z + kDirZ[d];
                        float dummy_y = 0.0f;
                        if (find_walkable_span(*chf_base, nx1, nz1, y1, 0.55f, dummy_y) >= 0) continue;

                        // Probe across obstacle thickness 0.45m .. 1.60m
                        float max_obs_top = -1e9f;
                        bool any_obs = false;
                        bool ceiling_hit = false;

                        for (int step = 1; step <= vault_max_step; ++step) {
                            int px = x + kDirX[d] * step;
                            int pz = z + kDirZ[d] * step;
                            if (px < bdr || px >= w - bdr || pz < bdr || pz >= h - bdr) break;

                            if (step >= vault_min_step && any_obs && !ceiling_hit) {
                                // Look for a valid landing walkable span on the far side
                                const rcCompactCell &cl = chf_base->cells[px + pz * w];
                                int best_land = -1;
                                float best_y2 = 0.0f;
                                float best_score = 1e9f;
                                for (int j = (int)cl.index, nj = (int)(cl.index + cl.count); j < nj; ++j) {
                                    unsigned char a2 = chf_base->areas[j];
                                    if (a2 == RC_NULL_AREA || a2 == BF1_AREA_DESTRUCTIBLE) continue;
                                    float y2 = chf_base->bmin[1] + chf_base->spans[j].y * chf_base->ch;
                                    float rise_from_1 = max_obs_top - y1;
                                    float rise_from_2 = max_obs_top - y2;
                                    bool bidir = (rise_from_1 >= 0.42f && rise_from_1 <= 2.05f &&
                                                  rise_from_2 >= 0.20f && rise_from_2 <= 2.05f &&
                                                  fabsf(y2 - y1) <= 2.05f);
                                    bool oneway_drop = (rise_from_1 >= 0.42f && rise_from_1 <= 2.05f &&
                                                        (y1 - y2) > 0.50f && (y1 - y2) <= 4.20f);
                                    if (bidir || oneway_drop) {
                                        float sc = fabsf(y2 - y1);
                                        if (sc < best_score) {
                                            best_score = sc;
                                            best_land = j;
                                            best_y2 = y2;
                                        }
                                    }
                                }
                                if (best_land >= 0) {
                                    float wx2 = chf_base->bmin[0] + (px + 0.5f) * chf_base->cs;
                                    float wz2 = chf_base->bmin[2] + (pz + 0.5f) * chf_base->cs;

                                    // Spatial deduplication (>= 1.25m from existing links in this tile)
                                    bool too_close = false;
                                    float mx = 0.5f * (wx1 + wx2);
                                    float my = 0.5f * (y1 + best_y2);
                                    float mz = 0.5f * (wz1 + wz2);
                                    for (size_t k = 0; k < om_rads.size(); ++k) {
                                        float emx = 0.5f * (om_verts[k * 6 + 0] + om_verts[k * 6 + 3]);
                                        float emy = 0.5f * (om_verts[k * 6 + 1] + om_verts[k * 6 + 4]);
                                        float emz = 0.5f * (om_verts[k * 6 + 2] + om_verts[k * 6 + 5]);
                                        float ddx = mx - emx, ddy = my - emy, ddz = mz - emz;
                                        if (ddx * ddx + ddz * ddz < 1.25f * 1.25f && fabsf(ddy) < 1.2f) {
                                            too_close = true;
                                            break;
                                        }
                                    }
                                    if (!too_close) {
                                        bool bidir = ((max_obs_top - best_y2) <= 2.05f && fabsf(best_y2 - y1) <= 2.05f);
                                        om_verts.push_back(wx1); om_verts.push_back(y1);      om_verts.push_back(wz1);
                                        om_verts.push_back(wx2); om_verts.push_back(best_y2); om_verts.push_back(wz2);
                                        om_rads.push_back(0.45f);
                                        om_dirs.push_back(bidir ? DT_OFFMESH_CON_BIDIR : 0);
                                        om_areas.push_back(BF1_AREA_CLIMB);
                                        om_flags.push_back(BF1_FLAG_CLIMB);
                                        om_ids.push_back((unsigned int)(10000 + om_rads.size()));

                                        // Add a crisp 0.24m-wide visual vault bridge ribbon to vis_climb
                                        float vx = wx2 - wx1, vz = wz2 - wz1;
                                        float vlen = sqrtf(vx * vx + vz * vz);
                                        if (vlen > 0.05f) {
                                            float sx = (-vz / vlen) * 0.12f;
                                            float sz = ( vx / vlen) * 0.12f;
                                            float top_y = max_obs_top + 0.18f;
                                            VisTri t1, t2;
                                            t1.v[0] = wx1 - sx; t1.v[1] = y1 + 0.25f;      t1.v[2] = wz1 - sz;
                                            t1.v[3] = wx1 + sx; t1.v[4] = y1 + 0.25f;      t1.v[5] = wz1 + sz;
                                            t1.v[6] = mx  + sx; t1.v[7] = top_y;           t1.v[8] = mz  + sz;
                                            t2.v[0] = mx  - sx; t2.v[1] = top_y;           t2.v[2] = mz  - sz;
                                            t2.v[3] = mx  + sx; t2.v[4] = top_y;           t2.v[5] = mz  + sz;
                                            t2.v[6] = wx2 + sx; t2.v[7] = best_y2 + 0.25f; t2.v[8] = wz2 + sz;
                                            res.vis_climb.push_back(t1);
                                            res.vis_climb.push_back(t2);
                                        }
                                    }
                                    break;
                                }
                            }

                            // Accumulate obstacle column height
                            float col_top = -1e9f;
                            bool col_ceil = false;
                            if (check_column_obstacle(px, pz, y1, y1, col_top, col_ceil)) {
                                if (col_ceil || (col_top - y1) > 2.05f) {
                                    ceiling_hit = true;
                                    break;
                                }
                                if (col_top > max_obs_top) max_obs_top = col_top;
                                any_obs = true;
                            }
                        }
                    }
                }
            }
        }

        rcFreeHeightField(solid_climb);
        solid_climb = nullptr;

        // Polygonize Layer 4 (Climb only, clean independent Blender mesh)
        if (any_climb) {
            memcpy(chf_climb->areas, climb_only_areas.data(), (size_t)chf_climb->spanCount);
            polygonize_chf_to_vis(ctx, cfg_climb, *chf_climb, 0.24f, res.vis_climb);
        }

        // Build unified Detour runtime tile (Outdoor + Indoor + Destructible + Climb + Vault Links)
        memcpy(chf_climb->areas, unified_areas.data(), (size_t)chf_climb->spanCount);
        if (rcBuildDistanceField(&ctx, *chf_climb) &&
            rcBuildRegions(&ctx, *chf_climb, cfg_climb.borderSize, cfg_climb.minRegionArea, cfg_climb.mergeRegionArea)) {
            rcContourSet *cset = rcAllocContourSet();
            rcPolyMesh *pmesh = rcAllocPolyMesh();
            rcPolyMeshDetail *dmesh = rcAllocPolyMeshDetail();
            if (cset && pmesh && dmesh &&
                rcBuildContours(&ctx, *chf_climb, cfg_climb.maxSimplificationError, cfg_climb.maxEdgeLen, *cset) &&
                rcBuildPolyMesh(&ctx, *cset, cfg_climb.maxVertsPerPoly, *pmesh) &&
                rcBuildPolyMeshDetail(&ctx, *pmesh, *chf_climb,
                                      cfg_climb.detailSampleDist, cfg_climb.detailSampleMaxError, *dmesh) &&
                pmesh->npolys > 0) {
                for (int i = 0; i < pmesh->npolys; ++i) {
                    unsigned char a = pmesh->areas[i];
                    if (a == BF1_AREA_INDOOR)            pmesh->flags[i] = BF1_FLAG_WALK | BF1_FLAG_INDOOR;
                    else if (a == BF1_AREA_DESTRUCTIBLE) pmesh->flags[i] = BF1_FLAG_DESTRUCTIBLE;
                    else if (a == BF1_AREA_CLIMB)        pmesh->flags[i] = BF1_FLAG_CLIMB;
                    else                                 pmesh->flags[i] = BF1_FLAG_WALK;
                }
                dtNavMeshCreateParams params;
                memset(&params, 0, sizeof(params));
                params.verts            = pmesh->verts;
                params.vertCount        = pmesh->nverts;
                params.polys            = pmesh->polys;
                params.polyAreas        = pmesh->areas;
                params.polyFlags        = pmesh->flags;
                params.polyCount        = pmesh->npolys;
                params.nvp              = pmesh->nvp;
                params.detailMeshes     = dmesh->meshes;
                params.detailVerts      = dmesh->verts;
                params.detailVertsCount = dmesh->nverts;
                params.detailTris       = dmesh->tris;
                params.detailTriCount   = dmesh->ntris;
                if (!om_rads.empty()) {
                    params.offMeshConVerts = om_verts.data();
                    params.offMeshConRad   = om_rads.data();
                    params.offMeshConDir   = om_dirs.data();
                    params.offMeshConAreas = om_areas.data();
                    params.offMeshConFlags = om_flags.data();
                    params.offMeshConUserID= om_ids.data();
                    params.offMeshConCount = (int)om_rads.size();
                }
                params.walkableHeight   = cfg_climb.walkableHeight * cfg_climb.ch;
                params.walkableRadius   = cfg_climb.walkableRadius * cfg_climb.cs;
                params.walkableClimb    = cfg_climb.walkableClimb * cfg_climb.ch;
                params.tileX            = tx;
                params.tileY            = tz;
                params.tileLayer        = 0;
                rcVcopy(params.bmin, pmesh->bmin);
                rcVcopy(params.bmax, pmesh->bmax);
                params.cs               = cfg_climb.cs;
                params.ch               = cfg_climb.ch;
                params.buildBvTree      = true;

                unsigned char *nav_data = nullptr;
                int nav_sz = 0;
                if (dtCreateNavMeshData(&params, &nav_data, &nav_sz) && nav_data && nav_sz > 0) {
                    res.detour_data = nav_data;
                    res.detour_size = nav_sz;
                } else {
                    dtFree(nav_data);
                }
            }
            rcFreeContourSet(cset);
            rcFreePolyMesh(pmesh);
            rcFreePolyMeshDetail(dmesh);
        }
        rcFreeCompactHeightfield(chf_climb);
    }

    if (chf_intact) rcFreeCompactHeightfield(chf_intact);
    rcFreeCompactHeightfield(chf_base);
    return res;
}

static void write_vis_group(FILE *fp, const char *gname, long long &v_base,
                            const std::vector<TileResult> &results,
                            int which, long long &out_tris) {
    fprintf(fp, "g %s\n", gname);
    out_tris = 0;
    for (const auto &r : results) {
        const std::vector<VisTri> &vec =
            (which == 0) ? r.vis_walkable :
            (which == 1) ? r.vis_indoor :
            (which == 2) ? r.vis_destructible : r.vis_climb;
        for (const auto &t : vec) {
            fprintf(fp, "v %.3f %.3f %.3f\nv %.3f %.3f %.3f\nv %.3f %.3f %.3f\nf %lld %lld %lld\n",
                    t.v[0], t.v[1], t.v[2],
                    t.v[3], t.v[4], t.v[5],
                    t.v[6], t.v[7], t.v[8],
                    v_base, v_base + 1, v_base + 2);
            v_base += 3;
            out_tris++;
        }
    }
}

int main(int argc, char **argv) {
    if (argc < 3) {
        printf("Usage: bf1_recast_baker <input.obj> <out.navmesh> [out_vis.obj] [cellSize=0.16] [--bounds xmin xmax ymin ymax zmin zmax]\n");
        return 1;
    }
    const char *in_obj  = argv[1];
    const char *out_nav = argv[2];
    const char *out_vis = (argc >= 4 && argv[3][0] != '-') ? argv[3] : nullptr;
    float cs            = (argc >= 5 && argv[4][0] != '-') ? strtof(argv[4], nullptr) : 0.16f;

    bool use_crop = false;
    float crop_min[3] = { -1e30f, -1e30f, -1e30f };
    float crop_max[3] = {  1e30f,  1e30f,  1e30f };
    for (int i = 3; i < argc; ++i) {
        if (strcmp(argv[i], "--bounds") == 0 && i + 6 < argc) {
            use_crop    = true;
            crop_min[0] = strtof(argv[i + 1], nullptr);
            crop_max[0] = strtof(argv[i + 2], nullptr);
            crop_min[1] = strtof(argv[i + 3], nullptr);
            crop_max[1] = strtof(argv[i + 4], nullptr);
            crop_min[2] = strtof(argv[i + 5], nullptr);
            crop_max[2] = strtof(argv[i + 6], nullptr);
            break;
        }
    }

    auto t0 = std::chrono::steady_clock::now();

    std::vector<float>         verts;
    std::vector<int>           tris;
    std::vector<unsigned char> tri_groups;
    float bmin[3], bmax[3];
    long long n_terr = 0, n_stat = 0, n_dest = 0;

    printf("[1/4] Loading layered OBJ: %s ...\n", in_obj);
    if (!load_obj_layered(in_obj, use_crop, crop_min, crop_max, verts, tris, tri_groups,
                          bmin, bmax, n_terr, n_stat, n_dest)) return 2;

    const int nverts = (int)(verts.size() / 3);
    const int ntris  = (int)(tris.size() / 3);
    auto t1 = std::chrono::steady_clock::now();
    printf("      Loaded V=%d, T=%d (Terrain=%lld, Static=%lld, Destructible=%lld) in %.2fs\n",
           nverts, ntris, n_terr, n_stat, n_dest, std::chrono::duration<double>(t1 - t0).count());

    rcConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cs                     = cs;
    cfg.ch                     = (cs <= 0.07f) ? 0.05f : ((cs <= 0.12f) ? 0.08f : 0.10f);
    cfg.walkableSlopeAngle     = 55.0f;
    cfg.walkableHeight         = (int)ceilf(1.65f / cfg.ch);
    cfg.walkableClimb          = (int)floorf(0.56f / cfg.ch);
    cfg.walkableRadius         = (int)ceilf(0.28f / cfg.cs);
    cfg.maxEdgeLen             = (int)(10.0f / cfg.cs);
    cfg.maxSimplificationError = (cs <= 0.07f) ? 1.0f : 1.15f; // ~5cm razor-sharp contour fit at cs=0.05m
    cfg.minRegionArea          = std::max(16, (int)roundf(0.45f / (cfg.cs * cfg.cs))); // ~0.45 m^2
    cfg.mergeRegionArea        = std::max(64, (int)roundf(4.0f  / (cfg.cs * cfg.cs))); // ~4.0 m^2
    cfg.maxVertsPerPoly        = 6;
    const float tile_world_m   = (cs <= 0.07f) ? 20.0f : ((cs <= 0.12f) ? 24.0f : 32.0f);
    cfg.tileSize               = (int)roundf(tile_world_m / cfg.cs);
    cfg.borderSize             = cfg.walkableRadius + 3;
    cfg.width                  = cfg.tileSize + cfg.borderSize * 2;
    cfg.height                 = cfg.tileSize + cfg.borderSize * 2;
    cfg.detailSampleDist       = 4.0f * cfg.cs;
    cfg.detailSampleMaxError   = 1.5f * cfg.ch;

    int gw = 0, gh = 0;
    rcCalcGridSize(bmin, bmax, cfg.cs, &gw, &gh);
    const int tw = (gw + cfg.tileSize - 1) / cfg.tileSize;
    const int th = (gh + cfg.tileSize - 1) / cfg.tileSize;
    const int total_tiles = tw * th;
    const float tcs = cfg.tileSize * cfg.cs;
    const float border_m = cfg.borderSize * cfg.cs;

    printf("[2/4] Binning %d triangles into %dx%d (%d) tiles (cs=%.2fm, ch=%.2fm, r=%.2fm)...\n",
           ntris, tw, th, total_tiles, cfg.cs, cfg.ch, cfg.walkableRadius * cfg.cs);

    std::vector<std::vector<int>> bins((size_t)total_tiles);
    for (int i = 0; i < ntris; ++i) {
        int i0 = tris[(size_t)i * 3 + 0];
        int i1 = tris[(size_t)i * 3 + 1];
        int i2 = tris[(size_t)i * 3 + 2];
        float x0 = verts[(size_t)i0 * 3], z0 = verts[(size_t)i0 * 3 + 2];
        float x1 = verts[(size_t)i1 * 3], z1 = verts[(size_t)i1 * 3 + 2];
        float x2 = verts[(size_t)i2 * 3], z2 = verts[(size_t)i2 * 3 + 2];
        float tminx = std::min({x0, x1, x2}) - border_m;
        float tmaxx = std::max({x0, x1, x2}) + border_m;
        float tminz = std::min({z0, z1, z2}) - border_m;
        float tmaxz = std::max({z0, z1, z2}) + border_m;

        int tx0 = std::max(0, std::min(tw - 1, (int)floorf((tminx - bmin[0]) / tcs)));
        int tx1 = std::max(0, std::min(tw - 1, (int)floorf((tmaxx - bmin[0]) / tcs)));
        int tz0 = std::max(0, std::min(th - 1, (int)floorf((tminz - bmin[2]) / tcs)));
        int tz1 = std::max(0, std::min(th - 1, (int)floorf((tmaxz - bmin[2]) / tcs)));

        for (int tz = tz0; tz <= tz1; ++tz) {
            for (int tx = tx0; tx <= tx1; ++tx) {
                bins[(size_t)(tz * tw + tx)].push_back(i);
            }
        }
    }
    auto t2 = std::chrono::steady_clock::now();
    printf("      Binning complete in %.2fs\n", std::chrono::duration<double>(t2 - t1).count());

    dtNavMesh *nav = dtAllocNavMesh();
    dtNavMeshParams nav_params;
    rcVcopy(nav_params.orig, bmin);
    nav_params.tileWidth  = tcs;
    nav_params.tileHeight = tcs;
    int tile_bits = 1;
    while ((1 << tile_bits) < total_tiles) tile_bits++;
    if (tile_bits > 14) tile_bits = 14;
    int poly_bits = 22 - tile_bits;
    nav_params.maxTiles   = 1 << tile_bits;
    nav_params.maxPolys   = 1 << poly_bits;
    if (dtStatusFailed(nav->init(&nav_params))) {
        fprintf(stderr, "[ERROR] dtNavMesh::init failed\n");
        return 3;
    }

    unsigned int nthreads = std::max(1u, std::min(12u, std::thread::hardware_concurrency()));
    printf("[3/4] Baking 4 independent layers (Walkable / Indoor / Destructible / Climb) across %u threads...\n",
           nthreads);

    std::vector<TileResult> results((size_t)total_tiles);
    std::atomic<int> next_tile(0);
    std::atomic<int> done_tiles(0);

    std::vector<std::thread> workers;
    for (unsigned int w = 0; w < nthreads; ++w) {
        workers.emplace_back([&]() {
            for (;;) {
                int idx = next_tile.fetch_add(1);
                if (idx >= total_tiles) break;
                int tx = idx % tw;
                int tz = idx / tw;
                results[(size_t)idx] = build_tile_4layers(tx, tz, verts, tris, tri_groups,
                                                          bins[(size_t)idx], cfg, bmin, bmax);
                std::vector<int>().swap(bins[(size_t)idx]);
                int d = done_tiles.fetch_add(1) + 1;
                if (d % 100 == 0 || d == total_tiles) {
                    printf("      Progress: %d / %d tiles\n", d, total_tiles);
                    fflush(stdout);
                }
            }
        });
    }
    for (auto &thrd : workers) thrd.join();

    int added = 0;
    for (int i = 0; i < total_tiles; ++i) {
        if (results[(size_t)i].detour_data) {
            if (dtStatusSucceed(nav->addTile(results[(size_t)i].detour_data,
                                             results[(size_t)i].detour_size,
                                             DT_TILE_FREE_DATA, 0, nullptr))) {
                added++;
            } else {
                dtFree(results[(size_t)i].detour_data);
            }
            results[(size_t)i].detour_data = nullptr;
        }
    }

    auto t3 = std::chrono::steady_clock::now();
    printf("[4/4] Baked %d tiles in %.2fs! Saving %s ...\n",
           added, std::chrono::duration<double>(t3 - t2).count(), out_nav);

    FILE *fp = fopen(out_nav, "wb");
    if (!fp) {
        fprintf(stderr, "[ERROR] Cannot write %s\n", out_nav);
        dtFreeNavMesh(nav);
        return 4;
    }
    NavMeshSetHeader hdr;
    hdr.magic    = NAVMESHSET_MAGIC;
    hdr.version  = NAVMESHSET_VERSION;
    hdr.numTiles = added;
    memcpy(&hdr.params, nav->getParams(), sizeof(dtNavMeshParams));
    fwrite(&hdr, sizeof(hdr), 1, fp);

    const dtNavMesh *cnav = nav;
    for (int i = 0; i < cnav->getMaxTiles(); ++i) {
        const dtMeshTile *tile = cnav->getTile(i);
        if (!tile || !tile->header || !tile->dataSize) continue;
        NavMeshTileHeader thdr;
        thdr.tileRef  = cnav->getTileRef(tile);
        thdr.dataSize = tile->dataSize;
        fwrite(&thdr, sizeof(thdr), 1, fp);
        fwrite(tile->data, tile->dataSize, 1, fp);
    }
    fclose(fp);

    if (out_vis) {
        FILE *vfp = fopen(out_vis, "wb");
        if (vfp) {
            static char io_buf[1 << 20];
            setvbuf(vfp, io_buf, _IOFBF, sizeof(io_buf));
            fprintf(vfp, "# BF1 Pro Bot 4-Layer Infantry NavMesh Visualization\n");
            long long v_base = 1;
            long long t_walk = 0, t_in = 0, t_dest = 0, t_climb = 0;
            write_vis_group(vfp, "NavMesh_Walkable",     v_base, results, 0, t_walk);
            write_vis_group(vfp, "NavMesh_Indoor",       v_base, results, 1, t_in);
            write_vis_group(vfp, "NavMesh_Destructible", v_base, results, 2, t_dest);
            write_vis_group(vfp, "NavMesh_Climb",        v_base, results, 3, t_climb);
            fclose(vfp);
            printf("[VIS] Exported %s\n", out_vis);
            printf("      1. NavMesh_Walkable (No-Dest, incl. Indoor): %lld tris\n", t_walk);
            printf("      2. NavMesh_Indoor                          : %lld tris\n", t_in);
            printf("      3. NavMesh_Destructible                    : %lld tris\n", t_dest);
            printf("      4. NavMesh_Climb (Continuous)              : %lld tris\n", t_climb);
        }
    }

    dtFreeNavMesh(nav);
    auto t4 = std::chrono::steady_clock::now();
    printf("ALL DONE in %.2fs total!\n", std::chrono::duration<double>(t4 - t0).count());
    return 0;
}
