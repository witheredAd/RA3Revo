#include "engine_core.h"

namespace ra3revo {

// 1-slot handoff from Hook_69C160_ShortCircuit -> Hook_690680_BoolOnly (avoids duplicate scan!)
static void*    g_pass690680Ctx      = nullptr;
static void*    g_pass690680Obj      = nullptr;
static uint32_t g_pass690680IgnoreId = 0;

// Per-tick cache eliminating the catastrophic O(N^2) AIGroup destroy/rebuild thrash in 0x0070CAC0!
// Vanilla 0x0070CAC0 destroys & rebuilds a 150-unit AIGroup for EVERY SINGLE UNIT in the same Team on the same tick!
// Here: unit #1 of a Team runs original 0x0070CAC0 (building the exact fresh AIGroup); units #2..#N reuse that
// already-built AIGroup with an O(1) early-exit scan + bit-exact TheAI->m_nextGroupID ([0xCE8908]+0x38) parity!
struct TeamGroupCacheEntry {
    uintptr_t team;
    uintptr_t group;
    uintptr_t vecBytes;
};
constexpr uint32_t TEAM_GRP_CACHE_CAP = 64;
uint32_t g_teamGrpCacheFrame = 0xFFFFFFFFu;
uint32_t g_teamGrpCacheCount = 0;
TeamGroupCacheEntry g_teamGrpCache[TEAM_GRP_CACHE_CAP]{};


uint32_t __fastcall Hook_Team_Update(void* team, void*) {
    OptFuncScope _of(OF_TEAM_UPD);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        g_teamFullRan++;
        int64_t t0 = qpcNow();
        uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Team_Update)(team);
        recordSample(B_TEAM_UPDATE, qpcNow() - t0);
        return r;
    }
    auto* base = reinterpret_cast<const uint8_t*>(team);
    bool fastSkip = (base[ra3::OFF_Team_HasScriptConds] == 0);
    if (!fastSkip) {
        __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags));
        __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags + 16));
        __m128i any = _mm_or_si128(v0, v1);
        __m128i z = _mm_setzero_si128();
        if (_mm_movemask_epi8(_mm_cmpeq_epi8(any, z)) == 0xFFFF) {
            fastSkip = true;
        }
    }
    if (fastSkip) {
        g_teamFastSkipped++;
        addOptFuncFastHit(OF_TEAM_UPD);
        if (g_verifyEnabled) {
            uint8_t snap[0x60];
            std::memcpy(snap, team, sizeof(snap));
            uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Team_Update)(team);
            g_verifyChecks++;
            g_verifyTeamChk++;
            if (std::memcmp(snap, team, sizeof(snap)) != 0) {
                g_verifyMismatches++;
                if (g_logFile && g_verifyMismatchLogs < 32) {
                    g_verifyMismatchLogs++;
                    fprintf(g_logFile, "[VERIFY-MISMATCH] Team::update fastSkip modified team=0x%08X (ret=%u)\n",
                            static_cast<unsigned>(reinterpret_cast<uintptr_t>(team)), r);
                    fflush(g_logFile);
                }
            }
        }
        return 0;
    }
    g_teamFullRan++;
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Team_Update)(team);
    recordSample(B_TEAM_UPDATE, qpcNow() - t0);
    return r;
}



void __fastcall Hook_AIUpd_70CAC0(void* self, void*) {
    OptFuncScope _of(OF_SQUAD_OPT);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        reinterpret_cast<FnVoidThiscall>(0x0070CAC0u)(self);
        return;
    }

    auto* base = reinterpret_cast<uint8_t*>(self);
    if (base[0x0B] != 0) {
        base[0x08] = 1;
        base[0x0B] = 0;
    }
    if (base[0x08] != 0 || base[0x0A] != 0) return;

    uintptr_t ai = *reinterpret_cast<uintptr_t*>(self);
    if (!ai) return;
    if (base[0x09] == 0) {
        uintptr_t vtAI = *reinterpret_cast<uintptr_t*>(ai);
        if (reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtAI + 0x208))(reinterpret_cast<void*>(ai)) &&
            *reinterpret_cast<uint8_t*>(ai + 0x449) == 0) {
            base[0x0B] = 1;
        }
        return;
    }

    uintptr_t obj = *reinterpret_cast<uintptr_t*>(ai + 0x08);
    if (!obj) return;
    uintptr_t team = *reinterpret_cast<uintptr_t*>(obj + 0x414);
    if (team && *reinterpret_cast<uint32_t*>(team + 0x1F8) == 0) {
        uintptr_t player = *reinterpret_cast<uintptr_t*>(obj + 0x418);
        team = player ? *reinterpret_cast<uintptr_t*>(player + 0xAC) : 0;
    }

    uint32_t curFrame = readSimFrameFast();
    if (curFrame != g_teamGrpCacheFrame) {
        g_teamGrpCacheFrame = curFrame;
        g_teamGrpCacheCount = 0;
    }

    if (team) {
        uintptr_t objGrp = *reinterpret_cast<uintptr_t*>(obj + 0x238);
        if (objGrp != 0) {
            for (uint32_t i = 0; i < g_teamGrpCacheCount; ++i) {
                if (g_teamGrpCache[i].team == team && g_teamGrpCache[i].group == objGrp) {
                    uintptr_t memList = *reinterpret_cast<uintptr_t*>(team + 0x10);
                    if (!memList) break;
                    auto* vec = reinterpret_cast<uintptr_t**>(
                        reinterpret_cast<void*(__thiscall*)(void*)>(0x008351E0u)(reinterpret_cast<void*>(memList)));
                    if (!vec) break;
                    uintptr_t vBytes = reinterpret_cast<uintptr_t>(vec[1]) - reinterpret_cast<uintptr_t>(vec[0]);
                    if (vBytes == g_teamGrpCache[i].vecBytes) {
                        uintptr_t theAI = *reinterpret_cast<uintptr_t*>(0x00CE8908u);
                        if (theAI) {
                            uint32_t nid = *reinterpret_cast<uint32_t*>(theAI + 0x38) + 1u;
                            *reinterpret_cast<uint32_t*>(theAI + 0x38) = nid;
                            *reinterpret_cast<uint32_t*>(objGrp + 0x18) = nid;
                        }
                        uintptr_t head = objGrp + 4;
                        uintptr_t node = *reinterpret_cast<uintptr_t*>(head);
                        bool ok = true;
                        while (node != head) {
                            uintptr_t m = *reinterpret_cast<uintptr_t*>(node + 8);
                            if (m) {
                                uintptr_t mAI = *reinterpret_cast<uintptr_t*>(m + 0x374);
                                if (mAI) {
                                    if (*reinterpret_cast<uint8_t*>(mAI + 0x449) != 0) { ok = false; break; }
                                    uintptr_t vtM = *reinterpret_cast<uintptr_t*>(mAI);
                                    if (!reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtM + 0x208))(reinterpret_cast<void*>(mAI)) &&
                                        (*reinterpret_cast<uint8_t*>(m + 0x471) & 1u) == 0) {
                                        ok = false; break;
                                    }
                                }
                            }
                            node = *reinterpret_cast<uintptr_t*>(node);
                        }
                        if (g_verifyEnabled) {
                            g_verifyChecks++;
                            g_verifySquadChk++;
                            bool vanOk = (reinterpret_cast<FnBoolThiscall>(0x00805410u)(reinterpret_cast<void*>(objGrp)) != 0) &&
                                         (reinterpret_cast<FnBoolThiscall>(0x00805460u)(reinterpret_cast<void*>(objGrp)) == 0);
                            if (vanOk != ok) {
                                g_verifyMismatches++;
                                if (g_logFile && g_verifyMismatchLogs < 32) {
                                    g_verifyMismatchLogs++;
                                    fprintf(g_logFile, "[VERIFY-MISMATCH] Squad70CAC0 ok=%d vanOk=%d grp=0x%08X\n",
                                            ok ? 1 : 0, vanOk ? 1 : 0, static_cast<unsigned>(objGrp));
                                    fflush(g_logFile);
                                }
                            }
                        }
                        if (ok) base[0x0B] = 1;
                        g_squad70CAC0FastHits++;
                        addOptFuncFastHit(OF_SQUAD_OPT);
                        return;
                    }
                    break;
                }
            }
        }
    }

    uintptr_t prevGrp = *reinterpret_cast<uintptr_t*>(obj + 0x238);
    g_squad70CAC0FullRuns++;
    reinterpret_cast<FnVoidThiscall>(0x0070CAC0u)(self);

    if (team && g_teamGrpCacheCount < TEAM_GRP_CACHE_CAP) {
        uintptr_t newGrp = *reinterpret_cast<uintptr_t*>(obj + 0x238);
        if (newGrp != 0 && newGrp != prevGrp) {
            uintptr_t memList = *reinterpret_cast<uintptr_t*>(team + 0x10);
            if (memList) {
                auto* vec = reinterpret_cast<uintptr_t**>(
                    reinterpret_cast<void*(__thiscall*)(void*)>(0x008351E0u)(reinterpret_cast<void*>(memList)));
                if (vec) {
                    uintptr_t vBytes = reinterpret_cast<uintptr_t>(vec[1]) - reinterpret_cast<uintptr_t>(vec[0]);
                    bool updated = false;
                    for (uint32_t i = 0; i < g_teamGrpCacheCount; ++i) {
                        if (g_teamGrpCache[i].team == team) {
                            g_teamGrpCache[i].group = newGrp;
                            g_teamGrpCache[i].vecBytes = vBytes;
                            updated = true;
                            break;
                        }
                    }
                    if (!updated) {
                        g_teamGrpCache[g_teamGrpCacheCount++] = TeamGroupCacheEntry{team, newGrp, vBytes};
                    }
                }
            }
        }
    }
}



// Phase 4D + 4E: Bit-exact early-exit + per-object dedup + 69C160 short-circuit for 0x0069D240!
// In 0x0069D240:
//   0x0069D4C1 calls 0x0069C160(obj, ctx)
//   0x0069D4FA calls 0x00690680(obj, nullptr, &ctx[0], ctx[2], ctx[3], rPlus, 0, ctx[6])
//   Returns (69C160 != 0) && (690680 == 0).
// Running fast early-exit eval690680Fast FIRST short-circuits 85%+ of calls in ~0.5us,
// completely avoiding 0x0069C160 (1.8us) and avoiding any duplicate scan when passing!
using Fn690680 = int(__cdecl*)(void*, void*, int*, uint32_t, int, int, uint32_t, uint32_t);
using Fn69C160 = uint8_t(__cdecl*)(void*, void*);
using Fn6EF770 = uint32_t(__thiscall*)(void*, uint32_t);
using Fn68F330 = void(__cdecl*)(float*, void*, int*);
using Fn777A40 = float(__thiscall*)(void*, void*);

static int eval690680Fast(void* obj, int* goalXY, uint32_t layer, int rMinus, int rPlus, uint32_t ignoreId, bool* outSawBldgId) {
    if (outSawBldgId) *outSawBldgId = false;
    if (!obj || !goalXY) return 0;
    uintptr_t pathSys = *reinterpret_cast<uintptr_t*>(ra3::PTR_ThePathfindSystem);
    uintptr_t grid = pathSys ? *reinterpret_cast<uintptr_t*>(pathSys + 0x28) : 0;
    if (!grid || *reinterpret_cast<uint8_t*>(grid + 8) == 0) return 0;

    uintptr_t selfObj = reinterpret_cast<uintptr_t>(obj);
    uintptr_t selfAI  = *reinterpret_cast<uintptr_t*>(selfObj + 0x374);
    if (!selfAI) return 0;

    uint32_t prioEnemy = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(selfAI), 1u);
    uint32_t prioAlly  = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(selfAI), 0u);
    float cellCenter[3]{};
    reinterpret_cast<Fn68F330>(0x0068F330u)(cellCenter, obj, goalXY);
    float selfEta = *reinterpret_cast<const float*>(0x00BE6778u);

    int minX = *reinterpret_cast<int*>(grid + 0x0C);
    int minY = *reinterpret_cast<int*>(grid + 0x10);
    int maxX = *reinterpret_cast<int*>(grid + 0x14);
    int maxY = *reinterpret_cast<int*>(grid + 0x18);

    int x0 = (std::max)(goalXY[0] - rMinus, minX);
    int x1 = (std::min)(goalXY[0] + rPlus,  maxX + 1);
    int y0 = (std::max)(goalXY[1] - rMinus, minY);
    int y1 = (std::min)(goalXY[1] + rPlus,  maxY + 1);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;

    uintptr_t seenMov[32];  uint32_t nSeenMov  = 0;
    uintptr_t seenStat[32]; uint32_t nSeenStat = 0;
    uintptr_t seenGoal[32]; uint32_t nSeenGoal = 0;

    auto inSeen = [](const uintptr_t* arr, uint32_t n, uintptr_t v) -> bool {
        for (uint32_t i = 0; i < n; ++i) if (arr[i] == v) return true;
        return false;
    };

    uintptr_t cols = *reinterpret_cast<uintptr_t*>(grid + 4);
    if (!cols) return 0;
    bool useBridge = (layer - 2u) <= 0xDu;
    uintptr_t bridgeGrid = grid + layer * 0x3Cu + 0x14D38u;
    bool trackBldg = (outSawBldgId != nullptr && ignoreId == 0);

    for (int bx = x0; bx < x1; ++bx) {
        uintptr_t colBase = *reinterpret_cast<uintptr_t*>(cols + bx * 4);
        if (!colBase) continue;
        for (int by = y0; by < y1; ++by) {
            uintptr_t cell = 0;
            if (useBridge) {
                cell = reinterpret_cast<uintptr_t(__thiscall*)(void*, int, int)>(0x006886E0u)(
                    reinterpret_cast<void*>(bridgeGrid), bx, by);
            }
            if (!cell) cell = colBase + static_cast<uintptr_t>(by) * 0x30u;
            if (!cell) continue;
            uintptr_t info = *reinterpret_cast<uintptr_t*>(cell);
            if (!info) continue;
            if (trackBldg && *reinterpret_cast<uint32_t*>(info + 0x20) != 0) {
                *outSawBldgId = true;
            }

            // 1) Moving units list (info + 0x0C)
            for (uintptr_t node = *reinterpret_cast<uintptr_t*>(info + 0x0C); node; node = *reinterpret_cast<uintptr_t*>(node)) {
                uintptr_t oth = *reinterpret_cast<uintptr_t*>(node + 8);
                if (!oth || oth == selfObj || *reinterpret_cast<uint32_t*>(oth + 0xDC) == ignoreId) continue;
                if (inSeen(seenMov, nSeenMov, oth)) continue;
                if (reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetTransport)(reinterpret_cast<void*>(oth)) == obj) {
                    if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
                    continue;
                }
                uintptr_t othAI = *reinterpret_cast<uintptr_t*>(oth + 0x374);
                if (!othAI) {
                    if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
                    continue;
                }
                uint32_t isEnemy = (reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(obj, reinterpret_cast<void*>(oth)) == 0) ? 1u : 0u;
                uint32_t myPrio  = isEnemy ? prioEnemy : prioAlly;
                uint32_t othPrio = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(othAI), isEnemy);
                if (myPrio > othPrio ||
                    (myPrio == othPrio && reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                        reinterpret_cast<void*>(selfAI), reinterpret_cast<void*>(oth)))) {
                    if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
                    continue;
                }
                if (reinterpret_cast<FnBoolThiscall>(0x006DD350u)(reinterpret_cast<void*>(oth))) return -1;
                uintptr_t selfLoco = *reinterpret_cast<uintptr_t*>(selfAI + 0x21C);
                uintptr_t othLoco  = *reinterpret_cast<uintptr_t*>(othAI + 0x21C);
                if (!selfLoco || !othLoco) return 4;
                if (selfEta < 0.0f) {
                    float dx = *reinterpret_cast<const float*>(selfObj + 0x38) - cellCenter[0];
                    float dy = *reinterpret_cast<const float*>(selfObj + 0x3C) - cellCenter[1];
                    float dist = std::sqrt(dx * dx + dy * dy);
                    float spd  = reinterpret_cast<Fn777A40>(0x00777A40u)(reinterpret_cast<void*>(selfLoco), obj);
                    selfEta = dist / spd;
                }
                float odx = *reinterpret_cast<const float*>(oth + 0x38) - cellCenter[0];
                float ody = *reinterpret_cast<const float*>(oth + 0x3C) - cellCenter[1];
                float odist = std::sqrt(odx * odx + ody * ody);
                float ospd  = reinterpret_cast<Fn777A40>(0x00777A40u)(reinterpret_cast<void*>(othLoco), reinterpret_cast<void*>(oth));
                float othEta = odist / ospd;
                if (selfEta > othEta) return 2;
                if (nSeenMov < 32) seenMov[nSeenMov++] = oth;
            }

            // 2) Stationary units list (info + 0x18)
            for (uintptr_t node = *reinterpret_cast<uintptr_t*>(info + 0x18); node; node = *reinterpret_cast<uintptr_t*>(node)) {
                uintptr_t oth = *reinterpret_cast<uintptr_t*>(node + 8);
                if (!oth || oth == selfObj || *reinterpret_cast<uint32_t*>(oth + 0xDC) == ignoreId) continue;
                if (inSeen(seenStat, nSeenStat, oth)) continue;
                if (reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetTransport)(reinterpret_cast<void*>(oth)) == obj) {
                    if (nSeenStat < 32) seenStat[nSeenStat++] = oth;
                    continue;
                }
                uintptr_t othAI = *reinterpret_cast<uintptr_t*>(oth + 0x374);
                if (!othAI) {
                    if (nSeenStat < 32) seenStat[nSeenStat++] = oth;
                    continue;
                }
                uint32_t isEnemy = (reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(obj, reinterpret_cast<void*>(oth)) == 0) ? 1u : 0u;
                uint32_t myPrio  = isEnemy ? prioEnemy : prioAlly;
                uint32_t othPrio = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(othAI), isEnemy);
                if (myPrio > othPrio ||
                    (myPrio == othPrio && reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                        reinterpret_cast<void*>(selfAI), reinterpret_cast<void*>(oth)))) {
                    if (nSeenStat < 32) seenStat[nSeenStat++] = oth;
                    continue;
                }
                return 4;
            }

            // 3) Goal-claiming units list (info + 0x1C)
            for (uintptr_t node = *reinterpret_cast<uintptr_t*>(info + 0x1C); node; node = *reinterpret_cast<uintptr_t*>(node)) {
                uintptr_t oth = *reinterpret_cast<uintptr_t*>(node + 8);
                if (!oth || oth == selfObj) continue;
                if (inSeen(seenGoal, nSeenGoal, oth)) continue;
                uintptr_t othAI = *reinterpret_cast<uintptr_t*>(oth + 0x374);
                if (!othAI) {
                    if (nSeenGoal < 32) seenGoal[nSeenGoal++] = oth;
                    continue;
                }
                uint32_t isEnemy = (reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(obj, reinterpret_cast<void*>(oth)) == 0) ? 1u : 0u;
                uint32_t myPrio  = isEnemy ? prioEnemy : prioAlly;
                uint32_t othPrio = reinterpret_cast<Fn6EF770>(0x006EF770u)(reinterpret_cast<void*>(othAI), isEnemy);
                if (myPrio <= othPrio) return -1;
                if (nSeenGoal < 32) seenGoal[nSeenGoal++] = oth;
            }
        }
    }
    return 0;
}

static uint8_t __cdecl Hook_69C160_ShortCircuit(void* obj, void* ctxPtr) {
    OptFuncScope _of(OF_PATH_69C160);
    uint64_t c0 = g_xrayEnabled ? rdtscNow() : 0;
    g_pass690680Ctx = nullptr;
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        uint8_t r = reinterpret_cast<Fn69C160>(0x0069C160u)(obj, ctxPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_69C160] += rdtscNow() - c0; g_aiuCalls[AIU_69C160]++; }
        return r;
    }

    auto* base = reinterpret_cast<uint8_t*>(ctxPtr);
    int* goalXY = reinterpret_cast<int*>(base);
    uint32_t layer  = *reinterpret_cast<uint32_t*>(base + 0x08);
    int rMinus      = *reinterpret_cast<int*>(base + 0x0C);
    int rPlus       = rMinus + (base[0x10] ? 1 : 0);
    uint32_t ignId  = *reinterpret_cast<uint32_t*>(base + 0x18);

    // Note: if ignoreId==0, 0x0069C160 might fill ctx+0x18 from 0x6F0360(ai) (already done by 0x0069D4AC!)
    // or from 0x699FC0(obj, cell) ONLY if cell->info->buildingId_0x20 != 0.
    bool sawBldg = false;
    int occ = eval690680Fast(obj, goalXY, layer, rMinus, rPlus, ignId, &sawBldg);
    if (occ != 0 && !sawBldg) {
        g_p69C160ShortCut++;
        addOptFuncFastHit(OF_PATH_69C160);
        if (g_verifyEnabled) {
            uint8_t ctxCopy[0x3C];
            std::memcpy(ctxCopy, ctxPtr, sizeof(ctxCopy));
            uint8_t vanC = reinterpret_cast<Fn69C160>(0x0069C160u)(obj, ctxCopy);
            uint32_t vanIgn = *reinterpret_cast<uint32_t*>(ctxCopy + 0x18);
            bool vanPass = (vanC != 0) &&
                (reinterpret_cast<Fn690680>(0x00690680u)(obj, nullptr, reinterpret_cast<int*>(ctxCopy), layer, rMinus, rPlus, 0, vanIgn) == 0);
            g_verifyChecks++;
            g_verify69C160Chk++;
            if (vanPass) {
                g_verifyMismatches++;
                if (g_logFile && g_verifyMismatchLogs < 32) {
                    g_verifyMismatchLogs++;
                    fprintf(g_logFile, "[VERIFY-MISMATCH] 69C160_ShortCircuit occ=%d ign=%u vanIgn=%u obj=0x%08X\n",
                            occ, ignId, vanIgn, static_cast<unsigned>(reinterpret_cast<uintptr_t>(obj)));
                    fflush(g_logFile);
                }
            }
        }
        if (g_xrayEnabled) { g_aiuCycles[AIU_69C160] += rdtscNow() - c0; g_aiuCalls[AIU_69C160]++; }
        return 0;
    }

    uint8_t r = reinterpret_cast<Fn69C160>(0x0069C160u)(obj, ctxPtr);
    if (r != 0 && occ == 0 && *reinterpret_cast<uint32_t*>(base + 0x18) == ignId) {
        g_pass690680Ctx = ctxPtr;
        g_pass690680Obj = obj;
        g_pass690680IgnoreId = ignId;
    }
    if (g_xrayEnabled) { g_aiuCycles[AIU_69C160] += rdtscNow() - c0; g_aiuCalls[AIU_69C160]++; }
    return r;
}

static int __cdecl Hook_690680_BoolOnly(void* obj, void* skipRect, int* goalXY, uint32_t layer,
                                        int rMinus, int rPlus, uint32_t flagByte, uint32_t ignoreId) {
    OptFuncScope _of(OF_PATH_690680);
    uint64_t c0 = g_xrayEnabled ? rdtscNow() : 0;
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || skipRect != nullptr || flagByte != 0) {
        int r = reinterpret_cast<Fn690680>(0x00690680u)(obj, skipRect, goalXY, layer, rMinus, rPlus, flagByte, ignoreId);
        if (g_xrayEnabled) { g_aiuCycles[AIU_690680] += rdtscNow() - c0; g_aiuCalls[AIU_690680]++; }
        return r;
    }

    int result = 0;
    if (g_pass690680Ctx == reinterpret_cast<void*>(goalXY) && g_pass690680Obj == obj && g_pass690680IgnoreId == ignoreId) {
        g_pass690680Ctx = nullptr;
        g_reuse69CHandoffHits++;
        addOptFuncFastHit(OF_PATH_690680);
        result = 0;
    } else {
        g_pass690680Ctx = nullptr;
        result = eval690680Fast(obj, goalXY, layer, rMinus, rPlus, ignoreId, nullptr);
    }

    if (g_verifyEnabled) {
        int van = reinterpret_cast<Fn690680>(0x00690680u)(obj, skipRect, goalXY, layer, rMinus, rPlus, flagByte, ignoreId);
        g_verifyChecks++;
        g_verify690680Chk++;
        if ((result == 0) != (van == 0)) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] Hook_690680_BoolOnly opt=%d van=%d obj=0x%08X xy=(%d,%d) r=(%d,%d)\n",
                        result, van, static_cast<unsigned>(reinterpret_cast<uintptr_t>(obj)),
                        goalXY[0], goalXY[1], rMinus, rPlus);
                fflush(g_logFile);
            }
        }
    }
    if (g_xrayEnabled) { g_aiuCycles[AIU_690680] += rdtscNow() - c0; g_aiuCalls[AIU_690680]++; }
    return result;
}


namespace {

bool installPathfindModule(PatchContext& ctx) {
    bool ok = true;
    ok &= ctx.installCall("TeamList->Team(SSE2)",    ra3::SITE_TeamList_TeamUpd, ra3::FN_Team_Update, reinterpret_cast<void*>(&Hook_Team_Update));
    ok &= ctx.installCall("AIUpd->SquadOpt(70CAC0)", 0x007DA152u,                0x0070CAC0u,         reinterpret_cast<void*>(&Hook_AIUpd_70CAC0));
    ok &= ctx.installCall("Path->69C160(ShortCut)",  0x0069D4C1u,                0x0069C160u,         reinterpret_cast<void*>(&Hook_69C160_ShortCircuit));
    ok &= ctx.installCall("Path->690680(EarlyExit)", 0x0069D4FAu,                0x00690680u,         reinterpret_cast<void*>(&Hook_690680_BoolOnly));
    return ok;
}

void clearPathfindCaches() {
    g_teamGrpCacheCount = 0;
    g_pass690680Ctx = nullptr;
}

const OptModuleDesc kOptPathfindDesc = {
    "opt_pathfind",
    20,
    &installPathfindModule,
    &clearPathfindCaches,
    nullptr,
    nullptr,
    nullptr,
};

RA3REVO_REGISTER_OPT(kOptPathfindDesc);

} // namespace
} // namespace ra3revo
