#include "engine_core.h"
#include "shared_ai.h"

namespace ra3revo {

struct ObjCollMeta {
    uintptr_t coll;
    uintptr_t obj;
    uintptr_t tmpl;
    uintptr_t ai;
    uintptr_t aiMod;
    uintptr_t crushMod;
    void*     goalObj;
    uint32_t  objId;
    uint32_t  tmplC0;
    uint32_t  tmplCC;
    uint32_t  tmplD4;
    uint32_t  selfPrio;
    uint32_t  waitLim;
    int8_t    crusherLv;
    int8_t    crushableLv;
    uint8_t   f1; // bit0=canAirHover, bit1=aiPermEarly, bit2=aiPermPostSt5, bit3=aiSpecSkipSelf,
                  // bit4=otherAiReject, bit5=isMoving, bit6=onCooldown, bit7=waitOk
    uint8_t   f2; // bit0=hasContain, bit1=hasTransport3EC, bit2=statusBit5, bit3=flag8CBit6,
                  // bit4=selfFlagsSkip, bit5=crushOtherSkip, bit6=crushSelfSkip, bit7=hasOtherNonCrushMod
};
constexpr uint32_t MAX_OBJ_META = 8192;
constexpr uint32_t OBJ_META_HT_SIZE = 16384;
constexpr uint32_t OBJ_META_HT_MASK = OBJ_META_HT_SIZE - 1;
ObjCollMeta g_objMeta[MAX_OBJ_META];

struct ObjMetaHtSlot {
    uintptr_t coll;
    uint32_t  gen;
    uint16_t  idx;
    uint16_t  pad;
};
ObjMetaHtSlot g_objMetaHt[OBJ_META_HT_SIZE]{};
uint32_t      g_objMetaGen = 1;

inline uint16_t internObjMeta(uintptr_t coll) {
    uint32_t h = static_cast<uint32_t>((coll >> 4) * 2654435761u) & OBJ_META_HT_MASK;
    for (uint32_t p = 0; p < 64; ++p) {
        ObjMetaHtSlot& s = g_objMetaHt[(h + p) & OBJ_META_HT_MASK];
        if (s.gen != g_objMetaGen) {
            if (g_objMetaCount >= MAX_OBJ_META) return 0xFFFFu;
            uint16_t idx = static_cast<uint16_t>(g_objMetaCount++);
            g_objMeta[idx].coll = coll;
            g_objMeta[idx].obj  = coll - 0x74u;
            s.coll = coll;
            s.gen  = g_objMetaGen;
            s.idx  = idx;
            return idx;
        }
        if (s.coll == coll) return s.idx;
    }
    return 0xFFFFu;
}

struct CollDirRes {
    uint8_t  aiMode;    // 0=SkipPerm, 1=RunFull7B78D0, 2=RunDirect786210, 3=SkipSpec
    uint8_t  blockType; // 1..10 from 0x76CEB0 (when aiMode==2)
    uint8_t  dirFlags;  // bit0=otherMov, bit1=relIsAlly(rel==2), bit2=onCooldown, bit3=vehVsInf, bit4=b4FastCapValid
    uint8_t  otherMods; // bit0=runCrushCollide, bit1=runOtherNonCrush
    uint32_t selfPrio;  // arg5 to 0x786210
    uint32_t otherPrio; // arg6 to 0x786210
};

struct CollJob {
    uintptr_t  pairNode;
    uintptr_t  nodeA;
    uintptr_t  nodeB;
    uintptr_t  collA;
    uintptr_t  collB;
    uint32_t   initState;
    uint16_t   metaA;
    uint16_t   metaB;
    uint8_t    flags; // bit0=activeHit, bit7=exoticFallback
    uint8_t    pad[3];
    CollDirRes dirA;
    CollDirRes dirB;
};
constexpr uint32_t MAX_COLL_JOBS = 131072;
CollJob g_collJobs[MAX_COLL_JOBS];

struct CollBatchCtx {
    CollJob*     jobs;
    ObjCollMeta* metas;
    uint32_t     count;
    uint32_t     metaCount;
    uint32_t     numChunks;
    uint32_t     curFrame;
    uint32_t     repathWaitFrames;
    bool         filterOnCollide;
};

// Parallel Stage 1 Reset (0x00998010) context
struct Stage1ResetCtx {
    uintptr_t inner;
    uint32_t  numChunks;
    uintptr_t deadPairs[ra3::WorkerPool::MAX_WORKERS + 1][1024];
    uint32_t  deadCount[ra3::WorkerPool::MAX_WORKERS + 1];
    std::atomic<bool> overflow{false};
};
Stage1ResetCtx g_stage1Ctx{};


// Open-addressing dirty-object set for speculative parallel validation (16384 slots = zero overflow!)
constexpr uint32_t MUTATED_SET_SIZE = 16384;
constexpr uint32_t MUTATED_SET_MASK = MUTATED_SET_SIZE - 1;
uintptr_t g_mutatedObjs[MUTATED_SET_SIZE]{};
bool g_mutatedOverflow = false;

inline void resetMutatedSet() {
    std::memset(g_mutatedObjs, 0, sizeof(g_mutatedObjs));
    g_mutatedOverflow = false;
}

inline void markObjMutated(uintptr_t obj) {
    if (!obj || g_mutatedOverflow) return;
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & MUTATED_SET_MASK;
    for (uint32_t probe = 0; probe < 64; ++probe) {
        uintptr_t& slot = g_mutatedObjs[(h + probe) & MUTATED_SET_MASK];
        if (slot == obj) return;
        if (slot == 0) { slot = obj; return; }
    }
    g_mutatedOverflow = true;
}

inline bool isObjMutated(uintptr_t obj) {
    if (g_mutatedOverflow) return true;
    if (!obj) return false;
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & MUTATED_SET_MASK;
    for (uint32_t probe = 0; probe < 64; ++probe) {
        uintptr_t slot = g_mutatedObjs[(h + probe) & MUTATED_SET_MASK];
        if (slot == obj) return true;
        if (slot == 0) return false;
    }
    return true;
}

// Telemetry counters for Phase 3 pre-filter effectiveness

// Per-tick open-addressed cache for Monotonicity Theorem on sub_69D240(selfObj, goalPos, 0):
// If sub_69D240(selfObj, gp, 0) with [ai+0x180]==0 returns TRUE, then ignoring ANY otherId MUST also return TRUE!
struct GoalPassCacheSlot {
    uintptr_t obj;
    uint32_t  frame;
    uint8_t   passable0; // 1 = passable even with ignoreId=0 -> guaranteed no-op for ALL b5/b6->case5 this tick!
};
constexpr uint32_t GOAL_PASS_CAP = 4096;
constexpr uint32_t GOAL_PASS_MASK = GOAL_PASS_CAP - 1;
GoalPassCacheSlot g_goalPassCache[GOAL_PASS_CAP]{};
uint32_t          g_goalPassGen = 1;

inline void bumpGoalPassGen() {
    g_goalPassGen++;
    if (g_goalPassGen == 0) {
        std::memset(g_goalPassCache, 0, sizeof(g_goalPassCache));
        g_goalPassGen = 1;
    }
}

inline int lookupGoalPass0(uintptr_t obj, uint32_t curGen) {
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & GOAL_PASS_MASK;
    for (uint32_t p = 0; p < 16; ++p) {
        const GoalPassCacheSlot& s = g_goalPassCache[(h + p) & GOAL_PASS_MASK];
        if (s.frame != curGen) return -1;
        if (s.obj == obj) return s.passable0 ? 1 : 0;
    }
    return -1;
}

inline void storeGoalPass0(uintptr_t obj, uint32_t curGen, bool pass0) {
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & GOAL_PASS_MASK;
    for (uint32_t p = 0; p < 16; ++p) {
        GoalPassCacheSlot& s = g_goalPassCache[(h + p) & GOAL_PASS_MASK];
        if (s.frame != curGen || s.obj == obj) {
            s.obj = obj;
            s.frame = curGen;
            s.passable0 = pass0 ? 1 : 0;
            return;
        }
    }
}


inline bool canObjAirHover(uintptr_t obj) {
    uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
    if ((*reinterpret_cast<uint32_t*>(tmpl + 0xC0) >> 14) & 1u) return true;
    uintptr_t ai = *reinterpret_cast<uintptr_t*>(obj + 0x374);
    if (!ai) return false;
    uintptr_t loco = *reinterpret_cast<uintptr_t*>(ai + 0x21C);
    if (!loco) return false;
    uintptr_t locoTmpl = *reinterpret_cast<uintptr_t*>(loco + 0x04);
    return (*reinterpret_cast<uint8_t*>(locoTmpl + 0x08) & 8u) != 0;
}

// Complete 100% pure read-only parallel Stage 1 Reset (0x00998010) across 5 cores!
// Disjoint bucket ranges -> disjoint writes to pair->state (+0x10 = 0).
// Rare dead pairs (nodeA->coll==0 || nodeB->coll==0) are recorded in per-chunk lists
// and unlinked sequentially on the Main Thread in exact bucket order into [inner+0xC05C]!
void parallelStage1ResetChunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<Stage1ResetCtx*>(ctxPtr);
    uint32_t bStart = (chunkIdx * static_cast<uint32_t>(ra3::NUM_CollInner_Buckets)) / ctx->numChunks;
    uint32_t bEnd   = ((chunkIdx + 1) * static_cast<uint32_t>(ra3::NUM_CollInner_Buckets)) / ctx->numChunks;
    auto* buckets = reinterpret_cast<uintptr_t*>(ctx->inner + ra3::OFF_CollInner_Buckets);
    uint32_t dCnt = 0;

    for (uint32_t b = bStart; b < bEnd; ++b) {
        uintptr_t pair = buckets[b];
        while (pair) {
            uintptr_t next = *reinterpret_cast<uintptr_t*>(pair + 0x30);
            uintptr_t nA   = *reinterpret_cast<uintptr_t*>(pair + 0x00);
            uintptr_t nB   = *reinterpret_cast<uintptr_t*>(pair + 0x04);
            if (!nA || !nB) { pair = next; continue; }
            if (*reinterpret_cast<uint32_t*>(nA + 0x14) != 0 || *reinterpret_cast<uint32_t*>(nB + 0x14) != 0) {
                if (*reinterpret_cast<uintptr_t*>(nA + 0x04) != 0 && *reinterpret_cast<uintptr_t*>(nB + 0x04) != 0) {
                    *reinterpret_cast<uint32_t*>(pair + 0x10) = 0;
                } else {
                    if (dCnt < 1024) {
                        ctx->deadPairs[chunkIdx][dCnt++] = pair;
                    } else {
                        ctx->overflow.store(true, std::memory_order_relaxed);
                    }
                }
            }
            pair = next;
        }
    }
    ctx->deadCount[chunkIdx] = dCnt;
}

void runParallelStage1Reset(uintptr_t inner) {
    uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, ra3::WorkerPool::MAX_WORKERS + 1u);
    if (nChunks < 2) {
        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage1_Reset)(reinterpret_cast<void*>(inner));
        return;
    }
    g_stage1Ctx.inner = inner;
    g_stage1Ctx.numChunks = nChunks;
    g_stage1Ctx.overflow.store(false, std::memory_order_relaxed);
    for (uint32_t c = 0; c < nChunks; ++c) g_stage1Ctx.deadCount[c] = 0;

    g_pool.parallelFor(nChunks, &parallelStage1ResetChunk, &g_stage1Ctx);

    if (g_stage1Ctx.overflow.load(std::memory_order_relaxed)) {
        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage1_Reset)(reinterpret_cast<void*>(inner));
        return;
    }

    // Sequential unlink in EXACT bucket order -> bit-exact freelist [inner+0xC05C]!
    for (uint32_t c = 0; c < nChunks; ++c) {
        uint32_t n = g_stage1Ctx.deadCount[c];
        for (uint32_t i = 0; i < n; ++i) {
            uintptr_t pair = g_stage1Ctx.deadPairs[c][i];
            uintptr_t next = *reinterpret_cast<uintptr_t*>(pair + 0x30);
            uintptr_t prevPtr = *reinterpret_cast<uintptr_t*>(pair + 0x2C);
            if (next) {
                *reinterpret_cast<uintptr_t*>(next + 0x2C) = prevPtr;
            }
            *reinterpret_cast<uintptr_t*>(prevPtr) = next;
            *reinterpret_cast<uintptr_t*>(pair + 0x2C) = 0;
            uintptr_t flHead = *reinterpret_cast<uintptr_t*>(inner + 0xC05C);
            *reinterpret_cast<uintptr_t*>(pair + 0x30) = flHead;
            *reinterpret_cast<uintptr_t*>(inner + 0xC05C) = pair;
        }
    }
    *reinterpret_cast<uint32_t*>(inner + 0xC060) = static_cast<uint32_t>(ra3::NUM_CollInner_Buckets - 1);
    *reinterpret_cast<uintptr_t*>(inner + 0xC064) = 0;

    if (g_verifyEnabled) {
        g_verifyChecks++;
        g_verifyS1Chk++;
        auto* buckets = reinterpret_cast<uintptr_t*>(inner + ra3::OFF_CollInner_Buckets);
        for (size_t b = 0; b < ra3::NUM_CollInner_Buckets; ++b) {
            uintptr_t pair = buckets[b];
            while (pair) {
                uintptr_t nA = *reinterpret_cast<uintptr_t*>(pair + 0x00);
                uintptr_t nB = *reinterpret_cast<uintptr_t*>(pair + 0x04);
                if (*reinterpret_cast<uint32_t*>(nA + 0x14) != 0 || *reinterpret_cast<uint32_t*>(nB + 0x14) != 0) {
                    if (*reinterpret_cast<uintptr_t*>(nA + 0x04) == 0 || *reinterpret_cast<uintptr_t*>(nB + 0x04) == 0 ||
                        *reinterpret_cast<uint32_t*>(pair + 0x10) != 0) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] Stage1Reset bucket=%zu pair=0x%08X state=%u\n",
                                    b, static_cast<unsigned>(pair), *reinterpret_cast<uint32_t*>(pair + 0x10));
                            fflush(g_logFile);
                        }
                        break;
                    }
                }
                pair = *reinterpret_cast<uintptr_t*>(pair + 0x30);
            }
        }
    }
}

// Phase 4B: 5-Core Per-Object Pre-Pass — computes all per-unit invariants ONCE per ~1,800 unique colliders
// instead of redundantly 80,000+ times per tick!
void parallelObjMetaChunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<CollBatchCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx->metaCount) / ctx->numChunks;
    uint32_t end   = ((chunkIdx + 1) * ctx->metaCount) / ctx->numChunks;
    if (start >= end) return;

    int64_t t0 = qpcNow();
    for (uint32_t i = start; i < end; ++i) {
        ObjCollMeta& m = ctx->metas[i];
        uintptr_t coll = m.coll;
        uintptr_t obj  = coll - 0x74;
        uintptr_t tmpl = *reinterpret_cast<uintptr_t*>(obj + 0x04);
        uintptr_t ai   = *reinterpret_cast<uintptr_t*>(obj + 0x374);

        m.obj    = obj;
        m.tmpl   = tmpl;
        m.ai     = ai;
        m.aiMod  = 0;
        m.crushMod = 0;
        m.goalObj  = nullptr;
        m.objId    = *reinterpret_cast<uint32_t*>(obj + 0xDC);
        m.waitLim  = 0;
        if (!tmpl) {
            m.tmplC0 = m.tmplCC = m.tmplD4 = 0;
            m.selfPrio = 0;
            m.crusherLv = 0;
            m.crushableLv = 0;
            m.f1 = 0;
            m.f2 = 0x80u;
            continue;
        }
        m.tmplC0   = *reinterpret_cast<uint32_t*>(tmpl + 0xC0);
        m.tmplCC   = *reinterpret_cast<uint32_t*>(tmpl + 0xCC);
        m.tmplD4   = *reinterpret_cast<uint32_t*>(tmpl + 0xD4);

        uintptr_t tmpl14 = *reinterpret_cast<uintptr_t*>(tmpl + 0x14);
        uint32_t prio = tmpl14 ? *reinterpret_cast<uint32_t*>(tmpl14 + 0x12C) : 0u;
        if (((*reinterpret_cast<uint32_t*>(obj + 0x90)) >> 21) & 1u) prio += 100u;
        m.selfPrio = prio;

        uint8_t f1 = 0;
        uint8_t f2 = 0;

        // Scan collide module vector ONCE per object!
        uintptr_t beg = *reinterpret_cast<uintptr_t*>(coll + 0x2A0);
        uintptr_t endM = *reinterpret_cast<uintptr_t*>(coll + 0x2A4);
        if (endM > beg) {
            auto** mods = reinterpret_cast<uintptr_t**>(beg);
            size_t cnt = (endM - beg) >> 2;
            for (size_t k = 0; k < cnt; ++k) {
                uintptr_t mod = reinterpret_cast<uintptr_t>(mods[k]);
                if (!mod) continue;
                uintptr_t vtMod = *reinterpret_cast<uintptr_t*>(mod);
                if (!vtMod) { f2 |= 0x80u; continue; }
                uintptr_t fn  = *reinterpret_cast<uintptr_t*>(vtMod);
                if (fn == ra3::FN_AIUpdate_OnCollide) {
                    if (!m.aiMod) m.aiMod = mod;
                    else f2 |= 0x80u;
                } else if (fn == ra3::FN_CrushCollide_OnCollide) {
                    if (!m.crushMod) m.crushMod = mod;
                    else f2 |= 0x80u;
                } else if (fn == 0x007C8940u) {
                    if (*reinterpret_cast<uint8_t*>(mod + 0x1Cu) != 0) f2 |= 0x80u;
                } else if (fn == 0x006D40E0u) {
                    // Audited CollideMod_6D40E0: calls [mod-4]->vfn+0x10(otherObj) first!
                    //   0x007A8B80 always returns false (100% no-op!)
                    //   0x00791FD0 returns false when [base+0x24]==[base+0x28] || [base+0x20]==0!
                    uintptr_t base4 = mod - 4;
                    uintptr_t vt4 = *reinterpret_cast<uintptr_t*>(base4);
                    uintptr_t fn10 = vt4 ? *reinterpret_cast<uintptr_t*>(vt4 + 0x10) : 0;
                    if (fn10 == 0x007A8B80u) {
                        // always no-op!
                    } else if (fn10 == 0x00791FD0u) {
                        if (*reinterpret_cast<uintptr_t*>(base4 + 0x24) != *reinterpret_cast<uintptr_t*>(base4 + 0x28) &&
                            *reinterpret_cast<uintptr_t*>(base4 + 0x20) != 0) {
                            f2 |= 0x80u;
                        }
                    } else {
                        f2 |= 0x80u;
                    }
                } else if (fn == 0x007CD250u) {
                    // Audited CollideMod_7CD250: returns immediately with ZERO writes when dword[mod+0x14] == 0!
                    if (*reinterpret_cast<uint32_t*>(mod + 0x14u) != 0) f2 |= 0x80u;
                } else {
                    f2 |= 0x80u;
                }
            }
        }

        // Common object flags
        if ((*reinterpret_cast<uintptr_t*>(obj + 0x328) != 0) ||
            (*reinterpret_cast<uintptr_t*>(obj + 0x32C) != *reinterpret_cast<uintptr_t*>(obj + 0x330))) {
            f2 |= 0x01u; // hasContain
        }
        if (*reinterpret_cast<uint32_t*>(obj + 0x3EC) != 0) f2 |= 0x02u; // hasTransport3EC
        if ((*reinterpret_cast<uint32_t*>(obj + 0x26C) & 0x20u) != 0) f2 |= 0x04u; // statusBit5
        if (((*reinterpret_cast<uint32_t*>(obj + 0x8C)) >> 6) & 1u) f2 |= 0x08u; // flag8CBit6
        if (((*reinterpret_cast<uint32_t*>(obj + 0x80)) >> 4) & 1u) f2 |= 0x10u; // selfFlagsSkip (== coll+0x0C)

        // Air/hover flag
        uintptr_t loco = ai ? *reinterpret_cast<uintptr_t*>(ai + 0x21C) : 0;
        bool airHover = ((m.tmplC0 >> 14) & 1u) != 0;
        if (!airHover && loco) {
            uintptr_t locoTmpl = *reinterpret_cast<uintptr_t*>(loco + 0x04);
            if (locoTmpl) airHover = ((*reinterpret_cast<uint8_t*>(locoTmpl + 0x08) & 8u) != 0);
        }
        if (airHover) f1 |= 0x01u;

        // AI invariants
        if (ai) {
            uintptr_t vtAI = *reinterpret_cast<uintptr_t*>(ai);
            uint8_t mov = reinterpret_cast<FnBoolU8>(ra3::FN_AI_IsMoving)(reinterpret_cast<void*>(ai), 0);
            if (mov) f1 |= 0x20u;
            uint8_t v274 = reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtAI + 0x274))(reinterpret_cast<void*>(ai));
            uint8_t s6EF = reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai));
            if (!v274 || s6EF) f1 |= 0x10u; // otherAiReject

            bool specSelf = (!mov || !v274 || s6EF);
            if (!specSelf && loco && (((*reinterpret_cast<uint32_t*>(loco + 0x40)) >> 7) & 1u)) specSelf = true;
            if (!specSelf && ((m.tmplC0 >> 10) & 1u)) {
                uintptr_t sm = *reinterpret_cast<uintptr_t*>(ai + 0x3C);
                uintptr_t st = sm ? *reinterpret_cast<uintptr_t*>(sm + 4) : 0;
                uint32_t stId = st ? *reinterpret_cast<uint32_t*>(st + 4) : 0xF423Fu;
                if (stId == 0x12u) specSelf = true;
            }
            if (specSelf) f1 |= 0x08u;

            if (m.aiMod) {
                if (*reinterpret_cast<uint8_t*>(m.aiMod + 0x414) != 0 ||
                    *reinterpret_cast<uint8_t*>(m.aiMod + 0x415) != 0 ||
                    *reinterpret_cast<uint32_t*>(m.aiMod + 0x174) > ctx->curFrame) {
                    f1 |= 0x02u; // aiPermEarly
                }
                if (((m.tmplD4 >> 12) & 1u) != 0 || *reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0) {
                    f1 |= 0x04u; // aiPermPostSt5
                }
                uint32_t elapsed = ctx->curFrame - *reinterpret_cast<uint32_t*>(ai + 0x1A0);
                if (elapsed < ctx->repathWaitFrames) f1 |= 0x40u; // onCooldown
                uint32_t wl = reinterpret_cast<FnU32_0>(0x006D8E40u)(reinterpret_cast<void*>(obj)) * 2u + 1u;
                m.waitLim = wl;
                if (*reinterpret_cast<uint32_t*>(ai + 0x190) <= wl) f1 |= 0x80u; // waitOk
            }

            m.goalObj = reinterpret_cast<FnPtrThiscall0>(*reinterpret_cast<uintptr_t*>(vtAI + 0x24C))(reinterpret_cast<void*>(ai));
        }

        // CrushCollide invariants (precomputed ONCE per object!)
        m.crusherLv   = reinterpret_cast<FnI8Thiscall>(ra3::FN_Obj_GetCrusherLevel)(reinterpret_cast<void*>(obj));
        m.crushableLv = reinterpret_cast<FnI8Thiscall>(ra3::FN_Obj_GetCrushableLevel)(reinterpret_cast<void*>(obj));

        bool crushOtherSkip = ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) != 0) || (((m.tmplCC >> 10) & 1u) != 0);
        if (!crushOtherSkip) {
            if (!reinterpret_cast<FnPtrThiscall0>(0x006DD170u)(reinterpret_cast<void*>(obj))) {
                crushOtherSkip = true;
            } else if (*reinterpret_cast<uint8_t*>(tmpl + 0x311) == 0 &&
                       (((*reinterpret_cast<uint32_t*>(obj + 0x98)) >> 27) & 1u) == 0) {
                if ((((*reinterpret_cast<uint32_t*>(obj + 0x84)) >> 19) & 1u) != 0 || !loco) {
                    crushOtherSkip = true;
                } else {
                    float spd = *reinterpret_cast<const float*>(loco + 0x38);
                    if (spd <= *reinterpret_cast<const float*>(0x00BE8B30u) ||
                        spd <= *reinterpret_cast<const float*>(0x00BE6670u)) {
                        crushOtherSkip = true;
                    }
                }
            }
        }
        if (crushOtherSkip) f2 |= 0x20u;

        bool crushSelfSkip = ((*reinterpret_cast<uint8_t*>(obj + 0x9A) & 1u) != 0) ||
                             ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) != 0) ||
                             ((f2 & 0x08u) != 0);
        if (!crushSelfSkip) {
            uintptr_t body = *reinterpret_cast<uintptr_t*>(obj + 0x378);
            if (body && *reinterpret_cast<uint8_t*>(body + 0xE0) != 0) crushSelfSkip = true;
        }
        if (crushSelfSkip) f2 |= 0x40u;

        m.f1 = f1;
        m.f2 = f2;
    }
    int64_t dt = qpcNow() - t0;
    g_mtWorkerTotalTicks.fetch_add(dt, std::memory_order_relaxed);
}

// Complete 100% pure read-only parallel evaluator for AIUpdateInterface::onCollide (0x007B78D0 + 0x00796AA0 + 0x0076CEB0)
// using precomputed ObjCollMeta (ZERO redundant virtual/function calls across 83k+ pair directions!).
inline void evalAIOnCollideMeta(const ObjCollMeta& ms, const ObjCollMeta& mo, CollDirRes& out) {
    if (ms.f1 & 0x02u) { out.aiMode = 0; return; } // aiPermEarly (414/415/174>frame)

    uintptr_t mod = ms.aiMod;
    uint32_t otherId = mo.objId;
    if (otherId == *reinterpret_cast<uint32_t*>(mod + 0x158)) { out.aiMode = 0; return; }

    uintptr_t ai = ms.ai;
    if (!ai) { out.aiMode = 1; return; }
    uintptr_t ignBeg = *reinterpret_cast<uintptr_t*>(ai + 0x474);
    uintptr_t ignEnd = *reinterpret_cast<uintptr_t*>(ai + 0x478);
    for (uintptr_t p = ignBeg; p < ignEnd; p += 0x14) {
        if (*reinterpret_cast<uint32_t*>(p + 8) == otherId) { out.aiMode = 0; return; }
    }

    // If both are air/hover, 0x76CCC0 can adjust speed -> must run original 0x007B78D0 on Main Thread!
    if ((ms.f1 & 0x01u) && (mo.f1 & 0x01u)) {
        g_aiMode1Reasons[0].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    if (otherId == *reinterpret_cast<uint32_t*>(mod + 0x4E8)) { out.aiMode = 0; return; }

    // SSE2-accelerated 0x6F0500: m_collidedIDs ([ai+0x514..0x518])
    auto* colBeg = *reinterpret_cast<const uint32_t**>(ai + 0x514);
    auto* colEnd = *reinterpret_cast<const uint32_t**>(ai + 0x518);
    if (colBeg < colEnd && sse2ContainsU32(colBeg, colEnd, otherId)) { out.aiMode = 0; return; }

    uintptr_t otherAI = mo.ai;
    if (!otherAI) { out.aiMode = 0; return; }

    uintptr_t selfObj  = ms.obj;
    uintptr_t otherObj = mo.obj;

    // Template checks (0x7B7951..0x7B79A1)
    uint32_t rel = 0xFFFFFFFFu;
    if (((ms.tmplCC >> 10) & 1u) && ((mo.tmplCC >> 10) & 1u)) {
        rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj));
        if (rel != 0) { out.aiMode = 0; return; }
    }
    if (((ms.tmplCC >> 27) & 1u) && ((mo.tmplC0 >> 10) & 1u)) {
        out.aiMode = 0; return;
    }

    // Status bit 5 (garrison/capture) -> must run full 0x007B78D0 on Main Thread
    if (ms.f2 & 0x04u) {
        g_aiMode1Reasons[1].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // Monotonic early exits directly from handleCollisionWithUnit (0x00786232 & 0x00786243)!
    if (ms.f1 & 0x04u) { out.aiMode = 0; return; }

    // Fast guard for transports (+0x3EC != 0) -> Main Thread
    if ((ms.f2 & 0x02u) || (mo.f2 & 0x02u)) {
        g_aiMode1Reasons[2].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // Ultra-fast 1-instruction precomputed reject: replaces loco+0x40, IsMoving, 2x v274, stId==0x12, 2x 6EF8A0!
    if ((ms.f1 & 0x08u) || (mo.f1 & 0x10u)) { out.aiMode = 3; return; }

    if (rel == 0xFFFFFFFFu) {
        rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj));
    }
    if (rel == 0 && reinterpret_cast<FnSub75CE20>(ra3::FN_Obj_Sub75CE20)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj), 2u)) {
        out.aiMode = 3; return;
    }

    if (((ms.tmplCC >> 10) & 1u) && rel == 2u) {
        if (*reinterpret_cast<uint32_t*>(selfObj + 0x454) != 1u) { out.aiMode = 3; return; }
        g_aiMode1Reasons[3].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // 0x7B7B32..0x7B7B9E: obj+0x8C bit 6 ignore-list check
    if (ms.f2 & 0x08u) {
        auto* b = *reinterpret_cast<const uint32_t**>(otherObj + 0x4B8);
        auto* e = *reinterpret_cast<const uint32_t**>(otherObj + 0x4BC);
        if (b < e && sse2ContainsU32(b, e, ms.objId)) { out.aiMode = 3; return; }
    } else if (mo.f2 & 0x08u) {
        auto* b = *reinterpret_cast<const uint32_t**>(selfObj + 0x4B8);
        auto* e = *reinterpret_cast<const uint32_t**>(selfObj + 0x4BC);
        if (b < e && sse2ContainsU32(b, e, otherId)) { out.aiMode = 3; return; }
    }

    // 0x796B8E..0x796BCC: goal-object match check using precomputed goalObj (ZERO virtual calls!)
    if (mo.goalObj == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
    if (mo.goalObj != nullptr && mo.goalObj == ms.goalObj) {
        float d2 = reinterpret_cast<FnFloatPtr1>(0x0068A450u)(reinterpret_cast<void*>(selfObj), mo.goalObj);
        float thresh = *reinterpret_cast<const float*>(0x00BE6708u);
        if (thresh > d2) { out.aiMode = 3; return; }
    }

    // 0x796D15: findBlockingAhead(ai, otherObj) — pure read-only, ZERO locks!
    uint32_t blockType = reinterpret_cast<FnU32Ptr1>(ra3::FN_AI_FindBlockingAhead)(
        reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj));
    if (blockType == 0) { out.aiMode = 3; return; }

    // 0x7B79F0..0x7B7A63: contain-module checks
    if (mo.f2 & 0x01u) {
        void* cm1 = reinterpret_cast<FnFindContain>(ra3::FN_Obj_FindContain)(
            reinterpret_cast<void*>(otherObj), reinterpret_cast<void*>(selfObj), 1u);
        if (cm1) {
            uintptr_t vtCM = *reinterpret_cast<uintptr_t*>(cm1);
            if (reinterpret_cast<FnCanContain>(*reinterpret_cast<uintptr_t*>(vtCM + 0x94))(
                    cm1, reinterpret_cast<void*>(selfObj), 1u, 0u)) {
                if (ms.goalObj == reinterpret_cast<void*>(otherObj)) { out.aiMode = 3; return; }
            }
        }
    }
    if (ms.f2 & 0x01u) {
        void* cm2 = reinterpret_cast<FnFindContain>(ra3::FN_Obj_FindContain)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj), 1u);
        if (cm2) {
            uintptr_t vtCM = *reinterpret_cast<uintptr_t*>(cm2);
            if (reinterpret_cast<FnCanContain>(*reinterpret_cast<uintptr_t*>(vtCM + 0x94))(
                    cm2, reinterpret_cast<void*>(otherObj), 1u, 0u)) {
                if (mo.goalObj == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
            }
        }
    }

    // 0x7B79A8..0x7B79EA: lock-free pre-check for 0x716660(selfObj)==otherObj & 0x716660(otherObj)==selfObj
    auto mightTargetMatch = [](uintptr_t obj, uintptr_t aiPtr, uint32_t targetId) -> bool {
        if ((*reinterpret_cast<uint8_t*>(obj + 0x471) & 1u) != 0) return false;
        uintptr_t h1 = *reinterpret_cast<uintptr_t*>(aiPtr + 0x484);
        if (h1) {
            if (*reinterpret_cast<uint32_t*>(h1 + 0x2C) == targetId ||
                *reinterpret_cast<uint32_t*>(h1 + 0x24) == targetId ||
                *reinterpret_cast<uint8_t*>(h1 + 0xA0) != 0) return true;
        }
        uintptr_t ws = *reinterpret_cast<uintptr_t*>(obj + 0x37C);
        if (ws) {
            auto* b = *reinterpret_cast<uintptr_t**>(ws + 0x24);
            auto* e = *reinterpret_cast<uintptr_t**>(ws + 0x28);
            for (auto* p = b; p < e; ++p) {
                uintptr_t w = *p;
                if (!w) continue;
                uintptr_t vtW = *reinterpret_cast<uintptr_t*>(w);
                if (!vtW) continue;
                uintptr_t sl = reinterpret_cast<uintptr_t(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtW + 0x10))(reinterpret_cast<void*>(w));
                if (sl) {
                    uintptr_t h2 = *reinterpret_cast<uintptr_t*>(sl + 0x90);
                    if (h2 && (*reinterpret_cast<uint32_t*>(h2 + 0x2C) == targetId ||
                               *reinterpret_cast<uint32_t*>(h2 + 0x24) == targetId ||
                               *reinterpret_cast<uint8_t*>(h2 + 0xA0) != 0)) return true;
                }
            }
        }
        return false;
    };
    if (mightTargetMatch(selfObj, ai, otherId)) {
        void* c1 = reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetContainerA)(reinterpret_cast<void*>(selfObj));
        if (c1 == reinterpret_cast<void*>(otherObj)) { out.aiMode = 3; return; }
    }
    if (mightTargetMatch(otherObj, otherAI, ms.objId)) {
        void* c2 = reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetContainerA)(reinterpret_cast<void*>(otherObj));
        if (c2 == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
    }

    uint8_t otherMov = (mo.f1 & 0x20u) ? 1u : 0u;
    uint32_t selfPrio  = ms.selfPrio;
    uint32_t otherPrio = mo.selfPrio;

    bool vehVsInf = (blockType != 1u) && (((mo.tmplC0 >> 10) & 1u) != 0) && (((ms.tmplC0 >> 10) & 1u) == 0);
    bool onCooldown = (ms.f1 & 0x40u) != 0;

    if ((ms.f1 & 0x80u) && !vehVsInf) {
        if (blockType > 6u) {
            out.aiMode = 3; return;
        }
        if (onCooldown && rel == 2u) {
            if (blockType == 1u || blockType == 2u || blockType == 5u) {
                out.aiMode = 3; return;
            }
        }
        if (blockType == 1u) {
            if (reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF8F0u)(
                    reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj))) {
                out.aiMode = 3; return;
            }
        } else if (blockType == 3u) {
            if (reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006F04D0u)(
                    reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj))) {
                out.aiMode = 3; return;
            }
        } else if (blockType == 6u) {
            if (reinterpret_cast<uint8_t(__thiscall*)(void*, uint32_t)>(0x006EF960u)(
                    reinterpret_cast<void*>(ai), otherId)) {
                out.aiMode = 3; return;
            }
            if (onCooldown && rel == 2u) {
                bool goesToCase5 = (selfPrio > otherPrio) ||
                    (selfPrio == otherPrio &&
                     !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                         reinterpret_cast<void*>(otherAI), reinterpret_cast<void*>(selfObj)));
                if (goesToCase5) {
                    out.aiMode = 3; return;
                }
            }
        }
    }

    out.aiMode    = 2;
    out.blockType = static_cast<uint8_t>(blockType);
    out.dirFlags  = (otherMov ? 1u : 0u) | ((rel == 2u) ? 2u : 0u) | (onCooldown ? 4u : 0u) | (vehVsInf ? 8u : 0u);
    out.selfPrio  = selfPrio;
    out.otherPrio = otherPrio;
}

// Phase 4A + 4B: Meta-accelerated CrushCollide pre-filter (fixes FrontCrushOnly=1 friendly leak -> kills 367k OthRan!)
inline bool prefilterCrushCollideMeta(const ObjCollMeta& ms, const ObjCollMeta& mo) {
    if ((mo.f2 & 0x20u) || (ms.f2 & 0x40u)) return false; // 1-cycle skip for 95% of pairs!
    if (mo.crusherLv < ms.crushableLv) return false;

    uintptr_t mod = ms.crushMod;
    auto* beg = *reinterpret_cast<const uint32_t**>(mod + 0x24);
    auto* end = *reinterpret_cast<const uint32_t**>(mod + 0x28);
    if (beg < end && sse2ContainsU32(beg, end, mo.objId)) return false;

    if (mo.crusherLv == ms.crushableLv &&
        !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006FB430u)(
            reinterpret_cast<void*>(mo.obj), reinterpret_cast<void*>(ms.obj))) {
        return false;
    }

    // 0x7A3720..0x7A37B4: Friendly-unit no-crush filter — reached for BOTH FrontCrushOnly==0 AND FrontCrushOnly==1!
    // (0x7A3657..0x7A371A is pure read-only dot-product math that either early-returns or falls through to 0x7A3720!)
    uintptr_t modData = *reinterpret_cast<uintptr_t*>(mod - 0x0C);
    if (modData &&
        (ms.tmplC0 & 1u) == 0 &&
        (*reinterpret_cast<uint32_t*>(mo.obj + 0x84) & ((1u << 28) | (1u << 22))) == 0 &&
        (((*reinterpret_cast<uint32_t*>(mo.obj + 0xB0)) >> 21) & 1u) == 0 &&
        (((*reinterpret_cast<uint32_t*>(ms.tmpl + 0xDC)) >> 7) & 1u) == 0 &&
        *reinterpret_cast<uint8_t*>(mo.tmpl + 0x310) == 0 &&
        *reinterpret_cast<uint8_t*>(modData + 0x12) == 0) {
        uint32_t rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(mo.obj), reinterpret_cast<void*>(ms.obj));
        if (rel != 0 &&
            (((*reinterpret_cast<uint32_t*>(ms.tmpl + 0xE0)) >> 15) & 1u) == 0 &&
            (((ms.f2 & 0x04u) == 0) || (((*reinterpret_cast<uint32_t*>(ms.tmpl + 0xD8)) >> 12) & 1u) == 0)) {
            return false;
        }
    }
    return true;
}

inline void evalDirMeta(const ObjCollMeta& ms, const ObjCollMeta& mo,
                        CollDirRes& out, uint32_t& outAiSkip, uint32_t& outCrushSkip) {
    out.aiMode = 0;
    out.otherMods = 0;
    if ((mo.f2 & 0x10u) || (ms.f2 & 0x10u)) return;

    if (ms.aiMod) {
        evalAIOnCollideMeta(ms, mo, out);
        if (out.aiMode == 0) outAiSkip++;
    }
    if (ms.crushMod) {
        if (prefilterCrushCollideMeta(ms, mo)) {
            out.otherMods |= 0x01u;
        } else {
            outCrushSkip++;
        }
    }
    if (ms.f2 & 0x80u) {
        out.otherMods |= 0x02u;
    }
}

void parallelCollStage3Chunk(uint32_t chunkIdx, void* ctxPtr) {
    auto* ctx = reinterpret_cast<CollBatchCtx*>(ctxPtr);
    uint32_t start = (chunkIdx * ctx->count) / ctx->numChunks;
    uint32_t end = ((chunkIdx + 1) * ctx->count) / ctx->numChunks;
    if (start >= end) return;

    int64_t t0 = qpcNow();
    auto fnIsOverlap = reinterpret_cast<FnIsOverlapping>(ra3::FN_Object_IsOverlapping);
    uint32_t localAiSkip = 0;
    uint32_t localCrushSkip = 0;

    for (uint32_t i = start; i < end; ++i) {
        CollJob& j = ctx->jobs[i];
        if (j.metaA == 0xFFFFu || j.metaB == 0xFFFFu) {
            j.flags = 0x80u;
            continue;
        }

        const ObjCollMeta& mA = ctx->metas[j.metaA];
        const ObjCollMeta& mB = ctx->metas[j.metaB];
        uint32_t st = j.initState;
        if (st == 0) {
            uint8_t hit = fnIsOverlap(reinterpret_cast<void*>(mA.obj), reinterpret_cast<void*>(mB.obj), 2);
            st = hit ? 1u : 2u;
            *reinterpret_cast<uint32_t*>(j.pairNode + 0x10) = st;
        }
        if (st != 1u) {
            j.flags = 0;
            continue;
        }

        j.flags = 0x01u;
        evalDirMeta(mA, mB, j.dirA, localAiSkip, localCrushSkip);
        evalDirMeta(mB, mA, j.dirB, localAiSkip, localCrushSkip);
    }

    if (localAiSkip) g_aiCollFilteredOut.fetch_add(localAiSkip, std::memory_order_relaxed);
    if (localCrushSkip) g_crushFilteredOut.fetch_add(localCrushSkip, std::memory_order_relaxed);
    int64_t dt = qpcNow() - t0;
    g_mtWorkerTotalTicks.fetch_add(dt, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(end - start, std::memory_order_relaxed);
}



uint64_t computeCollPosHashSafe(uintptr_t inner) {
    uint64_t h = 14695981039346656037ull;
    g_inSafeProbe++;
    __try {
        uintptr_t node = *reinterpret_cast<uintptr_t*>(inner);
        uint32_t guard = 0;
        while (node && guard++ < 50000) {
            uintptr_t coll = *reinterpret_cast<uintptr_t*>(node + 0x04);
            if (coll && *reinterpret_cast<uintptr_t*>(coll) == ra3::VT_Object_Collider) {
                uintptr_t obj = coll - 0x74;
                uint32_t id = *reinterpret_cast<uint32_t*>(obj + 0xDC);
                uint32_t fx = *reinterpret_cast<uint32_t*>(obj + 0x38);
                uint32_t fy = *reinterpret_cast<uint32_t*>(obj + 0x3C);
                uint32_t fz = *reinterpret_cast<uint32_t*>(obj + 0x40);
                h ^= id; h *= 1099511628211ull;
                h ^= fx; h *= 1099511628211ull;
                h ^= fy; h *= 1099511628211ull;
                h ^= fz; h *= 1099511628211ull;
            }
            node = *reinterpret_cast<uintptr_t*>(node + 0x10);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    g_inSafeProbe--;
    return h;
}

static bool collectCollJobsSafe(uintptr_t inner, uint32_t* outTotal, uint32_t* outNeedNarrow, uint32_t* outState1, uint32_t* outMaxChain) {
    uint32_t tot = 0, need = 0, s1 = 0, maxCh = 0;
    g_collJobCount = 0;
    g_objMetaCount = 0;
    g_objMetaGen++;
    if (g_objMetaGen == 0) {
        std::memset(g_objMetaHt, 0, sizeof(g_objMetaHt));
        g_objMetaGen = 1;
    }
    bool overflow = false;
    g_inSafeProbe++;
    __try {
        auto* buckets = reinterpret_cast<uintptr_t*>(inner + ra3::OFF_CollInner_Buckets);
        for (size_t b = 0; b < ra3::NUM_CollInner_Buckets; ++b) {
            uintptr_t node = buckets[b];
            uint32_t ch = 0;
            while (node) {
                ch++;
                tot++;
                uint32_t st = *reinterpret_cast<uint32_t*>(node + 0x10);
                if (st == 0) need++;
                else if (st == 1) s1++;
                if (st != 2) {
                    uintptr_t nA = *reinterpret_cast<uintptr_t*>(node + 0x00);
                    uintptr_t nB = *reinterpret_cast<uintptr_t*>(node + 0x04);
                    if (nA && nB) {
                        uintptr_t cA = *reinterpret_cast<uintptr_t*>(nA + 0x04);
                        uintptr_t cB = *reinterpret_cast<uintptr_t*>(nB + 0x04);
                        if (cA && cB) {
                            if (g_collJobCount < MAX_COLL_JOBS) {
                                CollJob& job = g_collJobs[g_collJobCount++];
                                job.pairNode = node;
                                job.nodeA = nA;
                                job.nodeB = nB;
                                job.collA = cA;
                                job.collB = cB;
                                job.initState = st;
                                job.flags = 0;
                                if (*reinterpret_cast<uintptr_t*>(cA) == ra3::VT_Object_Collider &&
                                    *reinterpret_cast<uintptr_t*>(cB) == ra3::VT_Object_Collider) {
                                    job.metaA = internObjMeta(cA);
                                    job.metaB = internObjMeta(cB);
                                } else {
                                    job.metaA = 0xFFFFu;
                                    job.metaB = 0xFFFFu;
                                }
                            } else {
                                overflow = true;
                            }
                        }
                    }
                }
                node = *reinterpret_cast<uintptr_t*>(node + 0x30);
                if (ch > 20000) break;
            }
            if (ch > maxCh) maxCh = ch;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        g_collJobCount = 0;
        overflow = true;
    }
    g_inSafeProbe--;
    *outTotal = tot;
    *outNeedNarrow = need;
    *outState1 = s1;
    *outMaxChain = maxCh;
    return !overflow;
}

struct MainDispatchCounters {
    uint64_t specSkp = 0;
    uint64_t flag1A9Skp = 0;
    uint64_t directRan = 0;
    uint64_t dirtyRe = 0;
    uint64_t fullRan = 0;
};

struct ObjCollSnap {
    uint32_t f80, f9A, f26C, px, py, pz;
    uint8_t  f471, a1A9;
    uintptr_t a150, a478, a224;
    void capture(uintptr_t obj) {
        f80  = *reinterpret_cast<uint32_t*>(obj + 0x80);
        f9A  = *reinterpret_cast<uint32_t*>(obj + 0x98);
        f26C = *reinterpret_cast<uint32_t*>(obj + 0x26C);
        px   = *reinterpret_cast<uint32_t*>(obj + 0x38);
        py   = *reinterpret_cast<uint32_t*>(obj + 0x3C);
        pz   = *reinterpret_cast<uint32_t*>(obj + 0x40);
        f471 = *reinterpret_cast<uint8_t*>(obj + 0x471);
        uintptr_t ai = *reinterpret_cast<uintptr_t*>(obj + 0x374);
        if (ai) {
            a1A9 = *reinterpret_cast<uint8_t*>(ai + 0x1A9);
            a150 = *reinterpret_cast<uintptr_t*>(ai + 0x150);
            a478 = *reinterpret_cast<uintptr_t*>(ai + 0x478);
            a224 = *reinterpret_cast<uintptr_t*>(ai + 0x224);
        } else {
            a1A9 = 0; a150 = a478 = a224 = 0;
        }
    }
    bool changed(uintptr_t obj) const {
        if (*reinterpret_cast<uint32_t*>(obj + 0x80) != f80 ||
            *reinterpret_cast<uint32_t*>(obj + 0x98) != f9A ||
            *reinterpret_cast<uint32_t*>(obj + 0x26C) != f26C ||
            *reinterpret_cast<uint32_t*>(obj + 0x38) != px ||
            *reinterpret_cast<uint32_t*>(obj + 0x3C) != py ||
            *reinterpret_cast<uint32_t*>(obj + 0x40) != pz ||
            *reinterpret_cast<uint8_t*>(obj + 0x471) != f471) return true;
        uintptr_t ai = *reinterpret_cast<uintptr_t*>(obj + 0x374);
        if (ai) {
            if (*reinterpret_cast<uint8_t*>(ai + 0x1A9) != a1A9 ||
                *reinterpret_cast<uintptr_t*>(ai + 0x150) != a150 ||
                *reinterpret_cast<uintptr_t*>(ai + 0x478) != a478 ||
                *reinterpret_cast<uintptr_t*>(ai + 0x224) != a224) return true;
        }
        return false;
    }
};

// Live shadow determinism verifier helpers (ONLY called when RA3REVO_VERIFY=1)
static void verifyAiSkipShadow(const char* tag, uintptr_t mod, uintptr_t selfObj, uintptr_t otherObj, void* pt, void* norm) {
    uintptr_t ai = mod - 0x28;
    uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
    uint8_t snapAI[0x540];
    uint8_t snapSelfPos[0x10], snapSelfFlags[0x40];
    uint32_t snapSelf26C = *reinterpret_cast<uint32_t*>(selfObj + 0x26C);
    uint8_t snapOtherAI[0x60]{};
    std::memcpy(snapAI, reinterpret_cast<const void*>(ai), sizeof(snapAI));
    std::memcpy(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos));
    std::memcpy(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags));
    if (otherAI) std::memcpy(snapOtherAI, reinterpret_cast<const void*>(otherAI + 0x150), sizeof(snapOtherAI));

    reinterpret_cast<FnObjOnCollide>(ra3::FN_AIUpdate_OnCollide)(
        reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);

    g_verifyChecks++;
    g_verifyAiSkipChk++;

    // Compare AIUpdateInterface (ignoring unread dead storage [ai+0x470..0x473] when written by cooldown no-op)
    bool only470 = false;
    int firstDiffOff = -1;
    const auto* curAI = reinterpret_cast<const uint8_t*>(ai);
    for (int off = 0; off < 0x540; ++off) {
        if (curAI[off] != snapAI[off]) {
            if (off >= 0x470 && off < 0x474) {
                only470 = true;
            } else {
                firstDiffOff = off;
                break;
            }
        }
    }
    bool selfDiff = (std::memcmp(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos)) != 0) ||
                    (std::memcmp(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags)) != 0) ||
                    (*reinterpret_cast<uint32_t*>(selfObj + 0x26C) != snapSelf26C);
    bool otherDiff = otherAI && (std::memcmp(snapOtherAI, reinterpret_cast<const void*>(otherAI + 0x150), sizeof(snapOtherAI)) != 0);

    if (firstDiffOff >= 0 || selfDiff || otherDiff) {
        g_verifyMismatches++;
        if (g_logFile && g_verifyMismatchLogs < 32) {
            g_verifyMismatchLogs++;
            fprintf(g_logFile, "[VERIFY-MISMATCH] AI_Skip(%s) aiOff=0x%X selfDiff=%d otherDiff=%d self=0x%08X other=0x%08X\n",
                    tag, firstDiffOff, selfDiff ? 1 : 0, otherDiff ? 1 : 0,
                    static_cast<unsigned>(selfObj), static_cast<unsigned>(otherObj));
            fflush(g_logFile);
        }
    } else if (only470) {
        g_verifyBenign470++;
    }
}

static void verifyCrushOr7C8940SkipShadow(const char* tag, uintptr_t fn, uintptr_t mod, uintptr_t selfObj, uintptr_t otherObj, void* pt, void* norm) {
    uint8_t snapSelfPos[0x10], snapSelfFlags[0x40], snapOtherFlags[0x40];
    uint32_t snapSelf26C = *reinterpret_cast<uint32_t*>(selfObj + 0x26C);
    uint8_t snapSelf471  = *reinterpret_cast<uint8_t*>(selfObj + 0x471);
    uint8_t snapMod[0x34];
    uintptr_t body = *reinterpret_cast<uintptr_t*>(selfObj + 0x378);
    uint8_t snapBodyE0 = body ? *reinterpret_cast<uint8_t*>(body + 0xE0) : 0;

    std::memcpy(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos));
    std::memcpy(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags));
    std::memcpy(snapOtherFlags, reinterpret_cast<const void*>(otherObj + 0x80), sizeof(snapOtherFlags));
    std::memcpy(snapMod, reinterpret_cast<const void*>(mod), sizeof(snapMod));

    reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);

    g_verifyChecks++;
    g_verifyCrushChk++;

    bool diff = (std::memcmp(snapSelfPos, reinterpret_cast<const void*>(selfObj + 0x38), sizeof(snapSelfPos)) != 0) ||
                (std::memcmp(snapSelfFlags, reinterpret_cast<const void*>(selfObj + 0x80), sizeof(snapSelfFlags)) != 0) ||
                (std::memcmp(snapOtherFlags, reinterpret_cast<const void*>(otherObj + 0x80), sizeof(snapOtherFlags)) != 0) ||
                (std::memcmp(snapMod, reinterpret_cast<const void*>(mod), sizeof(snapMod)) != 0) ||
                (*reinterpret_cast<uint32_t*>(selfObj + 0x26C) != snapSelf26C) ||
                (*reinterpret_cast<uint8_t*>(selfObj + 0x471) != snapSelf471) ||
                (body && *reinterpret_cast<uint8_t*>(body + 0xE0) != snapBodyE0);
    if (diff) {
        g_verifyMismatches++;
        if (g_logFile && g_verifyMismatchLogs < 32) {
            g_verifyMismatchLogs++;
            fprintf(g_logFile, "[VERIFY-MISMATCH] %s skip mutated state! self=0x%08X other=0x%08X mod=0x%08X\n",
                    tag, static_cast<unsigned>(selfObj), static_cast<unsigned>(otherObj), static_cast<unsigned>(mod));
            fflush(g_logFile);
        }
    }
}

static void dispatchDirV3(uintptr_t selfColl, uintptr_t otherObj, void* pt, void* norm,
                          const CollDirRes& dr, const ObjCollMeta& mSelf, const ObjCollMeta& mOther,
                          uint32_t curFrame, uint32_t repathWaitFrames, uint32_t b4BrakeWaitFrames, MainDispatchCounters& cnt) {
    uint32_t waitLim = mSelf.waitLim;
    uint8_t mode = dr.aiMode;
    uint8_t otherBits = dr.otherMods;
    if (!g_verifyEnabled && mode == 0 && otherBits == 0) return;

    uintptr_t selfObj = selfColl - 0x74;
    uintptr_t selfAI  = *reinterpret_cast<uintptr_t*>(selfObj + 0x374);
    const char* skipReason = (mode == 0) ? "Mode0Perm" : nullptr;

    // Monotonic 1ns fast-skip: if !bothAirHover && !status5 (guaranteed for mode 2 & 3) and [ai+0x1A9] != 0!
    if ((mode == 2 || mode == 3) && selfAI && *reinterpret_cast<uint8_t*>(selfAI + 0x1A9) != 0 &&
        ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C)) & 0x20u) == 0) {
        cnt.flag1A9Skp++;
        mode = 0;
        skipReason = "Flag1A9";
        if (!g_verifyEnabled && otherBits == 0) return;
    }

    // Live main-thread check for case 2 (0x00786368): no-op when !vehVsInf && waitOk && otherAI->waitCount<=0 && self wins prio!
    if (mode == 2 && dr.blockType == 2u && (dr.dirFlags & 0x08u) == 0 && selfAI &&
        *reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim && !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
        uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
        if (otherAI && *reinterpret_cast<int32_t*>(otherAI + 0x190) <= 0) {
            bool skipC2 = (dr.selfPrio > dr.otherPrio) ||
                (dr.selfPrio == dr.otherPrio &&
                 !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                     reinterpret_cast<void*>(otherAI), reinterpret_cast<void*>(selfObj)));
            if (skipC2) {
                cnt.specSkp++;
                mode = 0;
                skipReason = "Case2NoWait";
                if (!g_verifyEnabled && otherBits == 0) return;
            }
        }
    }

    // Live main-thread idempotent fast-path for blockType == 3 (0x007863B2 -> 0x0073B040(ai, repathWaitFrames))
    // Note: evalAIOnCollideMeta already verified !0x6F04D0(selfAI, otherObj) when !vehVsInf && waitOk!
    if (mode == 2 && dr.blockType == 3u && (dr.dirFlags & 0x08u) == 0 && selfAI &&
        *reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim &&
        !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
        if ((*reinterpret_cast<uint32_t*>(selfObj + 0x84) & 0x200000u) != 0 &&
            *reinterpret_cast<uint32_t*>(selfAI + 0x190) != 0 &&
            *reinterpret_cast<uint8_t*>(selfAI + 0x43A) != 0 &&
            *reinterpret_cast<uint32_t*>(selfAI + 0x1A4) == repathWaitFrames) {
            cnt.specSkp++;
            mode = 0;
            skipReason = "Case3Idemp";
            if (!g_verifyEnabled && otherBits == 0) return;
        }
    }

    // Live main-thread idempotent fast-path for blockType == 4 when otherBraking (119k calls -> 1ns skip!)
    // Non-braking speed-match (~150 calls/tick) runs cleanly via direct 0x00786210 on Main Thread (zero worker 0x75C8C0 calls!).
    if (mode == 2 && dr.blockType == 4u && (dr.dirFlags & 0x08u) == 0 && selfAI &&
        *reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim &&
        !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
        uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
        bool otherBraking = ((*reinterpret_cast<uint32_t*>(otherObj + 0x84) & ((1u << 21) | (1u << 19))) != 0) ||
                            (otherAI && *reinterpret_cast<int32_t*>(otherAI + 0x190) > 0);
        if (otherBraking) {
            if ((*reinterpret_cast<uint32_t*>(selfObj + 0x84) & 0x200000u) != 0 &&
                *reinterpret_cast<uint32_t*>(selfAI + 0x190) != 0 &&
                *reinterpret_cast<uint8_t*>(selfAI + 0x43A) != 0 &&
                *reinterpret_cast<uint32_t*>(selfAI + 0x1A4) == b4BrakeWaitFrames) {
                cnt.specSkp++;
                mode = 0;
                skipReason = "Case4BrakeIdemp";
                if (!g_verifyEnabled && otherBits == 0) return;
            }
        }
    }
    (void)mOther;

    // Live main-thread checks for case 5 & case 6 (when !vehVsInf):
    if (mode == 2 && (dr.blockType == 5u || dr.blockType == 6u) && (dr.dirFlags & 0x08u) == 0 && selfAI) {
        bool goesToCase5 = (dr.blockType == 5u);
        if (dr.blockType == 6u) {
            uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
            if (otherAI && *reinterpret_cast<int32_t*>(otherAI + 0x190) > 0) {
                goesToCase5 = true;
            } else if (dr.selfPrio > dr.otherPrio) {
                goesToCase5 = true;
            } else if (dr.selfPrio == dr.otherPrio && otherAI &&
                       !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006EF7A0u)(
                           reinterpret_cast<void*>(otherAI), reinterpret_cast<void*>(selfObj))) {
                goesToCase5 = true;
            }
        }
        if (goesToCase5) {
            if (*reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim) {
                // 1) Cooldown + ally fast-skip (case 6 with live otherAI->waitCount > 0)
                if ((dr.dirFlags & 0x06u) == 0x06u) {
                    cnt.specSkp++;
                    mode = 0;
                    skipReason = "Case6Cooldown";
                    if (!g_verifyEnabled && otherBits == 0) return;
                }
                // 2) Monotonicity Theorem cache on sub_69D240(selfObj, goalPos, 0):
                //    Only when [ai+0x180]==0 && [ai+0x184]==0 (so 0x78653A writes 0->0 and 0x6F0360 sees 0)
                else if (*reinterpret_cast<uint32_t*>(selfAI + 0x180) == 0 &&
                         *reinterpret_cast<uint32_t*>(selfAI + 0x184) == 0 &&
                         !isObjMutated(selfObj)) {
                    int cached = lookupGoalPass0(selfObj, g_goalPassGen);
                    if (cached == 1) {
                        g_b56PassCacheHit++;
                        cnt.specSkp++;
                        mode = 0;
                        skipReason = "GoalPassCache";
                        if (!g_verifyEnabled && otherBits == 0) return;
                    } else if (cached == -1) {
                        float gp[3]{};
                        reinterpret_cast<void*(__thiscall*)(void*, float*)>(0x006EF670u)(reinterpret_cast<void*>(selfAI), gp);
                        uint8_t p0 = reinterpret_cast<uint8_t(__cdecl*)(void*, float*, uint32_t)>(0x0069D240u)(
                            reinterpret_cast<void*>(selfObj), gp, 0u);
                        storeGoalPass0(selfObj, g_goalPassGen, p0 != 0);
                        if (p0 != 0) {
                            g_b56PassCacheHit++;
                            cnt.specSkp++;
                            mode = 0;
                            skipReason = "GoalPass0";
                            if (!g_verifyEnabled && otherBits == 0) return;
                        }
                    }
                }
            }
        }
    }

    bool isDirtyFallback = false;
    if (mode == 3) {
        if (!isObjMutated(selfObj) && !isObjMutated(otherObj)) {
            cnt.specSkp++;
            mode = 0;
            skipReason = "Mode3Spec";
            if (!g_verifyEnabled && otherBits == 0) return;
        } else {
            cnt.dirtyRe++;
            isDirtyFallback = true;
            mode = 1; // fallback to full 0x007B78D0
        }
    }

    uint32_t otherFlags = *reinterpret_cast<uint32_t*>(otherObj + 0x80);
    if (((otherFlags >> 4) & 1u) != 0) return;
    for (size_t m = 0;; ++m) {
        uintptr_t beg = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A0);
        uintptr_t end = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A4);
        if (end <= beg) break;
        size_t count = (end - beg) >> 2;
        if (m >= count) break;
        uint32_t selfFlags = *reinterpret_cast<uint32_t*>(selfColl + 0x0C);
        if (((selfFlags >> 4) & 1u) != 0) break;
        auto* mods = reinterpret_cast<uintptr_t*>(beg);
        uintptr_t mod = mods[m];
        if (!mod) continue;
        uintptr_t vt  = *reinterpret_cast<uintptr_t*>(mod);
        if (!vt) continue;
        uintptr_t fn  = *reinterpret_cast<uintptr_t*>(vt);
        if (fn == ra3::FN_AIUpdate_OnCollide) {
            if (mode == 0) {
                if (g_verifyEnabled && skipReason != nullptr) {
                    verifyAiSkipShadow(skipReason, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            uintptr_t ai = mod - 0x28;
            if (mode == 2 && *reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0 &&
                ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C)) & 0x20u) == 0) {
                cnt.flag1A9Skp++;
                if (g_verifyEnabled) {
                    verifyAiSkipShadow("Loop1A9", mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            if (mode == 2 && !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
                if (g_verifyEnabled) {
                    g_verifyChecks++;
                    g_verifyDir786Chk++;
                    uint32_t liveBt = reinterpret_cast<FnU32Ptr1>(ra3::FN_AI_FindBlockingAhead)(
                        reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj));
                    uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
                    uint8_t liveOM = otherAI ? reinterpret_cast<FnBoolU8>(ra3::FN_AI_IsMoving)(reinterpret_cast<void*>(otherAI), 0) : 0;
                    if (liveBt != dr.blockType || liveOM != (dr.dirFlags & 1u)) {
                        g_verifyMismatches++;
                        if (g_logFile && g_verifyMismatchLogs < 32) {
                            g_verifyMismatchLogs++;
                            fprintf(g_logFile, "[VERIFY-MISMATCH] Dir786 args bt=%u/%u oMov=%u/%u self=0x%08X other=0x%08X\n",
                                    dr.blockType, liveBt, (dr.dirFlags & 1u), liveOM,
                                    static_cast<unsigned>(selfObj), static_cast<unsigned>(otherObj));
                            fflush(g_logFile);
                        }
                    }
                }
                uintptr_t b150 = *reinterpret_cast<uintptr_t*>(ai + 0x150);
                uintptr_t b478 = *reinterpret_cast<uintptr_t*>(ai + 0x478);
                uint32_t  b26C = *reinterpret_cast<uint32_t*>(selfObj + 0x26C);

                cnt.directRan++;
                if (g_xrayEnabled && dr.blockType <= 6u) g_dir786BlockCnt[dr.blockType]++;
                reinterpret_cast<FnHandleCollWithUnit>(ra3::FN_AI_HandleCollWithUnit)(
                    reinterpret_cast<void*>(ai),
                    reinterpret_cast<void*>(selfObj),
                    reinterpret_cast<void*>(otherObj),
                    dr.blockType, (dr.dirFlags & 1u), dr.selfPrio, dr.otherPrio);

                bool a1A9Set = (*reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0);
                if (a1A9Set) {
                    if (reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai)) != 0 ||
                        *reinterpret_cast<uint32_t*>(selfObj + 0x26C) != b26C) {
                        markObjMutated(selfObj);
                        bumpGoalPassGen();
                    }
                } else if (*reinterpret_cast<uint32_t*>(selfObj + 0x26C) != b26C ||
                           *reinterpret_cast<uintptr_t*>(ai + 0x150) != b150 ||
                           *reinterpret_cast<uintptr_t*>(ai + 0x478) != b478) {
                    markObjMutated(selfObj);
                    bumpGoalPassGen();
                }
            } else {
                if (mode == 2) { cnt.dirtyRe++; isDirtyFallback = true; }
                cnt.fullRan++;
                bumpGoalPassGen();
                ObjCollSnap sSelf{}, sOther{};
                sSelf.capture(selfObj);
                sOther.capture(otherObj);
                uint8_t b6EF = reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai));

                reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);

                if (isDirtyFallback) {
                    bool a1A9Set = (*reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0);
                    uint8_t a6EF = reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai));
                    if (a6EF != b6EF ||
                        *reinterpret_cast<uint32_t*>(selfObj + 0x26C) != sSelf.f26C ||
                        (!a1A9Set && (*reinterpret_cast<uintptr_t*>(ai + 0x150) != sSelf.a150 ||
                                      *reinterpret_cast<uintptr_t*>(ai + 0x478) != sSelf.a478))) {
                        markObjMutated(selfObj);
                    }
                } else {
                    if (sSelf.changed(selfObj)) markObjMutated(selfObj);
                    if (sOther.changed(otherObj)) markObjMutated(otherObj);
                }
            }
        } else if (fn == ra3::FN_CrushCollide_OnCollide) {
            if ((otherBits & 0x01u) == 0) {
                if (g_verifyEnabled) {
                    verifyCrushOr7C8940SkipShadow("CrushCollide", fn, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            ObjCollSnap sSelf{}, sOther{};
            sSelf.capture(selfObj);
            sOther.capture(otherObj);
            reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);
            g_s3OtherModCalls++;
            if (g_xrayEnabled) g_s3CrushRan++;
            if (sSelf.changed(selfObj)) { markObjMutated(selfObj); bumpGoalPassGen(); }
            if (sOther.changed(otherObj)) { markObjMutated(otherObj); bumpGoalPassGen(); }
        } else {
            if ((otherBits & 0x02u) == 0) {
                if (g_verifyEnabled && (fn == 0x007C8940u || fn == 0x006D40E0u || fn == 0x007CD250u)) {
                    const char* tag = (fn == 0x006D40E0u) ? "Mod6D40E0" : ((fn == 0x007CD250u) ? "Mod7CD250" : "Mod7C8940");
                    verifyCrushOr7C8940SkipShadow(tag, fn, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            if (fn == 0x007C8940u && *reinterpret_cast<uint8_t*>(mod + 0x1Cu) == 0) {
                if (g_verifyEnabled) {
                    verifyCrushOr7C8940SkipShadow("Mod7C8940Live", fn, mod, selfObj, otherObj, pt, norm);
                }
                continue;
            }
            ObjCollSnap sSelf{}, sOther{};
            sSelf.capture(selfObj);
            sOther.capture(otherObj);
            reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);
            g_s3OtherModCalls++;
            if (g_xrayEnabled) { g_s3NonCrushRan++; g_s3HotOtherFn = fn; }
            if (sSelf.changed(selfObj)) { markObjMutated(selfObj); bumpGoalPassGen(); }
            if (sOther.changed(otherObj)) { markObjMutated(otherObj); bumpGoalPassGen(); }
        }
    }
}

void __fastcall Hook_CollisionUpdate(void* self, void*) {
    ++g_updModStep;
    OptRegistry::instance().onSimPhaseBoundary();
    int64_t tAll0 = qpcNow();
    uintptr_t inner = 0;
    uintptr_t headObj = 0;
    if (safeReadPtr(reinterpret_cast<uintptr_t>(self) + ra3::OFF_CollMgr_Inner, &inner) && inner != 0 &&
        safeReadPtr(inner, &headObj) && headObj != 0) {
        *reinterpret_cast<uint8_t*>(inner + ra3::OFF_CollInner_InUpdate) = 1;

        bool runMT = g_multiCoreEnabled.load(std::memory_order_relaxed);
        static uint32_t s_lastCollPairs = 0;
        int64_t t1 = qpcNow();
        uint64_t cS1_0 = rdtscNow();
        if (runMT && s_lastCollPairs >= 1024u) {
            runParallelStage1Reset(inner);
            addOptFuncFastHit(OF_COLL_STAGE1);
        } else {
            reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage1_Reset)(reinterpret_cast<void*>(inner));
        }
        recordOptFunc(OF_COLL_STAGE1, rdtscNow() - cS1_0);
        int64_t t2 = qpcNow();
        recordSample(B_COLL_STAGE1_RESET, t2 - t1);

        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage2_SAP)(reinterpret_cast<void*>(inner));
        int64_t t3 = qpcNow();
        recordSample(B_COLL_STAGE2_SAP, t3 - t2);

        uint32_t totP = 0, needP = 0, s1P = 0, maxCh = 0;
        bool okCollect = collectCollJobsSafe(inner, &totP, &needP, &s1P, &maxCh);
        s_lastCollPairs = totP;
        g_collTel.totalPairsSum += totP;
        if (totP > g_collTel.totalPairsMax) g_collTel.totalPairsMax = totP;
        g_collTel.needNarrowSum += needP;
        if (needP > g_collTel.needNarrowMax) g_collTel.needNarrowMax = needP;
        g_collTel.state1Sum += s1P;
        if (s1P > g_collTel.state1Max) g_collTel.state1Max = s1P;
        if (maxCh > g_collTel.maxChainLen) g_collTel.maxChainLen = maxCh;
        g_collTel.samples++;

        uint32_t curFrame = readSimFrame();
        uint32_t repathWaitFrames = 0;
        uint32_t b4BrakeWaitFrames = 0;
        {
            uintptr_t gl = 0;
            if (safeReadPtr(ra3::PTR_TheGameLogic, &gl) && gl) {
                int32_t baseWait = *reinterpret_cast<const int32_t*>(0x00CAF9D0u);
                float speedScale = *reinterpret_cast<const float*>(gl + 0x1BC);
                float fpsScale   = *reinterpret_cast<const float*>(0x00CDBC58u);
                float mulConst   = *reinterpret_cast<const float*>(0x00BE6678u);
                repathWaitFrames  = static_cast<uint32_t>(static_cast<int64_t>(static_cast<double>(baseWait) * static_cast<double>(speedScale)));
                b4BrakeWaitFrames = static_cast<uint32_t>(static_cast<int64_t>(static_cast<double>(speedScale) * static_cast<double>(fpsScale) * static_cast<double>(mulConst)));
            }
        }

        uint64_t cS3_0 = rdtscNow();
        if (runMT && okCollect && g_collJobCount >= 256) {
            int64_t tm0 = qpcNow();
            uint32_t nJobs = g_collJobCount;
            uint32_t nMetas = g_objMetaCount;
            // Pre-warm Object lazy caches ([obj+0x48] bits 0/1/2: dir2D + terrain/water heights)
            // on Main Thread BEFORE waking workers (eliminates 0x7E2920/0x7DF6D0/0x7E2A90 cross-thread races!).
            for (uint32_t i = 0; i < nMetas; ++i) {
                uintptr_t coll = g_objMeta[i].coll;
                if (coll) prewarmObjectCachesMT(coll - 0x74u);
            }
            uint32_t nMetaChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, (nMetas + 63u) / 64u);
            uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount() + 1u, (nJobs + 63u) / 64u);
            CollBatchCtx ctx{g_collJobs, g_objMeta, nJobs, nMetas, nMetaChunks, curFrame, repathWaitFrames, true};
            if (nMetas > 0) {
                if (nMetaChunks >= 2) {
                    g_pool.parallelFor(nMetaChunks, &parallelObjMetaChunk, &ctx);
                } else {
                    ctx.numChunks = 1;
                    parallelObjMetaChunk(0, &ctx);
                }
            }
            ctx.numChunks = nChunks;
            if (nChunks >= 2) {
                g_mtDispatches.fetch_add(1, std::memory_order_relaxed);
                g_pool.parallelFor(nChunks, &parallelCollStage3Chunk, &ctx);
            } else {
                ctx.numChunks = 1;
                parallelCollStage3Chunk(0, &ctx);
            }
            int64_t tm1 = qpcNow();
            recordSample(B_COLL_MT_NARROW_WALL, tm1 - tm0);

            // Deterministic Sequential Main-Thread Dispatch in EXACT original hash-bucket order!
            resetMutatedSet();
            bumpGoalPassGen();
            MainDispatchCounters cnt{};
            for (uint32_t i = 0; i < nJobs; ++i) {
                const CollJob& j = g_collJobs[i];
                uint8_t fl = j.flags;
                if (fl == 0) continue;

                if (fl & 0x80u) {
                    uintptr_t cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                    uintptr_t cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                    if (!cA || !cB) continue;
                    void* pt   = reinterpret_cast<void*>(j.pairNode + 0x14);
                    void* norm = reinterpret_cast<void*>(j.pairNode + 0x20);
                    if (*reinterpret_cast<uint32_t*>(j.pairNode + 0x10) == 0) {
                        uintptr_t vtA = *reinterpret_cast<uintptr_t*>(cA);
                        uintptr_t vtB = *reinterpret_cast<uintptr_t*>(cB);
                        void* otherRef = reinterpret_cast<void*(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtB + 0x0C))(reinterpret_cast<void*>(cB));
                        uint8_t hit = reinterpret_cast<FnObjCollTest>(*reinterpret_cast<uintptr_t*>(vtA + 0x20))(reinterpret_cast<void*>(cA), otherRef, pt, norm);
                        *reinterpret_cast<uint32_t*>(j.pairNode + 0x10) = hit ? 1u : 2u;
                    }
                    if (*reinterpret_cast<uint32_t*>(j.pairNode + 0x10) == 1u) {
                        uintptr_t vtA = *reinterpret_cast<uintptr_t*>(cA);
                        uintptr_t vtB = *reinterpret_cast<uintptr_t*>(cB);
                        void* objB = reinterpret_cast<void*(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtB + 0x0C))(reinterpret_cast<void*>(cB));
                        reinterpret_cast<FnObjOnCollide>(*reinterpret_cast<uintptr_t*>(vtA + 0x24))(reinterpret_cast<void*>(cA), objB, pt, norm);
                        bumpGoalPassGen();
                        cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                        cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                        if (cA && cB) {
                            float negN[3] = {
                                -reinterpret_cast<float*>(norm)[0],
                                -reinterpret_cast<float*>(norm)[1],
                                -reinterpret_cast<float*>(norm)[2]
                            };
                            vtA = *reinterpret_cast<uintptr_t*>(cA);
                            vtB = *reinterpret_cast<uintptr_t*>(cB);
                            void* objA = reinterpret_cast<void*(__thiscall*)(void*)>(*reinterpret_cast<uintptr_t*>(vtA + 0x0C))(reinterpret_cast<void*>(cA));
                            reinterpret_cast<FnObjOnCollide>(*reinterpret_cast<uintptr_t*>(vtB + 0x24))(reinterpret_cast<void*>(cB), objA, pt, negN);
                        }
                    }
                    continue;
                }

                // Skip immediately if both directions are permanently no-op!
                if (!g_verifyEnabled && j.dirA.aiMode == 0 && j.dirA.otherMods == 0 && j.dirB.aiMode == 0 && j.dirB.otherMods == 0) continue;

                // Re-verify both colliders still alive (exact match to 0x998154 / 0x9981CA)
                uintptr_t cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                uintptr_t cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                if (!cA || !cB) continue;

                void* pt   = reinterpret_cast<void*>(j.pairNode + 0x14);
                void* norm = reinterpret_cast<void*>(j.pairNode + 0x20);
                const ObjCollMeta& mA = g_objMeta[j.metaA];
                const ObjCollMeta& mB = g_objMeta[j.metaB];

                if (g_verifyEnabled || j.dirA.aiMode != 0 || j.dirA.otherMods != 0) {
                    dispatchDirV3(cA, cB - 0x74, pt, norm, j.dirA, mA, mB, curFrame, repathWaitFrames, b4BrakeWaitFrames, cnt);
                    cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                    cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                    if (!cA || !cB) continue;
                }
                if (g_verifyEnabled || j.dirB.aiMode != 0 || j.dirB.otherMods != 0) {
                    float negN[3] = {
                        -reinterpret_cast<float*>(norm)[0],
                        -reinterpret_cast<float*>(norm)[1],
                        -reinterpret_cast<float*>(norm)[2]
                    };
                    dispatchDirV3(cB, cA - 0x74, pt, negN, j.dirB, mB, mA, curFrame, repathWaitFrames, b4BrakeWaitFrames, cnt);
                }
            }
            g_aiCollSpecSkipped.fetch_add(cnt.specSkp, std::memory_order_relaxed);
            g_aiCollFlag1A9Skip.fetch_add(cnt.flag1A9Skp, std::memory_order_relaxed);
            g_aiCollDirectRan.fetch_add(cnt.directRan, std::memory_order_relaxed);
            g_aiCollDirtyFallback.fetch_add(cnt.dirtyRe, std::memory_order_relaxed);
            g_aiCollDispatched.fetch_add(cnt.fullRan, std::memory_order_relaxed);
            addOptFuncFastHit(OF_COLL_STAGE3);
            recordOptFunc(OF_COLL_STAGE3, rdtscNow() - cS3_0);
            recordSample(B_COLL_STAGE3_NARROW, qpcNow() - tm1);
        } else {
            int64_t t4 = qpcNow();
            reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage3_Narrow)(reinterpret_cast<void*>(inner));
            recordOptFunc(OF_COLL_STAGE3, rdtscNow() - cS3_0);
            recordSample(B_COLL_STAGE3_NARROW, qpcNow() - t4);
        }

        *reinterpret_cast<uint8_t*>(inner + ra3::OFF_CollInner_InUpdate) = 0;

        // Deterministic checkpoint every 50 frames (hashes exact X/Y/Z IEEE-754 bits + TheAI->m_nextGroupID!)
        if (curFrame >= 50 && (curFrame % 50) == 0 && curFrame != g_lastDetCheckFrame && g_logFile) {
            g_lastDetCheckFrame = curFrame;
            uint32_t lCnt[4]{};
            readUpdateModuleCounts(lCnt);
            uint32_t totM = lCnt[0] + lCnt[1] + lCnt[2] + lCnt[3];
            uint64_t posHash = computeCollPosHashSafe(inner);
            uintptr_t theAI = 0;
            uint32_t nextGrpId = 0;
            if (safeReadPtr(ra3::PTR_TheAI, &theAI) && theAI) safeReadU32(theAI + 0x38, &nextGrpId);
            fprintf(g_logFile, "[DET-CHECK] Frame=%u MultiCore=%d UpdMods=%u [%u/%u/%u/%u] CollPairs=%u NextGrpID=%u PosHash=0x%016llX\n",
                    curFrame, runMT ? 1 : 0, totM, lCnt[0], lCnt[1], lCnt[2], lCnt[3], totP, nextGrpId,
                    static_cast<unsigned long long>(posHash));
            fflush(g_logFile);
        }
    } else {
        g_origCollisionUpdate(self);
    }
    recordSample(B_COLLISION, qpcNow() - tAll0);
}


namespace {

bool installCollisionModule(PatchContext& ctx) {
    return ctx.installVtable("CollisionManager::upd",
                             ra3::VTSLOT_CollisionMgr_Update,
                             ra3::FN_CollisionMgr_Update,
                             reinterpret_cast<void*>(&Hook_CollisionUpdate),
                             &g_origCollisionUpdate);
}

void clearCollisionCaches() {
    std::memset(g_goalPassCache, 0, sizeof(g_goalPassCache));
    g_goalPassGen = 1;
}

const OptModuleDesc kOptCollisionDesc = {
    "opt_collision",
    10,
    &installCollisionModule,
    &clearCollisionCaches,
    nullptr,
    nullptr,
    nullptr,
};

RA3REVO_REGISTER_OPT(kOptCollisionDesc);

} // namespace
} // namespace ra3revo
