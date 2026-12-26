#include "engine_core.h"
#include "shared_ai.h"

namespace ra3revo {

// Phase 5B: 100% Bit-Exact Per-Tick Enemy Composition Cache for AIBuildMgr (0x008939C0)
//   Vanilla 0x008C4FB0 calls 0x008939C0 once per buildable template in queue; EVERY call
//   re-walks every enemy player's 0x0D & 0x2E RB-trees and locks global 0xCD8D80 thousands of times,
//   even though myArmyComp, enemyUnitsComp, and enemyStructsComp are 100% template-independent!
//   Here:
//     1. Lock-free Per-Tick PlayerUnitCache (0x0D units + pre-aggregated 0x2E struct histograms)
//        shared across ALL 5-7 AI players (ZERO 0xCD8D80 mutex locks!).
//     2. Per-Tick SkirmishCompCache builds myArmyComp + enemyUnitsComp + enemyStructsComp ONCE per
//        AI player, reused across all templates scored this tick, and destroyed at end of TheAI::update!
// ---------------------------------------------------------------------------
struct Ra3UnitComp {
    uint32_t  pad0;
    uintptr_t left;
    uintptr_t right;
    uintptr_t root;
    uint32_t  color;
    uint32_t  size;

    void init() {
        pad0 = 0;
        uintptr_t sent = reinterpret_cast<uintptr_t>(&left);
        left = sent;
        right = sent;
        root = 0;
        color = 0;
        size = 0;
    }
    void destroy() {
        if (root) {
            reinterpret_cast<void(__thiscall*)(void*, uintptr_t)>(0x005C7050u)(this, root);
        }
        init();
    }
    void addId(uint32_t tid, uint32_t count) {
        auto fnOpIdx = reinterpret_cast<uint32_t*(__thiscall*)(void*, const uint32_t*)>(0x0053CB30u);
        uint32_t* slot = fnOpIdx(this, &tid);
        *slot += count;
    }
};


constexpr uint32_t MAX_PL_CACHE_SLOTS  = 32;

CachedPlayerUnit       g_plUnits[MAX_PL_UNIT_CACHE];
uint32_t               g_plUnitCnt = 0;
CachedPlayerStructHist g_plStructs[MAX_PL_STRUCT_HIST];
uint32_t               g_plStructCnt = 0;
PlayerCompSnap         g_plSnaps[MAX_PL_CACHE_SLOTS]{};
uint32_t               g_plSnapCount = 0;
uint32_t               g_plSnapGen   = 1;
bool                   g_plSnapOverflow = false;

struct SkirmishCompEntry {
    uintptr_t   skirmishAI;
    bool        valid;
    Ra3UnitComp myArmy;
    Ra3UnitComp enemyUnits;
    Ra3UnitComp enemyStructs;
};
constexpr uint32_t MAX_SKIRMISH_COMPS = 16;
SkirmishCompEntry g_skirmishComps[MAX_SKIRMISH_COMPS]{};
uint32_t          g_skirmishCompCount = 0;

struct PwrAdvCacheEntry {
    int32_t   myPlayerId;
    int32_t   enemyPlayerId;
    uintptr_t paramsPtr;
    float     scoreA;
    float     scoreB;
};
constexpr uint32_t MAX_PWRADV_CACHE = 256;
PwrAdvCacheEntry g_pwrAdvCache[MAX_PWRADV_CACHE]{};
uint32_t         g_pwrAdvCacheCount = 0;

// ---------------------------------------------------------------------------
// Phase 6A-2: 100% Bit-Exact Per-Tick Player 0x0F Template-Bucketed Cache
//             for AIHasObjectHeuristic (0x0089B9F0, slot 0x00C5E8E8)
// ---------------------------------------------------------------------------
struct Cached0FObj {
    uintptr_t obj;
    uint8_t   layerBit; // 1 = underwater, 2 = above water
    uint8_t   pad[3];
};
struct Cached0FBucket {
    uintptr_t ctrlPlayer;
    uintptr_t tmplPtr;
    uint32_t  objOff;
    uint32_t  objCnt;
    uint8_t   layerMaskUnion;
    uint8_t   pad[3];
};
struct Player0FSnap {
    int32_t  playerId;
    uint32_t bktOff;
    uint32_t bktCnt;
    uint32_t gen;
};
struct HasObjMemoEntry {
    uintptr_t paramsPtr;
    uintptr_t myPlayer;
    uint32_t  wantLayerMask;
    uint8_t   invert;
    uint8_t   matched;
    uint8_t   pad[2];
    uint8_t   filterBytes[0x70];
};

constexpr uint32_t MAX_0F_OBJS     = 32768;
constexpr uint32_t MAX_0F_BUCKETS  = 4096;
constexpr uint32_t MAX_0F_MEMO     = 512;

Cached0FObj     g_0fObjs[MAX_0F_OBJS];
uint32_t        g_0fObjCnt = 0;
Cached0FBucket  g_0fBkts[MAX_0F_BUCKETS];
uint32_t        g_0fBktCnt = 0;
Player0FSnap    g_0fSnaps[MAX_PL_CACHE_SLOTS]{};
uint32_t        g_0fSnapCnt = 0;
bool            g_0fOverflow = false;
HasObjMemoEntry g_hasObjMemo[MAX_0F_MEMO]{};
uint32_t        g_hasObjMemoCnt = 0;

struct Temp0FItem {
    uintptr_t obj;
    uintptr_t ctrlPlayer;
    uintptr_t tmplPtr;
    uint8_t   layerBit;
    uint8_t   pad[3];
};
Temp0FItem g_tmp0F[MAX_0F_OBJS];

inline void clearBldScoreCaches() {
    for (uint32_t i = 0; i < g_skirmishCompCount; ++i) {
        if (g_skirmishComps[i].valid) {
            g_skirmishComps[i].myArmy.destroy();
            g_skirmishComps[i].enemyUnits.destroy();
            g_skirmishComps[i].enemyStructs.destroy();
            g_skirmishComps[i].valid = false;
        }
    }
    g_skirmishCompCount = 0;
    g_pwrAdvCacheCount = 0;
    g_0fObjCnt = 0;
    g_0fBktCnt = 0;
    g_0fSnapCnt = 0;
    g_0fOverflow = false;
    g_hasObjMemoCnt = 0;
    g_plUnitCnt = 0;
    g_plStructCnt = 0;
    g_plSnapCount = 0;
    g_plSnapOverflow = false;
    g_plSnapGen++;
    if (g_plSnapGen == 0) g_plSnapGen = 1;
}

inline uint32_t readTmplId(uintptr_t tmpl) {
    uintptr_t p14 = *reinterpret_cast<uintptr_t*>(tmpl + 0x14);
    uintptr_t p0  = *reinterpret_cast<uintptr_t*>(p14);
    return *reinterpret_cast<uint32_t*>(p0 + 4);
}

const PlayerCompSnap* getOrBuildPlayerCompSnap(int32_t playerId) {
    for (uint32_t i = 0; i < g_plSnapCount; ++i) {
        if (g_plSnaps[i].playerId == playerId && g_plSnaps[i].gen == g_plSnapGen) {
            g_reuseCompSnapHits++;
            return &g_plSnaps[i];
        }
    }
    if (g_plSnapCount >= MAX_PL_CACHE_SLOTS) {
        g_plSnapOverflow = true;
        return nullptr;
    }
    g_reuseCompSnapBuilds++;

    uintptr_t partMgr   = *reinterpret_cast<uintptr_t*>(0x00CD8D08u);
    uintptr_t gameLogic = *reinterpret_cast<uintptr_t*>(ra3::PTR_TheGameLogic);
    if (!partMgr || !gameLogic) return nullptr;

    auto fnGetSet = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
    auto fnNextNd = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);

    uint32_t uStart = g_plUnitCnt;
    uintptr_t uSet = fnGetSet(reinterpret_cast<void*>(partMgr), playerId, 0x0Du);
    if (uSet) {
        uintptr_t sent = uSet + 4;
        uintptr_t node = *reinterpret_cast<uintptr_t*>(uSet + 8);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj && (*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) == 0) {
                    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                    if (tmpl) {
                        if (g_plUnitCnt < MAX_PL_UNIT_CACHE) {
                            CachedPlayerUnit& cu = g_plUnits[g_plUnitCnt++];
                            cu.obj    = obj;
                            cu.tmplId = readTmplId(tmpl);
                            cu.x = *reinterpret_cast<const float*>(obj + 0x38);
                            cu.y = *reinterpret_cast<const float*>(obj + 0x3C);
                            cu.z = *reinterpret_cast<const float*>(obj + 0x40);
                        } else {
                            g_plSnapOverflow = true;
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    uint32_t sStart = g_plStructCnt;
    uintptr_t sSet = fnGetSet(reinterpret_cast<void*>(partMgr), playerId, 0x2Eu);
    if (sSet) {
        uintptr_t sent = sSet + 4;
        uintptr_t node = *reinterpret_cast<uintptr_t*>(sSet + 8);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj) {
                    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                    if (tmpl) {
                        uint32_t tid = readTmplId(tmpl);
                        uint32_t aliveInc = ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) == 0) ? 1u : 0u;
                        bool found = false;
                        for (uint32_t k = sStart; k < g_plStructCnt; ++k) {
                            if (g_plStructs[k].tmplId == tid) {
                                g_plStructs[k].count++;
                                g_plStructs[k].countAlive += aliveInc;
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            if (g_plStructCnt < MAX_PL_STRUCT_HIST) {
                                g_plStructs[g_plStructCnt++] = CachedPlayerStructHist{tid, 1u, aliveInc};
                            } else {
                                g_plSnapOverflow = true;
                            }
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    PlayerCompSnap& snap = g_plSnaps[g_plSnapCount++];
    snap.playerId  = playerId;
    snap.unitOff   = uStart;
    snap.unitCnt   = g_plUnitCnt - uStart;
    snap.structOff = sStart;
    snap.structCnt = g_plStructCnt - sStart;
    snap.gen       = g_plSnapGen;
    return &snap;
}

static SkirmishCompEntry* getOrBuildSkirmishComp(uintptr_t skirmishAI) {
    for (uint32_t i = 0; i < g_skirmishCompCount; ++i) {
        if (g_skirmishComps[i].skirmishAI == skirmishAI && g_skirmishComps[i].valid) {
            g_reuseSkirmCompHits++;
            addOptFuncFastHit(OF_BLD_SCORE);
            return &g_skirmishComps[i];
        }
    }
    if (g_skirmishCompCount >= MAX_SKIRMISH_COMPS) return nullptr;
    g_reuseSkirmCompBuilds++;

    uintptr_t ownerPl = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8A8);
    if (!ownerPl) return nullptr;
    uintptr_t armyInfo = *reinterpret_cast<uintptr_t*>(ownerPl + 0x38);
    if (!armyInfo) return nullptr;
    uintptr_t tgtMgr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x6F8);
    if (!tgtMgr) return nullptr;
    uintptr_t zoneData = *reinterpret_cast<uintptr_t*>(tgtMgr + 0x34);
    if (!zoneData) return nullptr;

    SkirmishCompEntry& e = g_skirmishComps[g_skirmishCompCount];
    e.skirmishAI = skirmishAI;
    e.myArmy.init();
    e.enemyUnits.init();
    e.enemyStructs.init();
    e.valid = true;
    g_skirmishCompCount++;

    // 1. Copy own army composition once (matches 0x893A30)
    reinterpret_cast<void(__cdecl*)(void*, const void*)>(0x0086D610u)(
        &e.myArmy, reinterpret_cast<const void*>(armyInfo + 8));

    // 2. Build enemyUnits + enemyStructs once across all enemy players (lock-free!)
    uint32_t enemyMask = *reinterpret_cast<uint32_t*>(zoneData + 0x2C);
    uintptr_t playerList = *reinterpret_cast<uintptr_t*>(ra3::PTR_ThePlayerList);
    if (enemyMask && playerList) {
        auto fnNextPl   = reinterpret_cast<uintptr_t(__thiscall*)(void*, uint32_t*)>(0x00839120u);
        auto fnFindBase = reinterpret_cast<void*(__thiscall*)(void*, void*, const float*)>(0x00893320u);
        auto fnBasePos  = reinterpret_cast<const float*(__thiscall*)(void*)>(0x00892E50u);

        uintptr_t aiDataPtr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8B0);
        uintptr_t aiData    = aiDataPtr ? *reinterpret_cast<uintptr_t*>(aiDataPtr) : 0;
        void* baseFilter    = aiData ? *reinterpret_cast<void**>(aiData + 0x17C) : nullptr;
        float threatRad     = aiData ? *reinterpret_cast<const float*>(aiData + 0x38) : 0.0f;
        float threatRadSq   = threatRad * threatRad;
        uint32_t threatWt   = aiData ? *reinterpret_cast<uint32_t*>(aiData + 0x3C) : 1u;

        while (enemyMask != 0) {
            uintptr_t ep = fnNextPl(reinterpret_cast<void*>(playerList), &enemyMask);
            if (!ep) break;
            int32_t epId = *reinterpret_cast<int32_t*>(ep + 0x20);
            const PlayerCompSnap* snap = getOrBuildPlayerCompSnap(epId);
            if (!snap || g_plSnapOverflow) {
                e.myArmy.destroy();
                e.enemyUnits.destroy();
                e.enemyStructs.destroy();
                e.valid = false;
                g_skirmishCompCount--;
                return nullptr;
            }
            for (uint32_t u = 0; u < snap->unitCnt; ++u) {
                const CachedPlayerUnit& cu = g_plUnits[snap->unitOff + u];
                uint32_t wt = 1u;
                float pos[3] = {cu.x, cu.y, 0.0f};
                void* nearBase = fnFindBase(reinterpret_cast<void*>(skirmishAI + 0x458), baseFilter, pos);
                if (nearBase) {
                    const float* bp = fnBasePos(nearBase);
                    float dy = cu.y - bp[1];
                    float dx = cu.x - bp[0];
                    float d2 = (dy * dy) + (dx * dx);
                    if (threatRadSq > d2) wt = threatWt;
                }
                e.enemyUnits.addId(cu.tmplId, wt);
            }
            for (uint32_t s = 0; s < snap->structCnt; ++s) {
                const CachedPlayerStructHist& sh = g_plStructs[snap->structOff + s];
                e.enemyStructs.addId(sh.tmplId, sh.count);
            }
        }
    }
    return &e;
}

using FnBldScore8939C0 = float(__thiscall*)(void*, void*, void*, float*);
using Fn86EEF0 = float(__cdecl*)(const void*, const void*, float, const void*, const void*, float);

float __fastcall Hook_BldScore_8939C0(void* self, void*, void* tmplPtr, void* skirmishAIPtr, float* outBaseRatio) {
    OptFuncScope _of(OF_BLD_SCORE);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !tmplPtr || !skirmishAIPtr || !outBaseRatio) {
        return reinterpret_cast<FnBldScore8939C0>(0x008939C0u)(self, tmplPtr, skirmishAIPtr, outBaseRatio);
    }

    uintptr_t skirmishAI = reinterpret_cast<uintptr_t>(skirmishAIPtr);
    uintptr_t ownerPl = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8A8);
    if (!ownerPl || !*reinterpret_cast<uintptr_t*>(ownerPl + 0x38)) return 0.0f;
    uintptr_t tgtMgr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x6F8);
    if (!tgtMgr || !*reinterpret_cast<uintptr_t*>(tgtMgr + 0x34)) return 0.0f;

    float savedBaseIn = *outBaseRatio;
    SkirmishCompEntry* comp = getOrBuildSkirmishComp(skirmishAI);
    if (!comp) {
        return reinterpret_cast<FnBldScore8939C0>(0x008939C0u)(self, tmplPtr, skirmishAIPtr, outBaseRatio);
    }

    uintptr_t aiDataPtr = *reinterpret_cast<uintptr_t*>(skirmishAI + 0x8B0);
    uintptr_t aiData    = *reinterpret_cast<uintptr_t*>(aiDataPtr);
    float wCost       = *reinterpret_cast<const float*>(aiData + 0x24);
    float wTime       = *reinterpret_cast<const float*>(aiData + 0x28);
    float wDef        = *reinterpret_cast<const float*>(aiData + 0x2C);
    float wOff        = *reinterpret_cast<const float*>(aiData + 0x30);
    float structScale = *reinterpret_cast<const float*>(aiData + 0x34);

    float defScale = reinterpret_cast<float(__thiscall*)(void*, void*)>(0x008865B0u)(skirmishAIPtr, tmplPtr);
    float offScale = reinterpret_cast<float(__thiscall*)(void*, void*)>(0x00886640u)(skirmishAIPtr, tmplPtr);
    int32_t iCost  = reinterpret_cast<int32_t(__thiscall*)(void*, void*, uint32_t, int32_t)>(0x007DF7E0u)(
        tmplPtr, reinterpret_cast<void*>(ownerPl), 0u, -1);
    int32_t iTime  = reinterpret_cast<int32_t(__thiscall*)(void*, void*, uint32_t, int32_t, uint32_t)>(0x007E2E90u)(
        tmplPtr, reinterpret_cast<void*>(ownerPl), 0u, -1, 1u);

    float costTimeFactor = *reinterpret_cast<const float*>(0x00BE6200u); // 1.0f
    float fCost = static_cast<float>(iCost);
    float fTime = static_cast<float>(iTime);
    if (wCost > 0.0f && fCost > 0.0f && fTime > 0.0f) {
        float cTerm = (*reinterpret_cast<const float*>(0x00C5DD38u) / fCost) * (costTimeFactor - wTime);
        float tTerm = (*reinterpret_cast<const float*>(0x00C5DD3Cu) / fTime) * wTime;
        costTimeFactor = (cTerm + tTerm) * wCost + (costTimeFactor - wCost);
    }

    float offWeight = (costTimeFactor * offScale) * wOff;
    float defWeight = (costTimeFactor * defScale) * wDef;

    auto fn86EEF0 = reinterpret_cast<Fn86EEF0>(0x0086EEF0u);
    const void* emptyComp = reinterpret_cast<const void*>(0x00CB1E68u);
    float maxCap = *reinterpret_cast<const float*>(0x00C5DD48u);
    float eps    = *reinterpret_cast<const float*>(0x00BE8B30u);

    if (*outBaseRatio <= 0.0f) {
        float bDef = fn86EEF0(&comp->myArmy, emptyComp, defWeight, &comp->enemyUnits, &comp->enemyStructs, structScale);
        float bOff = fn86EEF0(&comp->enemyUnits, &comp->enemyStructs, structScale, &comp->myArmy, emptyComp, offWeight);
        float bRat = maxCap;
        if (bDef > 0.0f) {
            float q = bOff / bDef;
            bRat = (maxCap > q) ? q : maxCap;
        }
        *outBaseRatio = bRat;
    }

    Ra3UnitComp candComp;
    candComp.init();
    candComp.addId(readTmplId(reinterpret_cast<uintptr_t>(tmplPtr)), 1u);

    float cDef = fn86EEF0(&comp->myArmy, &candComp, defWeight, &comp->enemyUnits, &comp->enemyStructs, structScale);
    float cOff = fn86EEF0(&comp->enemyUnits, &comp->enemyStructs, structScale, &comp->myArmy, &candComp, offWeight);
    candComp.destroy();

    float res = maxCap;
    if (cDef > 0.0f) {
        float q = cOff / cDef;
        res = (maxCap > q) ? q : maxCap;
    }
    if (*outBaseRatio > eps) {
        res = res / *outBaseRatio;
    }

    if (g_verifyEnabled) {
        float vanBase = savedBaseIn;
        float vanRes  = reinterpret_cast<FnBldScore8939C0>(0x008939C0u)(self, tmplPtr, skirmishAIPtr, &vanBase);
        uint32_t optBits = 0, vanBits = 0, optBaseBits = 0, vanBaseBits = 0;
        std::memcpy(&optBits, &res, 4);
        std::memcpy(&vanBits, &vanRes, 4);
        std::memcpy(&optBaseBits, outBaseRatio, 4);
        std::memcpy(&vanBaseBits, &vanBase, 4);
        g_verifyChecks++;
        g_verifyBldScoreChk++;
        if (optBits != vanBits || optBaseBits != vanBaseBits) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] BldScore8939C0 res=%.6f/%.6f (0x%08X/0x%08X) base=%.6f/%.6f\n",
                        res, vanRes, optBits, vanBits, *outBaseRatio, vanBase);
                fflush(g_logFile);
            }
        }
    }
    return res;
}

// ---------------------------------------------------------------------------
// Phase 6A: 100% Bit-Exact Per-Tick Cache + Lock-Free PlayerCompSnap for
//           AIPowerAdvantageHeuristic::evaluate (0x0089AE70, slot 0x00C5E8C0)
// ---------------------------------------------------------------------------
float __fastcall Hook_PwrAdv_89AE70(void* self, void*, void* aiPtr, float* outMinInt) {
    OptFuncScope _of(OF_PWR_ADV);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !self || !aiPtr || !outMinInt) {
        return g_origPwrAdv89AE70(self, aiPtr, outMinInt);
    }

    float savedMinInt = *outMinInt;
    float oneF = *reinterpret_cast<const float*>(0x00BE6200u); // 1.0f
    if (*outMinInt > oneF) *outMinInt = oneF;

    uintptr_t ai = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t myPlayer = *reinterpret_cast<uintptr_t*>(ai + 0x8A8);
    if (!myPlayer) return 0.0f;
    uintptr_t tgtMgr = *reinterpret_cast<uintptr_t*>(ai + 0x6F8);
    if (!tgtMgr) return 0.0f;
    uintptr_t curTgt = *reinterpret_cast<uintptr_t*>(tgtMgr + 0x34);
    if (!curTgt) return 0.0f;

    struct { uintptr_t p0; uint32_t p1; uint32_t p2; uint8_t f; uint8_t pad[3]; } itObj;
    itObj.p0 = curTgt;
    itObj.p1 = *reinterpret_cast<uint32_t*>(curTgt + 0x0C);
    itObj.p2 = *reinterpret_cast<uint32_t*>(curTgt + 0x08);
    itObj.f  = 0;
    *reinterpret_cast<uint16_t*>(curTgt + 0x30) += 1u;
    int32_t enemyId = reinterpret_cast<int32_t(__thiscall*)(void*)>(0x0088A790u)(&itObj);
    if (itObj.p0) *reinterpret_cast<uint16_t*>(itObj.p0 + 0x30) -= 1u;

    int32_t myId = *reinterpret_cast<int32_t*>(myPlayer + 0x20);
    uintptr_t paramsPtr = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 4);
    if (!paramsPtr) {
        *outMinInt = savedMinInt;
        return g_origPwrAdv89AE70(self, aiPtr, outMinInt);
    }

    float scoreA = 0.0f, scoreB = 0.0f;
    bool hit = false;
    for (uint32_t i = 0; i < g_pwrAdvCacheCount; ++i) {
        const PwrAdvCacheEntry& ce = g_pwrAdvCache[i];
        if (ce.myPlayerId == myId && ce.enemyPlayerId == enemyId && ce.paramsPtr == paramsPtr) {
            scoreA = ce.scoreA;
            scoreB = ce.scoreB;
            hit = true;
            g_pwrAdvHits++;
            addOptFuncFastHit(OF_PWR_ADV);
            break;
        }
    }

    if (!hit) {
        const PlayerCompSnap* mySnap = getOrBuildPlayerCompSnap(myId);
        const PlayerCompSnap* enSnap = getOrBuildPlayerCompSnap(enemyId);
        if (!mySnap || !enSnap || g_plSnapOverflow) {
            *outMinInt = savedMinInt;
            return g_origPwrAdv89AE70(self, aiPtr, outMinInt);
        }

        Ra3UnitComp myMap, enMap;
        myMap.init();
        enMap.init();

        void* objFilter = reinterpret_cast<void*>(paramsPtr + 8);
        auto fnMatch = reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x007DF6C0u);
        for (uint32_t i = 0; i < mySnap->unitCnt; ++i) {
            const CachedPlayerUnit& cu = g_plUnits[mySnap->unitOff + i];
            if (fnMatch(reinterpret_cast<void*>(cu.obj), objFilter)) {
                myMap.addId(cu.tmplId, 1u);
            }
        }
        for (uint32_t i = 0; i < enSnap->unitCnt; ++i) {
            const CachedPlayerUnit& cu = g_plUnits[enSnap->unitOff + i];
            if (fnMatch(reinterpret_cast<void*>(cu.obj), objFilter)) {
                enMap.addId(cu.tmplId, 1u);
            }
        }
        if (*reinterpret_cast<const uint8_t*>(paramsPtr + 0x51) != 0) {
            for (uint32_t s = 0; s < mySnap->structCnt; ++s) {
                const CachedPlayerStructHist& sh = g_plStructs[mySnap->structOff + s];
                if (sh.countAlive > 0) myMap.addId(sh.tmplId, sh.countAlive);
            }
        }
        if (*reinterpret_cast<const uint8_t*>(paramsPtr + 0x52) != 0) {
            for (uint32_t s = 0; s < enSnap->structCnt; ++s) {
                const CachedPlayerStructHist& sh = g_plStructs[enSnap->structOff + s];
                if (sh.countAlive > 0) enMap.addId(sh.tmplId, sh.countAlive);
            }
        }

        auto fn86F330 = reinterpret_cast<float(__cdecl*)(const void*, const void*)>(0x0086F330u);
        scoreA = fn86F330(&myMap, &enMap);
        scoreB = fn86F330(&enMap, &myMap);
        myMap.destroy();
        enMap.destroy();

        g_pwrAdvMisses++;
        if (g_pwrAdvCacheCount < MAX_PWRADV_CACHE) {
            g_pwrAdvCache[g_pwrAdvCacheCount++] = PwrAdvCacheEntry{myId, enemyId, paramsPtr, scoreA, scoreB};
        }
    }

    float cap9999 = *reinterpret_cast<const float*>(0x00C20C78u);
    uint8_t invert = *reinterpret_cast<const uint8_t*>(paramsPtr + 0x50);
    float thresh   = *reinterpret_cast<const float*>(paramsPtr + 0x04);
    float res = 0.0f;
    if (scoreB > cap9999) {
        res = invert ? 1.0f : 0.0f;
    } else if (scoreA > cap9999) {
        res = invert ? 0.0f : 1.0f;
    } else if ((scoreB / scoreA) > thresh) {
        res = invert ? 1.0f : 0.0f;
    } else {
        res = invert ? 0.0f : 1.0f;
    }

    if (g_verifyEnabled) {
        float vanMinInt = savedMinInt;
        float vanRes = g_origPwrAdv89AE70(self, aiPtr, &vanMinInt);
        uint32_t ob = 0, vb = 0, om = 0, vm = 0;
        std::memcpy(&ob, &res, 4); std::memcpy(&vb, &vanRes, 4);
        std::memcpy(&om, outMinInt, 4); std::memcpy(&vm, &vanMinInt, 4);
        g_verifyChecks++;
        g_verifyPwrAdvChk++;
        if (ob != vb || om != vm) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] PwrAdv89AE70 res=%.6f/%.6f min=%.6f/%.6f sA=%.4f sB=%.4f\n",
                        res, vanRes, *outMinInt, vanMinInt, scoreA, scoreB);
                fflush(g_logFile);
            }
        }
    }
    return res;
}

static const Player0FSnap* getOrBuildPlayer0FSnap(int32_t playerId) {
    for (uint32_t i = 0; i < g_0fSnapCnt; ++i) {
        if (g_0fSnaps[i].playerId == playerId && g_0fSnaps[i].gen == g_plSnapGen) {
            g_reuse0FSnapHits++;
            return &g_0fSnaps[i];
        }
    }
    if (g_0fSnapCnt >= MAX_PL_CACHE_SLOTS) {
        g_0fOverflow = true;
        return nullptr;
    }
    g_reuse0FSnapBuilds++;

    uintptr_t partMgr     = *reinterpret_cast<uintptr_t*>(0x00CD8D08u);
    uintptr_t gameLogic   = *reinterpret_cast<uintptr_t*>(ra3::PTR_TheGameLogic);
    uintptr_t terrainLog  = *reinterpret_cast<uintptr_t*>(0x00CE8F68u);
    if (!partMgr || !gameLogic || !terrainLog) return nullptr;

    auto fnGetSet    = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
    auto fnNextNd    = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);
    auto fnIsUndWtr  = reinterpret_cast<uint8_t(__thiscall*)(void*, float, float, uint32_t, uint32_t)>(0x0085A780u);
    auto fnGetCtrlPl = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(0x006DD460u);

    uint32_t tmpCnt = 0;
    uintptr_t oSet = fnGetSet(reinterpret_cast<void*>(partMgr), playerId, 0x0Fu);
    if (oSet) {
        uintptr_t sent = oSet + 4;
        uintptr_t node = *reinterpret_cast<uintptr_t*>(oSet + 8);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<uint32_t*>(node + 0x10);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj) {
                    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
                    if (tmpl) {
                        if (tmpCnt < MAX_0F_OBJS) {
                            float ox = *reinterpret_cast<const float*>(obj + 0x38);
                            float oy = *reinterpret_cast<const float*>(obj + 0x3C);
                            uint8_t uw = fnIsUndWtr(reinterpret_cast<void*>(terrainLog), ox, oy, 0u, 0u);
                            Temp0FItem& it = g_tmp0F[tmpCnt++];
                            it.obj        = obj;
                            it.ctrlPlayer = fnGetCtrlPl(reinterpret_cast<void*>(obj));
                            it.tmplPtr    = tmpl;
                            it.layerBit   = uw ? 1u : 2u;
                        } else {
                            g_0fOverflow = true;
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    uint32_t bktStart = g_0fBktCnt;
    if (tmpCnt > 0 && !g_0fOverflow) {
        if (g_0fObjCnt + tmpCnt > MAX_0F_OBJS) {
            g_0fOverflow = true;
            return nullptr;
        }
        std::sort(g_tmp0F, g_tmp0F + tmpCnt, [](const Temp0FItem& a, const Temp0FItem& b) {
            if (a.ctrlPlayer != b.ctrlPlayer) return a.ctrlPlayer < b.ctrlPlayer;
            return a.tmplPtr < b.tmplPtr;
        });

        uint32_t i = 0;
        while (i < tmpCnt) {
            if (g_0fBktCnt >= MAX_0F_BUCKETS) {
                g_0fOverflow = true;
                return nullptr;
            }
            uintptr_t cp = g_tmp0F[i].ctrlPlayer;
            uintptr_t tp = g_tmp0F[i].tmplPtr;
            uint32_t oStart = g_0fObjCnt;
            uint8_t lMask = 0;
            while (i < tmpCnt && g_tmp0F[i].ctrlPlayer == cp && g_tmp0F[i].tmplPtr == tp) {
                g_0fObjs[g_0fObjCnt++] = Cached0FObj{g_tmp0F[i].obj, g_tmp0F[i].layerBit, {0, 0, 0}};
                lMask |= g_tmp0F[i].layerBit;
                ++i;
            }
            g_0fBkts[g_0fBktCnt++] = Cached0FBucket{cp, tp, oStart, g_0fObjCnt - oStart, lMask, {0, 0, 0}};
        }
    }
    if (g_0fOverflow) return nullptr;

    Player0FSnap& snap = g_0fSnaps[g_0fSnapCnt++];
    snap.playerId = playerId;
    snap.bktOff   = bktStart;
    snap.bktCnt   = g_0fBktCnt - bktStart;
    snap.gen      = g_plSnapGen;
    return &snap;
}

float __fastcall Hook_HasObj_89B9F0(void* self, void*, void* aiPtr, float* outMinInt) {
    OptFuncScope _of(OF_HAS_OBJ);
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !self || !aiPtr) {
        return g_origHasObj89B9F0(self, aiPtr, outMinInt);
    }

    uintptr_t ai       = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t myPlayer = *reinterpret_cast<uintptr_t*>(ai + 0x8A8);
    uintptr_t params   = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 4);
    if (!params) {
        return g_origHasObj89B9F0(self, aiPtr, outMinInt);
    }

    g_hasObjCalls++;
    uint8_t invert = *reinterpret_cast<const uint8_t*>(params + 0x78);
    uint32_t wantLayerMask = *reinterpret_cast<const uint32_t*>(params + 4);
    const void* filterBytesPtr = reinterpret_cast<const void*>(params + 8);

    int matched = -1;
    for (uint32_t i = 0; i < g_hasObjMemoCnt; ++i) {
        const HasObjMemoEntry& me = g_hasObjMemo[i];
        if (me.myPlayer == myPlayer &&
            (me.paramsPtr == params ||
             (me.wantLayerMask == wantLayerMask && me.invert == invert &&
              std::memcmp(me.filterBytes, filterBytesPtr, 0x70) == 0))) {
            matched = me.matched;
            g_hasObjMemoHits++;
            addOptFuncFastHit(OF_HAS_OBJ);
            break;
        }
    }

    if (matched < 0) {
        void* filter = reinterpret_cast<void*>(params + 8);
        uint32_t playerMask = reinterpret_cast<uint32_t(__thiscall*)(void*, void*)>(0x004D93C0u)(
            filter, reinterpret_cast<void*>(myPlayer));

        auto fnRelCheck  = reinterpret_cast<uint8_t(__cdecl*)(void*, uintptr_t, uintptr_t, uint32_t)>(0x004D9310u);
        auto fnTmplCheck = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t, uintptr_t, uintptr_t, uint32_t)>(0x004DFF50u);
        auto fnStatCheck = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t)>(0x004D9280u);
        auto fnFullMatch = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t, uintptr_t)>(0x004E39C0u);
        bool hasShroudRule = (*reinterpret_cast<const uint32_t*>(params + 0x10) != 0);

        matched = 0;
        int32_t pid = 0;
        uint32_t pm = playerMask;
        while (pm != 0 && !matched) {
            if (pm & 1u) {
                const Player0FSnap* snap = getOrBuildPlayer0FSnap(pid);
                if (!snap) {
                    return g_origHasObj89B9F0(self, aiPtr, outMinInt);
                }
                for (uint32_t b = 0; b < snap->bktCnt; ++b) {
                    const Cached0FBucket& bkt = g_0fBkts[snap->bktOff + b];
                    if ((bkt.layerMaskUnion & wantLayerMask) == 0) continue;
                    if (!fnTmplCheck(filter, bkt.tmplPtr, bkt.ctrlPlayer, myPlayer, 1u)) continue;
                    if (!hasShroudRule) {
                        if (!fnRelCheck(reinterpret_cast<void*>(params + 0x10), bkt.ctrlPlayer, myPlayer, 1u)) continue;
                    }
                    for (uint32_t o = 0; o < bkt.objCnt; ++o) {
                        const Cached0FObj& co = g_0fObjs[bkt.objOff + o];
                        if ((co.layerBit & wantLayerMask) == 0) continue;
                        uint8_t ok = hasShroudRule
                            ? fnFullMatch(filter, co.obj, myPlayer)
                            : fnStatCheck(filter, co.obj);
                        if (ok) {
                            matched = 1;
                            break;
                        }
                    }
                    if (matched) break;
                }
            }
            pm >>= 1;
            pid++;
        }

        if (g_hasObjMemoCnt < MAX_0F_MEMO) {
            HasObjMemoEntry& ne = g_hasObjMemo[g_hasObjMemoCnt++];
            ne.paramsPtr     = params;
            ne.myPlayer      = myPlayer;
            ne.wantLayerMask = wantLayerMask;
            ne.invert        = invert;
            ne.matched       = static_cast<uint8_t>(matched);
            ne.pad[0] = ne.pad[1] = 0;
            std::memcpy(ne.filterBytes, filterBytesPtr, 0x70);
        }
    }

    float oneF = *reinterpret_cast<const float*>(0x00BE6200u);
    float res = matched ? (invert ? oneF : 0.0f) : (invert ? 0.0f : oneF);

    if (g_verifyEnabled) {
        float vanMin = outMinInt ? *outMinInt : 0.0f;
        float vanRes = g_origHasObj89B9F0(self, aiPtr, outMinInt ? &vanMin : nullptr);
        uint32_t ob = 0, vb = 0;
        std::memcpy(&ob, &res, 4); std::memcpy(&vb, &vanRes, 4);
        g_verifyChecks++;
        g_verifyHasObjChk++;
        if (ob != vb) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] HasObj89B9F0 res=%.4f/%.4f matched=%d inv=%u\n",
                        res, vanRes, matched, static_cast<unsigned>(invert));
                fflush(g_logFile);
            }
        }
    }
    return res;
}



// Phase 8B (Direction 3): 5-Core TheAI::update Read-Only Parallel Pre-Evaluation
//   1. 5-Core runParallelAIPrePassImpl():
//      Pre-builds ALL active players' PlayerCompSnap (0x0D units + 0x2E struct histograms)
//      and Player0FSnap (0x0F underwater-classified template buckets) in parallel across
//      5 CPU cores into disjoint per-player slots before Player 0..19 updates on Main Thread!
//   2. 5-Core AIMicro_Sensor_8C6780 (0x008CDBA8 + 0x008C6AF5):
//      Pre-gathers squad members' enemy-only QuadTree spatial candidates in parallel across
//      5 CPU cores in exact 0x00996AD0 depth-first order, then serves 0x008C6AF5 via a
//      ref-counted static QtIterVec with ZERO malloc/free and ZERO Main-Thread QuadTree walks!
//   3. Lock-Free AIStrat_Cent_89D590 (0x008C9F90):
//      Computes Strat.Sub0 army centroid directly from 5-core PlayerCompSnap using exact
//      SSE2 addss + x87 fdivrp/fmul parity (ZERO 0x00CD8D80 mutex locks, ZERO hash lookups!).
// ---------------------------------------------------------------------------
constexpr uint32_t PAR_PL_MAX_UNITS   = 2048u;
constexpr uint32_t PAR_PL_MAX_STRUCTS = 256u;
constexpr uint32_t PAR_PL_MAX_0F_OBJS = 2048u;
constexpr uint32_t PAR_PL_MAX_0F_BKTS = 256u;

struct ParPlayerSlot {
    int32_t                playerId;
    uint32_t               unitCnt;
    uint32_t               structCnt;
    uint32_t               obj0FCnt;
    uint32_t               bkt0FCnt;
    bool                   compOk;
    bool                   s0fOk;
    CachedPlayerUnit       units[PAR_PL_MAX_UNITS];
    CachedPlayerStructHist structs[PAR_PL_MAX_STRUCTS];
    Temp0FItem             tmp0F[PAR_PL_MAX_0F_OBJS];
    Cached0FObj            objs0F[PAR_PL_MAX_0F_OBJS];
    Cached0FBucket         bkts0F[PAR_PL_MAX_0F_BKTS];
};
static ParPlayerSlot g_parPlSlots[20];

struct ParAIPrePassCtx {
    uintptr_t partMgr;
    uintptr_t gameLogic;
    uintptr_t terrainLog;
    int32_t   pids[20];
    uint32_t  count;
    uint32_t  numChunks;
};

static void buildParPlayerSlot(ParPlayerSlot& dst, int32_t pid, uintptr_t partMgr, uintptr_t gameLogic, uintptr_t terrainLog) {
    dst.playerId  = pid;
    dst.unitCnt   = 0u;
    dst.structCnt = 0u;
    dst.obj0FCnt  = 0u;
    dst.bkt0FCnt  = 0u;
    dst.compOk    = true;
    dst.s0fOk     = (terrainLog != 0u);

    auto fnGetSet    = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t, uint32_t)>(0x004E02A0u);
    auto fnNextNd    = reinterpret_cast<uintptr_t(__cdecl*)(uintptr_t)>(0x00B74A10u);
    auto fnIsUndWtr  = reinterpret_cast<uint8_t(__thiscall*)(void*, float, float, uint32_t, uint32_t)>(0x0085A780u);
    auto fnGetCtrlPl = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(0x006DD460u);

    // 1. 0x0D Units (with exact x, y, z in RB-tree order)
    uintptr_t uSet = fnGetSet(reinterpret_cast<void*>(partMgr), pid, 0x0Du);
    if (uSet) {
        uintptr_t sent = uSet + 4u;
        uintptr_t node = *reinterpret_cast<const uintptr_t*>(uSet + 8u);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<const uint32_t*>(node + 0x10u);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj && (*reinterpret_cast<const uint8_t*>(obj + 0x471u) & 1u) == 0u) {
                    uintptr_t tmpl = *reinterpret_cast<const uintptr_t*>(obj + 0x04u);
                    if (tmpl) {
                        if (dst.unitCnt < PAR_PL_MAX_UNITS) {
                            CachedPlayerUnit& cu = dst.units[dst.unitCnt++];
                            cu.obj    = obj;
                            cu.tmplId = readTmplId(tmpl);
                            cu.x      = *reinterpret_cast<const float*>(obj + 0x38u);
                            cu.y      = *reinterpret_cast<const float*>(obj + 0x3Cu);
                            cu.z      = *reinterpret_cast<const float*>(obj + 0x40u);
                        } else {
                            dst.compOk = false;
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    // 2. 0x2E Structures histogram
    uintptr_t sSet = fnGetSet(reinterpret_cast<void*>(partMgr), pid, 0x2Eu);
    if (sSet && dst.compOk) {
        uintptr_t sent = sSet + 4u;
        uintptr_t node = *reinterpret_cast<const uintptr_t*>(sSet + 8u);
        while (node && node != sent) {
            uint32_t objId = *reinterpret_cast<const uint32_t*>(node + 0x10u);
            if (objId) {
                uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                if (obj) {
                    uintptr_t tmpl = *reinterpret_cast<const uintptr_t*>(obj + 0x04u);
                    if (tmpl) {
                        uint32_t tid = readTmplId(tmpl);
                        uint32_t aliveInc = ((*reinterpret_cast<const uint8_t*>(obj + 0x471u) & 1u) == 0u) ? 1u : 0u;
                        bool found = false;
                        for (uint32_t k = 0; k < dst.structCnt; ++k) {
                            if (dst.structs[k].tmplId == tid) {
                                dst.structs[k].count++;
                                dst.structs[k].countAlive += aliveInc;
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            if (dst.structCnt < PAR_PL_MAX_STRUCTS) {
                                dst.structs[dst.structCnt++] = CachedPlayerStructHist{tid, 1u, aliveInc};
                            } else {
                                dst.compOk = false;
                            }
                        }
                    }
                }
            }
            node = fnNextNd(node);
        }
    }

    // 3. 0x0F Template-bucketed objects + underwater terrain classification
    if (dst.s0fOk) {
        uint32_t tmpCnt = 0u;
        uintptr_t oSet = fnGetSet(reinterpret_cast<void*>(partMgr), pid, 0x0Fu);
        if (oSet) {
            uintptr_t sent = oSet + 4u;
            uintptr_t node = *reinterpret_cast<const uintptr_t*>(oSet + 8u);
            while (node && node != sent) {
                uint32_t objId = *reinterpret_cast<const uint32_t*>(node + 0x10u);
                if (objId) {
                    uintptr_t obj = lookupGameLogicObjectMT(gameLogic, objId);
                    if (obj) {
                        uintptr_t tmpl = *reinterpret_cast<const uintptr_t*>(obj + 0x04u);
                        if (tmpl) {
                            if (tmpCnt < PAR_PL_MAX_0F_OBJS) {
                                float ox = *reinterpret_cast<const float*>(obj + 0x38u);
                                float oy = *reinterpret_cast<const float*>(obj + 0x3Cu);
                                uint8_t uw = fnIsUndWtr(reinterpret_cast<void*>(terrainLog), ox, oy, 0u, 0u);
                                Temp0FItem& it = dst.tmp0F[tmpCnt++];
                                it.obj        = obj;
                                it.ctrlPlayer = fnGetCtrlPl(reinterpret_cast<void*>(obj));
                                it.tmplPtr    = tmpl;
                                it.layerBit   = uw ? 1u : 2u;
                            } else {
                                dst.s0fOk = false;
                                break;
                            }
                        }
                    }
                }
                node = fnNextNd(node);
            }
        }
        if (dst.s0fOk && tmpCnt > 0u) {
            std::sort(dst.tmp0F, dst.tmp0F + tmpCnt, [](const Temp0FItem& a, const Temp0FItem& b) {
                if (a.ctrlPlayer != b.ctrlPlayer) return a.ctrlPlayer < b.ctrlPlayer;
                return a.tmplPtr < b.tmplPtr;
            });
            uint32_t i = 0u;
            while (i < tmpCnt) {
                if (dst.bkt0FCnt >= PAR_PL_MAX_0F_BKTS) {
                    dst.s0fOk = false;
                    break;
                }
                uintptr_t cp = dst.tmp0F[i].ctrlPlayer;
                uintptr_t tp = dst.tmp0F[i].tmplPtr;
                uint32_t oStart = dst.obj0FCnt;
                uint8_t lMask = 0u;
                while (i < tmpCnt && dst.tmp0F[i].ctrlPlayer == cp && dst.tmp0F[i].tmplPtr == tp) {
                    dst.objs0F[dst.obj0FCnt++] = Cached0FObj{dst.tmp0F[i].obj, dst.tmp0F[i].layerBit, {0, 0, 0}};
                    lMask |= dst.tmp0F[i].layerBit;
                    ++i;
                }
                dst.bkts0F[dst.bkt0FCnt++] = Cached0FBucket{cp, tp, oStart, dst.obj0FCnt - oStart, lMask, {0, 0, 0}};
            }
        }
    }
}

static void parallelAIPrePassChunk(uint32_t chunkIdx, void* ctxPtr) {
    const auto& ctx = *reinterpret_cast<const ParAIPrePassCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx.count) / ctx.numChunks;
    uint32_t end   = ((chunkIdx + 1u) * ctx.count) / ctx.numChunks;
    if (start >= end) return;
    int64_t t0 = qpcNow();
    for (uint32_t i = start; i < end; ++i) {
        buildParPlayerSlot(g_parPlSlots[i], ctx.pids[i], ctx.partMgr, ctx.gameLogic, ctx.terrainLog);
    }
    g_mtWorkerTotalTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(end - start, std::memory_order_relaxed);
}

void runParallelAIPrePassImpl() {
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) return;
    // Adaptive 5-core threshold: only wake OS worker threads when previous tick's live AI snapshot demand >= 1400 entries
    // (~700 active units+structures across all players). Light maps build lazily on Main Thread with zero wakeup cost!
    if (g_lastTheAiSnapObjs < 1400u) return;

    uintptr_t plList     = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePlayerList);
    uintptr_t partMgr    = *reinterpret_cast<const uintptr_t*>(0x00CD8D08u);
    uintptr_t gameLogic  = *reinterpret_cast<const uintptr_t*>(ra3::PTR_TheGameLogic);
    uintptr_t terrainLog = *reinterpret_cast<const uintptr_t*>(0x00CE8F68u);
    if (!plList || !partMgr || !gameLogic) return;

    ensureSpatialRelCache();

    ParAIPrePassCtx ctx{};
    ctx.partMgr    = partMgr;
    ctx.gameLogic  = gameLogic;
    ctx.terrainLog = terrainLog;
    uint32_t activeSkirmishAIs = 0u;

    for (int32_t i = 0; i < 20; ++i) {
        uintptr_t p = g_spRelCache.valid ? g_spRelCache.plPtrs[i] : 0u;
        if (!p) continue;
        int32_t pid = *reinterpret_cast<const int32_t*>(p + 0x20u);
        if (pid < 0 || pid >= 20) continue;
        bool dup = false;
        for (uint32_t k = 0; k < ctx.count; ++k) {
            if (ctx.pids[k] == pid) { dup = true; break; }
        }
        if (dup) continue;
        ctx.pids[ctx.count++] = pid;

        uintptr_t sk = *reinterpret_cast<const uintptr_t*>(p + ra3::OFF_Player_SkirmishAI);
        if (sk && *reinterpret_cast<const uint8_t*>(sk + ra3::OFF_SkirmishAI_Disabled) == 0u) {
            activeSkirmishAIs++;
        }
    }

    if (activeSkirmishAIs == 0u || ctx.count < 2u) return;

    int64_t t0 = qpcNow();
    uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, ctx.count);
    ctx.numChunks = nChunks;
    if (nChunks >= 2u) {
        g_mtDispatches.fetch_add(1u, std::memory_order_relaxed);
        g_pool.parallelFor(nChunks, &parallelAIPrePassChunk, &ctx);
    } else {
        parallelAIPrePassChunk(0u, &ctx);
    }

    // Flatten disjoint per-player results into g_plSnaps & g_0fSnaps in deterministic player order!
    for (uint32_t i = 0; i < ctx.count; ++i) {
        const ParPlayerSlot& s = g_parPlSlots[i];
        if (s.compOk && g_plSnapCount < MAX_PL_CACHE_SLOTS &&
            g_plUnitCnt + s.unitCnt <= MAX_PL_UNIT_CACHE &&
            g_plStructCnt + s.structCnt <= MAX_PL_STRUCT_HIST) {
            uint32_t uOff = g_plUnitCnt;
            if (s.unitCnt > 0u) {
                std::memcpy(&g_plUnits[g_plUnitCnt], s.units, s.unitCnt * sizeof(CachedPlayerUnit));
                g_plUnitCnt += s.unitCnt;
            }
            uint32_t stOff = g_plStructCnt;
            if (s.structCnt > 0u) {
                std::memcpy(&g_plStructs[g_plStructCnt], s.structs, s.structCnt * sizeof(CachedPlayerStructHist));
                g_plStructCnt += s.structCnt;
            }
            PlayerCompSnap& cs = g_plSnaps[g_plSnapCount++];
            cs.playerId  = s.playerId;
            cs.unitOff   = uOff;
            cs.unitCnt   = s.unitCnt;
            cs.structOff = stOff;
            cs.structCnt = s.structCnt;
            cs.gen       = g_plSnapGen;
            g_reuseCompSnapBuilds++;
        }
        if (s.s0fOk && g_0fSnapCnt < MAX_PL_CACHE_SLOTS &&
            g_0fObjCnt + s.obj0FCnt <= MAX_0F_OBJS &&
            g_0fBktCnt + s.bkt0FCnt <= MAX_0F_BUCKETS) {
            uint32_t oBase = g_0fObjCnt;
            if (s.obj0FCnt > 0u) {
                std::memcpy(&g_0fObjs[g_0fObjCnt], s.objs0F, s.obj0FCnt * sizeof(Cached0FObj));
                g_0fObjCnt += s.obj0FCnt;
            }
            uint32_t bOff = g_0fBktCnt;
            for (uint32_t b = 0; b < s.bkt0FCnt; ++b) {
                Cached0FBucket nb = s.bkts0F[b];
                nb.objOff += oBase;
                g_0fBkts[g_0fBktCnt++] = nb;
            }
            Player0FSnap& os = g_0fSnaps[g_0fSnapCnt++];
            os.playerId = s.playerId;
            os.bktOff   = bOff;
            os.bktCnt   = s.bkt0FCnt;
            os.gen      = g_plSnapGen;
            g_reuse0FSnapBuilds++;
        }
    }
    recordSample(B_AI_PREPASS_MT_WALL, qpcNow() - t0);
}


namespace {

bool installAiBuildModule(PatchContext& ctx) {
    bool ok = true;
    ok &= ctx.installCall("AIBuild->Score1(8939C0)", 0x008C5086u, 0x008939C0u, reinterpret_cast<void*>(&Hook_BldScore_8939C0));
    ok &= ctx.installCall("AIBuild->Score2(8939C0)", 0x008C513Fu, 0x008939C0u, reinterpret_cast<void*>(&Hook_BldScore_8939C0));
    ok &= ctx.installVtable("AIPwrAdvHeur(89AE70)",  0x00C5E8C0u, 0x0089AE70u, reinterpret_cast<void*>(&Hook_PwrAdv_89AE70), &g_origPwrAdv89AE70);
    ok &= ctx.installVtable("AIHasObjHeur(89B9F0)",  0x00C5E8E8u, 0x0089B9F0u, reinterpret_cast<void*>(&Hook_HasObj_89B9F0), &g_origHasObj89B9F0);
    return ok;
}

void clearAiBuildCaches() {
    clearBldScoreCaches();
    g_prePass.count = 0;
}

void onAiBuildTheAIBegin() {
    clearBldScoreCaches();
    g_prePass.count = 0;
    runParallelAIPrePassImpl();
}

void onAiBuildTheAIEnd() {
    g_lastTheAiSnapObjs = g_plUnitCnt + g_plStructCnt + g_0fObjCnt;
    g_prePass.count = 0;
    clearBldScoreCaches();
}

const OptModuleDesc kOptAiBuildDesc = {
    "opt_ai_build",
    40,
    &installAiBuildModule,
    &clearAiBuildCaches,
    nullptr,
    &onAiBuildTheAIBegin,
    &onAiBuildTheAIEnd,
};

RA3REVO_REGISTER_OPT(kOptAiBuildDesc);

} // namespace
} // namespace ra3revo
