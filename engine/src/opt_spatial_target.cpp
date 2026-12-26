#include "engine_core.h"
#include "shared_ai.h"

namespace ra3revo {

// Phase 8A (Direction 4): Zero-Alloc Implicit Per-Player QuadTree Broadphase & Target Wakeup
//   Reads SAGE's live 21+1 ref-counted implicit QuadTrees ([pm + 0x18 + slot*16] & [pm + 0x168])
//   directly with 0.000 ms maintenance overhead and zero heap allocations:
//     1. TgtFind_836A80 (0x00837968, 0x008379B1, 0x008379D3):
//        Replaces 22 function calls/query in 0x007FE750 + 11 stack filters + malloc(0x18)/free()
//        + redundant slot-0 neutral-prop tree walk with a ~25 ns enemy-QuadTree presence check!
//     2. TgtSupp_835770 (0x008368C8 -> 0x00835770 HealFind + 0x00837A81/0x00837B8B -> 0x00835930 AltFind):
//        Inline healthRatio < 1.0f injured check inside QuadTree broadphase skips 100% of full-HP
//        friendly bases without malloc/free or 0x007AE610 relationship evaluations!
// ---------------------------------------------------------------------------
struct QtImplicitNode {
    uint32_t  childObjCount; // +0x00: exact object count in 4 descendant subtrees (0 -> leaf / empty subtree!)
    uintptr_t head;          // +0x04: PartitionNode* linked list at this cell (next at +0x14, part at +0x04)
};

SpatialRelCache g_spRelCache{};

struct EmptyTgtDisk {
    uint32_t  step;
    uint32_t  mask;
    uintptr_t selfObj;
    float     x;
    float     y;
    float     r;
};
static EmptyTgtDisk g_emptyTgtDisk{};

void refreshSpatialRelCache() {
    uintptr_t plList = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePlayerList);
    if (!plList) {
        g_spRelCache.valid = false;
        return;
    }
    uint32_t curF = readSimFrameFast();
    auto fnGetNth = reinterpret_cast<uintptr_t(__thiscall*)(void*, int32_t)>(0x00838F60u);
    auto fnGetRel = reinterpret_cast<uint32_t(__thiscall*)(void*, int32_t, uint32_t)>(0x00839170u);

    uint32_t actCnt = 0u;
    for (int32_t i = 0; i < 20; ++i) {
        uintptr_t p = fnGetNth(reinterpret_cast<void*>(plList), i);
        g_spRelCache.plPtrs[i] = p;
        if (p) {
            int32_t pid = *reinterpret_cast<const int32_t*>(p + 0x20);
            if (pid >= 0 && pid < 20) {
                g_spRelCache.rel3[pid] = fnGetRel(reinterpret_cast<void*>(plList), pid, 3u);
                g_spRelCache.rel4[pid] = fnGetRel(reinterpret_cast<void*>(plList), pid, 4u);
                g_spRelCache.rel7[pid] = fnGetRel(reinterpret_cast<void*>(plList), pid, 7u);
                g_spRelCache.activePtrs[actCnt] = p;
                g_spRelCache.activeBits[actCnt] = (1u << static_cast<uint32_t>(pid));
                ++actCnt;
            }
        }
    }
    g_spRelCache.activeCnt   = actCnt;
    g_spRelCache.disgStep    = 0u;
    g_spRelCache.allDisgMask = 0u;
    g_spRelCache.frame       = curF;
    g_spRelCache.valid       = true;
}

void ensureSpatialRelCache() {
    uint32_t curF = readSimFrameFast();
    if (!g_spRelCache.valid || g_spRelCache.frame != curF) {
        refreshSpatialRelCache();
    }
}

static inline uint32_t getDisguisedPlayerMaskFast() {
    if (g_spRelCache.disgStep != g_updModStep) {
        uint32_t dm = 0u;
        uint32_t n = g_spRelCache.activeCnt;
        for (uint32_t i = 0u; i < n; ++i) {
            uintptr_t p = g_spRelCache.activePtrs[i];
            if (*reinterpret_cast<const int32_t*>(p + 0x125Cu) > 0) {
                dm |= g_spRelCache.activeBits[i];
            }
        }
        g_spRelCache.allDisgMask = dm;
        g_spRelCache.disgStep    = g_updModStep;
    }
    return g_spRelCache.allDisgMask;
}

// Bit-exact O(1) replacement for AITargetHandler::getTargetPlayerMask (0x007FE750)
static inline uint32_t computeTargetPlayerMaskFast(uintptr_t ownerObj) {
    uintptr_t ownerPl = *reinterpret_cast<const uintptr_t*>(ownerObj + 0x418u); // exact 0x006DD460
    if (!ownerPl) return 0u;
    int32_t myPid = *reinterpret_cast<const int32_t*>(ownerPl + 0x20u);
    if (myPid < 0 || myPid >= 20) return 0xFFFFFFFFu;

    ensureSpatialRelCache();
    if (!g_spRelCache.valid) return 0xFFFFFFFFu;

    uint32_t cc = *reinterpret_cast<const uint32_t*>(ownerObj + 0xCCu);
    if ((cc >> 10) & 1u) {
        return g_spRelCache.rel7[myPid];
    }

    uint32_t r3 = g_spRelCache.rel3[myPid];
    uint32_t disgMask = (r3 != 0u) ? (r3 & getDisguisedPlayerMaskFast()) : 0u;
    return g_spRelCache.rel4[myPid] | disgMask;
}

using FnQtDistLeaf = float(__cdecl*)(const float*, void*, float);

enum QtBroadphaseMode : uint32_t {
    QTBM_COMBAT_FIND = 0, // BEF5E0: requires ctrlPlayer != NULL && ((playerMask >> pid) & 1)
    QTBM_HEAL_INJURED,    // BEF5F0 + C1CC64: requires injured (healthRatio < 1.0f), skips unowned teamless props
    QTBM_ALT_ALLY,        // BEF5F0: skips unowned teamless props
    QTBM_MICRO_ENEMY      // BEC210 + C1CBCC: alive & (ctrlPlayer != NULL || team != NULL)
};

static bool qtTreeHasCandidateRec(
    const QtImplicitNode* node, uint32_t childStride,
    int32_t minGX, int32_t minGY, int32_t maxGX, int32_t maxGY,
    int32_t nodeX, int32_t nodeY, int32_t nodeSize,
    const float* pos, float radius, float radiusSq, FnQtDistLeaf fnDist,
    uintptr_t selfObj, uint32_t allowedPlayerMask, QtBroadphaseMode bmode)
{
    for (;;) {
        for (uintptr_t pn = node->head; pn != 0u; pn = *reinterpret_cast<const uintptr_t*>(pn + 0x14u)) {
            uintptr_t part = *reinterpret_cast<const uintptr_t*>(pn + 0x04u);
            if (!part) continue;

            // Distance check FIRST on hot PartitionData (matches 0x00996B23, avoids 99% of cold Object* cache misses!)
            float d = fnDist(pos, reinterpret_cast<void*>(part), radius);
            if (d > radiusSq) continue;

            uintptr_t partVt = *reinterpret_cast<const uintptr_t*>(part);
            auto fnGetObj = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<const uintptr_t*>(partVt + 0x08u));
            uintptr_t cand = fnGetObj(reinterpret_cast<void*>(part));
            if (!cand || cand == selfObj) continue;
            if (*reinterpret_cast<const uint8_t*>(cand + 0x471u) & 1u) continue; // dead

            if (bmode == QTBM_COMBAT_FIND) {
                // Exact BEF5E0 (0x006DE920) check: cand->m_controllingPlayer must be non-null & in allowedPlayerMask!
                uintptr_t ctrlPl = *reinterpret_cast<const uintptr_t*>(cand + 0x418u);
                if (!ctrlPl) continue;
                uint32_t pid = *reinterpret_cast<const uint32_t*>(ctrlPl + 0x20u);
                if (pid >= 32u || ((allowedPlayerMask >> pid) & 1u) == 0u) continue;
                if (*reinterpret_cast<const uint8_t*>(cand + 0x80u) & 1u) continue; // 0x7AC7B6
            } else {
                // Exact BEF5F0 (0x006DE990) / C1CBCC (0x006DE610): unowned teamless props are always NEUTRAL (1) -> rejected!
                uintptr_t ctrlPl = *reinterpret_cast<const uintptr_t*>(cand + 0x418u);
                uintptr_t team   = *reinterpret_cast<const uintptr_t*>(cand + 0x414u);
                if (!ctrlPl && !team) continue;
                if (bmode == QTBM_HEAL_INJURED) {
                    uintptr_t body = *reinterpret_cast<const uintptr_t*>(cand + 0x33Cu);
                    if (!body) continue;
                    uintptr_t bVt = *reinterpret_cast<const uintptr_t*>(body);
                    float hpRatio = reinterpret_cast<float(__thiscall*)(void*)>(
                        *reinterpret_cast<const uintptr_t*>(bVt + 0x40u))(reinterpret_cast<void*>(body));
                    float oneF = *reinterpret_cast<const float*>(0x00BE6200u);
                    if (!(oneF > hpRatio)) continue;
                }
            }
            return true;
        }

        if (node->childObjCount == 0u || nodeSize <= 1) {
            return false;
        }

        int32_t half = nodeSize >> 1;
        int32_t midX = nodeX + half;
        int32_t midY = nodeY + half;
        const QtImplicitNode* childBase = node + 1; // +8 bytes
        uint32_t nextStride = childStride >> 2;

        bool doY0 = (minGY < midY);
        bool doY1 = (maxGY >= midY);
        bool doX0 = (minGX < midX);
        bool doX1 = (maxGX >= midX);

        if (doY0) {
            if (doX0) {
                if (!doX1 && !doY1) {
                    node = childBase;
                    childStride = nextStride;
                    nodeSize = half;
                    continue;
                }
                if (qtTreeHasCandidateRec(childBase, nextStride, minGX, minGY, maxGX, maxGY,
                                          nodeX, nodeY, half, pos, radius, radiusSq, fnDist,
                                          selfObj, allowedPlayerMask, bmode)) return true;
            }
            if (doX1) {
                const QtImplicitNode* c1 = childBase + childStride;
                if (!doY1) {
                    node = c1;
                    childStride = nextStride;
                    nodeX = midX;
                    nodeSize = half;
                    continue;
                }
                if (qtTreeHasCandidateRec(c1, nextStride, minGX, minGY, maxGX, maxGY,
                                          midX, nodeY, half, pos, radius, radiusSq, fnDist,
                                          selfObj, allowedPlayerMask, bmode)) return true;
            }
        }
        if (doY1) {
            if (doX0) {
                const QtImplicitNode* c2 = childBase + (childStride << 1);
                if (!doX1) {
                    node = c2;
                    childStride = nextStride;
                    nodeY = midY;
                    nodeSize = half;
                    continue;
                }
                if (qtTreeHasCandidateRec(c2, nextStride, minGX, minGY, maxGX, maxGY,
                                          nodeX, midY, half, pos, radius, radiusSq, fnDist,
                                          selfObj, allowedPlayerMask, bmode)) return true;
            }
            if (doX1) {
                node = childBase + childStride * 3u;
                childStride = nextStride;
                nodeX = midX;
                nodeY = midY;
                nodeSize = half;
                continue;
            }
        }
        return false;
    }
}

static bool qtHasAnyCandidate(
    const float* pos, float radius, uint32_t distMode,
    uint32_t allowedPlayerMask, uintptr_t selfObj, QtBroadphaseMode bmode)
{
    if (bmode == QTBM_COMBAT_FIND && allowedPlayerMask == 0u) return false;
    if (!(radius >= 0.0f) || distMode > 3u) return true; // conservative fallback for negative/NaN
    uintptr_t outerPm = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePartitionManager);
    if (!outerPm) return true;
    uintptr_t pm = *reinterpret_cast<const uintptr_t*>(outerPm + 0x28u);
    if (!pm) return true;

    int32_t gridDim = *reinterpret_cast<const int32_t*>(pm + 0x180u);
    if (gridDim <= 0) return true;

    float fDim      = static_cast<float>(static_cast<uint32_t>(gridDim));
    float invScale  = *reinterpret_cast<const float*>(pm + 0x17Cu);
    float worldMinX = *reinterpret_cast<const float*>(pm + 0x00u);
    float worldMinY = *reinterpret_cast<const float*>(pm + 0x04u);

    int32_t minGX = static_cast<int32_t>(((pos[0] - radius) - worldMinX) * invScale * fDim);
    int32_t maxGX = static_cast<int32_t>(((pos[0] + radius) - worldMinX) * invScale * fDim);
    int32_t minGY = static_cast<int32_t>(((pos[1] - radius) - worldMinY) * invScale * fDim);
    int32_t maxGY = static_cast<int32_t>(((pos[1] + radius) - worldMinY) * invScale * fDim);
    if (minGX < 0) minGX = 0; else if (minGX >= gridDim) minGX = gridDim - 1;
    if (maxGX < 0) maxGX = 0; else if (maxGX >= gridDim) maxGX = gridDim - 1;
    if (minGY < 0) minGY = 0; else if (minGY >= gridDim) minGY = gridDim - 1;
    if (maxGY < 0) maxGY = 0; else if (maxGY >= gridDim) maxGY = gridDim - 1;

    float radiusSq = radius * radius;
    FnQtDistLeaf fnDist = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + distMode * 4u);
    if (!fnDist) return true;

    auto checkTreeAt = [&](uintptr_t tree) -> bool {
        uintptr_t beg = *reinterpret_cast<const uintptr_t*>(tree + 0x00u);
        uintptr_t end = *reinterpret_cast<const uintptr_t*>(tree + 0x04u);
        if (!beg || beg >= end) return false;
        const auto* root = reinterpret_cast<const QtImplicitNode*>(beg);
        if (root->childObjCount == 0u && root->head == 0u) return false;
        uint32_t stride = static_cast<uint32_t>((end - beg) >> 3) >> 2;
        return qtTreeHasCandidateRec(root, stride, minGX, minGY, maxGX, maxGY,
                                     0, 0, gridDim, pos, radius, radiusSq, fnDist,
                                     selfObj, allowedPlayerMask, bmode);
    };

    // 1. Check active player trees (slots 1..20) FIRST via BSF bit-scan so hits early-exit in ~0.08us!
    unsigned long slotIdx = 0;
    uint32_t playerSlots = (allowedPlayerMask & 0xFFFFFu) << 1;
    while (_BitScanForward(&slotIdx, playerSlots)) {
        playerSlots &= (playerSlots - 1u);
        if (checkTreeAt(pm + 0x18u + static_cast<uint32_t>(slotIdx) * 16u)) {
            return true;
        }
    }

    // 2. Check Slot 0 (unowned/neutral tree [pm + 0x18]) LAST!
    // Note: Slot 21 ([pm + 0x168]) is NEVER visited because all 14 PartitionFilters in
    // 0x836A80 / 0x835770 / 0x835930 / 0x8C6780 have vfn0C (wantSlot21) == 0x0076C230 (return false)!
    if (checkTreeAt(pm + 0x18u)) return true;
    return false;
}

struct Ra3RawPtrVec {
    uintptr_t begin;
    uintptr_t end;
    uintptr_t cap;
};

static inline void freeRa3RawPtrVec(Ra3RawPtrVec& v) {
    if (v.begin) {
        reinterpret_cast<void(__cdecl*)(void*)>(0x00416830u)(reinterpret_cast<void*>(v.begin));
        v.begin = v.end = v.cap = 0u;
    }
}

uint8_t __fastcall Hook_TgtFind_836A80(void* thPtr, void*, uint32_t mode, void* outVec, void* weapPtr) {
    OptFuncScope _of(OF_TGT_FIND);
    using FnOrig = uint8_t(__thiscall*)(void*, uint32_t, void*, void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x00836A80u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !thPtr || !outVec) {
        return fnOrig(thPtr, mode, outVec, weapPtr);
    }

    uintptr_t th = reinterpret_cast<uintptr_t>(thPtr);
    uintptr_t ownerObj = *reinterpret_cast<const uintptr_t*>(th + 0x80);
    if (!ownerObj) {
        return fnOrig(thPtr, mode, outVec, weapPtr);
    }
    if (mode > 2u || (mode == 0u && !weapPtr)) {
        return 0u;
    }

    float pos[3]{};
    float scanRadius = 0.0f;
    if (mode == 0u) {
        uintptr_t w = reinterpret_cast<uintptr_t>(weapPtr);
        scanRadius = reinterpret_cast<float(__thiscall*)(void*)>(0x0099ACE0u)(reinterpret_cast<void*>(w + 0x10));
        reinterpret_cast<void(__thiscall*)(void*, float*)>(0x0085AAA0u)(weapPtr, pos);
    } else {
        float vis = reinterpret_cast<float(__thiscall*)(void*)>(0x006FCA80u)(reinterpret_cast<void*>(ownerObj));
        float mult = *reinterpret_cast<const float*>(th + 0x20);
        scanRadius = vis * mult;
        const float* p = reinterpret_cast<const float*(__thiscall*)(void*)>(0x007FE810u)(thPtr);
        if (!p) return fnOrig(thPtr, mode, outVec, weapPtr);
        pos[0] = p[0]; pos[1] = p[1]; pos[2] = p[2];
    }

    uint32_t playerMask = computeTargetPlayerMaskFast(ownerObj);
    bool provenEmpty = (playerMask == 0u);

    // Intra-UpdateModule frozen-world Triangle-Inequality empty-disk reuse:
    // Eliminates redundant mode=0 weaponRange QuadTree walk 6 insns after mode=2 visionRange returned empty!
    if (!provenEmpty &&
        g_emptyTgtDisk.step == g_updModStep &&
        g_emptyTgtDisk.mask == playerMask &&
        g_emptyTgtDisk.selfObj == ownerObj &&
        scanRadius >= 0.0f) {
        float marginR = g_emptyTgtDisk.r - scanRadius - 0.05f;
        if (marginR >= 0.0f) {
            float dx = pos[0] - g_emptyTgtDisk.x;
            float dy = pos[1] - g_emptyTgtDisk.y;
            if ((dx * dx + dy * dy) <= (marginR * marginR)) {
                provenEmpty = true;
            }
        }
    }

    if (!provenEmpty && !qtHasAnyCandidate(pos, scanRadius, 1u, playerMask, ownerObj, QTBM_COMBAT_FIND)) {
        provenEmpty = true;
        if (g_emptyTgtDisk.step != g_updModStep ||
            g_emptyTgtDisk.selfObj != ownerObj ||
            g_emptyTgtDisk.mask != playerMask ||
            scanRadius > g_emptyTgtDisk.r) {
            g_emptyTgtDisk.step    = g_updModStep;
            g_emptyTgtDisk.mask    = playerMask;
            g_emptyTgtDisk.selfObj = ownerObj;
            g_emptyTgtDisk.x       = pos[0];
            g_emptyTgtDisk.y       = pos[1];
            g_emptyTgtDisk.r       = scanRadius;
        }
    }

    if (provenEmpty) {
        addOptFuncFastHit(OF_TGT_FIND);
        if (g_verifyEnabled) {
            Ra3RawPtrVec verVec{0u, 0u, 0u};
            uint8_t vanRet = fnOrig(thPtr, mode, &verVec, weapPtr);
            g_verifyChecks++;
            g_verifyTgtFindChk++;
            if (vanRet != 0u || verVec.end != verVec.begin) {
                g_verifyMismatches++;
                if (g_logFile && g_verifyMismatchLogs < 32) {
                    g_verifyMismatchLogs++;
                    fprintf(g_logFile, "[VERIFY-MISMATCH] TgtFind_836A80 mode=%u mask=0x%X rad=%.2f vanRet=%u cnt=%u\n",
                            mode, playerMask, scanRadius, static_cast<unsigned>(vanRet),
                            static_cast<unsigned>((verVec.end - verVec.begin) >> 2));
                    fflush(g_logFile);
                }
            }
            freeRa3RawPtrVec(verVec);
        }
        return 0u;
    }

    g_emptyTgtDisk.step = 0u;
    return fnOrig(thPtr, mode, outVec, weapPtr);
}

uint8_t __fastcall Hook_TgtSupp_835770(void* thPtr, void*, void* outVec) {
    OptFuncScope _of(OF_TGT_SUPP);
    using FnOrig = uint8_t(__thiscall*)(void*, void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x00835770u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !thPtr || !outVec) {
        return fnOrig(thPtr, outVec);
    }

    uintptr_t th = reinterpret_cast<uintptr_t>(thPtr);
    uintptr_t ownerObj = *reinterpret_cast<const uintptr_t*>(th + 0x80u);
    if (!ownerObj) return 0u;

    uintptr_t ownerPl = *reinterpret_cast<const uintptr_t*>(ownerObj + 0x418u);
    if (ownerPl) {
        int32_t myPid = *reinterpret_cast<const int32_t*>(ownerPl + 0x20u);
        if (myPid >= 0 && myPid < 20) {
            ensureSpatialRelCache();
            if (g_spRelCache.valid) {
                float vis = reinterpret_cast<float(__thiscall*)(void*)>(0x006FCA80u)(reinterpret_cast<void*>(ownerObj));
                const float* pos = reinterpret_cast<const float*>(ownerObj + 0x38u);
                uint32_t allyMask = g_spRelCache.rel3[myPid];
                if (!qtHasAnyCandidate(pos, vis, 2u, allyMask, ownerObj, QTBM_HEAL_INJURED)) {
                    addOptFuncFastHit(OF_TGT_SUPP);
                    if (g_verifyEnabled) {
                        Ra3RawPtrVec verVec{0u, 0u, 0u};
                        uint8_t vanRet = fnOrig(thPtr, &verVec);
                        g_verifyChecks++;
                        g_verifyTgtSuppChk++;
                        if (vanRet != 0u || verVec.end != verVec.begin) {
                            g_verifyMismatches++;
                            if (g_logFile && g_verifyMismatchLogs < 32) {
                                g_verifyMismatchLogs++;
                                fprintf(g_logFile, "[VERIFY-MISMATCH] TgtSupp_835770 pid=%d rad=%.2f vanRet=%u cnt=%u\n",
                                        myPid, vis, static_cast<unsigned>(vanRet),
                                        static_cast<unsigned>((verVec.end - verVec.begin) >> 2));
                                fflush(g_logFile);
                            }
                        }
                        freeRa3RawPtrVec(verVec);
                    }
                    return 0u;
                }
            }
        }
    }
    return fnOrig(thPtr, outVec);
}

uint8_t __fastcall Hook_TgtAlt_835930(void* thPtr, void*, void* outVec) {
    OptFuncScope _of(OF_TGT_SUPP);
    if (!thPtr) return 0u;
    uintptr_t th = reinterpret_cast<uintptr_t>(thPtr);
    uintptr_t thData = *reinterpret_cast<const uintptr_t*>(th + 0x14u);
    if (!thData || !(*reinterpret_cast<const float*>(thData + 0x0Cu) > 0.0f)) {
        return 0u; // exact 0x00835939..0x00835948 3-insn early return for non-alt-target units!
    }

    using FnOrig = uint8_t(__thiscall*)(void*, void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x00835930u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !outVec) {
        return fnOrig(thPtr, outVec);
    }

    float radius = *reinterpret_cast<const float*>(thData + 0x0Cu);

    uintptr_t ownerObj = *reinterpret_cast<const uintptr_t*>(th + 0x80u);
    if (!ownerObj) return 0u;

    // Exact 0x00835954..0x0083596B early-exit check BEFORE touching PartitionManager (skips 99.9% of units in 15ns!)
    void* altMod = reinterpret_cast<void*(__thiscall*)(void*)>(0x006DE200u)(reinterpret_cast<void*>(ownerObj));
    if (!altMod || reinterpret_cast<int32_t(__thiscall*)(void*)>(0x00A81360u)(altMod) != 1) {
        addOptFuncFastHit(OF_TGT_SUPP);
        if (g_verifyEnabled) {
            Ra3RawPtrVec verVec{0u, 0u, 0u};
            uint8_t vanRet = fnOrig(thPtr, &verVec);
            g_verifyChecks++;
            g_verifyTgtSuppChk++;
            if (vanRet != 0u || verVec.end != verVec.begin) {
                g_verifyMismatches++;
            }
            freeRa3RawPtrVec(verVec);
        }
        return 0u;
    }

    uintptr_t ownerPl = *reinterpret_cast<const uintptr_t*>(ownerObj + 0x418u);
    if (ownerPl) {
        int32_t myPid = *reinterpret_cast<const int32_t*>(ownerPl + 0x20u);
        if (myPid >= 0 && myPid < 20) {
            ensureSpatialRelCache();
            if (g_spRelCache.valid) {
                const float* pos = reinterpret_cast<const float*>(ownerObj + 0x38u);
                uint32_t allyMask = g_spRelCache.rel3[myPid];
                if (!qtHasAnyCandidate(pos, radius, 0u, allyMask, ownerObj, QTBM_ALT_ALLY)) {
                    addOptFuncFastHit(OF_TGT_SUPP);
                    if (g_verifyEnabled) {
                        Ra3RawPtrVec verVec{0u, 0u, 0u};
                        uint8_t vanRet = fnOrig(thPtr, &verVec);
                        g_verifyChecks++;
                        g_verifyTgtSuppChk++;
                        if (vanRet != 0u || verVec.end != verVec.begin) {
                            g_verifyMismatches++;
                            if (g_logFile && g_verifyMismatchLogs < 32) {
                                g_verifyMismatchLogs++;
                                fprintf(g_logFile, "[VERIFY-MISMATCH] TgtAlt_835930 pid=%d rad=%.2f vanRet=%u\n",
                                        myPid, radius, static_cast<unsigned>(vanRet));
                                fflush(g_logFile);
                            }
                        }
                        freeRa3RawPtrVec(verVec);
                    }
                    return 0u;
                }
            }
        }
    }
    return fnOrig(thPtr, outVec);
}



// 5-Core Parallel Read-Only Squad Sensor Pre-Gather + Zero-Alloc QtIterVec for AIMicroManager::gatherSensorInfo (0x008C6780)
constexpr uint32_t MAX_MICRO_SQUAD_UNITS = 128u;
constexpr uint32_t MAX_MICRO_UNIT_CANDS  = 256u;

struct MicroRawCand {
    uintptr_t obj;
    uintptr_t part;
};

struct MicroUnitPre {
    uintptr_t unitObj;
    float     pos[3];
    float     maxRadius;
    uint32_t  candCnt;
    bool      valid;
    bool      consumed;
};

struct QtResultPair {
    uintptr_t obj;
    float     distSq;
};

static MicroUnitPre g_microUnits[MAX_MICRO_SQUAD_UNITS];
static MicroRawCand g_microCands[MAX_MICRO_SQUAD_UNITS][MAX_MICRO_UNIT_CANDS];
static uint32_t     g_microUnitCount  = 0u;
static bool         g_microPreActive  = false;
static bool         g_microDirectMode = false;
static uint32_t     g_microDirectSlotMask = 0u;
static QtIterVec    g_microStaticIter{};
static QtResultPair g_microOutPairs[MAX_MICRO_UNIT_CANDS];

struct MicroGatherCtx {
    uintptr_t pm;
    int32_t   gridDim;
    float     fDim;
    float     invScale;
    float     worldMinX;
    float     worldMinY;
    uint32_t  slotMask;
    uint32_t  unitCount;
    uint32_t  numChunks;
};

static void qtGatherTreeRec(
    const QtImplicitNode* node, uint32_t childStride,
    int32_t minGX, int32_t minGY, int32_t maxGX, int32_t maxGY,
    int32_t nodeX, int32_t nodeY, int32_t nodeSize,
    const float* pos, float maxRad, float maxRadSq, FnQtDistLeaf fnDist1,
    MicroRawCand* outBuf, uint32_t& outCnt, bool& overflow)
{
    for (;;) {
        for (uintptr_t pn = node->head; pn != 0u; pn = *reinterpret_cast<const uintptr_t*>(pn + 0x14u)) {
            uintptr_t part = *reinterpret_cast<const uintptr_t*>(pn + 0x04u);
            if (!part) continue;
            // Distance check FIRST on hot PartitionData (matches 0x00996B23, skips 99% of cold Object* loads!)
            float d = fnDist1(pos, reinterpret_cast<void*>(part), maxRad);
            if (d > maxRadSq) continue;

            uintptr_t partVt = *reinterpret_cast<const uintptr_t*>(part);
            auto fnGetObj = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<const uintptr_t*>(partVt + 0x08u));
            uintptr_t cand = fnGetObj(reinterpret_cast<void*>(part));
            if (!cand) continue;
            // BEC210 (0x006DE870) is always in 0x008C6780's filter chain and rejects dead objects (+0x471 & 1)!
            if (*reinterpret_cast<const uint8_t*>(cand + 0x471u) & 1u) continue;
            // C1CBCC (0x006DE610) requires ENEMIES (rel==0); unowned teamless props are always NEUTRAL (rel==1)!
            if (*reinterpret_cast<const uintptr_t*>(cand + 0x418u) == 0u &&
                *reinterpret_cast<const uintptr_t*>(cand + 0x414u) == 0u) {
                continue;
            }
            if (outCnt < MAX_MICRO_UNIT_CANDS) {
                outBuf[outCnt++] = MicroRawCand{cand, part};
            } else {
                overflow = true;
                return;
            }
        }

        if (node->childObjCount == 0u || nodeSize <= 1) return;

        int32_t half = nodeSize >> 1;
        int32_t midX = nodeX + half;
        int32_t midY = nodeY + half;
        const QtImplicitNode* childBase = node + 1;
        uint32_t nextStride = childStride >> 2;

        bool doY0 = (minGY < midY);
        bool doY1 = (maxGY >= midY);
        bool doX0 = (minGX < midX);
        bool doX1 = (maxGX >= midX);

        if (doY0) {
            if (doX0) {
                if (!doX1 && !doY1) {
                    node = childBase; childStride = nextStride; nodeSize = half; continue;
                }
                qtGatherTreeRec(childBase, nextStride, minGX, minGY, maxGX, maxGY,
                                nodeX, nodeY, half, pos, maxRad, maxRadSq, fnDist1, outBuf, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                const QtImplicitNode* c1 = childBase + childStride;
                if (!doY1) {
                    node = c1; childStride = nextStride; nodeX = midX; nodeSize = half; continue;
                }
                qtGatherTreeRec(c1, nextStride, minGX, minGY, maxGX, maxGY,
                                midX, nodeY, half, pos, maxRad, maxRadSq, fnDist1, outBuf, outCnt, overflow);
                if (overflow) return;
            }
        }
        if (doY1) {
            if (doX0) {
                const QtImplicitNode* c2 = childBase + (childStride << 1);
                if (!doX1) {
                    node = c2; childStride = nextStride; nodeY = midY; nodeSize = half; continue;
                }
                qtGatherTreeRec(c2, nextStride, minGX, minGY, maxGX, maxGY,
                                nodeX, midY, half, pos, maxRad, maxRadSq, fnDist1, outBuf, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                node = childBase + childStride * 3u;
                childStride = nextStride; nodeX = midX; nodeY = midY; nodeSize = half; continue;
            }
        }
        return;
    }
}

static void gatherMicroUnitCands(uint32_t idx, const MicroGatherCtx& ctx, FnQtDistLeaf fnDist1) {
    MicroUnitPre& u = g_microUnits[idx];
    u.candCnt = 0u;
    if (!(u.maxRadius >= 0.0f)) { u.valid = false; return; }

    int32_t minGX = static_cast<int32_t>(((u.pos[0] - u.maxRadius) - ctx.worldMinX) * ctx.invScale * ctx.fDim);
    int32_t maxGX = static_cast<int32_t>(((u.pos[0] + u.maxRadius) - ctx.worldMinX) * ctx.invScale * ctx.fDim);
    int32_t minGY = static_cast<int32_t>(((u.pos[1] - u.maxRadius) - ctx.worldMinY) * ctx.invScale * ctx.fDim);
    int32_t maxGY = static_cast<int32_t>(((u.pos[1] + u.maxRadius) - ctx.worldMinY) * ctx.invScale * ctx.fDim);
    if (minGX < 0) minGX = 0; else if (minGX >= ctx.gridDim) minGX = ctx.gridDim - 1;
    if (maxGX < 0) maxGX = 0; else if (maxGX >= ctx.gridDim) maxGX = ctx.gridDim - 1;
    if (minGY < 0) minGY = 0; else if (minGY >= ctx.gridDim) minGY = ctx.gridDim - 1;
    if (maxGY < 0) maxGY = 0; else if (maxGY >= ctx.gridDim) maxGY = ctx.gridDim - 1;

    float maxRadSq = u.maxRadius * u.maxRadius;
    bool overflow = false;
    MicroRawCand* outBuf = g_microCands[idx];

    for (uint32_t slot = 0; slot < 21u && !overflow; ++slot) {
        if (((ctx.slotMask >> slot) & 1u) == 0u) continue;
        uintptr_t tree = ctx.pm + 0x18u + slot * 16u;
        uintptr_t beg  = *reinterpret_cast<const uintptr_t*>(tree + 0x00u);
        uintptr_t end  = *reinterpret_cast<const uintptr_t*>(tree + 0x04u);
        if (!beg || beg >= end) continue;
        const auto* root = reinterpret_cast<const QtImplicitNode*>(beg);
        if (root->childObjCount == 0u && root->head == 0u) continue;
        uint32_t stride = static_cast<uint32_t>((end - beg) >> 3) >> 2;
        qtGatherTreeRec(root, stride, minGX, minGY, maxGX, maxGY,
                        0, 0, ctx.gridDim, u.pos, u.maxRadius, maxRadSq, fnDist1, outBuf, u.candCnt, overflow);
    }

    // Slot 21 ([pm + 0x168]) is intentionally skipped: all 5 PartitionFilters in 0x008C6780 return false from vfn0C!
    u.valid = !overflow;
}

static void parallelMicroGatherChunk(uint32_t chunkIdx, void* ctxPtr) {
    const auto& ctx = *reinterpret_cast<const MicroGatherCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx.unitCount) / ctx.numChunks;
    uint32_t end   = ((chunkIdx + 1u) * ctx.unitCount) / ctx.numChunks;
    if (start >= end) return;
    int64_t t0 = qpcNow();
    FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
    for (uint32_t i = start; i < end; ++i) {
        gatherMicroUnitCands(i, ctx, fnDist1);
    }
    g_mtWorkerTotalTicks.fetch_add(qpcNow() - t0, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(end - start, std::memory_order_relaxed);
}

void __fastcall Hook_MicroSensor_8C6780(void* microMgr, void*) {
    OptFuncScope _of(OF_MICRO_SENS);
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x008C6780u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !microMgr || g_microPreActive) {
        fnOrig(microMgr);
        return;
    }

    uintptr_t esi      = reinterpret_cast<uintptr_t>(microMgr);
    uintptr_t aiPl     = *reinterpret_cast<const uintptr_t*>(esi + 0x00u);
    uintptr_t team     = *reinterpret_cast<const uintptr_t*>(esi + 0x04u);
    uintptr_t cfg      = *reinterpret_cast<const uintptr_t*>(esi + 0x18u);
    uintptr_t outerPm  = *reinterpret_cast<const uintptr_t*>(ra3::PTR_ThePartitionManager);
    uintptr_t pm       = outerPm ? *reinterpret_cast<const uintptr_t*>(outerPm + 0x28u) : 0u;
    int32_t   gridDim  = pm ? *reinterpret_cast<const int32_t*>(pm + 0x180u) : 0;

    if (!aiPl || !team || !cfg || !pm || gridDim <= 0) {
        fnOrig(microMgr);
        return;
    }

    int32_t aiPid = *reinterpret_cast<const int32_t*>(aiPl + 0x20u);
    if (aiPid < 0 || aiPid >= 20) {
        fnOrig(microMgr);
        return;
    }
    ensureSpatialRelCache();
    if (!g_spRelCache.valid) {
        fnOrig(microMgr);
        return;
    }

    auto* vec = reinterpret_cast<uintptr_t**>(
        reinterpret_cast<void*(__thiscall*)(void*)>(0x00839E80u)(reinterpret_cast<void*>(team)));
    if (!vec || vec[0] >= vec[1]) {
        fnOrig(microMgr);
        return;
    }

    size_t rawCnt = static_cast<size_t>(vec[1] - vec[0]);
    float maxScale = *reinterpret_cast<const float*>(esi + 0x274u);
    if (1.0f > maxScale) maxScale = 1.0f;
    uint32_t mode198 = *reinterpret_cast<const uint32_t*>(esi + 0x198u);
    if (mode198 == 1u) {
        float s48 = *reinterpret_cast<const float*>(cfg + 0x48u);
        if (s48 > maxScale) maxScale = s48;
    } else if (mode198 == 5u) {
        float s34 = *reinterpret_cast<const float*>(cfg + 0x34u);
        if (s34 > maxScale) maxScale = s34;
    }
    float cfg1C = *reinterpret_cast<const float*>(cfg + 0x1Cu);
    auto fnGetVis = reinterpret_cast<float(__thiscall*)(void*)>(0x006FCA80u);

    uint32_t uCnt = 0u;
    bool squadOverflow = false;
    for (size_t i = 0; i < rawCnt; ++i) {
        uintptr_t u = vec[0][i];
        // Exact 0x0084F110..0x0084F13E filter: alive, uncontained, not under construction, and mobile/selectable unit!
        if (!u || (*reinterpret_cast<const uint8_t*>(u + 0x471u) & 1u) != 0u) continue;
        if (*reinterpret_cast<const uintptr_t*>(u + 0x38Cu) != 0u) continue;
        if ((*reinterpret_cast<const uint32_t*>(u + 0x80u) >> 3) & 1u) continue;
        uintptr_t utmpl = *reinterpret_cast<const uintptr_t*>(u + 0x04u);
        if (!utmpl || ((*reinterpret_cast<const uint32_t*>(utmpl + 0xC0u) >> 1) & 1u) == 0u) continue;
        if (uCnt >= MAX_MICRO_SQUAD_UNITS) {
            squadOverflow = true;
            break;
        }
        MicroUnitPre& mu = g_microUnits[uCnt++];
        mu.unitObj   = u;
        mu.pos[0]    = *reinterpret_cast<const float*>(u + 0x38u);
        mu.pos[1]    = *reinterpret_cast<const float*>(u + 0x3Cu);
        mu.pos[2]    = *reinterpret_cast<const float*>(u + 0x40u);
        float vis    = fnGetVis(reinterpret_cast<void*>(u));
        mu.maxRadius = (vis * cfg1C * maxScale) + 0.01f;
        mu.candCnt   = 0u;
        mu.valid     = false;
        mu.consumed  = false;
    }

    if (uCnt == 0u || squadOverflow) {
        fnOrig(microMgr);
        return;
    }

    // 3-Regime Adaptive Zero-Alloc Strategy:
    //   Regime A (uCnt >= 4): 1-pass Squad Bounding Disk broadphase (~0.25us) marks entire marching squad empty!
    //   Regime B (!empty && uCnt >= 16): 5-core parallel pre-gather across worker threads!
    //   Regime C (!empty && uCnt < 16): Direct 1-pass zero-alloc QuadTree gather inside Hook_MicroSensor_Query_8C6AF5
    //             (eliminates malloc/free, C1CBCC::getPlayerMask, intermediate buffer copy, and double fnDist1!).
    bool squadAllEmpty = false;
    uint32_t enemyMask = g_spRelCache.rel4[aiPid];
    if (uCnt >= 4u) {
        float minX = g_microUnits[0].pos[0], maxX = minX;
        float minY = g_microUnits[0].pos[1], maxY = minY;
        for (uint32_t i = 1u; i < uCnt; ++i) {
            float ux = g_microUnits[i].pos[0];
            float uy = g_microUnits[i].pos[1];
            if (ux < minX) minX = ux; else if (ux > maxX) maxX = ux;
            if (uy < minY) minY = uy; else if (uy > maxY) maxY = uy;
        }
        float squadCenter[3] = { 0.5f * (minX + maxX), 0.5f * (minY + maxY), g_microUnits[0].pos[2] };
        float squadRad = 0.0f;
        bool radOk = true;
        for (uint32_t i = 0u; i < uCnt; ++i) {
            if (!(g_microUnits[i].maxRadius >= 0.0f)) { radOk = false; break; }
            float dx = g_microUnits[i].pos[0] - squadCenter[0];
            float dy = g_microUnits[i].pos[1] - squadCenter[1];
            float rNeed = std::sqrt(dx * dx + dy * dy) + g_microUnits[i].maxRadius;
            if (rNeed > squadRad) squadRad = rNeed;
        }
        squadRad += 0.25f;
        if (radOk && squadRad <= 1400.0f &&
            !qtHasAnyCandidate(squadCenter, squadRad, 1u, enemyMask, 0u, QTBM_MICRO_ENEMY)) {
            for (uint32_t i = 0u; i < uCnt; ++i) {
                g_microUnits[i].candCnt = 0u;
                g_microUnits[i].valid   = true;
            }
            squadAllEmpty = true;
        }
    }

    bool useDirectMode = false;
    if (!squadAllEmpty) {
        if (uCnt >= 16u) {
            MicroGatherCtx mctx{};
            mctx.pm        = pm;
            mctx.gridDim   = gridDim;
            mctx.fDim      = static_cast<float>(static_cast<uint32_t>(gridDim));
            mctx.invScale  = *reinterpret_cast<const float*>(pm + 0x17Cu);
            mctx.worldMinX = *reinterpret_cast<const float*>(pm + 0x00u);
            mctx.worldMinY = *reinterpret_cast<const float*>(pm + 0x04u);
            mctx.slotMask  = (enemyMask << 1) | 1u;
            mctx.unitCount = uCnt;
            uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, uCnt / 4u);
            mctx.numChunks = nChunks;
            int64_t tMt0 = qpcNow();
            if (nChunks >= 2u) {
                g_mtDispatches.fetch_add(1u, std::memory_order_relaxed);
                g_pool.parallelFor(nChunks, &parallelMicroGatherChunk, &mctx);
                recordSample(B_AI_PREPASS_MT_WALL, qpcNow() - tMt0);
            } else {
                FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
                for (uint32_t i = 0; i < uCnt; ++i) {
                    gatherMicroUnitCands(i, mctx, fnDist1);
                }
            }
        } else {
            useDirectMode = true;
        }
    }

    g_microDirectMode     = useDirectMode;
    g_microDirectSlotMask = (enemyMask << 1) | 1u;
    g_microUnitCount      = uCnt;
    g_microPreActive      = true;
    fnOrig(microMgr);
    g_microPreActive      = false;
    g_microDirectMode     = false;
    g_microUnitCount      = 0u;
}

static void qtDirectGatherRec(
    const QtImplicitNode* node, uint32_t childStride,
    int32_t minGX, int32_t minGY, int32_t maxGX, int32_t maxGY,
    int32_t nodeX, int32_t nodeY, int32_t nodeSize,
    const float* pos, float rad, float radSq, FnQtDistLeaf fnDist1,
    void* filters, uint32_t& outCnt, bool& overflow)
{
    auto fnApplyChain = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t)>(0x00994280u);
    for (;;) {
        for (uintptr_t pn = node->head; pn != 0u; pn = *reinterpret_cast<const uintptr_t*>(pn + 0x14u)) {
            uintptr_t part = *reinterpret_cast<const uintptr_t*>(pn + 0x04u);
            if (!part) continue;
            float d = fnDist1(pos, reinterpret_cast<void*>(part), rad);
            if (d > radSq) continue;

            uintptr_t partVt = *reinterpret_cast<const uintptr_t*>(part);
            auto fnGetObj = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<const uintptr_t*>(partVt + 0x08u));
            uintptr_t cand = fnGetObj(reinterpret_cast<void*>(part));
            if (!cand) continue;
            if (*reinterpret_cast<const uint8_t*>(cand + 0x471u) & 1u) continue;
            if (*reinterpret_cast<const uintptr_t*>(cand + 0x418u) == 0u &&
                *reinterpret_cast<const uintptr_t*>(cand + 0x414u) == 0u) continue;
            if (filters && !fnApplyChain(filters, cand)) continue;

            if (outCnt < MAX_MICRO_UNIT_CANDS) {
                g_microOutPairs[outCnt++] = QtResultPair{cand, d};
            } else {
                overflow = true;
                return;
            }
        }

        if (node->childObjCount == 0u || nodeSize <= 1) return;

        int32_t half = nodeSize >> 1;
        int32_t midX = nodeX + half;
        int32_t midY = nodeY + half;
        const QtImplicitNode* childBase = node + 1;
        uint32_t nextStride = childStride >> 2;

        bool doY0 = (minGY < midY);
        bool doY1 = (maxGY >= midY);
        bool doX0 = (minGX < midX);
        bool doX1 = (maxGX >= midX);

        if (doY0) {
            if (doX0) {
                if (!doX1 && !doY1) { node = childBase; childStride = nextStride; nodeSize = half; continue; }
                qtDirectGatherRec(childBase, nextStride, minGX, minGY, maxGX, maxGY,
                                  nodeX, nodeY, half, pos, rad, radSq, fnDist1, filters, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                const QtImplicitNode* c1 = childBase + childStride;
                if (!doY1) { node = c1; childStride = nextStride; nodeX = midX; nodeSize = half; continue; }
                qtDirectGatherRec(c1, nextStride, minGX, minGY, maxGX, maxGY,
                                  midX, nodeY, half, pos, rad, radSq, fnDist1, filters, outCnt, overflow);
                if (overflow) return;
            }
        }
        if (doY1) {
            if (doX0) {
                const QtImplicitNode* c2 = childBase + (childStride << 1);
                if (!doX1) { node = c2; childStride = nextStride; nodeY = midY; nodeSize = half; continue; }
                qtDirectGatherRec(c2, nextStride, minGX, minGY, maxGX, maxGY,
                                  nodeX, midY, half, pos, rad, radSq, fnDist1, filters, outCnt, overflow);
                if (overflow) return;
            }
            if (doX1) {
                node = childBase + childStride * 3u;
                childStride = nextStride; nodeX = midX; nodeY = midY; nodeSize = half; continue;
            }
        }
        return;
    }
}

void* __fastcall Hook_MicroSensor_Query_8C6AF5(
    void* pmPtr, void*,
    void* outIter, const float* pos, float radius,
    uint32_t distMode, void* filters, uint32_t sortMode)
{
    using FnOrig = void*(__thiscall*)(void*, void*, const float*, float, uint32_t, void*, uint32_t);
    auto fnOrig = reinterpret_cast<FnOrig>(0x009977E0u);

    if (!g_microPreActive || !g_multiCoreEnabled.load(std::memory_order_relaxed) ||
        !pmPtr || !outIter || !pos || distMode != 1u || sortMode != 0u || !(radius >= 0.0f)) {
        return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
    }

    uintptr_t unitObj = reinterpret_cast<uintptr_t>(pos) - 0x38u;
    uint32_t outCnt = 0u;
    float dbgMaxRad = radius;

    if (g_microDirectMode) {
        uintptr_t pm = *reinterpret_cast<const uintptr_t*>(reinterpret_cast<uintptr_t>(pmPtr) + 0x28u);
        int32_t gridDim = pm ? *reinterpret_cast<const int32_t*>(pm + 0x180u) : 0;
        FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
        if (!pm || gridDim <= 0 || !fnDist1) {
            return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        }
        float fDim      = static_cast<float>(static_cast<uint32_t>(gridDim));
        float invScale  = *reinterpret_cast<const float*>(pm + 0x17Cu);
        float worldMinX = *reinterpret_cast<const float*>(pm + 0x00u);
        float worldMinY = *reinterpret_cast<const float*>(pm + 0x04u);
        int32_t minGX = static_cast<int32_t>(((pos[0] - radius) - worldMinX) * invScale * fDim);
        int32_t maxGX = static_cast<int32_t>(((pos[0] + radius) - worldMinX) * invScale * fDim);
        int32_t minGY = static_cast<int32_t>(((pos[1] - radius) - worldMinY) * invScale * fDim);
        int32_t maxGY = static_cast<int32_t>(((pos[1] + radius) - worldMinY) * invScale * fDim);
        if (minGX < 0) minGX = 0; else if (minGX >= gridDim) minGX = gridDim - 1;
        if (maxGX < 0) maxGX = 0; else if (maxGX >= gridDim) maxGX = gridDim - 1;
        if (minGY < 0) minGY = 0; else if (minGY >= gridDim) minGY = gridDim - 1;
        if (maxGY < 0) maxGY = 0; else if (maxGY >= gridDim) maxGY = gridDim - 1;

        float radSq = radius * radius;
        bool overflow = false;
        for (uint32_t slot = 0; slot < 21u && !overflow; ++slot) {
            if (((g_microDirectSlotMask >> slot) & 1u) == 0u) continue;
            uintptr_t tree = pm + 0x18u + slot * 16u;
            uintptr_t beg  = *reinterpret_cast<const uintptr_t*>(tree + 0x00u);
            uintptr_t end  = *reinterpret_cast<const uintptr_t*>(tree + 0x04u);
            if (!beg || beg >= end) continue;
            const auto* root = reinterpret_cast<const QtImplicitNode*>(beg);
            if (root->childObjCount == 0u && root->head == 0u) continue;
            uint32_t stride = static_cast<uint32_t>((end - beg) >> 3) >> 2;
            qtDirectGatherRec(root, stride, minGX, minGY, maxGX, maxGY,
                              0, 0, gridDim, pos, radius, radSq, fnDist1, filters, outCnt, overflow);
        }
        if (overflow) {
            return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        }
        addOptFuncFastHit(OF_MICRO_SENS);
    } else {
        int matchIdx = -1;
        for (uint32_t i = 0; i < g_microUnitCount; ++i) {
            if (!g_microUnits[i].consumed && g_microUnits[i].unitObj == unitObj) {
                g_microUnits[i].consumed = true;
                if (g_microUnits[i].valid && radius <= g_microUnits[i].maxRadius) {
                    matchIdx = static_cast<int>(i);
                }
                break;
            }
        }
        if (matchIdx < 0) {
            return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        }
        addOptFuncFastHit(OF_MICRO_SENS);
        const MicroUnitPre& mu = g_microUnits[matchIdx];
        dbgMaxRad = mu.maxRadius;
        if (mu.candCnt > 0u) {
            FnQtDistLeaf fnDist1 = *reinterpret_cast<FnQtDistLeaf* const>(0x00CB85E0u + 4u);
            auto fnApplyChain = reinterpret_cast<uint8_t(__thiscall*)(void*, uintptr_t)>(0x00994280u);
            float radiusSq = radius * radius;
            const MicroRawCand* cands = g_microCands[matchIdx];
            for (uint32_t c = 0; c < mu.candCnt; ++c) {
                float d = fnDist1(pos, reinterpret_cast<void*>(cands[c].part), radius);
                if (d > radiusSq) continue;
                if (filters && !fnApplyChain(filters, cands[c].obj)) continue;
                g_microOutPairs[outCnt++] = QtResultPair{cands[c].obj, d};
            }
        }
    }

    uintptr_t begPtr = (outCnt > 0u) ? reinterpret_cast<uintptr_t>(&g_microOutPairs[0]) : 0u;
    uintptr_t endPtr = (outCnt > 0u) ? reinterpret_cast<uintptr_t>(&g_microOutPairs[outCnt]) : 0u;
    g_microStaticIter.begin    = begPtr;
    g_microStaticIter.end      = endPtr;
    g_microStaticIter.cap      = endPtr;
    g_microStaticIter.pad0C    = 0u;
    g_microStaticIter.cur      = begPtr;
    g_microStaticIter.refCount = 0x3FFFFFFFu; // prevents 0x008C6E41 from calling free()!
    *reinterpret_cast<QtIterVec**>(outIter) = &g_microStaticIter;

    if (g_verifyEnabled) {
        QtIterVec* vanIv = nullptr;
        fnOrig(pmPtr, &vanIv, pos, radius, distMode, filters, sortMode);
        g_verifyChecks++;
        g_verifyMicroSensChk++;
        size_t vanCnt = (vanIv && vanIv->end >= vanIv->begin) ? ((vanIv->end - vanIv->begin) >> 3) : 0u;
        bool diff = (vanCnt != outCnt);
        if (!diff && vanCnt > 0u && vanIv) {
            const auto* vp = reinterpret_cast<const QtResultPair*>(vanIv->begin);
            for (size_t k = 0; k < vanCnt; ++k) {
                if (vp[k].obj != g_microOutPairs[k].obj) {
                    diff = true;
                    break;
                }
            }
        }
        if (diff) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] AIMicro_Sensor_8C6780 unit=0x%08X optCnt=%u vanCnt=%u rad=%.2f/%.2f\n",
                        static_cast<unsigned>(unitObj), outCnt, static_cast<unsigned>(vanCnt), radius, dbgMaxRad);
                fflush(g_logFile);
            }
        }
        if (vanIv) {
            auto fnFree = reinterpret_cast<void(__cdecl*)(void*)>(0x00416830u);
            if (vanIv->begin) fnFree(reinterpret_cast<void*>(vanIv->begin));
            fnFree(vanIv);
        }
    }

    return outIter;
}

namespace {

bool installSpatialTargetModule(PatchContext& ctx) {
    bool ok = true;
    ok &= ctx.installCall("Tgt->Find1(836A80)",    0x00837968u, 0x00836A80u, reinterpret_cast<void*>(&Hook_TgtFind_836A80));
    ok &= ctx.installCall("Tgt->Find2(836A80)",    0x008379B1u, 0x00836A80u, reinterpret_cast<void*>(&Hook_TgtFind_836A80));
    ok &= ctx.installCall("Tgt->Find3(836A80)",    0x008379D3u, 0x00836A80u, reinterpret_cast<void*>(&Hook_TgtFind_836A80));
    ok &= ctx.installCall("Tgt->SuppHeal(835770)", 0x008368C8u, 0x00835770u, reinterpret_cast<void*>(&Hook_TgtSupp_835770));
    ok &= ctx.installCall("Tgt->SuppAlt1(835930)", 0x00837A81u, 0x00835930u, reinterpret_cast<void*>(&Hook_TgtAlt_835930));
    ok &= ctx.installCall("Tgt->SuppAlt2(835930)", 0x00837B8Bu, 0x00835930u, reinterpret_cast<void*>(&Hook_TgtAlt_835930));
    ok &= ctx.installCall("Micro->Sens(8C6780)",   0x008CDBA8u, 0x008C6780u, reinterpret_cast<void*>(&Hook_MicroSensor_8C6780));
    ok &= ctx.installCall("Micro->Query(9977E0)",  0x008C6AF5u, 0x009977E0u, reinterpret_cast<void*>(&Hook_MicroSensor_Query_8C6AF5));
    return ok;
}

void clearSpatialTargetCaches() {
    g_spRelCache.valid  = false;
    g_emptyTgtDisk.step = 0u;
    g_microPreActive    = false;
    g_microDirectMode   = false;
    g_microUnitCount    = 0u;
}

void onSpatialPhaseBoundary() {
    g_emptyTgtDisk.step = 0u;
}

const OptModuleDesc kOptSpatialTargetDesc = {
    "opt_spatial_target",
    70,
    &installSpatialTargetModule,
    &clearSpatialTargetCaches,
    &onSpatialPhaseBoundary,
    nullptr,
    nullptr,
};

RA3REVO_REGISTER_OPT(kOptSpatialTargetDesc);

} // namespace
} // namespace ra3revo
