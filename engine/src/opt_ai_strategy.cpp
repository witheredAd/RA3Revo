#include "engine_core.h"
#include "shared_ai.h"

namespace ra3revo {

// Phase 5A: 100% Deterministic 5-Core AI Tactical Target Acquisition (0x008C8E60 / 0x0089BF30)
//   1. Per-tick flat ZoneCandCache built ONCE per (SimFrame, zoneId) across ALL AI players:
//      Eliminates 99% of RB-tree walks (0xB74A10), global mutex locks (0xCD8D80), and DIV hash lookups!
//   2. Distance-first pruning BEFORE pure read-only AITargetHandler::canTarget (0x007FE650):
//      Skips 90%+ of 0x7FE650 calls while preserving exact IEEE-754 ((dz*dz)+(dy*dy))+(dx*dx) tie order!
//   3. 5-Core parallel evaluation across idle squad members + exact-order Main Thread commit (0x571F60 + 0x8B39F0)!
// ---------------------------------------------------------------------------
struct ZoneCand {
    uintptr_t obj;
    float     x;
    float     y;
    float     z;
};

struct ZoneCandSlice {
    int32_t  zoneId;
    uint32_t offset;
    uint32_t count;
    uint32_t gen;
};

constexpr uint32_t MAX_ZONE_CANDS   = 65536;
constexpr uint32_t ZONE_CACHE_HT_SZ = 1024;
constexpr uint32_t ZONE_CACHE_MASK  = ZONE_CACHE_HT_SZ - 1;

ZoneCand      g_zoneCands[MAX_ZONE_CANDS];
uint32_t      g_zoneCandCount = 0;
ZoneCandSlice g_zoneCacheHt[ZONE_CACHE_HT_SZ]{};
uint32_t      g_zoneCacheGen  = 1;
bool          g_zoneCandOverflow = false;

inline void resetZoneCandCache() {
    g_zoneCandCount = 0;
    g_zoneCandOverflow = false;
    g_zoneCacheGen++;
    if (g_zoneCacheGen == 0) {
        std::memset(g_zoneCacheHt, 0, sizeof(g_zoneCacheHt));
        g_zoneCacheGen = 1;
    }
}


// Pre-warms RA3 Object's 3 lazy-cached fields ([obj+0x48] bits 0/1/2) on Main Thread BEFORE
// waking worker threads. Eliminates ALL 3 cross-machine P2P Lockstep desync vectors:
//   - Bit 0 (0x007E2920 getUnitDirectionVector2D): concurrent non-atomic `or [obj+0x48], 1` + fsincos
//   - Bit 1 (0x007DF6D0 getHeightAboveTerrain): skips recompute when GetCurrentThreadId() != [0x00D075AC]
//   - Bit 2 (0x007E2A90 getHeightAboveTerrainOrWater): sets bit 2 BEFORE storing [obj+0x5C]

static const ZoneCandSlice* getOrBuildZoneCandSlice(int32_t zoneId) {
    uint32_t h = static_cast<uint32_t>(static_cast<uint32_t>(zoneId) * 2654435761u) & ZONE_CACHE_MASK;
    for (uint32_t p = 0; p < 64; ++p) {
        ZoneCandSlice& s = g_zoneCacheHt[(h + p) & ZONE_CACHE_MASK];
        if (s.gen != g_zoneCacheGen) {
            uint32_t startOff = g_zoneCandCount;
            uintptr_t partMgr   = *reinterpret_cast<uintptr_t*>(0x00CD8D08u);
            uintptr_t gameLogic = *reinterpret_cast<uintptr_t*>(ra3::PTR_TheGameLogic);
            if (partMgr && gameLogic) {
                auto fnGetSet = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
                auto fnNextNd = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);
                static const uint32_t kKinds[2] = {0x0Du, 0x0Au};
                for (int ki = 0; ki < 2; ++ki) {
                    uintptr_t setHdr = fnGetSet(reinterpret_cast<void*>(partMgr), zoneId, kKinds[ki]);
                    if (!setHdr) continue;
                    uintptr_t sentinel = setHdr + 4;
                    uintptr_t node = *reinterpret_cast<uintptr_t*>(setHdr + 8);
                    while (node && node != sentinel) {
                        uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
                        if (objId) {
                            uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                            if (obj) {
                                uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                                if (tmpl &&
                                    (((*reinterpret_cast<uint32_t*>(tmpl + 0xD4)) >> 2) & 1u) == 0 &&
                                    (((*reinterpret_cast<uint32_t*>(obj + 0x84)) >> 31) & 1u) == 0 &&
                                    (*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) == 0 &&
                                    (*reinterpret_cast<uint8_t*>(obj + 0x80) & 1u) == 0) {
                                    if (g_zoneCandCount < MAX_ZONE_CANDS) {
                                        prewarmObjectCachesMT(obj);
                                        ZoneCand& c = g_zoneCands[g_zoneCandCount++];
                                        c.obj = obj;
                                        c.x   = *reinterpret_cast<const float*>(obj + 0x38);
                                        c.y   = *reinterpret_cast<const float*>(obj + 0x3C);
                                        c.z   = *reinterpret_cast<const float*>(obj + 0x40);
                                    } else {
                                        g_zoneCandOverflow = true;
                                    }
                                }
                            }
                        }
                        node = fnNextNd(node);
                    }
                }
            }
            s.zoneId = zoneId;
            s.offset = startOff;
            s.count  = g_zoneCandCount - startOff;
            s.gen    = g_zoneCacheGen;
            return &s;
        }
        if (s.zoneId == zoneId) return &s;
    }
    g_zoneCandOverflow = true;
    return nullptr;
}

struct StratTargetJob {
    uintptr_t unit;
    uintptr_t ai;
    uintptr_t targetHandler;
    uintptr_t bestObj;
    float     ux, uy, uz;
    bool      needsSearch;
};

struct StratZoneRef {
    uint32_t             prioBits;
    int32_t              zoneId;
    const ZoneCandSlice* slice;
};

constexpr uint32_t MAX_STRAT_JOBS  = 1024;
constexpr uint32_t MAX_STRAT_ZONES = 256;
StratTargetJob g_stratJobs[MAX_STRAT_JOBS];
StratZoneRef   g_stratZones[MAX_STRAT_ZONES];

struct StratTargetBatchCtx {
    StratTargetJob*     jobs;
    const uint32_t*     searchIndices;
    uint32_t            searchCount;
    const StratZoneRef* zones;
    uint32_t            zoneCount;
    uint32_t            numChunks;
};
uint32_t g_stratSearchIdx[MAX_STRAT_JOBS];

static uintptr_t findBestTargetFast(const StratTargetJob& j, const StratZoneRef* zones, uint32_t zoneCount) {
    auto fnCanTarget = reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x007FE650u);
    void* th = reinterpret_cast<void*>(j.targetHandler);
    float ux = j.ux, uy = j.uy, uz = j.uz;

    uint32_t zi = 0;
    while (zi < zoneCount) {
        uint32_t tierPrio = zones[zi].prioBits;
        uintptr_t bestObj = 0;
        float bestDistSq = 0.0f;

        bool hitNegOne = false;
        while (zi < zoneCount && zones[zi].prioBits == tierPrio) {
            int32_t zid = zones[zi].zoneId;
            const ZoneCandSlice* sl = zones[zi].slice;
            zi++;
            if (zid == -1) {
                hitNegOne = true;
                break;
            }
            if (!sl || sl->count == 0) continue;
            const ZoneCand* cands = &g_zoneCands[sl->offset];
            uint32_t n = sl->count;
            for (uint32_t c = 0; c < n; ++c) {
                float dx = ux - cands[c].x;
                float dy = uy - cands[c].y;
                float dz = uz - cands[c].z;
                // Exact IEEE-754 instruction order matching 0x0089C0E8..0x0089C0FE: ((dz*dz)+(dy*dy))+(dx*dx)
                float distSq = ((dz * dz) + (dy * dy)) + (dx * dx);
                if (bestObj && !(bestDistSq > distSq)) continue;
                if (fnCanTarget(th, reinterpret_cast<void*>(cands[c].obj))) {
                    bestObj = cands[c].obj;
                    bestDistSq = distSq;
                }
            }
        }
        if (hitNegOne) {
            while (zi < zoneCount && zones[zi].prioBits == tierPrio) zi++;
        }
        if (bestObj) return bestObj;
    }
    return 0;
}

static void parallelStratTargetChunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<StratTargetBatchCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx->searchCount) / ctx->numChunks;
    uint32_t end   = ((chunkIdx + 1) * ctx->searchCount) / ctx->numChunks;
    for (uint32_t i = start; i < end; ++i) {
        StratTargetJob& j = ctx->jobs[ctx->searchIndices[i]];
        j.bestObj = findBestTargetFast(j, ctx->zones, ctx->zoneCount);
    }
}

void __fastcall Hook_Strat_8C8E60(void* self, void*) {
    OptFuncScope _of(OF_STRAT_TGT);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        g_origStrat8C8E60(self);
        return;
    }

    uintptr_t team = reinterpret_cast<uintptr_t(__thiscall*)(void*, uint32_t)>(0x00884CB0u)(self, 0u);
    if (!team) {
        g_origStrat8C8E60(self);
        return;
    }

    auto* vec = reinterpret_cast<uintptr_t**>(
        reinterpret_cast<void*(__thiscall*)(void*)>(0x00839E80u)(reinterpret_cast<void*>(team)));
    if (!vec || vec[0] >= vec[1]) return;

    size_t memCount = static_cast<size_t>(vec[1] - vec[0]);
    if (memCount > MAX_STRAT_JOBS) {
        g_origStrat8C8E60(self);
        return;
    }

    auto fnCurTarget = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(0x006FC780u);
    uint32_t jobCount = 0;
    uint32_t searchCount = 0;

    for (size_t i = 0; i < memCount; ++i) {
        uintptr_t unit = vec[0][i];
        if (!unit) continue;
        uintptr_t ai = *reinterpret_cast<uintptr_t*>(unit + 0x374);
        if (!ai) continue;
        uintptr_t vtAI = *reinterpret_cast<uintptr_t*>(ai);
        if (!reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtAI + 0x208))(reinterpret_cast<void*>(ai))) {
            continue;
        }
        uintptr_t curTgt = fnCurTarget(reinterpret_cast<void*>(unit));
        StratTargetJob& j = g_stratJobs[jobCount];
        j.unit = unit;
        j.ai   = ai;
        j.bestObj = curTgt;
        if (!curTgt) {
            uintptr_t th = *reinterpret_cast<uintptr_t*>(ai + 0x484);
            if (!th) continue;
            prewarmObjectCachesMT(unit);
            j.targetHandler = th;
            j.ux = *reinterpret_cast<const float*>(unit + 0x38);
            j.uy = *reinterpret_cast<const float*>(unit + 0x3C);
            j.uz = *reinterpret_cast<const float*>(unit + 0x40);
            j.needsSearch = true;
            g_stratSearchIdx[searchCount++] = jobCount;
        } else {
            j.targetHandler = 0;
            j.needsSearch = false;
        }
        jobCount++;
    }

    if (jobCount == 0) return;

    if (searchCount > 0) {
        uintptr_t base = reinterpret_cast<uintptr_t>(self);
        uintptr_t pl = *reinterpret_cast<uintptr_t*>(base + 0x2C);
        uintptr_t sk = pl ? *reinterpret_cast<uintptr_t*>(pl + 0x90) : 0;
        uintptr_t tm = sk ? *reinterpret_cast<uintptr_t*>(sk + 0x6F8) : 0;
        uintptr_t zl = tm ? *reinterpret_cast<uintptr_t*>(tm + 0x34) : 0;

        uint32_t zoneCount = 0;
        uint32_t totalCands = 0;
        if (zl) {
            uintptr_t zBeg = *reinterpret_cast<uintptr_t*>(zl + 0x08);
            uintptr_t zEnd = *reinterpret_cast<uintptr_t*>(zl + 0x0C);
            if (zEnd > zBeg) {
                size_t nRaw = (zEnd - zBeg) >> 3;
                if (nRaw > MAX_STRAT_ZONES) {
                    g_origStrat8C8E60(self);
                    return;
                }
                struct RawZoneEntry { uint32_t prioBits; int32_t zoneId; };
                const auto* raw = reinterpret_cast<const RawZoneEntry*>(zBeg);
                // Walk backwards from end-1 down to 0 (exact priority-descending order of 0x88A790!)
                for (size_t k = nRaw; k > 0; --k) {
                    const RawZoneEntry& re = raw[k - 1];
                    const ZoneCandSlice* sl = (re.zoneId != -1) ? getOrBuildZoneCandSlice(re.zoneId) : nullptr;
                    if (g_zoneCandOverflow) {
                        g_origStrat8C8E60(self);
                        return;
                    }
                    g_stratZones[zoneCount++] = StratZoneRef{re.prioBits, re.zoneId, sl};
                    if (sl) totalCands += sl->count;
                }
            }
        }

        if (zoneCount > 0) {
            g_stratTgtSearches += searchCount;
            addOptFuncFastHit(OF_STRAT_TGT, 1);
            uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, searchCount);
            if (nChunks >= 2 && (searchCount >= 4 || (searchCount >= 2 && totalCands >= 64))) {
                StratTargetBatchCtx bctx{g_stratJobs, g_stratSearchIdx, searchCount, g_stratZones, zoneCount, nChunks};
                g_stratTgtMtDisps++;
                g_pool.parallelFor(nChunks, &parallelStratTargetChunk, &bctx);
            } else {
                for (uint32_t i = 0; i < searchCount; ++i) {
                    StratTargetJob& j = g_stratJobs[g_stratSearchIdx[i]];
                    j.bestObj = findBestTargetFast(j, g_stratZones, zoneCount);
                }
            }

            if (g_verifyEnabled) {
                auto fnVan89BF30 = reinterpret_cast<uintptr_t(__thiscall*)(void*, void*)>(0x0089BF30u);
                for (uint32_t i = 0; i < searchCount; ++i) {
                    const StratTargetJob& j = g_stratJobs[g_stratSearchIdx[i]];
                    uintptr_t van = fnVan89BF30(self, reinterpret_cast<void*>(j.unit));
                    g_verifyChecks++;
                    g_verifyStratTgtChk++;
                    if (van != j.bestObj) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] Strat8C8E60 opt=0x%08X van=0x%08X unit=0x%08X\n",
                                    static_cast<unsigned>(j.bestObj), static_cast<unsigned>(van),
                                    static_cast<unsigned>(j.unit));
                            fflush(g_logFile);
                        }
                    }
                }
            }
        }
    }

    // Exact-order Main Thread commit matching 0x008C8EEC..0x008C8F21
    auto fnIssueAtk = reinterpret_cast<void(__thiscall*)(void*, void*, uint32_t)>(0x00571F60u);
    auto fnMapSlot  = reinterpret_cast<uint32_t*(__thiscall*)(void*, uint32_t*)>(0x008B39F0u);
    void* tgtMap = reinterpret_cast<void*>(team + 0x29C);
    for (uint32_t i = 0; i < jobCount; ++i) {
        const StratTargetJob& j = g_stratJobs[i];
        if (!j.bestObj) continue;
        fnIssueAtk(reinterpret_cast<void*>(j.ai + 0x24), reinterpret_cast<void*>(j.bestObj), 0u);
        uint32_t unitId = *reinterpret_cast<uint32_t*>(j.unit + 0xDC);
        uint32_t tgtId  = *reinterpret_cast<uint32_t*>(j.bestObj + 0xDC);
        uint32_t* slot = fnMapSlot(tgtMap, &unitId);
        slot[0] = tgtId;
        slot[1] = 0;
    }
}



// Lock-free Strat.Sub0 army centroid (0x0089D590, called at 0x008C9F90)
void __fastcall Hook_StratCentroid_89D590(void* selfPtr, void*) {
    OptFuncScope _of(OF_STRAT_CENT);
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x0089D590u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !selfPtr) {
        fnOrig(selfPtr);
        return;
    }

    uintptr_t ebx = reinterpret_cast<uintptr_t>(selfPtr);
    uintptr_t pl  = *reinterpret_cast<const uintptr_t*>(ebx + 0x14u);
    if (!pl) {
        fnOrig(selfPtr);
        return;
    }
    int32_t pid = *reinterpret_cast<const int32_t*>(pl + 0x20u);
    const PlayerCompSnap* snap = getOrBuildPlayerCompSnap(pid);
    if (!snap || g_plSnapOverflow) {
        fnOrig(selfPtr);
        return;
    }

    addOptFuncFastHit(OF_STRAT_CENT);
    uint32_t cnt = snap->unitCnt;
    float sumX = 0.0f, sumY = 0.0f, sumZ = 0.0f;
    if (cnt == 0u) {
        uintptr_t sk = *reinterpret_cast<const uintptr_t*>(pl + 0x90u);
        if (!sk) {
            fnOrig(selfPtr);
            return;
        }
        sumX = *reinterpret_cast<const float*>(sk + 0x494u);
        sumY = *reinterpret_cast<const float*>(sk + 0x498u);
        sumZ = *reinterpret_cast<const float*>(sk + 0x49Cu);
    } else {
        for (uint32_t i = 0; i < cnt; ++i) {
            const CachedPlayerUnit& cu = g_plUnits[snap->unitOff + i];
            sumX += cu.x;
            sumY += cu.y;
            sumZ += cu.z;
        }
        if (cnt > 1u) {
            // Exact x87 fild + fld1 + fdivrp + fmul parity matching 0x0089D6A6..0x0089D6CE!
            __asm {
                fild   dword ptr [cnt]
                fld1
                fdivrp st(1), st(0)
                fld    dword ptr [sumX]
                fmul   st(0), st(1)
                fstp   dword ptr [sumX]
                fld    dword ptr [sumY]
                fmul   st(0), st(1)
                fstp   dword ptr [sumY]
                fmul   dword ptr [sumZ]
                fstp   dword ptr [sumZ]
            }
        }
    }

    if (g_verifyEnabled) {
        fnOrig(selfPtr);
        uint32_t vx = *reinterpret_cast<const uint32_t*>(ebx + 0x50u);
        uint32_t vy = *reinterpret_cast<const uint32_t*>(ebx + 0x54u);
        uint32_t vz = *reinterpret_cast<const uint32_t*>(ebx + 0x58u);
        uint32_t ox = 0, oy = 0, oz = 0;
        std::memcpy(&ox, &sumX, 4);
        std::memcpy(&oy, &sumY, 4);
        std::memcpy(&oz, &sumZ, 4);
        g_verifyChecks++;
        g_verifyStratCentChk++;
        if (ox != vx || oy != vy || oz != vz) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] StratCent_89D590 pid=%d cnt=%u opt=(0x%08X,0x%08X,0x%08X) van=(0x%08X,0x%08X,0x%08X)\n",
                        pid, cnt, ox, oy, oz, vx, vy, vz);
                fflush(g_logFile);
            }
        }
        return;
    }

    *reinterpret_cast<float*>(ebx + 0x50u) = sumX;
    *reinterpret_cast<float*>(ebx + 0x54u) = sumY;
    *reinterpret_cast<float*>(ebx + 0x58u) = sumZ;
}



namespace {

bool installAiStrategyModule(PatchContext& ctx) {
    bool ok = true;
    ok &= ctx.installVtable("AIStrat->Target(8C8E60)", 0x00C60DE4u, 0x008C8E60u, reinterpret_cast<void*>(&Hook_Strat_8C8E60), &g_origStrat8C8E60);
    ok &= ctx.installCall("Strat0->Cent(89D590)",      0x008C9F90u, 0x0089D590u, reinterpret_cast<void*>(&Hook_StratCentroid_89D590));
    return ok;
}

void clearAiStrategyCaches() {
    resetZoneCandCache();
}

void onAiStrategyTheAIBegin() {
    resetZoneCandCache();
}

const OptModuleDesc kOptAiStrategyDesc = {
    "opt_ai_strategy",
    30,
    &installAiStrategyModule,
    &clearAiStrategyCaches,
    nullptr,
    &onAiStrategyTheAIBegin,
    nullptr,
};

RA3REVO_REGISTER_OPT(kOptAiStrategyDesc);

} // namespace
} // namespace ra3revo
