#include "engine_core.h"
#include "shared_ai.h"

namespace ra3revo {

// Shared L1 direct-mapped cache: (LuaEventList*, eventHash) -> hasNonEmptyHandler (immutable per ObjectTemplate!)
constexpr uint32_t LUA_EV_CACHE_SIZE = 4096u;
constexpr uint32_t LUA_EV_CACHE_MASK = LUA_EV_CACHE_SIZE - 1u;
struct LuaEvCacheEntry {
    uintptr_t evList;
    uint32_t  evHash;
    uint8_t   valid;
    uint8_t   hasHandler;
    uint16_t  pad;
};
static LuaEvCacheEntry g_luaEvCache[LUA_EV_CACHE_SIZE]{};

static inline uintptr_t getObjLuaEventList(uintptr_t obj) {
    uintptr_t scriptMod = *reinterpret_cast<const uintptr_t*>(obj + 0x370);
    if (!scriptMod) return 0u;
    uintptr_t vt = *reinterpret_cast<const uintptr_t*>(scriptMod);
    if (!vt) return 0u;
    using FnGetEvList = uintptr_t(__thiscall*)(void*);
    return reinterpret_cast<FnGetEvList>(*reinterpret_cast<const uintptr_t*>(vt + 0x04))(reinterpret_cast<void*>(scriptMod));
}

static inline bool luaEventListHasHandler(uintptr_t evList, uint32_t evHash) {
    if (!evList) return false;
    uintptr_t beg = *reinterpret_cast<const uintptr_t*>(evList + 0x08);
    uintptr_t end = *reinterpret_cast<const uintptr_t*>(evList + 0x0C);
    if (beg == end) return false;

    uint32_t slot = ((static_cast<uint32_t>(evList) >> 3) ^ (evHash * 2654435761u)) & LUA_EV_CACHE_MASK;
    LuaEvCacheEntry& ce = g_luaEvCache[slot];
    if (ce.valid && ce.evList == evList && ce.evHash == evHash) {
        return ce.hasHandler != 0u;
    }

    // Cold miss (once per (ObjectTemplate, eventHash)): call vanilla 0x0059FF80 so sorting & lookup are 100% identical!
    uint8_t outFlag = 0;
    using FnLookup = uintptr_t(__thiscall*)(void*, uint32_t, uint8_t*);
    uintptr_t strSlot = reinterpret_cast<FnLookup>(0x0059FF80u)(reinterpret_cast<void*>(evList), evHash, &outFlag);
    bool has = false;
    if (strSlot) {
        const char* strData = *reinterpret_cast<const char* const*>(strSlot);
        if (strData && *reinterpret_cast<const uint16_t*>(strData - 4) != 0u) {
            has = true;
        }
    }
    ce.evList     = evList;
    ce.evHash     = evHash;
    ce.hasHandler = has ? 1u : 0u;
    ce.valid      = 1u;
    return has;
}

// Per-LuaEventList pre-indexed cache of matching ModelCondition (0x150..0x154) & ObjectStatus (0x160..0x164) global events
constexpr uint32_t LUA_FLAG_CACHE_SIZE = 256u;
constexpr uint32_t LUA_FLAG_CACHE_MASK = LUA_FLAG_CACHE_SIZE - 1u;
constexpr uint32_t LUA_FLAG_MAX_MATCH  = 16u;
struct LuaFlagFilterEntry {
    uintptr_t evList;
    uintptr_t mcBeg;
    uintptr_t mcEnd;
    uintptr_t osBeg;
    uintptr_t osEnd;
    uint8_t   valid;
    uint8_t   mcOverflow;
    uint8_t   osOverflow;
    uint8_t   mcCount;
    uint8_t   osCount;
    uintptr_t mcPtrs[LUA_FLAG_MAX_MATCH];
    uintptr_t osPtrs[LUA_FLAG_MAX_MATCH];
};
static LuaFlagFilterEntry g_luaFlagCache[LUA_FLAG_CACHE_SIZE]{};

static inline const LuaFlagFilterEntry& getLuaFlagFilter(uintptr_t evList, uintptr_t luaEng) {
    uintptr_t mcBeg = *reinterpret_cast<const uintptr_t*>(luaEng + 0x150);
    uintptr_t mcEnd = *reinterpret_cast<const uintptr_t*>(luaEng + 0x154);
    uintptr_t osBeg = *reinterpret_cast<const uintptr_t*>(luaEng + 0x160);
    uintptr_t osEnd = *reinterpret_cast<const uintptr_t*>(luaEng + 0x164);

    uint32_t slot = ((static_cast<uint32_t>(evList) >> 3) * 2654435761u) & LUA_FLAG_CACHE_MASK;
    LuaFlagFilterEntry& fe = g_luaFlagCache[slot];
    if (fe.valid && fe.evList == evList && fe.mcBeg == mcBeg && fe.mcEnd == mcEnd && fe.osBeg == osBeg && fe.osEnd == osEnd) {
        return fe;
    }

    fe.evList     = evList;
    fe.mcBeg      = mcBeg;
    fe.mcEnd      = mcEnd;
    fe.osBeg      = osBeg;
    fe.osEnd      = osEnd;
    fe.mcOverflow = 0u;
    fe.osOverflow = 0u;
    fe.mcCount    = 0u;
    fe.osCount    = 0u;

    for (uintptr_t p = mcBeg; p < mcEnd; p += 0x80u) {
        uint32_t h = *reinterpret_cast<const uint32_t*>(p);
        if (luaEventListHasHandler(evList, h)) {
            if (fe.mcCount < LUA_FLAG_MAX_MATCH) fe.mcPtrs[fe.mcCount++] = p;
            else { fe.mcOverflow = 1u; break; }
        }
    }
    for (uintptr_t p = osBeg; p < osEnd; p += 0x40u) {
        uint32_t h = *reinterpret_cast<const uint32_t*>(p);
        if (luaEventListHasHandler(evList, h)) {
            if (fe.osCount < LUA_FLAG_MAX_MATCH) fe.osPtrs[fe.osCount++] = p;
            else { fe.osOverflow = 1u; break; }
        }
    }
    fe.valid = 1u;
    return fe;
}

static uint32_t g_curNugget726740EvHash = 0u;

static inline void clearPhase7ACaches() {
    std::memset(g_luaEvCache, 0, sizeof(g_luaEvCache));
    std::memset(g_luaFlagCache, 0, sizeof(g_luaFlagCache));
    g_nugEvtRawTested = 0;
    g_nugEvtPassed    = 0;
}

// 1. FlagDiff_6EF5A0 (0x006EF5A0): SSE2 88B direct compare + per-template Lua flag-event skip!
void __fastcall Hook_FlagDiff_6EF5A0(void* aiPtr, void*) {
    OptFuncScope _of(OF_FLAG_DIFF);
    uint64_t t0 = g_xrayEnabled ? __rdtsc() : 0;
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x006EF5A0u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !aiPtr) {
        fnOrig(aiPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    uintptr_t gl = *reinterpret_cast<const uintptr_t*>(0x00CD8CE4u);
    if (!gl || *reinterpret_cast<const uint32_t*>(gl + 0x50) < 2u) {
        fnOrig(aiPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    uintptr_t ai  = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t obj = *reinterpret_cast<const uintptr_t*>(ai + 0x08);
    const uint32_t* curMC = reinterpret_cast<const uint32_t*>(obj + 0xA0);
    uint32_t*       oldMC = reinterpret_cast<uint32_t*>(ai + 0x2B8);
    const uint32_t* curOS = reinterpret_cast<const uint32_t*>(obj + 0x80);
    uint32_t*       oldOS = reinterpret_cast<uint32_t*>(ai + 0x2F4);

    // SSE2 60-byte ModelCondition compare (48B SIMD + 12B scalar)
    __m128i m0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curMC + 0)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldMC + 0)));
    __m128i m1 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curMC + 4)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldMC + 4)));
    __m128i m2 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curMC + 8)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldMC + 8)));
    __m128i mOr = _mm_or_si128(_mm_or_si128(m0, m1), m2);
    uint32_t mcDiff = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(mOr, _mm_setzero_si128())) ^ 0xFFFF)
                    | (curMC[12] ^ oldMC[12]) | (curMC[13] ^ oldMC[13]) | (curMC[14] ^ oldMC[14]);

    // SSE2 28-byte ObjectStatus compare (16B SIMD + 12B scalar)
    __m128i s0 = _mm_xor_si128(_mm_loadu_si128(reinterpret_cast<const __m128i*>(curOS + 0)),
                               _mm_loadu_si128(reinterpret_cast<const __m128i*>(oldOS + 0)));
    uint32_t osDiff = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi8(s0, _mm_setzero_si128())) ^ 0xFFFF)
                    | (curOS[4] ^ oldOS[4]) | (curOS[5] ^ oldOS[5]) | (curOS[6] ^ oldOS[6]);

    if ((mcDiff | osDiff) == 0u) {
        addOptFuncFastHit(OF_FLAG_DIFF);
        if (g_verifyEnabled) {
            g_verifyChecks++;
            g_verifyFlagDiffChk++;
            if (std::memcmp(curMC, oldMC, 60) != 0 || std::memcmp(curOS, oldOS, 28) != 0) {
                g_verifyMismatches++;
            }
        }
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    uintptr_t luaEng = *reinterpret_cast<const uintptr_t*>(0x00CDD17Cu);
    if (!luaEng || *reinterpret_cast<const uint32_t*>(0x00CDD180u) != 0u) {
        fnOrig(aiPtr);
        if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
        return;
    }

    // Snapshot new flags BEFORE any Lua callback could mutate obj flags (exact same as vanilla 0x006EF5E5..0x006EF5FA)
    uint32_t newMC[15];
    uint32_t newOS[7];
    if (mcDiff) std::memcpy(newMC, curMC, 60);
    if (osDiff) std::memcpy(newOS, curOS, 28);

    uintptr_t evList = getObjLuaEventList(obj);
    bool emptyEvList = (!evList || *reinterpret_cast<const uintptr_t*>(evList + 0x08) == *reinterpret_cast<const uintptr_t*>(evList + 0x0C));

    bool anyFastSkip = false;
    if (mcDiff) {
        bool needVanillaMC = false;
        if (!emptyEvList) {
            const LuaFlagFilterEntry& fe = getLuaFlagFilter(evList, luaEng);
            if (fe.mcOverflow) {
                needVanillaMC = true;
            } else if (fe.mcCount > 0u) {
                using FnMatchMC = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchMC = reinterpret_cast<FnMatchMC>(0x0056E2B0u);
                for (uint8_t i = 0; i < fe.mcCount; ++i) {
                    void* ev = reinterpret_cast<void*>(fe.mcPtrs[i]);
                    if (fnMatchMC(ev, newMC) && !fnMatchMC(ev, oldMC)) {
                        needVanillaMC = true;
                        break;
                    }
                }
            }
        }
        if (needVanillaMC) {
            using FnFireMC = void(__thiscall*)(void*, const void*, const void*, void*);
            reinterpret_cast<FnFireMC>(0x005A2750u)(reinterpret_cast<void*>(luaEng), newMC, oldMC, reinterpret_cast<void*>(obj));
        } else {
            anyFastSkip = true;
            if (g_verifyEnabled) {
                g_verifyChecks++;
                g_verifyFlagDiffChk++;
                // Verify NO global MC event had both a transition AND a handler on this object
                using FnMatchMC = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchMC = reinterpret_cast<FnMatchMC>(0x0056E2B0u);
                uintptr_t b = *reinterpret_cast<const uintptr_t*>(luaEng + 0x150);
                uintptr_t e = *reinterpret_cast<const uintptr_t*>(luaEng + 0x154);
                for (uintptr_t p = b; p < e; p += 0x80u) {
                    if (fnMatchMC(reinterpret_cast<void*>(p), newMC) && !fnMatchMC(reinterpret_cast<void*>(p), oldMC)) {
                        if (!emptyEvList && luaEventListHasHandler(evList, *reinterpret_cast<const uint32_t*>(p))) {
                            g_verifyMismatches++;
                            break;
                        }
                    }
                }
            }
        }
        std::memcpy(oldMC, newMC, 60);
    }

    if (osDiff) {
        bool needVanillaOS = false;
        if (!emptyEvList) {
            const LuaFlagFilterEntry& fe = getLuaFlagFilter(evList, luaEng);
            if (fe.osOverflow) {
                needVanillaOS = true;
            } else if (fe.osCount > 0u) {
                using FnMatchOS = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchOS = reinterpret_cast<FnMatchOS>(0x0056E310u);
                for (uint8_t i = 0; i < fe.osCount; ++i) {
                    void* ev = reinterpret_cast<void*>(fe.osPtrs[i]);
                    if (fnMatchOS(ev, newOS) && !fnMatchOS(ev, oldOS)) {
                        needVanillaOS = true;
                        break;
                    }
                }
            }
        }
        if (needVanillaOS) {
            using FnFireOS = void(__thiscall*)(void*, const void*, const void*, void*);
            reinterpret_cast<FnFireOS>(0x005A2850u)(reinterpret_cast<void*>(luaEng), newOS, oldOS, reinterpret_cast<void*>(obj));
        } else {
            anyFastSkip = true;
            if (g_verifyEnabled) {
                g_verifyChecks++;
                g_verifyFlagDiffChk++;
                using FnMatchOS = uint8_t(__thiscall*)(void*, const void*);
                auto fnMatchOS = reinterpret_cast<FnMatchOS>(0x0056E310u);
                uintptr_t b = *reinterpret_cast<const uintptr_t*>(luaEng + 0x160);
                uintptr_t e = *reinterpret_cast<const uintptr_t*>(luaEng + 0x164);
                for (uintptr_t p = b; p < e; p += 0x40u) {
                    if (fnMatchOS(reinterpret_cast<void*>(p), newOS) && !fnMatchOS(reinterpret_cast<void*>(p), oldOS)) {
                        if (!emptyEvList && luaEventListHasHandler(evList, *reinterpret_cast<const uint32_t*>(p))) {
                            g_verifyMismatches++;
                            break;
                        }
                    }
                }
            }
        }
        std::memcpy(oldOS, newOS, 28);
    }

    if (anyFastSkip) {
        addOptFuncFastHit(OF_FLAG_DIFF);
    }
    if (g_xrayEnabled) { g_aiuCycles[AIU_7A9_6EF5A0] += (__rdtsc() - t0); g_aiuCalls[AIU_7A9_6EF5A0]++; }
}

// 2. LocomPick_73ABC0 (0x0073ABC0 inside 0x007DCFD0): Exact single-locomotor no-op short-circuit!
// Proven from 0x0073ABD7..0x0073AC17 + 0x0070CEB0 + 0x006EF43D: when curLoco != NULL and locomotor list
// has 0 entries or 1 entry == curLoco, 0x0073ABC0 is 100% side-effect-free and skips pathfind grid lookup!
void __fastcall Hook_LocomPick_73ABC0(void* aiPtr, void*) {
    OptFuncScope _of(OF_LOCOM_PICK);
    using FnOrig = void(__thiscall*)(void*);
    auto fnOrig = reinterpret_cast<FnOrig>(0x0073ABC0u);

    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !aiPtr) {
        fnOrig(aiPtr);
        return;
    }

    uintptr_t ai      = reinterpret_cast<uintptr_t>(aiPtr);
    uintptr_t curLoco = *reinterpret_cast<const uintptr_t*>(ai + 0x21C);
    if (curLoco) {
        uintptr_t beg = *reinterpret_cast<const uintptr_t*>(ai + 0x200);
        uintptr_t end = *reinterpret_cast<const uintptr_t*>(ai + 0x204);
        if (end == beg || (end - beg == 4u && *reinterpret_cast<const uintptr_t*>(beg) == curLoco)) {
            addOptFuncFastHit(OF_LOCOM_PICK);
            if (g_verifyEnabled) {
                g_verifyChecks++;
                g_verifyLocomChk++;
                fnOrig(aiPtr);
                if (*reinterpret_cast<const uintptr_t*>(ai + 0x21C) != curLoco) {
                    g_verifyMismatches++;
                    if (g_verifyMismatchLogs < 20 && g_logFile) {
                        g_verifyMismatchLogs++;
                        fprintf(g_logFile, "[VERIFY-MISMATCH] LocomPick_73ABC0 cur=0x%08X after=0x%08X\n",
                                static_cast<unsigned>(curLoco),
                                static_cast<unsigned>(*reinterpret_cast<const uintptr_t*>(ai + 0x21C)));
                        fflush(g_logFile);
                    }
                }
            }
            return;
        }
    }
    fnOrig(aiPtr);
}

// 3. NuggetEvt_726740 (0x00726740):
// Chains a 2-ns inline PartitionFilter onto PartitionManager::iterateObjectsInRange (0x007267E4)
// so dead objects and objects whose ObjectTemplate does NOT listen to eventHash are rejected
// INSIDE QuadTree traversal — eliminating heap vector growth, distance quicksort (sortMode=1), and 0x005A0060 misses!

struct LuaListenerFilter {
    virtual void* dtor(uint32_t) { return this; }
    virtual bool apply(void* objPtr) {
        g_nugEvtRawTested++;
        if (!objPtr) return false;
        uintptr_t obj = reinterpret_cast<uintptr_t>(objPtr);
        if (*reinterpret_cast<const uint8_t*>(obj + 0x471) & 1u) return false; // dead (0x0072684A skips dead!)
        uintptr_t evList = getObjLuaEventList(obj);
        if (luaEventListHasHandler(evList, eventHash)) {
            g_nugEvtPassed++;
            return true;
        }
        if (clearCdd180OnReject) {
            *reinterpret_cast<uint32_t*>(0x00CDD180u) = 0u;
        }
        return false;
    }
    virtual uint32_t getPlayerMask() { return 0xFFFFFFFFu; }
    virtual bool wantSlot21() { return false; }

    void*    next;                // +0x04 (matches PartitionFilter::m_next!)
    uint32_t eventHash;           // +0x08
    bool     clearCdd180OnReject; // +0x0C
};
static_assert(offsetof(LuaListenerFilter, next) == 4, "LuaListenerFilter::next must be at +0x04");

void* __fastcall Hook_Nugget726740_FindTpl(void* storePtr, void*, uint32_t nameHash) {
    using FnOrig = void*(__thiscall*)(void*, uint32_t);
    void* tpl = reinterpret_cast<FnOrig>(0x0056E900u)(storePtr, nameHash);
    g_curNugget726740EvHash = tpl ? *reinterpret_cast<const uint32_t*>(tpl) : 0u;
    return tpl;
}

void* __fastcall Hook_Nugget726740_Query(
    void* pmPtr, void*,
    void* outIter, const float* pos, float radius,
    uint32_t distMode, void* filters, uint32_t sortMode)
{
    OptFuncScope _of(OF_NUGGET_EVT);
    using FnOrig = void*(__thiscall*)(void*, void*, const float*, float, uint32_t, void*, uint32_t);
    auto fnOrig = reinterpret_cast<FnOrig>(0x009977E0u);

    uint32_t evHash = g_curNugget726740EvHash;
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed) || !pmPtr || !outIter || !filters || evHash == 0u) {
        return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
    }

    uintptr_t luaEng = *reinterpret_cast<const uintptr_t*>(0x00CDD17Cu);
    if (!luaEng || *reinterpret_cast<const uintptr_t*>(luaEng + 0x24) == 0u ||
        *reinterpret_cast<const int32_t*>(luaEng + 0x170) > 10) {
        return fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
    }

    LuaListenerFilter lf{};
    lf.eventHash = evHash;
    bool cddZero = (*reinterpret_cast<const uint32_t*>(0x00CDD180u) == 0u);
    uint64_t testedBefore = g_nugEvtRawTested;
    uint64_t passedBefore = g_nugEvtPassed;

    void* ret = nullptr;
    if (cddZero) {
        // Put LuaListenerFilter FIRST: rejects trees/props/non-listeners in 2 insns BEFORE PartitionFilterRelationship!
        lf.next = filters;
        lf.clearCdd180OnReject = false;
        ret = fnOrig(pmPtr, outIter, pos, radius, distMode, &lf, sortMode);
    } else {
        // Rare nested Lua yield case: put LuaListenerFilter AFTER filters so 0x00CDD180 is cleared iff pfr passed!
        uintptr_t tail = reinterpret_cast<uintptr_t>(filters);
        while (*reinterpret_cast<const uintptr_t*>(tail + 0x04) != 0u) {
            tail = *reinterpret_cast<const uintptr_t*>(tail + 0x04);
        }
        lf.next = nullptr;
        lf.clearCdd180OnReject = true;
        *reinterpret_cast<uintptr_t*>(tail + 0x04) = reinterpret_cast<uintptr_t>(&lf);
        ret = fnOrig(pmPtr, outIter, pos, radius, distMode, filters, sortMode);
        *reinterpret_cast<uintptr_t*>(tail + 0x04) = 0u;
    }

    uint64_t nTested = g_nugEvtRawTested - testedBefore;
    uint64_t nPassed = g_nugEvtPassed - passedBefore;
    if (nTested > nPassed) {
        addOptFuncFastHit(OF_NUGGET_EVT);
    }

    if (g_verifyEnabled) {
        QtIterVec* vanIv = nullptr;
        fnOrig(pmPtr, &vanIv, pos, radius, distMode, filters, sortMode);
        g_verifyChecks++;
        g_verifyNugEvtChk++;
        QtIterVec* optIv = *reinterpret_cast<QtIterVec**>(outIter);
        size_t optCnt = (optIv && optIv->end >= optIv->begin) ? ((optIv->end - optIv->begin) >> 3) : 0u;
        size_t vanPassCnt = 0u;
        bool diff = false;
        if (vanIv && vanIv->end > vanIv->begin) {
            const uintptr_t* vp = reinterpret_cast<const uintptr_t*>(vanIv->begin);
            size_t vn = (vanIv->end - vanIv->begin) >> 3;
            const uintptr_t* op = optIv ? reinterpret_cast<const uintptr_t*>(optIv->begin) : nullptr;
            for (size_t i = 0; i < vn; ++i) {
                uintptr_t obj = vp[i * 2];
                if (!obj || (*reinterpret_cast<const uint8_t*>(obj + 0x471) & 1u)) continue;
                uintptr_t evList = getObjLuaEventList(obj);
                if (!evList) continue;
                uint8_t fl = 0;
                uintptr_t ss = reinterpret_cast<uintptr_t(__thiscall*)(void*, uint32_t, uint8_t*)>(0x0059FF80u)(
                    reinterpret_cast<void*>(evList), evHash, &fl);
                const char* sd = ss ? *reinterpret_cast<const char* const*>(ss) : nullptr;
                if (!sd || *reinterpret_cast<const uint16_t*>(sd - 4) == 0u) continue;
                if (vanPassCnt >= optCnt || !op || op[vanPassCnt * 2] != obj) {
                    diff = true;
                }
                vanPassCnt++;
            }
        }
        if (vanPassCnt != optCnt) diff = true;
        if (diff) {
            g_verifyMismatches++;
            if (g_verifyMismatchLogs < 20 && g_logFile) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] NuggetEvt_726740 evHash=0x%08X optCnt=%u vanPass=%u\n",
                        evHash, static_cast<unsigned>(optCnt), static_cast<unsigned>(vanPassCnt));
                fflush(g_logFile);
            }
        }
        if (vanIv) {
            auto fnFree = reinterpret_cast<void(__cdecl*)(void*)>(0x00416830u);
            if (vanIv->begin) fnFree(reinterpret_cast<void*>(vanIv->begin));
            fnFree(vanIv);
        }
    }

    return ret;
}



namespace {

bool installUnitEventsModule(PatchContext& ctx) {
    bool ok = true;
    ok &= ctx.installCall("7A9->FlagDiff(6EF5A0)", 0x007A9878u, 0x006EF5A0u, reinterpret_cast<void*>(&Hook_FlagDiff_6EF5A0));
    ok &= ctx.installCall("Locom->Pick(73ABC0)",   0x007DD065u, 0x0073ABC0u, reinterpret_cast<void*>(&Hook_LocomPick_73ABC0));
    ok &= ctx.installCall("NugEvt->Tpl(56E900)",   0x00726760u, 0x0056E900u, reinterpret_cast<void*>(&Hook_Nugget726740_FindTpl));
    ok &= ctx.installCall("NugEvt->Query(9977E0)", 0x007267E4u, 0x009977E0u, reinterpret_cast<void*>(&Hook_Nugget726740_Query));
    return ok;
}

const OptModuleDesc kOptUnitEventsDesc = {
    "opt_unit_events",
    60,
    &installUnitEventsModule,
    &clearPhase7ACaches,
    nullptr,
    nullptr,
    nullptr,
};

RA3REVO_REGISTER_OPT(kOptUnitEventsDesc);

} // namespace
} // namespace ra3revo
