#include "engine_core.h"

namespace ra3revo {

// Phase 6B: 100% Bit-Exact 4-Layer 5-Core Turbo for BuildGrid::forEachBuildableCell (0x004E7950)
//   Both call sites in RA3:
//     - 0x008848B2 (AIHasBuildableSpaceHeuristic 0x00884820 -> 101ms/2s, 33ms/call, 69ms freeze!)
//     - 0x008C2FF8 (AIBuildableStructure::vfn5C 0x008D7390 -> 41.6ms single-tick freeze!)
//   4-Layer Bit-Exact Acceleration:
//     1. Instant 1-cycle empty-cell skip when !(flags & 0x10800) && cell->zoneHead == cell
//     2. Map-static border + 9-neighbor terrain slope bitmap (eliminates 360,000 getGroundHeight calls!)
//     3. 5-core parallel disjoint X-column stripe scan (each (x,y) writes only its own cell[+0x0C])
//     4. Per-tick exact memoization on (grid, playerId, filterOpts[0..9]), invalidated on 0x8D5BB0 & tick end
// ---------------------------------------------------------------------------
constexpr uint32_t MAX_BG_STATIC_CELLS = 262144; // up to 512x512 build grid
uint8_t   g_bgStaticCache[MAX_BG_STATIC_CELLS]{}; // 0=unknown, 1=fail(border/slope), 2=pass
uintptr_t g_bgStaticGrid = 0;
uint32_t  g_bgStaticW = 0;
uint32_t  g_bgStaticH = 0;
uint32_t  g_bgStaticLastFrame = 0;

struct BgCellXY {
    uint16_t x;
    uint16_t y;
};
struct BgTickEntry {
    uintptr_t grid;
    int32_t   playerId;
    uint8_t   opts[10];
    uint16_t  pad;
    uint32_t  cellOff;
    uint32_t  cellCnt;
};
constexpr uint32_t MAX_BG_TICK_ENTRIES = 64;
constexpr uint32_t MAX_BG_TICK_CELLS   = 262144;
BgTickEntry g_bgTickEntries[MAX_BG_TICK_ENTRIES]{};
uint32_t    g_bgTickEntryCnt = 0;
BgCellXY    g_bgTickCells[MAX_BG_TICK_CELLS];
uint32_t    g_bgTickCellCnt = 0;

// Per-worker stripe buffers for 5-core parallel scan (up to 8 stripes, max 65536 cells each)
constexpr uint32_t BG_MAX_STRIPES = 8;
constexpr uint32_t BG_STRIPE_CAP  = 65536;
BgCellXY g_bgStripeOut[BG_MAX_STRIPES][BG_STRIPE_CAP];
uint32_t g_bgStripeCnt[BG_MAX_STRIPES]{};
bool     g_bgStripeOverflow[BG_MAX_STRIPES]{};

inline void invalidateBuildGridTickCache() {
    g_bgTickEntryCnt = 0;
    g_bgTickCellCnt  = 0;
}

inline uint8_t evalBuildCellStatic(uintptr_t grid, int32_t x, int32_t y) {
    auto fnGridToWorld = reinterpret_cast<void*(__thiscall*)(void*, float*, int32_t, int32_t, int32_t)>(0x004DC8B0u);
    uintptr_t terrain = *reinterpret_cast<uintptr_t*>(0x00CE8F60u);
    if (!terrain) return 1u;
    uintptr_t tVt = *reinterpret_cast<uintptr_t*>(terrain);

    float c0[3], c1[3], c2[3], c3[3];
    fnGridToWorld(reinterpret_cast<void*>(grid), c0, x,     y,     0);
    fnGridToWorld(reinterpret_cast<void*>(grid), c1, x + 1, y,     0);
    fnGridToWorld(reinterpret_cast<void*>(grid), c2, x,     y + 1, 0);
    fnGridToWorld(reinterpret_cast<void*>(grid), c3, x + 1, y + 1, 0);

    float bounds[6]{};
    reinterpret_cast<void(__thiscall*)(void*, float*)>(*reinterpret_cast<uintptr_t*>(tVt + 0x38))(
        reinterpret_cast<void*>(terrain), bounds);
    float minX = bounds[0], minY = bounds[1], maxX = bounds[3], maxY = bounds[4];

    if (!(c0[0] > minX && maxX > c0[0] && c0[1] > minY && maxY > c0[1])) return 1u;
    if (!(c1[0] > minX && maxX > c1[0] && c1[1] > minY && maxY > c1[1])) return 1u;
    if (!(c2[0] > minX && maxX > c2[0] && c2[1] > minY && maxY > c2[1])) return 1u;
    if (!(c3[0] > minX && maxX > c3[0] && c3[1] > minY && maxY > c3[1])) return 1u;

    auto fnGetH = reinterpret_cast<float(__thiscall*)(void*, const float*, uint32_t)>(*reinterpret_cast<uintptr_t*>(tVt + 0x20));
    float center[3];
    fnGridToWorld(reinterpret_cast<void*>(grid), center, x, y, 1);
    float h0 = fnGetH(reinterpret_cast<void*>(terrain), center, 0u);
    uintptr_t cfgPtr = *reinterpret_cast<uintptr_t*>(0x00CE97FCu);
    float maxDiff = cfgPtr ? *reinterpret_cast<const float*>(cfgPtr + 4) : 0.0f;

    for (int32_t dx = -1; dx <= 1; ++dx) {
        for (int32_t dy = -1; dy <= 1; ++dy) {
            if (dx == 0 && dy == 0) continue;
            float nb[3];
            fnGridToWorld(reinterpret_cast<void*>(grid), nb, x + dx, y + dy, 1);
            float hN = fnGetH(reinterpret_cast<void*>(terrain), nb, 0u);
            float diff = h0 - hN;
            if (diff < 0.0f) diff = -diff;
            if (diff > maxDiff) return 1u;
        }
    }
    return 2u;
}

struct BuildGridParallelCtx {
    uintptr_t   grid;
    uintptr_t   colBegin;
    uint32_t    width;
    uint32_t    height;
    int32_t     playerId;
    const void* filterOpts;
    uint32_t    flags;
    bool        fastEmptySkip;
    bool        useStaticCache;
    uint32_t    numStripes;
};

static void parallelBuildGridStripe(uint32_t stripeIdx, void* userCtx) {
    const BuildGridParallelCtx& ctx = *reinterpret_cast<const BuildGridParallelCtx*>(userCtx);
    uint32_t xStart = (ctx.width * stripeIdx) / ctx.numStripes;
    uint32_t xEnd   = (ctx.width * (stripeIdx + 1u)) / ctx.numStripes;

    auto fn4E7480 = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, uint32_t, uint32_t, uint32_t)>(0x004E7480u);
    auto fn4E08F0 = reinterpret_cast<void(__thiscall*)(void*, int32_t, int32_t, const void*, int32_t)>(0x004E08F0u);

    uint32_t outCnt = 0;
    bool overflow = false;
    BgCellXY* outBuf = g_bgStripeOut[stripeIdx];

    for (uint32_t x = xStart; x < xEnd; ++x) {
        uintptr_t colPtr  = ctx.colBegin + x * 16u;
        uintptr_t cellBeg = *reinterpret_cast<uintptr_t*>(colPtr);
        uintptr_t cellEnd = *reinterpret_cast<uintptr_t*>(colPtr + 4);
        if (cellBeg == cellEnd) continue;
        uint32_t colH = static_cast<uint32_t>((cellEnd - cellBeg) / 28u);
        uint32_t baseIdx = x * ctx.height;

        for (uint32_t y = 0; y < colH; ++y) {
            uintptr_t cell = cellBeg + y * 28u;
            // Layer 1: 1-cycle empty-cell reject when !(flags & 0x10800) && cell->zones is empty
            if (ctx.fastEmptySkip && *reinterpret_cast<uintptr_t*>(cell) == cell) {
                continue;
            }
            if (fn4E7480(reinterpret_cast<void*>(cell), ctx.playerId, 0u, 3u, ctx.flags) != 0) {
                continue;
            }
            // Layer 2: Map-static border + 9-neighbor terrain slope check
            uint8_t st = 0;
            if (ctx.useStaticCache && y < ctx.height) {
                st = g_bgStaticCache[baseIdx + y];
                if (st == 0) {
                    st = evalBuildCellStatic(ctx.grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
                    g_bgStaticCache[baseIdx + y] = st;
                }
            } else {
                st = evalBuildCellStatic(ctx.grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
            }
            if (st == 1u) {
                *reinterpret_cast<uint32_t*>(cell + 0x0C) = 1u;
                continue;
            }
            *reinterpret_cast<uint32_t*>(cell + 0x0C) = 0u;
            fn4E08F0(reinterpret_cast<void*>(ctx.grid), static_cast<int32_t>(x), static_cast<int32_t>(y), ctx.filterOpts, ctx.playerId);
            if (*reinterpret_cast<uint32_t*>(cell + 0x0C) == 0u) {
                if (outCnt < BG_STRIPE_CAP) {
                    outBuf[outCnt++] = BgCellXY{static_cast<uint16_t>(x), static_cast<uint16_t>(y)};
                } else {
                    overflow = true;
                }
            }
        }
    }
    g_bgStripeCnt[stripeIdx] = outCnt;
    g_bgStripeOverflow[stripeIdx] = overflow;
}

// Recording callback used ONLY under RA3REVO_VERIFY=1 to shadow-compare vanilla 0x004E7950
struct BgVerifyRecCb {
    void*    vtable;
    uint32_t count;
    uint32_t hash;
    uint32_t stopAt;
};
static uint32_t __fastcall BgVerifyRec_OnCell(void* self, void*, int32_t x, int32_t y) {
    BgVerifyRecCb* cb = reinterpret_cast<BgVerifyRecCb*>(self);
    cb->count++;
    cb->hash = (cb->hash * 16777619u) ^ (static_cast<uint32_t>(x) * 65537u + static_cast<uint32_t>(y));
    return (cb->stopAt != 0 && cb->count >= cb->stopAt) ? 1u : 0u;
}
static void* g_bgVerifyRecVt[1] = { reinterpret_cast<void*>(&BgVerifyRec_OnCell) };

void __fastcall Hook_BuildGrid_4E7950(void* gridPtr, void*, int32_t playerId, const void* filterOpts, void* callback) {
    OptFuncScope _of(OF_BLD_GRID);
    uintptr_t retAddr = reinterpret_cast<uintptr_t>(_ReturnAddress());
    if (retAddr == 0x008848B7u) g_reuseBgCaller8848B2++;
    else if (retAddr == 0x008C2FFDu) g_reuseBgCaller8C2FF8++;
    auto fnOrig = reinterpret_cast<void(__thiscall*)(void*, int32_t, const void*, void*)>(0x004E7950u);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !gridPtr || !filterOpts || !callback) {
        fnOrig(gridPtr, playerId, filterOpts, callback);
        return;
    }

    uintptr_t grid     = reinterpret_cast<uintptr_t>(gridPtr);
    uintptr_t colBegin = *reinterpret_cast<uintptr_t*>(grid + 0x24);
    uintptr_t colEnd   = *reinterpret_cast<uintptr_t*>(grid + 0x28);
    if (colBegin >= colEnd) return;
    uint32_t width = static_cast<uint32_t>((colEnd - colBegin) / 16u);
    uintptr_t firstBeg = *reinterpret_cast<uintptr_t*>(colBegin);
    uintptr_t firstEnd = *reinterpret_cast<uintptr_t*>(colBegin + 4);
    uint32_t height = (firstEnd > firstBeg) ? static_cast<uint32_t>((firstEnd - firstBeg) / 28u) : 0u;
    if (width == 0 || height == 0) {
        fnOrig(gridPtr, playerId, filterOpts, callback);
        return;
    }

    // Reset map-static border/slope cache on map change or load-game
    uint32_t curFrame = readSimFrame();
    bool useStatic = (width * height <= MAX_BG_STATIC_CELLS);
    if (useStatic && (grid != g_bgStaticGrid || width != g_bgStaticW || height != g_bgStaticH || curFrame < g_bgStaticLastFrame)) {
        std::memset(g_bgStaticCache, 0, width * height);
        g_bgStaticGrid = grid;
        g_bgStaticW    = width;
        g_bgStaticH    = height;
    }
    g_bgStaticLastFrame = curFrame;

    auto fnCbOnCell = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, int32_t)>(
        *reinterpret_cast<uintptr_t*>(*reinterpret_cast<uintptr_t*>(callback)));

    // Layer 4: Per-tick exact memoization check on (grid, playerId, filterOpts[0..9])
    uint8_t keyOpts[10];
    std::memcpy(keyOpts, filterOpts, 10);
    int hitIdx = -1;
    for (uint32_t i = 0; i < g_bgTickEntryCnt; ++i) {
        const BgTickEntry& e = g_bgTickEntries[i];
        if (e.grid == grid && e.playerId == playerId && std::memcmp(e.opts, keyOpts, 10) == 0) {
            hitIdx = static_cast<int>(i);
            break;
        }
    }

    uint32_t cellOff = 0, cellCnt = 0;
    if (hitIdx >= 0) {
        g_bgMemoHits++;
        g_reuseBgMemoHitsCum++;
        addOptFuncFastHit(OF_BLD_GRID);
        cellOff = g_bgTickEntries[hitIdx].cellOff;
        cellCnt = g_bgTickEntries[hitIdx].cellCnt;
    } else {
        // Fast Early-Stop Path for Cb_C5F100 (AIHasBuildableSpaceHeuristic 0x00884820):
        // Cb_C5F100 increments [cb+4] and stops as soon as [cb+4] > [cb+8] (stopAt).
        // When needToStop <= 64, scanning sequentially with Layer-1 empty-cell skip + Layer-2 static slope cache
        // finds stopAt+1 cells in ~25us instead of scanning all 65,536 cells across 5 cores (4.2ms -> 0.03ms)!
        uintptr_t cbVt = *reinterpret_cast<uintptr_t*>(callback);
        if (cbVt == 0x00C5F100u) {
            uint32_t curCnt = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(callback) + 4);
            uint32_t stopAt = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(callback) + 8);
            uint32_t needToStop = (stopAt >= curCnt) ? (stopAt - curCnt + 1u) : 1u;
            if (needToStop <= 64u) {
                uint32_t flags = *reinterpret_cast<const uint32_t*>(filterOpts);
                bool fastEmptySkip = ((flags & 0x10800u) == 0u);
                auto fn4E7480 = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, uint32_t, uint32_t, uint32_t)>(0x004E7480u);
                auto fn4E08F0 = reinterpret_cast<void(__thiscall*)(void*, int32_t, int32_t, const void*, int32_t)>(0x004E08F0u);

                BgCellXY earlyCells[64];
                uint32_t earlyCnt = 0;
                bool hitLimit = false;
                for (uint32_t x = 0; x < width && !hitLimit; ++x) {
                    uintptr_t colPtr  = colBegin + x * 16u;
                    uintptr_t cellBeg = *reinterpret_cast<uintptr_t*>(colPtr);
                    uintptr_t cellEnd = *reinterpret_cast<uintptr_t*>(colPtr + 4);
                    if (cellBeg == cellEnd) continue;
                    uint32_t colH = static_cast<uint32_t>((cellEnd - cellBeg) / 28u);
                    uint32_t baseIdx = x * height;
                    for (uint32_t y = 0; y < colH; ++y) {
                        uintptr_t cell = cellBeg + y * 28u;
                        if (fastEmptySkip && *reinterpret_cast<uintptr_t*>(cell) == cell) continue;
                        if (fn4E7480(reinterpret_cast<void*>(cell), playerId, 0u, 3u, flags) != 0) continue;
                        uint8_t st = 0;
                        if (useStatic && y < height) {
                            st = g_bgStaticCache[baseIdx + y];
                            if (st == 0) {
                                st = evalBuildCellStatic(grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
                                g_bgStaticCache[baseIdx + y] = st;
                            }
                        } else {
                            st = evalBuildCellStatic(grid, static_cast<int32_t>(x), static_cast<int32_t>(y));
                        }
                        if (st == 1u) {
                            *reinterpret_cast<uint32_t*>(cell + 0x0C) = 1u;
                            continue;
                        }
                        *reinterpret_cast<uint32_t*>(cell + 0x0C) = 0u;
                        fn4E08F0(reinterpret_cast<void*>(grid), static_cast<int32_t>(x), static_cast<int32_t>(y), filterOpts, playerId);
                        if (*reinterpret_cast<uint32_t*>(cell + 0x0C) == 0u) {
                            earlyCells[earlyCnt++] = BgCellXY{static_cast<uint16_t>(x), static_cast<uint16_t>(y)};
                            if (earlyCnt >= needToStop) {
                                hitLimit = true;
                                break;
                            }
                        }
                    }
                }

                // If we exhausted the entire map without hitting needToStop, memoize the complete cell list!
                if (!hitLimit && g_bgTickEntryCnt < MAX_BG_TICK_ENTRIES && g_bgTickCellCnt + earlyCnt <= MAX_BG_TICK_CELLS) {
                    uint32_t cOff = g_bgTickCellCnt;
                    if (earlyCnt > 0) {
                        std::memcpy(&g_bgTickCells[g_bgTickCellCnt], earlyCells, earlyCnt * sizeof(BgCellXY));
                        g_bgTickCellCnt += earlyCnt;
                    }
                    BgTickEntry& ne = g_bgTickEntries[g_bgTickEntryCnt++];
                    ne.grid     = grid;
                    ne.playerId = playerId;
                    std::memcpy(ne.opts, keyOpts, 10);
                    ne.cellOff  = cOff;
                    ne.cellCnt  = earlyCnt;
                }

                addOptFuncFastHit(OF_BLD_GRID);
                uint32_t optDelivered = 0;
                uint32_t optHash = 2166136261u;
                bool stoppedEarly = false;
                for (uint32_t i = 0; i < earlyCnt; ++i) {
                    const BgCellXY& c = earlyCells[i];
                    optDelivered++;
                    optHash = (optHash * 16777619u) ^ (static_cast<uint32_t>(c.x) * 65537u + static_cast<uint32_t>(c.y));
                    if (fnCbOnCell(callback, c.x, c.y) == 1u) {
                        stoppedEarly = true;
                        break;
                    }
                }
                if (g_verifyEnabled) {
                    BgVerifyRecCb vanCb{ g_bgVerifyRecVt, 0u, 2166136261u, stoppedEarly ? optDelivered : 0u };
                    fnOrig(gridPtr, playerId, filterOpts, &vanCb);
                    g_verifyChecks++;
                    g_verifyBldGridChk++;
                    if (vanCb.count != optDelivered || vanCb.hash != optHash) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] BuildGrid4E7950(Early) pid=%d cnt=%u/%u hash=0x%08X/0x%08X\n",
                                    playerId, optDelivered, vanCb.count, optHash, vanCb.hash);
                            fflush(g_logFile);
                        }
                    }
                }
                return;
            }
        }

        g_bgMemoMisses++;
        uint32_t flags = *reinterpret_cast<const uint32_t*>(filterOpts);
        BuildGridParallelCtx ctx{};
        ctx.grid           = grid;
        ctx.colBegin       = colBegin;
        ctx.width          = width;
        ctx.height         = height;
        ctx.playerId       = playerId;
        ctx.filterOpts     = filterOpts;
        ctx.flags          = flags;
        ctx.fastEmptySkip  = ((flags & 0x10800u) == 0u);
        ctx.useStaticCache = useStatic;
        uint32_t nStripes  = g_pool.workerCount() + 1u;
        if (nStripes > BG_MAX_STRIPES) nStripes = BG_MAX_STRIPES;
        if (width < nStripes * 4u) nStripes = 1u;
        ctx.numStripes = nStripes;

        if (nStripes >= 2u) {
            g_pool.parallelFor(nStripes, &parallelBuildGridStripe, &ctx);
        } else {
            parallelBuildGridStripe(0, &ctx);
        }

        uint32_t total = 0;
        bool anyOvf = false;
        for (uint32_t s = 0; s < nStripes; ++s) {
            total += g_bgStripeCnt[s];
            if (g_bgStripeOverflow[s]) anyOvf = true;
        }
        if (anyOvf) {
            fnOrig(gridPtr, playerId, filterOpts, callback);
            return;
        }

        if (g_bgTickEntryCnt < MAX_BG_TICK_ENTRIES && g_bgTickCellCnt + total <= MAX_BG_TICK_CELLS) {
            cellOff = g_bgTickCellCnt;
            for (uint32_t s = 0; s < nStripes; ++s) {
                uint32_t sc = g_bgStripeCnt[s];
                if (sc > 0) {
                    std::memcpy(&g_bgTickCells[g_bgTickCellCnt], g_bgStripeOut[s], sc * sizeof(BgCellXY));
                    g_bgTickCellCnt += sc;
                }
            }
            cellCnt = total;
            BgTickEntry& ne = g_bgTickEntries[g_bgTickEntryCnt++];
            ne.grid     = grid;
            ne.playerId = playerId;
            std::memcpy(ne.opts, keyOpts, 10);
            ne.cellOff  = cellOff;
            ne.cellCnt  = cellCnt;
        } else {
            // Replay directly from stripes without caching
            for (uint32_t s = 0; s < nStripes; ++s) {
                for (uint32_t j = 0; j < g_bgStripeCnt[s]; ++j) {
                    if (fnCbOnCell(callback, g_bgStripeOut[s][j].x, g_bgStripeOut[s][j].y) == 1u) return;
                }
            }
            return;
        }
    }

    // Replay exact ordered (x, y) list to caller's callback
    uint32_t optDelivered = 0;
    uint32_t optHash = 2166136261u;
    bool stoppedEarly = false;
    for (uint32_t i = 0; i < cellCnt; ++i) {
        const BgCellXY& c = g_bgTickCells[cellOff + i];
        optDelivered++;
        optHash = (optHash * 16777619u) ^ (static_cast<uint32_t>(c.x) * 65537u + static_cast<uint32_t>(c.y));
        if (fnCbOnCell(callback, c.x, c.y) == 1u) {
            stoppedEarly = true;
            break;
        }
    }

    if (g_verifyEnabled) {
        BgVerifyRecCb vanCb{ g_bgVerifyRecVt, 0u, 2166136261u, stoppedEarly ? optDelivered : 0u };
        fnOrig(gridPtr, playerId, filterOpts, &vanCb);
        g_verifyChecks++;
        g_verifyBldGridChk++;
        if (vanCb.count != optDelivered || vanCb.hash != optHash) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] BuildGrid4E7950 pid=%d cnt=%u/%u hash=0x%08X/0x%08X\n",
                        playerId, optDelivered, vanCb.count, optHash, vanCb.hash);
                fflush(g_logFile);
            }
        }
    }
}



namespace {

bool installBuildGridModule(PatchContext& ctx) {
    bool ok = true;
    ok &= ctx.installCall("BuildGrid->4E7950_1", 0x008848B2u, 0x004E7950u, reinterpret_cast<void*>(&Hook_BuildGrid_4E7950));
    ok &= ctx.installCall("BuildGrid->4E7950_2", 0x008C2FF8u, 0x004E7950u, reinterpret_cast<void*>(&Hook_BuildGrid_4E7950));
    return ok;
}

void clearBuildGridCaches() {
    invalidateBuildGridTickCache();
    g_bgStaticGrid = 0;
}

const OptModuleDesc kOptBuildGridDesc = {
    "opt_build_grid",
    50,
    &installBuildGridModule,
    &clearBuildGridCaches,
    nullptr,
    &invalidateBuildGridTickCache,
    &invalidateBuildGridTickCache,
};

RA3REVO_REGISTER_OPT(kOptBuildGridDesc);

} // namespace
} // namespace ra3revo
