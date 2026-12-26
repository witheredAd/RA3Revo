#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <intrin.h>
#include <emmintrin.h>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <share.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>
#include <type_traits>
#include <vector>

#include "../ra3_offsets.h"
#include "../thread_pool.h"
#include "opt_registry.h"

namespace ra3revo {

// ---------------------------------------------------------------------------
// High-resolution QPC + calibrated RDTSC timers
// ---------------------------------------------------------------------------
extern LARGE_INTEGER g_qpcFreq;
extern double g_qpcToMs;
extern double g_rdtscToMs;

inline int64_t qpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline uint64_t rdtscNow() {
    return __rdtsc();
}

// ---------------------------------------------------------------------------
// Subsystem Profiler Buckets
// ---------------------------------------------------------------------------
enum BucketId {
    B_GAME_ENGINE = 0,
    B_DISPLAY,
    B_GAME_CLIENT,
    B_APT_PLAYER,
    B_AUDIO,
    B_LOGIC_TOTAL,
    B_LOGIC_P1,
    B_LOGIC_P2,
    B_LOGIC_P3,
    B_LOGIC_P4,
    B_LOGIC_P5,
    B_SCRIPT_ENG,
    B_PARTITION,
    B_COLLISION,
    B_THE_AI,
    B_PATHFIND,
    B_SHROUD,
    B_PL_AIPLAYER_UPD,
    B_PL_TEAMLIST1,
    B_PL_TEAMLIST2,
    B_TEAM_UPDATE,
    B_TEAM_MICROMGR,
    B_PL_849940,
    B_PL_859690,
    B_PL_SHROUDSHARE,
    B_AI_SKIRMISH_TOTAL,
    B_AI_PREPASS_MT_WALL,
    B_AI_BUILD_MGR,
    B_AI_STRATEGY_MGR,
    B_AI_ECONOMY_MGR,
    B_BLD_EMERGMGR,
    B_BLD_887F70,
    B_BLD_8A3480,
    B_BLD_894D10,
    B_BLD_8C4FB0,
    B_BLD_88DFA0,
    B_BLD_8C5490,
    B_BLD_PLACESCAN,
    B_BLD_BASEBUILDER,
    B_BLD_UPGRADESCI,
    B_BLD_BUILDSTATE,
    B_BLD_STRUCT_8D7390,
    B_UPD_FIREWEAP_79F9F0,
    B_FW_NUGGETS_714170,
    B_FW_75A5D0,
    B_ENG_RENDER_WAIT,
    B_ENG_FX_PARTICLES,
    B_COLL_STAGE1_RESET,
    B_COLL_STAGE2_SAP,
    B_COLL_STAGE3_NARROW,
    B_COLL_MT_NARROW_WALL,
    B_COLL_S3_TEST_MT,
    B_COLL_S3_ONCOLLIDE,
    B_STRAT_89D720,
    B_STRAT_8D0300,
    B_STRAT_SUB0,
    B_STRAT_SUB1,
    B_STRAT_SUB2,
    B_COUNT
};

extern const char* const kBucketNames[B_COUNT];

struct BucketStats {
    int64_t ticks = 0;
    int64_t maxTicks = 0;
    uint32_t calls = 0;
};
extern BucketStats g_stats[B_COUNT];

inline void recordSample(BucketId id, int64_t dt) {
    BucketStats& s = g_stats[id];
    s.ticks += dt;
    if (dt > s.maxTicks) s.maxTicks = dt;
    s.calls++;
}

// ---------------------------------------------------------------------------
// Per-Function Optimization Telemetry (`[OPT-CUM]`)
// To track a new optimization function in scorecards, add its ID here + name
// in `kOptFuncNames` (`engine_core.cpp`), then wrap your hook with OptFuncScope.
// ---------------------------------------------------------------------------
enum OptFuncId {
    OF_COLL_STAGE1 = 0,
    OF_COLL_STAGE3,
    OF_TEAM_UPD,
    OF_SQUAD_OPT,
    OF_PATH_69C160,
    OF_PATH_690680,
    OF_STRAT_TGT,
    OF_BLD_SCORE,
    OF_PWR_ADV,
    OF_HAS_OBJ,
    OF_BLD_GRID,
    OF_FLAG_DIFF,
    OF_LOCOM_PICK,
    OF_NUGGET_EVT,
    OF_TGT_FIND,
    OF_TGT_SUPP,
    OF_MICRO_SENS,
    OF_STRAT_CENT,
    OF_COUNT
};

extern const char* const kOptFuncNames[OF_COUNT];

struct OptFuncStat {
    uint64_t calls;
    uint64_t fastHits;
    uint64_t cycles;
    uint64_t maxCycles;
};

extern OptFuncStat g_optFuncWin[OF_COUNT];
extern OptFuncStat g_optFuncCum[OF_COUNT];
extern uint64_t g_cumRdtscCycles;
extern double   g_cumWallMs;

inline void recordOptFunc(OptFuncId id, uint64_t dtCycles) {
    OptFuncStat& w = g_optFuncWin[id];
    w.calls++;
    w.cycles += dtCycles;
    if (dtCycles > w.maxCycles) w.maxCycles = dtCycles;
    OptFuncStat& c = g_optFuncCum[id];
    c.calls++;
    c.cycles += dtCycles;
    if (dtCycles > c.maxCycles) c.maxCycles = dtCycles;
}

inline void addOptFuncFastHit(OptFuncId id, uint64_t n = 1) {
    g_optFuncWin[id].fastHits += n;
    g_optFuncCum[id].fastHits += n;
}

inline void recordOptFuncSampled(OptFuncId id, uint64_t dtCycles, uint64_t stride, uint64_t fastInc) {
    OptFuncStat& w = g_optFuncWin[id];
    w.calls += stride;
    w.fastHits += fastInc;
    w.cycles += dtCycles * stride;
    if (dtCycles > w.maxCycles) w.maxCycles = dtCycles;
    OptFuncStat& c = g_optFuncCum[id];
    c.calls += stride;
    c.fastHits += fastInc;
    c.cycles += dtCycles * stride;
    if (dtCycles > c.maxCycles) c.maxCycles = dtCycles;
}

struct OptFuncScope {
    OptFuncId id;
    uint64_t  c0;
    explicit OptFuncScope(OptFuncId i) : id(i), c0(rdtscNow()) {}
    ~OptFuncScope() { recordOptFunc(id, rdtscNow() - c0); }
};

void resetOptFuncCum();

// ---------------------------------------------------------------------------
// Per-Module / Per-Player / PathQ / Collision Telemetry Structs
// ---------------------------------------------------------------------------
struct ModVtableStat {
    uintptr_t vtable = 0;
    uintptr_t fn = 0;
    uint64_t cycles = 0;
    uint64_t maxCycles = 0;
    uint32_t calls = 0;
};
constexpr size_t MOD_HT_SIZE = 512;
extern ModVtableStat g_modStats[MOD_HT_SIZE];
extern ModVtableStat g_collModStats[MOD_HT_SIZE];

inline void recordModSample(uintptr_t vt, uintptr_t fn, uint64_t dtCycles) {
    uint32_t h = static_cast<uint32_t>((vt >> 2) * 2654435761u) & (MOD_HT_SIZE - 1);
    for (size_t probe = 0; probe < MOD_HT_SIZE; ++probe) {
        ModVtableStat& slot = g_modStats[(h + probe) & (MOD_HT_SIZE - 1)];
        if (slot.vtable == vt) {
            slot.cycles += dtCycles;
            if (dtCycles > slot.maxCycles) slot.maxCycles = dtCycles;
            slot.calls++;
            return;
        }
        if (slot.vtable == 0) {
            slot.vtable = vt;
            slot.fn = fn;
            slot.cycles = dtCycles;
            slot.maxCycles = dtCycles;
            slot.calls = 1;
            return;
        }
    }
}

inline void recordCollModSample(uintptr_t vt, uintptr_t fn, uint64_t dtCycles) {
    uint32_t h = static_cast<uint32_t>((vt >> 2) * 2654435761u) & (MOD_HT_SIZE - 1);
    for (size_t probe = 0; probe < MOD_HT_SIZE; ++probe) {
        ModVtableStat& slot = g_collModStats[(h + probe) & (MOD_HT_SIZE - 1)];
        if (slot.vtable == vt) {
            slot.cycles += dtCycles;
            if (dtCycles > slot.maxCycles) slot.maxCycles = dtCycles;
            slot.calls++;
            return;
        }
        if (slot.vtable == 0) {
            slot.vtable = vt;
            slot.fn = fn;
            slot.cycles = dtCycles;
            slot.maxCycles = dtCycles;
            slot.calls = 1;
            return;
        }
    }
}

struct PlayerStat {
    uintptr_t ptr = 0;
    char name[32]{};
    int64_t ticks = 0;
    int64_t maxTicks = 0;
    uint32_t calls = 0;
};
extern PlayerStat g_playerStats[20];
extern int g_curPlayerSlot;

struct PathQueueTelemetry {
    uint64_t q1Sum = 0;
    uint32_t q1Max = 0;
    uint64_t q2Sum = 0;
    uint32_t q2Max = 0;
    uint64_t doneSum = 0;
    uint32_t doneMax = 0;
    uint32_t samples = 0;
    uint32_t lastCap = 0;
};
extern PathQueueTelemetry g_pathQ;

struct CollTelemetry {
    uint64_t totalPairsSum = 0;
    uint32_t totalPairsMax = 0;
    uint64_t needNarrowSum = 0;
    uint32_t needNarrowMax = 0;
    uint64_t state1Sum = 0;
    uint32_t state1Max = 0;
    uint32_t maxChainLen = 0;
    uint32_t samples = 0;
};
extern CollTelemetry g_collTel;

struct PrePassState {
    void* aiList[20]{};
    uint32_t count = 0;
    bool ranTargetMgr[20]{};
    bool ranEnemyScan[20]{};
};
extern PrePassState g_prePass;

enum AiuProbeId {
    AIU_7560C0 = 0,
    AIU_7558B0,
    AIU_837E90,
    AIU_4E8BF0,
    AIU_830320,
    AIU_7A9870,
    AIU_73AEA0,
    AIU_7215B0,
    AIU_70CAC0,
    AIU_69D240,
    AIU_69C160,
    AIU_690680,
    AIU_S1_8A71E0,
    AIU_S1_8D3D50,
    AIU_S1_8C95A0,
    AIU_S1_8D0390,
    AIU_S1_8C9290,
    AIU_S1_8BE330,
    AIU_S1_VFN2C,
    AIU_7A9_6EF5A0,
    AIU_7A9_SMUPD,
    AIU_7A9_VFN2A0,
    AIU_WS_838150,
    AIU_WS_7768A0,
    AIU_WS_75A070,
    AIU_WS_79B8D0,
    AIU_WS_78B5F0,
    AIU_WS_759DF0,
    AIU_COUNT
};
extern const char* const kAiuNames[AIU_COUNT];
extern uint64_t g_aiuCycles[AIU_COUNT];
extern uint32_t g_aiuCalls[AIU_COUNT];

// ---------------------------------------------------------------------------
// Shared Global State, Flags & Counters
// ---------------------------------------------------------------------------
extern ra3::WorkerPool g_pool;
extern std::atomic<int64_t>  g_mtWorkerTotalTicks;
extern std::atomic<uint32_t> g_mtDispatches;
extern std::atomic<uint32_t> g_mtItemsExecuted;

extern std::atomic<bool> g_unloading;
extern std::atomic<bool> g_affinityEnabled;
extern std::atomic<bool> g_affinityApplied;
extern std::atomic<bool> g_multiCoreEnabled;
extern std::atomic<bool> g_pathUnlockEnabled;
extern bool g_pathUnlockApplied;
extern uint32_t g_origMaxCellsPerFrame;
extern bool g_savedOrigMaxCells;

extern bool g_verifyEnabled;
extern bool g_xrayEnabled;
extern bool g_stressToggle;
extern bool g_autoAbvEnabled;
extern uint32_t g_autoAbvSec;
extern HWND g_gameHwnd;
extern double g_lastRenderFps;
extern PVOID g_vehHandle;
extern DWORD g_mainThreadId;
extern HMODULE g_selfModule;
extern FILE* g_logFile;
extern FILE* g_csvFile;
extern std::wstring g_dllDir;
extern bool g_runtimeHooksInstalled;
extern uint32_t g_updModStep;
extern uint32_t g_lastTheAiSnapObjs;
extern uint32_t g_lastDetCheckFrame;
extern thread_local int g_inSafeProbe;

// Collision crash-log & profiler counters
extern uint32_t g_collJobCount;
extern uint32_t g_objMetaCount;
extern std::atomic<uint64_t> g_aiCollFilteredOut;
extern std::atomic<uint64_t> g_aiCollSpecSkipped;
extern std::atomic<uint64_t> g_aiCollFlag1A9Skip;
extern std::atomic<uint64_t> g_aiCollDirectRan;
extern std::atomic<uint64_t> g_aiCollDispatched;
extern std::atomic<uint64_t> g_aiCollDirtyFallback;
extern std::atomic<uint64_t> g_crushFilteredOut;
extern std::atomic<uint64_t> g_aiMode1Reasons[5];
extern uint64_t g_dirtySrc[4];
extern uint64_t g_dir786BlockCnt[7];
extern uint64_t g_s3CrushRan;
extern uint64_t g_s3NonCrushRan;
extern uint64_t g_s3B4InlineRan;
extern uint64_t g_s3OtherModCalls;
extern uintptr_t g_s3HotOtherFn;
extern uint64_t g_b56PassCacheHit;

// Cross-function reuse & subsystem counters
extern uint32_t g_teamFastSkipped;
extern uint32_t g_teamFullRan;
extern uint64_t g_squad70CAC0FastHits;
extern uint64_t g_squad70CAC0FullRuns;
extern uint64_t g_p69C160ShortCut;
extern uint64_t g_stratTgtSearches;
extern uint64_t g_stratTgtMtDisps;
extern uint64_t g_pwrAdvHits;
extern uint64_t g_pwrAdvMisses;
extern uint64_t g_hasObjCalls;
extern uint64_t g_hasObjMemoHits;
extern uint64_t g_bgMemoHits;
extern uint64_t g_bgMemoMisses;
extern uint64_t g_nugEvtRawTested;
extern uint64_t g_nugEvtPassed;

extern uint64_t g_reuseCompSnapHits;
extern uint64_t g_reuseCompSnapBuilds;
extern uint64_t g_reuse0FSnapHits;
extern uint64_t g_reuse0FSnapBuilds;
extern uint64_t g_reuseSkirmCompHits;
extern uint64_t g_reuseSkirmCompBuilds;
extern uint64_t g_reuse69CHandoffHits;
extern uint64_t g_reuseBgCaller8848B2;
extern uint64_t g_reuseBgCaller8C2FF8;
extern uint64_t g_reuseBgMemoHitsCum;

// Live shadow verification counters
extern uint64_t g_verifyChecks;
extern uint64_t g_verifyMismatches;
extern uint64_t g_verifyBenign470;
extern uint64_t g_verifyAiSkipChk;
extern uint64_t g_verifyDir786Chk;
extern uint64_t g_verifyCrushChk;
extern uint64_t g_verifySquadChk;
extern uint64_t g_verifyTeamChk;
extern uint64_t g_verifyS1Chk;
extern uint64_t g_verify690680Chk;
extern uint64_t g_verify69C160Chk;
extern uint64_t g_verifyB4FastChk;
extern uint64_t g_verifyStratTgtChk;
extern uint64_t g_verifyBldScoreChk;
extern uint64_t g_verifyPwrAdvChk;
extern uint64_t g_verifyHasObjChk;
extern uint64_t g_verifyBldGridChk;
extern uint64_t g_verifyFlagDiffChk;
extern uint64_t g_verifyLocomChk;
extern uint64_t g_verifyNugEvtChk;
extern uint64_t g_verifyTgtFindChk;
extern uint64_t g_verifyTgtSuppChk;
extern uint64_t g_verifyMicroSensChk;
extern uint64_t g_verifyStratCentChk;
extern uint32_t g_verifyMismatchLogs;

void resetVerifyCounters();

// ---------------------------------------------------------------------------
// Function Pointer Typedefs & Engine Originals
// ---------------------------------------------------------------------------
using FnVoidThiscall       = void(__thiscall*)(void*);
using FnU32_0              = uint32_t(__thiscall*)(void*);
using FnU32_1              = uint32_t(__thiscall*)(void*, uint32_t);
using FnVoidCdecl          = void(__cdecl*)();
using FnU32_2              = uint32_t(__thiscall*)(void*, uint32_t, uint32_t);
using FnU32_3              = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t);
using FnU32_4              = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnU32_6              = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
using FnIntThiscall        = void(__thiscall*)(void*, int);
using FnPtrThiscall        = void(__thiscall*)(void*, void*);
using FnBoolThiscall       = uint8_t(__thiscall*)(void*);
using FnBoolU8             = uint8_t(__thiscall*)(void*, uint8_t);
using FnI8Thiscall         = int8_t(__thiscall*)(void*);
using FnU32Ptr             = uint32_t(__thiscall*)(void*, void*);
using FnPtrThiscall0       = void*(__thiscall*)(void*);
using FnFindContain        = void*(__thiscall*)(void*, void*, uint32_t);
using FnSub75CE20          = uint8_t(__thiscall*)(void*, void*, uint32_t);
using FnU32Ptr1            = uint32_t(__thiscall*)(void*, void*);
using FnFloatPtr1          = float(__thiscall*)(void*, void*);
using FnHandleCollWithUnit = uint8_t(__thiscall*)(void*, void*, void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnCanContain         = uint8_t(__thiscall*)(void*, void*, uint32_t, uint32_t);
using FnIsOverlapping      = uint8_t(__thiscall*)(void*, void*, int);
using FnObjCollTest        = uint8_t(__thiscall*)(void*, void*, void*, void*);
using FnObjOnCollide       = void(__thiscall*)(void*, void*, void*, void*);
using FnUpdateMod          = uint32_t(__thiscall*)(void*);
using FnHeurEval           = float(__thiscall*)(void*, void*, float*);

extern FnVoidThiscall g_origGameEngineUpdate;
extern FnIntThiscall  g_origGameLogicUpdate;
extern FnVoidThiscall g_origPartitionUpdate;
extern FnVoidThiscall g_origCollisionUpdate;
extern FnVoidThiscall g_origShroudUpdate;
extern FnVoidThiscall g_origTheAIUpdate;
extern FnVoidThiscall g_origPathfindUpdate;
extern FnVoidThiscall g_origScriptEngUpdate;
extern FnVoidThiscall g_origGameClientUpdate;
extern FnVoidThiscall g_origDisplayUpdate;
extern FnVoidThiscall g_origAptPlayerUpdate;
extern FnVoidThiscall g_origAudioUpdate;

extern FnVoidThiscall g_origAIPlayerUpdate;
extern FnPtrThiscall  g_origAIBuildMgrUpd;
extern FnPtrThiscall  g_origAIStrategyMgrUpd;
extern FnPtrThiscall  g_origAIEconomyMgrUpd;
extern FnPtrThiscall  g_origAIEmergMgrUpd;
extern FnU32_1        g_origAIBaseBldrUpd;
extern FnU32_1        g_origAIUpgSciUpd;
extern FnU32_1        g_origAIBuildStateUpd;
extern FnU32_1        g_origAIBuildStruct5C;
extern FnHeurEval     g_origPwrAdv89AE70;
extern FnHeurEval     g_origHasObj89B9F0;
extern FnU32_0        g_origWeaponSetUpd;
extern FnVoidThiscall g_origStrat8C8E60;
extern FnObjCollTest  g_origObjCollTest;
extern FnObjOnCollide g_origObjOnCollide;

// ---------------------------------------------------------------------------
// Core Services (Memory Safety, Patching, Hotkey Controls, Telemetry)
// ---------------------------------------------------------------------------
LONG CALLBACK CrashVehHandler(EXCEPTION_POINTERS* ep);
bool safeReadPtr(uintptr_t addr, uintptr_t* out);
bool safeReadU32(uintptr_t addr, uint32_t* out);
bool safeWriteU32(uintptr_t addr, uint32_t val);
void safeReadPlayerName(uintptr_t player, char outBuf[32]);

bool applyBytesPatch(uintptr_t addr, const uint8_t* expectedOrig, const uint8_t* newBytes, size_t len);
bool patchVtableSlot(uintptr_t slotAddr, uintptr_t expectedOrig, uintptr_t hookFn, uintptr_t* outOrig);
bool patchCallSiteE8(uintptr_t callAddr, uintptr_t expectedTarget, void* hookFn);
bool patchJmpSiteE9(uintptr_t jmpAddr, uintptr_t expectedTarget, void* hookFn);
void restoreAllPatches();

void applyPathfindUnlock(bool enable, bool logChange = true);
void applyThreadAffinity(bool enable);
void playToneAsync(uint32_t f1, uint32_t d1, uint32_t f2 = 0, uint32_t d2 = 0, uint32_t f3 = 0, uint32_t d3 = 0);
HWND getGameMainHwnd();
uint32_t readSimFrame();
void readUpdateModuleCounts(uint32_t counts[4]);
void clearAllRuntimeCaches();

inline uint32_t readSimFrameFast() {
    uintptr_t gl = *reinterpret_cast<const uintptr_t*>(ra3::PTR_TheGameLogic);
    return gl ? *reinterpret_cast<const uint32_t*>(gl + ra3::OFF_GameLogic_Frame) : 0u;
}

// ---------------------------------------------------------------------------
// Shared Hot Inline Engine Helpers
// ---------------------------------------------------------------------------
inline bool sse2ContainsU32(const uint32_t* begin, const uint32_t* end, uint32_t target) {
    size_t n = static_cast<size_t>(end - begin);
    size_t i = 0;
    if (n >= 4) {
        __m128i vt = _mm_set1_epi32(static_cast<int>(target));
        for (; i + 4 <= n; i += 4) {
            __m128i v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(begin + i));
            if (_mm_movemask_epi8(_mm_cmpeq_epi32(v, vt)) != 0) return true;
        }
    }
    for (; i < n; ++i) {
        if (begin[i] == target) return true;
    }
    return false;
}

// Lock-free GameLogic::findObjectByID (zero 0xCD8D80 mutex lock; safe during frozen read-only windows)
inline uintptr_t lookupGameLogicObjectMT(uintptr_t gameLogic, uint32_t objId) {
    if (!gameLogic || !objId) return 0;
    uint32_t bucketCount = *reinterpret_cast<uint32_t*>(gameLogic + 0xC4);
    if (!bucketCount) return 0;
    auto* buckets = *reinterpret_cast<uintptr_t**>(gameLogic + 0xC0);
    if (!buckets) return 0;
    uintptr_t node = buckets[objId % bucketCount];
    while (node) {
        if (*reinterpret_cast<uint32_t*>(node) == objId) {
            return *reinterpret_cast<uintptr_t*>(node + 4);
        }
        node = *reinterpret_cast<uintptr_t*>(node + 8);
    }
    return 0;
}

// Pre-warms RA3 Object's 3 lazy-cached fields ([obj+0x48] bits 0/1/2) on Main Thread BEFORE
// waking worker threads (eliminates 0x7E2920/0x7DF6D0/0x7E2A90 cross-machine P2P desync races).
inline void prewarmObjectCachesMT(uintptr_t obj) {
    if (!obj) return;
    uint8_t fl = *reinterpret_cast<const uint8_t*>(obj + 0x48u);
    if ((fl & 7u) == 7u) return;
    if ((fl & 1u) == 0u) {
        reinterpret_cast<void*(__thiscall*)(void*)>(0x007E2920u)(reinterpret_cast<void*>(obj));
    }
    if ((fl & 2u) == 0u) {
        (void)reinterpret_cast<float(__thiscall*)(void*)>(0x007DF6D0u)(reinterpret_cast<void*>(obj));
    }
    if ((fl & 4u) == 0u) {
        (void)reinterpret_cast<float(__thiscall*)(void*)>(0x007E2A90u)(reinterpret_cast<void*>(obj));
    }
}

} // namespace ra3revo
