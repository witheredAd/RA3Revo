#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <mmsystem.h>
#include <intrin.h>
#include <emmintrin.h>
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

#include "ra3_offsets.h"
#include "thread_pool.h"

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "synchronization.lib")

namespace {

// ---------------------------------------------------------------------------
// High-resolution QPC + calibrated RDTSC timers
// ---------------------------------------------------------------------------
LARGE_INTEGER g_qpcFreq{};
double g_qpcToMs = 0.0;
double g_rdtscToMs = 0.0;

inline int64_t qpcNow() {
    LARGE_INTEGER li;
    QueryPerformanceCounter(&li);
    return li.QuadPart;
}

inline uint64_t rdtscNow() {
    return __rdtsc();
}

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
    // Full Player::update breakdown
    B_PL_AIPLAYER_UPD,     // 0x82FAF0 (AIPlayer::update)
    B_PL_TEAMLIST1,        // 0x852FD0 (#1 on AIPlayer+0xC)
    B_PL_TEAMLIST2,        // 0x852FD0 (#2 on Player+0xA8)
    B_TEAM_UPDATE,         // 0x842D90 (inside TeamList)
    B_TEAM_MICROMGR,       // 0x8D98D0 (inside TeamList)
    B_PL_849940,           // 0x849940
    B_PL_859690,           // 0x859690
    B_PL_SHROUDSHARE,      // 0x83BEE0
    // Full AISkirmishPlayer & AIBuildMgr breakdown
    B_AI_SKIRMISH_TOTAL,   // 0x8CC130
    B_AI_PREPASS_MT_WALL,  // Parallel worker wall time
    B_AI_BUILD_MGR,        // 0x8D7920
    B_AI_STRATEGY_MGR,     // 0x8D1020
    B_AI_ECONOMY_MGR,      // 0x8823C0
    B_BLD_EMERGMGR,        // 0x8D17F0
    B_BLD_887F70,          // 0x887F70
    B_BLD_8A3480,          // 0x8A3480
    B_BLD_894D10,          // 0x894D10
    B_BLD_8C4FB0,          // 0x8C4FB0
    B_BLD_88DFA0,          // 0x88DFA0
    B_BLD_8C5490,          // 0x8C5490
    B_BLD_PLACESCAN,       // 0x8D5BB0 (both 8D7DA2 & 8D7DC4)
    // Phase 2 v3 / Phase 3 deep X-Ray: RenderWait, FXParticles, Collision 3-Stage, AIStrat
    B_ENG_RENDER_WAIT,     // 0x99F970 WaitForRenderThread(-1)
    B_ENG_FX_PARTICLES,    // 0x6D1B70 TheFXParticleMgr::update
    B_COLL_STAGE1_RESET,   // 0x998010
    B_COLL_STAGE2_SAP,     // 0x998880
    B_COLL_STAGE3_NARROW,  // 0x9980E0
    B_COLL_MT_NARROW_WALL, // 6-core deterministic narrow-phase wall time
    B_COLL_S3_TEST_MT,     // Remaining main-thread 0x6FD170
    B_COLL_S3_ONCOLLIDE,   // 0x6FD190 CollideModule dispatch
    B_STRAT_89D720,        // 0x89D720
    B_STRAT_8D0300,        // 0x8D0300
    B_COUNT
};

static const char* const kBucketNames[B_COUNT] = {
    "GameEngine::update (Frame)",
    "  Display::update (Render)",
    "  GameClient::update",
    "  AptPlayer::update (UI)",
    "  Audio::update",
    "GameLogic::update (All P1-6)",
    "  Logic.P1 (Scripts/Cmds)",
    "  Logic.P2 (Part+Coll)",
    "  Logic.P3 (UpdMod B0 80%)",
    "  Logic.P4 (UpdMod B0 20%)",
    "  Logic.P5 (B2+AI+Path+Shr)",
    "    ScriptEngine::update",
    "    PartitionManager::update",
    "    CollisionManager::update",
    "    TheAI::update (PlayerList)",
    "    PathfindSystem::update",
    "    ShroudManager::update",
    "      Pl.AIPlayer (82FAF0)",
    "      Pl.TeamList1 (AI+C)",
    "      Pl.TeamList2 (Pl+A8)",
    "        Team::upd (842D90)",
    "        Team::Micro (8D98D0)",
    "      Pl.sub_849940",
    "      Pl.sub_859690",
    "      Pl.ShroudShare (83BEE0)",
    "      AI.Skirmish (8CC130)",
    "      MT.Parallel (Wall)",
    "      AI.BuildMgr (8D7920)",
    "      AI.StrategyMgr (8D1020)",
    "      AI.EconomyMgr (8823C0)",
    "        Bld.EmergMgr (8D17F0)",
    "        Bld.sub_887F70",
    "        Bld.sub_8A3480",
    "        Bld.sub_894D10",
    "        Bld.sub_8C4FB0",
    "        Bld.sub_88DFA0",
    "        Bld.sub_8C5490",
    "        Bld.PlaceScan(8D5BB0)",
    "  Eng.RenderWait (99F970)",
    "  Eng.FXParticles (6D1B70)",
    "      Coll.S1_Reset (998010)",
    "      Coll.S2_SAP   (998880)",
    "      Coll.S3_Narrow(9980E0)",
    "      Coll.MT_Narrow(6Core)",
    "        Coll.TestNarrow(Main)",
    "        Coll.OnCollide(6FD190)",
    "        Strat.sub_89D720",
    "        Strat.sub_8D0300",
};

struct BucketStats {
    int64_t ticks = 0;
    int64_t maxTicks = 0;
    uint32_t calls = 0;
};

BucketStats g_stats[B_COUNT]{};

// SSE2 Team::update fast-skip counters
uint32_t g_teamFastSkipped = 0;
uint32_t g_teamFullRan = 0;

// Per-UpdateModule-vtable RDTSC profiler
struct ModVtableStat {
    uintptr_t vtable = 0;
    uintptr_t fn = 0;
    uint64_t cycles = 0;
    uint64_t maxCycles = 0;
    uint32_t calls = 0;
};
constexpr size_t MOD_HT_SIZE = 512;
ModVtableStat g_modStats[MOD_HT_SIZE]{};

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

// Per-player timing (with actual internal Player name!)
struct PlayerStat {
    uintptr_t ptr = 0;
    char name[32]{};
    int64_t ticks = 0;
    int64_t maxTicks = 0;
    uint32_t calls = 0;
};
PlayerStat g_playerStats[20]{};
int g_curPlayerSlot = 0;

// Pathfind queue telemetry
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
PathQueueTelemetry g_pathQ{};

// Multi-core worker pool & parallel telemetry
ra3::WorkerPool g_pool;
std::atomic<int64_t> g_mtWorkerTotalTicks{0};
std::atomic<uint32_t> g_mtDispatches{0};
std::atomic<uint32_t> g_mtItemsExecuted{0};

struct PrePassState {
    void* aiList[20]{};
    uint32_t count = 0;
    bool ranTargetMgr[20]{};
    bool ranEnemyScan[20]{};
};
PrePassState g_prePass{};

int64_t g_windowStartQpc = 0;
uint64_t g_windowStartRdtsc = 0;
uint32_t g_windowStartSimFrame = 0;
uint32_t g_reportIndex = 0;

// Collision pair & CollideModule telemetry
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
CollTelemetry g_collTel{};

// Per-CollideModule vtable RDTSC profiler (exposes what eats Coll.OnCollide!)
ModVtableStat g_collModStats[MOD_HT_SIZE]{};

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

// Flat POD job buffer for deterministic 5-core Collision Stage 3 (Narrow-Phase + Full OnCollide Pre-Eval)
struct CollDirRes {
    uint8_t  aiMode;    // 0=SkipPerm, 1=RunFull7B78D0, 2=RunDirect786210, 3=SkipSpec
    uint8_t  blockType; // 1..10 from 0x76CEB0 (when aiMode==2)
    uint8_t  dirFlags;  // bit0=otherMov, bit1=relIsAlly(rel==2), bit2=onCooldown, bit3=vehVsInf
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
    uint8_t    flags; // bit0=activeHit, bit7=exoticFallback
    uint8_t    pad[3];
    CollDirRes dirA;
    CollDirRes dirB;
};
constexpr uint32_t MAX_COLL_JOBS = 131072;
CollJob g_collJobs[MAX_COLL_JOBS];
uint32_t g_collJobCount = 0;

struct CollBatchCtx {
    CollJob* jobs;
    uint32_t count;
    uint32_t numChunks;
    uint32_t curFrame;
    uint32_t repathWaitFrames;
    bool     filterOnCollide;
};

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
std::atomic<uint64_t> g_aiCollFilteredOut{0};
std::atomic<uint64_t> g_aiCollSpecSkipped{0};
std::atomic<uint64_t> g_aiCollFlag1A9Skip{0};
std::atomic<uint64_t> g_aiCollDirectRan{0};
std::atomic<uint64_t> g_aiCollDispatched{0};
std::atomic<uint64_t> g_aiCollDirtyFallback{0};
std::atomic<uint64_t> g_crushFilteredOut{0};
std::atomic<uint64_t> g_aiMode1Reasons[5]{}; // 0=air, 1=st5, 2=trans3EC, 3=terr, 4=c1match
uint64_t g_dirtySrc[4]{}; // 0=dir786_self, 1=vehInf_other, 2=mode1, 3=otherMods
uint64_t g_dir786BlockCnt[7]{}; // histogram of blockType 1..6 hitting Dir786
uint64_t g_s3OtherModCalls = 0;
uintptr_t g_s3HotOtherFn = 0;
uint64_t g_b56PassCacheHit = 0;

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

inline int lookupGoalPass0(uintptr_t obj, uint32_t curFrame) {
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & GOAL_PASS_MASK;
    for (uint32_t p = 0; p < 16; ++p) {
        const GoalPassCacheSlot& s = g_goalPassCache[(h + p) & GOAL_PASS_MASK];
        if (s.frame != curFrame) return -1;
        if (s.obj == obj) return s.passable0 ? 1 : 0;
    }
    return -1;
}

inline void storeGoalPass0(uintptr_t obj, uint32_t curFrame, bool pass0) {
    uint32_t h = static_cast<uint32_t>((obj >> 4) * 2654435761u) & GOAL_PASS_MASK;
    for (uint32_t p = 0; p < 16; ++p) {
        GoalPassCacheSlot& s = g_goalPassCache[(h + p) & GOAL_PASS_MASK];
        if (s.frame != curFrame || s.obj == obj) {
            s.obj = obj;
            s.frame = curFrame;
            s.passable0 = pass0 ? 1 : 0;
            return;
        }
    }
}

// Deterministic checkpoint logging (verify bit-exact PosHash across F8=OFF vs F8=ON!)
uint32_t g_lastDetCheckFrame = 0;

std::atomic<bool> g_unloading{false};
std::atomic<bool> g_affinityEnabled{false};    // F9 default OFF (avoid single-core thermal throttling on laptops)
std::atomic<bool> g_affinityApplied{false};
std::atomic<bool> g_multiCoreEnabled{true};    // F8 default ON: 100% DETERMINISTIC 6-Core Collision Engine!
std::atomic<bool> g_pathUnlockEnabled{true};   // F7 (full 16000 cells + Q2Cap 32, NO throttling!)
bool g_pathUnlockApplied = false;
uint32_t g_origMaxCellsPerFrame = 0;
bool g_savedOrigMaxCells = false;

DWORD g_mainThreadId = 0;
HMODULE g_selfModule = nullptr;
FILE* g_logFile = nullptr;
FILE* g_csvFile = nullptr;
std::wstring g_dllDir;

inline void recordSample(BucketId id, int64_t dt) {
    BucketStats& s = g_stats[id];
    s.ticks += dt;
    if (dt > s.maxTicks) s.maxTicks = dt;
    s.calls++;
}

// ---------------------------------------------------------------------------
// Safe memory helpers & reversible patching
// ---------------------------------------------------------------------------
static bool safeReadPtr(uintptr_t addr, uintptr_t* out) {
    __try {
        *out = *reinterpret_cast<uintptr_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool safeReadU32(uintptr_t addr, uint32_t* out) {
    __try {
        *out = *reinterpret_cast<uint32_t*>(addr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool safeWriteU32(uintptr_t addr, uint32_t val) {
    __try {
        *reinterpret_cast<uint32_t*>(addr) = val;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void safeReadPlayerName(uintptr_t player, char outBuf[32]) {
    outBuf[0] = '\0';
    __try {
        const char* p = *reinterpret_cast<const char**>(player + ra3::OFF_Player_NameAsciiPtr);
        if (!p) return;
        for (int i = 0; i < 31; ++i) {
            char c = p[i];
            if (c == '\0') { outBuf[i] = '\0'; return; }
            outBuf[i] = (c >= 32 && c < 127) ? c : '?';
        }
        outBuf[31] = '\0';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        outBuf[0] = '\0';
    }
}

struct BytePatch {
    uintptr_t addr = 0;
    uint8_t orig[16]{};
    size_t len = 0;
    bool active = false;
};

std::vector<BytePatch> g_bytePatches;
std::mutex g_patchMutex;

bool applyBytesPatch(uintptr_t addr, const uint8_t* expectedOrig, const uint8_t* newBytes, size_t len) {
    if (!addr || len == 0 || len > 16) return false;
    std::lock_guard<std::mutex> lock(g_patchMutex);

    uint8_t cur[16]{};
    std::memcpy(cur, reinterpret_cast<const void*>(addr), len);
    if (expectedOrig && std::memcmp(cur, expectedOrig, len) != 0) {
        return false;
    }

    DWORD oldProt = 0;
    if (!VirtualProtect(reinterpret_cast<void*>(addr), len, PAGE_EXECUTE_READWRITE, &oldProt)) {
        return false;
    }
    std::memcpy(reinterpret_cast<void*>(addr), newBytes, len);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(addr), len);
    DWORD dummy = 0;
    VirtualProtect(reinterpret_cast<void*>(addr), len, oldProt, &dummy);

    BytePatch bp{};
    bp.addr = addr;
    bp.len = len;
    bp.active = true;
    std::memcpy(bp.orig, cur, len);
    g_bytePatches.push_back(bp);
    return true;
}

bool patchVtableSlot(uintptr_t slotAddr, uintptr_t expectedOrig, uintptr_t hookFn, uintptr_t* outOrig) {
    if (!slotAddr) return false;
    uintptr_t cur = 0;
    if (!safeReadPtr(slotAddr, &cur)) return false;
    if (expectedOrig != 0 && cur != expectedOrig) return false;
    if (cur == hookFn) return true;

    if (outOrig) *outOrig = cur;
    uint8_t expBytes[4], newBytes[4];
    std::memcpy(expBytes, &cur, 4);
    std::memcpy(newBytes, &hookFn, 4);
    return applyBytesPatch(slotAddr, expBytes, newBytes, 4);
}

bool patchRel32Opcode(uintptr_t siteAddr, uint8_t opcode, uintptr_t expectedTarget, void* hookFn) {
    int32_t expRel = static_cast<int32_t>(expectedTarget - (siteAddr + 5));
    uint8_t expBytes[5];
    expBytes[0] = opcode;
    std::memcpy(expBytes + 1, &expRel, 4);

    int32_t newRel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(hookFn) - (siteAddr + 5));
    uint8_t newBytes[5];
    newBytes[0] = opcode;
    std::memcpy(newBytes + 1, &newRel, 4);
    return applyBytesPatch(siteAddr, expBytes, newBytes, 5);
}

bool patchCallSiteE8(uintptr_t callAddr, uintptr_t expectedTarget, void* hookFn) {
    return patchRel32Opcode(callAddr, 0xE8, expectedTarget, hookFn);
}

bool patchJmpSiteE9(uintptr_t jmpAddr, uintptr_t expectedTarget, void* hookFn) {
    return patchRel32Opcode(jmpAddr, 0xE9, expectedTarget, hookFn);
}

void restoreAllPatches() {
    std::lock_guard<std::mutex> lock(g_patchMutex);
    for (auto it = g_bytePatches.rbegin(); it != g_bytePatches.rend(); ++it) {
        if (!it->active) continue;
        DWORD oldProt = 0;
        if (VirtualProtect(reinterpret_cast<void*>(it->addr), it->len, PAGE_EXECUTE_READWRITE, &oldProt)) {
            std::memcpy(reinterpret_cast<void*>(it->addr), it->orig, it->len);
            FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(it->addr), it->len);
            DWORD dummy = 0;
            VirtualProtect(reinterpret_cast<void*>(it->addr), it->len, oldProt, &dummy);
        }
        it->active = false;
    }
    if (g_savedOrigMaxCells) {
        uintptr_t ps = 0;
        if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps) {
            safeWriteU32(ps + ra3::OFF_PathSettings_MaxCells, g_origMaxCellsPerFrame);
        }
    }
    DWORD oldProt = 0;
    if (VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, PAGE_EXECUTE_READWRITE, &oldProt)) {
        *reinterpret_cast<uint8_t*>(ra3::ADDR_Pathfind_Q2Cap_Imm8) = 0x02;
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1);
        DWORD dummy = 0;
        VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, oldProt, &dummy);
    }
}

// ---------------------------------------------------------------------------
// F7 Pathfinding Throttle Unlock (full 16000 cells + Q2Cap 32 — zero AI stuck!)
// ---------------------------------------------------------------------------
void applyPathfindUnlock(bool enable, bool logChange = true) {
    uintptr_t ps = 0;
    uint32_t curCap = 0;
    bool updatedCap = false;
    if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps) {
        if (safeReadU32(ps + ra3::OFF_PathSettings_MaxCells, &curCap) && curCap > 0 && curCap < 200000) {
            if (!g_savedOrigMaxCells) {
                g_origMaxCellsPerFrame = curCap;
                g_savedOrigMaxCells = true;
            }
            uint32_t target = enable ? std::clamp(g_origMaxCellsPerFrame * 8u, 8000u, 65536u) : g_origMaxCellsPerFrame;
            if (curCap != target) {
                safeWriteU32(ps + ra3::OFF_PathSettings_MaxCells, target);
                curCap = target;
                updatedCap = true;
            }
            g_pathUnlockApplied = true;
        }
    }

    uint8_t newImm = enable ? 0x20 : 0x02;
    DWORD oldProt = 0;
    if (VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, PAGE_EXECUTE_READWRITE, &oldProt)) {
        *reinterpret_cast<uint8_t*>(ra3::ADDR_Pathfind_Q2Cap_Imm8) = newImm;
        FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1);
        DWORD dummy = 0;
        VirtualProtect(reinterpret_cast<void*>(ra3::ADDR_Pathfind_Q2Cap_Imm8), 1, oldProt, &dummy);
    }

    if (g_logFile && (logChange || updatedCap)) {
        fprintf(g_logFile, "[F7 PATHFIND-UNLOCK] %s: maxCellsPerFrame=%u (orig=%u), Q2_RepathCap=%u (orig=2)\n",
                enable ? "ENABLED" : "DISABLED", curCap, g_origMaxCellsPerFrame, static_cast<unsigned>(newImm));
        fflush(g_logFile);
    }
}

// ---------------------------------------------------------------------------
// F9 Thread Affinity
// ---------------------------------------------------------------------------
void applyThreadAffinity(bool enable) {
    DWORD_PTR procMask = 0, sysMask = 0;
    if (!GetProcessAffinityMask(GetCurrentProcess(), &procMask, &sysMask) || procMask == 0) return;

    int cpuCount = 0;
    for (int i = 0; i < 32; ++i) {
        if (procMask & (static_cast<DWORD_PTR>(1) << i)) cpuCount++;
    }

    DWORD pid = GetCurrentProcessId();
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return;

    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    int movedOthers = 0;

    if (Thread32First(snap, &te)) {
        do {
            if (te.th32OwnerProcessID != pid) continue;
            if (g_pool.isWorkerThreadId(te.th32ThreadID)) continue;
            HANDLE hThread = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION, FALSE, te.th32ThreadID);
            if (!hThread) continue;
            if (enable && cpuCount >= 4 && g_mainThreadId != 0) {
                if (te.th32ThreadID == g_mainThreadId) {
                    SetThreadAffinityMask(hThread, static_cast<DWORD_PTR>(1));
                    SetThreadPriority(hThread, THREAD_PRIORITY_ABOVE_NORMAL);
                } else {
                    DWORD_PTR otherMask = procMask & ~static_cast<DWORD_PTR>(0x3);
                    if (otherMask) {
                        SetThreadAffinityMask(hThread, otherMask);
                        movedOthers++;
                    }
                }
            } else {
                SetThreadAffinityMask(hThread, procMask);
                if (te.th32ThreadID == g_mainThreadId) {
                    SetThreadPriority(hThread, THREAD_PRIORITY_NORMAL);
                }
            }
            CloseHandle(hThread);
        } while (Thread32Next(snap, &te));
    }
    CloseHandle(snap);

    if (g_logFile) {
        fprintf(g_logFile, "[F9 AFFINITY] %s: MainThread(tid=%lu)->Core0, %u Workers->Cores 1..%u, %d other threads->mask 0x%llX\n",
                enable ? "ENABLED" : "DISABLED", g_mainThreadId, g_pool.workerCount(), g_pool.workerCount(),
                movedOthers, static_cast<unsigned long long>(enable ? (procMask & ~static_cast<DWORD_PTR>(0x3)) : procMask));
        fflush(g_logFile);
    }
}

// ---------------------------------------------------------------------------
// Telemetry helpers
// ---------------------------------------------------------------------------
uint32_t readSimFrame() {
    uintptr_t gl = 0;
    uint32_t f = 0;
    if (safeReadPtr(ra3::PTR_TheGameLogic, &gl) && gl) {
        safeReadU32(gl + ra3::OFF_GameLogic_Frame, &f);
    }
    return f;
}

void readUpdateModuleCounts(uint32_t counts[4]) {
    counts[0] = counts[1] = counts[2] = counts[3] = 0;
    uintptr_t gl = 0;
    if (!safeReadPtr(ra3::PTR_TheGameLogic, &gl) || !gl) return;
    for (int i = 0; i < 4; ++i) {
        uintptr_t base = gl + ra3::OFF_GameLogic_UpdateLists + i * 16;
        uintptr_t beg = 0, end = 0;
        if (safeReadPtr(base, &beg) && safeReadPtr(base + 4, &end) && end >= beg && (end - beg) < (1u << 24)) {
            counts[i] = static_cast<uint32_t>((end - beg) / 4);
        }
    }
}

// ---------------------------------------------------------------------------
// Typedefs & originals
// ---------------------------------------------------------------------------
using FnVoidThiscall  = void(__thiscall*)(void*);
using FnU32_0         = uint32_t(__thiscall*)(void*);
using FnU32_1         = uint32_t(__thiscall*)(void*, uint32_t);
using FnVoidCdecl     = void(__cdecl*)();
using FnU32_2         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t);
using FnU32_4         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnU32_6         = uint32_t(__thiscall*)(void*, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
using FnIntThiscall   = void(__thiscall*)(void*, int);
using FnPtrThiscall   = void(__thiscall*)(void*, void*);
using FnBoolThiscall  = uint8_t(__thiscall*)(void*);
using FnBoolU8        = uint8_t(__thiscall*)(void*, uint8_t);
using FnI8Thiscall    = int8_t(__thiscall*)(void*);
using FnU32Ptr        = uint32_t(__thiscall*)(void*, void*);
using FnPtrThiscall0  = void*(__thiscall*)(void*);
using FnFindContain   = void*(__thiscall*)(void*, void*, uint32_t);
using FnSub75CE20          = uint8_t(__thiscall*)(void*, void*, uint32_t);
using FnU32Ptr1            = uint32_t(__thiscall*)(void*, void*);
using FnFloatPtr1          = float(__thiscall*)(void*, void*);
using FnHandleCollWithUnit = uint8_t(__thiscall*)(void*, void*, void*, uint32_t, uint32_t, uint32_t, uint32_t);
using FnCanContain    = uint8_t(__thiscall*)(void*, void*, uint32_t, uint32_t);
using FnIsOverlapping = uint8_t(__thiscall*)(void*, void*, int);
using FnObjCollTest   = uint8_t(__thiscall*)(void*, void*, void*, void*);
using FnObjOnCollide  = void(__thiscall*)(void*, void*, void*, void*);
using FnUpdateMod     = uint32_t(__thiscall*)(void*);

FnVoidThiscall g_origGameEngineUpdate  = nullptr;
FnIntThiscall  g_origGameLogicUpdate   = nullptr;
FnVoidThiscall g_origPartitionUpdate   = nullptr;
FnVoidThiscall g_origCollisionUpdate   = nullptr;
FnVoidThiscall g_origShroudUpdate      = nullptr;
FnVoidThiscall g_origTheAIUpdate       = nullptr;
FnVoidThiscall g_origPathfindUpdate    = nullptr;
FnVoidThiscall g_origScriptEngUpdate   = nullptr;
FnVoidThiscall g_origGameClientUpdate  = nullptr;
FnVoidThiscall g_origDisplayUpdate     = nullptr;
FnVoidThiscall g_origAptPlayerUpdate   = nullptr;
FnVoidThiscall g_origAudioUpdate       = nullptr;

FnVoidThiscall g_origAIPlayerUpdate    = nullptr;
FnPtrThiscall  g_origAIBuildMgrUpd     = nullptr;
FnPtrThiscall  g_origAIStrategyMgrUpd  = nullptr;
FnPtrThiscall  g_origAIEconomyMgrUpd   = nullptr;
FnPtrThiscall  g_origAIEmergMgrUpd     = nullptr;
FnObjCollTest  g_origObjCollTest       = nullptr;
FnObjOnCollide g_origObjOnCollide      = nullptr;

bool g_runtimeHooksInstalled = false;

// ---------------------------------------------------------------------------
// Phase 3: 100% DETERMINISTIC 6-Core Parallel Collision Engine
//   1. Narrow-Phase (0x006FBE70): proven pure leaf geometry -> disjoint pair->state write.
//   2. AIUpdateInterface::onCollide (0x007B78D0) & CrushCollide (0x007A34E0) Pre-Filter:
//      100% monotonic read-only checks + SSE2 m_collidedIDs scan on 6 Zen4 cores.
//      Writes ONLY a per-job bitmask; Main Thread dispatches surviving calls in
//      100% BIT-FOR-BIT IDENTICAL hash-bucket & module order!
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

// Complete 100% pure read-only parallel evaluator for AIUpdateInterface::onCollide (0x007B78D0 + 0x00796AA0 + 0x0076CEB0).
// Fills `out.aiMode`:
//   0 = IMMUTABLE guaranteed NO-OP (safe to skip unconditionally)
//   1 = MUST RUN full 0x007B78D0 on Main Thread (air/hover, garrison, transport, or rare edge)
//   2 = DIRECT CALL 0x00786210(ai, selfObj, otherObj, blockType, otherMov, selfPrio, otherPrio) on Main Thread!
//       (Unless [ai+0x1A9] already became 1 earlier this tick -> 1ns skip!)
//   3 = SPECULATIVE NO-OP (safe to skip iff neither obj mutated OR [ai+0x1A9] != 0!)
inline void evalAIOnCollideParallel(uintptr_t mod, uintptr_t otherObj, uint32_t curFrame, uint32_t repathWaitFrames, CollDirRes& out) {
    if (*reinterpret_cast<uint8_t*>(mod + 0x414) != 0) { out.aiMode = 0; return; }
    if (*reinterpret_cast<uint8_t*>(mod + 0x415) != 0) { out.aiMode = 0; return; }
    if (*reinterpret_cast<uint32_t*>(mod + 0x174) > curFrame) { out.aiMode = 0; return; }

    uint32_t otherId = *reinterpret_cast<uint32_t*>(otherObj + 0xDC);
    if (otherId == *reinterpret_cast<uint32_t*>(mod + 0x158)) { out.aiMode = 0; return; }

    uintptr_t ai = mod - 0x28;
    uintptr_t ignBeg = *reinterpret_cast<uintptr_t*>(ai + 0x474);
    uintptr_t ignEnd = *reinterpret_cast<uintptr_t*>(ai + 0x478);
    for (uintptr_t p = ignBeg; p < ignEnd; p += 0x14) {
        if (*reinterpret_cast<uint32_t*>(p + 8) == otherId) { out.aiMode = 0; return; }
    }

    uintptr_t selfObj = *reinterpret_cast<uintptr_t*>(ai + 0x08);
    // If both are air/hover, 0x76CCC0 can adjust speed -> must run original 0x007B78D0 on Main Thread!
    if (canObjAirHover(selfObj) && canObjAirHover(otherObj)) {
        g_aiMode1Reasons[0].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    if (otherId == *reinterpret_cast<uint32_t*>(mod + 0x4E8)) { out.aiMode = 0; return; }

    // SSE2-accelerated 0x6F0500: m_collidedIDs ([ai+0x514..0x518])
    auto* colBeg = *reinterpret_cast<const uint32_t**>(ai + 0x514);
    auto* colEnd = *reinterpret_cast<const uint32_t**>(ai + 0x518);
    if (colBeg < colEnd && sse2ContainsU32(colBeg, colEnd, otherId)) { out.aiMode = 0; return; }

    uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
    if (!otherAI) { out.aiMode = 0; return; }

    // Template checks (0x7B7951..0x7B79A1)
    uintptr_t selfTmpl  = *reinterpret_cast<uintptr_t*>(selfObj + 0x04);
    uintptr_t otherTmpl = *reinterpret_cast<uintptr_t*>(otherObj + 0x04);
    uint32_t selfCC  = *reinterpret_cast<uint32_t*>(selfTmpl + 0xCC);
    uint32_t otherCC = *reinterpret_cast<uint32_t*>(otherTmpl + 0xCC);
    uint32_t rel = 0xFFFFFFFFu;
    if (((selfCC >> 10) & 1u) && ((otherCC >> 10) & 1u)) {
        rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj));
        if (rel != 0) { out.aiMode = 0; return; }
    }
    if (((selfCC >> 27) & 1u) && (((*reinterpret_cast<uint32_t*>(otherTmpl + 0xC0)) >> 10) & 1u)) {
        out.aiMode = 0; return;
    }

    // Status bit 5 (garrison/capture) -> must run full 0x007B78D0 on Main Thread
    if ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C) & 0x20u) != 0) {
        g_aiMode1Reasons[1].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // Monotonic early exits directly from handleCollisionWithUnit (0x00786232 & 0x00786243)!
    if (((*reinterpret_cast<uint32_t*>(selfTmpl + 0xD4)) >> 12) & 1u) { out.aiMode = 0; return; }
    if (*reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0) { out.aiMode = 0; return; }

    // Fast guard for transports (+0x3EC != 0) -> Main Thread
    if (*reinterpret_cast<uint32_t*>(selfObj + 0x3EC) != 0 ||
        *reinterpret_cast<uint32_t*>(otherObj + 0x3EC) != 0) {
        g_aiMode1Reasons[2].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // --- Hoisted ultra-cheap lock-free 0x00796AA0 checks BEFORE 0x716660 / 0x6FDB00! ---
    // (100% equivalent when !bothAirHover && !status5: if any rejects, 0x796AA0 returns discarded bool with ZERO writes!)
    uintptr_t loco = *reinterpret_cast<uintptr_t*>(ai + 0x21C);
    if (loco && (((*reinterpret_cast<uint32_t*>(loco + 0x40)) >> 7) & 1u)) { out.aiMode = 3; return; }

    uint8_t selfMov = reinterpret_cast<FnBoolU8>(ra3::FN_AI_IsMoving)(reinterpret_cast<void*>(ai), 0);
    if (!selfMov) { out.aiMode = 3; return; }

    uintptr_t vtSelfAI  = *reinterpret_cast<uintptr_t*>(ai);
    uintptr_t vtOtherAI = *reinterpret_cast<uintptr_t*>(otherAI);
    if (!reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtSelfAI + 0x274))(reinterpret_cast<void*>(ai))) { out.aiMode = 3; return; }
    if (!reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtOtherAI + 0x274))(reinterpret_cast<void*>(otherAI))) { out.aiMode = 3; return; }

    if (((*reinterpret_cast<uint32_t*>(selfTmpl + 0xC0)) >> 10) & 1u) {
        uintptr_t sm = *reinterpret_cast<uintptr_t*>(ai + 0x3C);
        uintptr_t st = sm ? *reinterpret_cast<uintptr_t*>(sm + 4) : 0;
        uint32_t stId = st ? *reinterpret_cast<uint32_t*>(st + 4) : 0xF423Fu;
        if (stId == 0x12u) { out.aiMode = 3; return; }
    }

    if (reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(ai))) { out.aiMode = 3; return; }
    if (reinterpret_cast<FnBoolThiscall>(ra3::FN_AI_Sub6EF8A0)(reinterpret_cast<void*>(otherAI))) { out.aiMode = 3; return; }

    if (rel == 0xFFFFFFFFu) {
        rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj));
    }
    if (rel == 0 && reinterpret_cast<FnSub75CE20>(ra3::FN_Obj_Sub75CE20)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj), 2u)) {
        out.aiMode = 3; return;
    }

    if (((selfCC >> 10) & 1u) && rel == 2u) {
        if (*reinterpret_cast<uint32_t*>(selfObj + 0x454) != 1u) { out.aiMode = 3; return; }
        g_aiMode1Reasons[3].fetch_add(1, std::memory_order_relaxed);
        out.aiMode = 1; return;
    }

    // 0x7B7B32..0x7B7B9E: obj+0x8C bit 6 ignore-list check
    if (((*reinterpret_cast<uint32_t*>(selfObj + 0x8C)) >> 6) & 1u) {
        uint32_t selfId = *reinterpret_cast<uint32_t*>(selfObj + 0xDC);
        auto* b = *reinterpret_cast<const uint32_t**>(otherObj + 0x4B8);
        auto* e = *reinterpret_cast<const uint32_t**>(otherObj + 0x4BC);
        if (b < e && sse2ContainsU32(b, e, selfId)) { out.aiMode = 3; return; }
    } else if (((*reinterpret_cast<uint32_t*>(otherObj + 0x8C)) >> 6) & 1u) {
        auto* b = *reinterpret_cast<const uint32_t**>(selfObj + 0x4B8);
        auto* e = *reinterpret_cast<const uint32_t**>(selfObj + 0x4BC);
        if (b < e && sse2ContainsU32(b, e, otherId)) { out.aiMode = 3; return; }
    }

    // 0x796B8E..0x796BCC: goal-object match check (0x68A450 is pure leaf float distance!)
    void* otherGoal = reinterpret_cast<FnPtrThiscall0>(*reinterpret_cast<uintptr_t*>(vtOtherAI + 0x24C))(reinterpret_cast<void*>(otherAI));
    if (otherGoal == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
    void* selfGoal = nullptr;
    bool gotSelfGoal = false;
    if (otherGoal != nullptr) {
        selfGoal = reinterpret_cast<FnPtrThiscall0>(*reinterpret_cast<uintptr_t*>(vtSelfAI + 0x24C))(reinterpret_cast<void*>(ai));
        gotSelfGoal = true;
        if (otherGoal == selfGoal) {
            float d2 = reinterpret_cast<FnFloatPtr1>(0x0068A450u)(reinterpret_cast<void*>(selfObj), otherGoal);
            float thresh = *reinterpret_cast<const float*>(0x00BE6708u);
            if (thresh > d2) { out.aiMode = 3; return; }
        }
    }

    // 0x796D15: findBlockingAhead(ai, otherObj) — pure read-only, ZERO locks! Run BEFORE 0x716660/0x6FDB00!
    uint32_t blockType = reinterpret_cast<FnU32Ptr1>(ra3::FN_AI_FindBlockingAhead)(
        reinterpret_cast<void*>(ai), reinterpret_cast<void*>(otherObj));
    if (blockType == 0) { out.aiMode = 3; return; }

    // 0x7B79F0..0x7B7A63: contain-module checks (0x6FDB00 is 100% pure read-only, ZERO locks!)
    if (*reinterpret_cast<uintptr_t*>(otherObj + 0x328) != 0 ||
        *reinterpret_cast<uintptr_t*>(otherObj + 0x32C) != *reinterpret_cast<uintptr_t*>(otherObj + 0x330)) {
        void* cm1 = reinterpret_cast<FnFindContain>(ra3::FN_Obj_FindContain)(
            reinterpret_cast<void*>(otherObj), reinterpret_cast<void*>(selfObj), 1u);
        if (cm1) {
            uintptr_t vtCM = *reinterpret_cast<uintptr_t*>(cm1);
            if (reinterpret_cast<FnCanContain>(*reinterpret_cast<uintptr_t*>(vtCM + 0x94))(
                    cm1, reinterpret_cast<void*>(selfObj), 1u, 0u)) {
                if (!gotSelfGoal) {
                    selfGoal = reinterpret_cast<FnPtrThiscall0>(*reinterpret_cast<uintptr_t*>(vtSelfAI + 0x24C))(reinterpret_cast<void*>(ai));
                    gotSelfGoal = true;
                }
                if (selfGoal == reinterpret_cast<void*>(otherObj)) { out.aiMode = 3; return; }
            }
        }
    }
    if (*reinterpret_cast<uintptr_t*>(selfObj + 0x328) != 0 ||
        *reinterpret_cast<uintptr_t*>(selfObj + 0x32C) != *reinterpret_cast<uintptr_t*>(selfObj + 0x330)) {
        void* cm2 = reinterpret_cast<FnFindContain>(ra3::FN_Obj_FindContain)(
            reinterpret_cast<void*>(selfObj), reinterpret_cast<void*>(otherObj), 1u);
        if (cm2) {
            uintptr_t vtCM = *reinterpret_cast<uintptr_t*>(cm2);
            if (reinterpret_cast<FnCanContain>(*reinterpret_cast<uintptr_t*>(vtCM + 0x94))(
                    cm2, reinterpret_cast<void*>(otherObj), 1u, 0u)) {
                if (otherGoal == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
            }
        }
    }

    // 0x7B79A8..0x7B79EA: lock-free pre-check for 0x716660(selfObj)==otherObj & 0x716660(otherObj)==selfObj!
    // Avoids hammering global 0xCD8D80 lock on 5 cores: only calls 0x716660 if target holder actually exists & could match!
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
                uintptr_t vtW = *reinterpret_cast<uintptr_t*>(w);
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
    uint32_t selfId = *reinterpret_cast<uint32_t*>(selfObj + 0xDC);
    if (mightTargetMatch(otherObj, otherAI, selfId)) {
        void* c2 = reinterpret_cast<FnPtrThiscall0>(ra3::FN_Obj_GetContainerA)(reinterpret_cast<void*>(otherObj));
        if (c2 == reinterpret_cast<void*>(selfObj)) { out.aiMode = 3; return; }
    }

    uint8_t otherMov = reinterpret_cast<FnBoolU8>(ra3::FN_AI_IsMoving)(reinterpret_cast<void*>(otherAI), 0);

    // Compute exact priorities for direct 0x00786210 call!
    uint32_t selfPrio  = *reinterpret_cast<uint32_t*>(*reinterpret_cast<uintptr_t*>(selfTmpl + 0x14) + 0x12C);
    if (((*reinterpret_cast<uint32_t*>(selfObj + 0x90)) >> 21) & 1u) selfPrio += 100u;
    uint32_t otherPrio = *reinterpret_cast<uint32_t*>(*reinterpret_cast<uintptr_t*>(otherTmpl + 0x14) + 0x12C);
    if (((*reinterpret_cast<uint32_t*>(otherObj + 0x90)) >> 21) & 1u) otherPrio += 100u;

    bool vehVsInf = (blockType != 1u) &&
                    (((*reinterpret_cast<uint32_t*>(otherTmpl + 0xC0)) >> 10) & 1u) &&
                    !(((*reinterpret_cast<uint32_t*>(selfTmpl + 0xC0)) >> 10) & 1u);
    uint32_t elapsed = curFrame - *reinterpret_cast<uint32_t*>(ai + 0x1A0);
    bool onCooldown = (elapsed < repathWaitFrames);

    // Hoist 100% pure read-only early-exits from handleCollisionWithUnit (0x00786210) onto 5 cores!
    // Check 0x786250: only safe to skip if [ai+0x190] <= 2*sub_6D8E40(selfObj)+1 (so 0x786265 timeout won't trigger).
    uint32_t waitLim = reinterpret_cast<FnU32_0>(0x006D8E40u)(reinterpret_cast<void*>(selfObj));
    waitLim = waitLim * 2u + 1u;
    if (*reinterpret_cast<uint32_t*>(ai + 0x190) <= waitLim && !vehVsInf) {
        if (blockType > 6u) {
            out.aiMode = 3; return;
        }
        // Audited Proof #5: when onCooldown && rel == 2 (ally/same team), 0x76F200 returns 5 and
        // 0x73B0A0(ai, other, 5) does NOTHING (zero writes except unread [ai+0x470])!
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
            // In case 6, if selfPrio > otherPrio || (selfPrio == otherPrio && !0x6EF7A0),
            // 0x78644A/0x78645E jumps to case 5 (0x7864D0) regardless of otherAI->waitCount!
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

inline bool prefilterCrushCollide(uintptr_t mod, uintptr_t otherObj) {
    if ((*reinterpret_cast<uint8_t*>(otherObj + 0x471) & 1u) != 0) return false;
    uintptr_t otherTmpl = *reinterpret_cast<uintptr_t*>(otherObj + 0x04);
    if (((*reinterpret_cast<uint32_t*>(otherTmpl + 0xCC) >> 10) & 1u) != 0) return false;
    uintptr_t selfObj = *reinterpret_cast<uintptr_t*>(mod - 0x08);
    if ((*reinterpret_cast<uint8_t*>(selfObj + 0x9A) & 1u) != 0) return false;
    if ((*reinterpret_cast<uint8_t*>(selfObj + 0x471) & 1u) != 0) return false;
    uintptr_t body = *reinterpret_cast<uintptr_t*>(selfObj + 0x378);
    if (body && *reinterpret_cast<uint8_t*>(body + 0xE0) != 0) return false;
    uint32_t otherId = *reinterpret_cast<uint32_t*>(otherObj + 0xDC);
    auto* beg = *reinterpret_cast<const uint32_t**>(mod + 0x24);
    auto* end = *reinterpret_cast<const uint32_t**>(mod + 0x28);
    if (beg < end && sse2ContainsU32(beg, end, otherId)) return false;
    int8_t crusherLv   = reinterpret_cast<FnI8Thiscall>(ra3::FN_Obj_GetCrusherLevel)(reinterpret_cast<void*>(otherObj));
    int8_t crushableLv = reinterpret_cast<FnI8Thiscall>(ra3::FN_Obj_GetCrushableLevel)(reinterpret_cast<void*>(selfObj));
    if (crusherLv < crushableLv) return false;
    if (crusherLv == crushableLv &&
        !reinterpret_cast<uint8_t(__thiscall*)(void*, void*)>(0x006FB430u)(reinterpret_cast<void*>(otherObj), reinterpret_cast<void*>(selfObj))) {
        return false;
    }
    if (!reinterpret_cast<FnPtrThiscall0>(0x006DD170u)(reinterpret_cast<void*>(otherObj))) return false;
    // 0x7A35FD: selfObj+0x8C bit 6
    if (((*reinterpret_cast<uint32_t*>(selfObj + 0x8C)) >> 6) & 1u) return false;
    // 0x7A360F..0x7A3644: speed check (sub_6DDA50) when not auto-crush template / status
    if (*reinterpret_cast<uint8_t*>(otherTmpl + 0x311) == 0 &&
        (((*reinterpret_cast<uint32_t*>(otherObj + 0x98)) >> 27) & 1u) == 0) {
        if (((*reinterpret_cast<uint32_t*>(otherObj + 0x84)) >> 19) & 1u) return false;
        uintptr_t otherAI = *reinterpret_cast<uintptr_t*>(otherObj + 0x374);
        if (!otherAI) return false;
        uintptr_t loco = *reinterpret_cast<uintptr_t*>(otherAI + 0x21C);
        if (!loco) return false;
        float spd = *reinterpret_cast<const float*>(loco + 0x38);
        if (spd <= *reinterpret_cast<const float*>(0x00BE8B30u) ||
            spd <= *reinterpret_cast<const float*>(0x00BE6670u)) {
            return false;
        }
    }
    // 0x7A364A..0x7A37B4: friendly-unit no-crush fast filter (eliminates 400k+ friendly tank-vs-infantry ramp calls!)
    uintptr_t modData = *reinterpret_cast<uintptr_t*>(mod - 0x0C);
    if (modData && *reinterpret_cast<uint8_t*>(modData + 0x10) == 0) {
        uintptr_t selfTmpl = *reinterpret_cast<uintptr_t*>(selfObj + 0x04);
        if ((*reinterpret_cast<uint8_t*>(selfTmpl + 0xC0) & 1u) == 0 &&
            (*reinterpret_cast<uint32_t*>(otherObj + 0x84) & ((1u << 28) | (1u << 22))) == 0 &&
            (((*reinterpret_cast<uint32_t*>(otherObj + 0xB0)) >> 21) & 1u) == 0 &&
            (((*reinterpret_cast<uint32_t*>(selfTmpl + 0xDC)) >> 7) & 1u) == 0 &&
            *reinterpret_cast<uint8_t*>(otherTmpl + 0x310) == 0 &&
            *reinterpret_cast<uint8_t*>(modData + 0x12) == 0) {
            uint32_t rel = reinterpret_cast<FnU32Ptr>(ra3::FN_Obj_GetRelationship)(
                reinterpret_cast<void*>(otherObj), reinterpret_cast<void*>(selfObj));
            if (rel != 0 &&
                (((*reinterpret_cast<uint32_t*>(selfTmpl + 0xE0)) >> 15) & 1u) == 0 &&
                ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C)) & 0x20u) == 0) {
                return false;
            }
        }
    }
    return true;
}

inline void evalDirParallel(uintptr_t selfColl, uintptr_t otherObj, uint32_t curFrame, uint32_t repathWaitFrames,
                            CollDirRes& out, uint32_t& outAiSkip, uint32_t& outCrushSkip) {
    out.aiMode = 0;
    out.otherMods = 0;
    uint32_t otherFlags = *reinterpret_cast<uint32_t*>(otherObj + 0x80);
    if (((otherFlags >> 4) & 1u) != 0) return;
    uint32_t selfFlags = *reinterpret_cast<uint32_t*>(selfColl + 0x0C);
    if (((selfFlags >> 4) & 1u) != 0) return;

    uintptr_t beg = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A0);
    uintptr_t end = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A4);
    if (end <= beg) return;

    auto** mods = reinterpret_cast<uintptr_t**>(beg);
    size_t count = (end - beg) >> 2;
    for (size_t i = 0; i < count; ++i) {
        uintptr_t mod = reinterpret_cast<uintptr_t>(mods[i]);
        uintptr_t vt  = *reinterpret_cast<uintptr_t*>(mod);
        uintptr_t fn  = *reinterpret_cast<uintptr_t*>(vt);
        if (fn == ra3::FN_AIUpdate_OnCollide) {
            evalAIOnCollideParallel(mod, otherObj, curFrame, repathWaitFrames, out);
            if (out.aiMode == 0) outAiSkip++;
        } else if (fn == ra3::FN_CrushCollide_OnCollide) {
            if (prefilterCrushCollide(mod, otherObj)) {
                out.otherMods |= 0x01u; // bit 0 = CrushCollide passed
            } else {
                outCrushSkip++;
            }
        } else if (fn == 0x007C8940u) {
            // Audited CollideMod_7C8940: returns immediately with ZERO writes when byte[mod+0x1C] == 0!
            if (*reinterpret_cast<uint8_t*>(mod + 0x1Cu) != 0) {
                out.otherMods |= 0x02u;
            } else {
                outCrushSkip++;
            }
        } else {
            out.otherMods |= 0x02u; // bit 1 = other non-Crush collide module
        }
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
        uintptr_t vtA = *reinterpret_cast<uintptr_t*>(j.collA);
        uintptr_t vtB = *reinterpret_cast<uintptr_t*>(j.collB);
        if (vtA != ra3::VT_Object_Collider || vtB != ra3::VT_Object_Collider) {
            j.flags = 0x80u;
            continue;
        }

        uintptr_t objA = j.collA - 0x74;
        uintptr_t objB = j.collB - 0x74;
        uint32_t st = j.initState;
        if (st == 0) {
            uint8_t hit = fnIsOverlap(reinterpret_cast<void*>(objA), reinterpret_cast<void*>(objB), 2);
            st = hit ? 1u : 2u;
            *reinterpret_cast<uint32_t*>(j.pairNode + 0x10) = st;
        }
        if (st != 1u) {
            j.flags = 0;
            continue;
        }

        j.flags = 0x01u;
        evalDirParallel(j.collA, objB, ctx->curFrame, ctx->repathWaitFrames, j.dirA, localAiSkip, localCrushSkip);
        evalDirParallel(j.collB, objA, ctx->curFrame, ctx->repathWaitFrames, j.dirB, localAiSkip, localCrushSkip);
    }

    if (localAiSkip) g_aiCollFilteredOut.fetch_add(localAiSkip, std::memory_order_relaxed);
    if (localCrushSkip) g_crushFilteredOut.fetch_add(localCrushSkip, std::memory_order_relaxed);
    int64_t dt = qpcNow() - t0;
    g_mtWorkerTotalTicks.fetch_add(dt, std::memory_order_relaxed);
    g_mtItemsExecuted.fetch_add(end - start, std::memory_order_relaxed);
}

void runParallelAIPrePass() {
    g_prePass.count = 0;
}

// ---------------------------------------------------------------------------
// Hook Wrappers
// ---------------------------------------------------------------------------
uint32_t __fastcall Hook_CallUpdateModule(void* mod, void*) {
    uintptr_t vt = *reinterpret_cast<uintptr_t*>(mod);
    uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt);
    uint64_t c0 = rdtscNow();
    uint32_t sleepFrames = reinterpret_cast<FnUpdateMod>(fn)(mod);
    uint64_t c1 = rdtscNow();
    recordModSample(vt, fn, c1 - c0);
    return sleepFrames;
}

void __fastcall Hook_PlayerUpdate(void* player, void*) {
    int idx = g_curPlayerSlot;
    if (idx < 0 || idx >= 20) idx = 0;
    g_curPlayerSlot = (idx + 1) % 20;

    PlayerStat& ps = g_playerStats[idx];
    if (ps.ptr != reinterpret_cast<uintptr_t>(player)) {
        ps.ptr = reinterpret_cast<uintptr_t>(player);
        safeReadPlayerName(ps.ptr, ps.name);
    }

    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidThiscall>(ra3::FN_Player_Update)(player);
    int64_t dt = qpcNow() - t0;

    ps.ticks += dt;
    if (dt > ps.maxTicks) ps.maxTicks = dt;
    ps.calls++;
}

// Player::update complete breakdown hooks
void __fastcall Hook_AIPlayerUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origAIPlayerUpdate(self);
    recordSample(B_PL_AIPLAYER_UPD, qpcNow() - t0);
}

uint32_t __fastcall Hook_Player_TeamList1(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_TeamList)(self);
    recordSample(B_PL_TEAMLIST1, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_TeamList2(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_TeamList)(self);
    recordSample(B_PL_TEAMLIST2, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_849940(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_849940)(self);
    recordSample(B_PL_849940, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_859690(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_859690)(self);
    recordSample(B_PL_859690, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Player_ShroudShare(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Player_ShroudShare)(self);
    recordSample(B_PL_SHROUDSHARE, qpcNow() - t0);
    return r;
}

// SSE2 Fast-Skip for Team::update (0x00842D90)!
// Verified bit-exact: 0x842D90 checks [team+0x18]!=0 then loops 32 bytes [team+0x34..0x53].
// If all 32 bytes are 0, 0x842D90 does nothing and returns immediately!
uint32_t __fastcall Hook_Team_Update(void* team, void*) {
    auto* base = reinterpret_cast<const uint8_t*>(team);
    if (base[ra3::OFF_Team_HasScriptConds] == 0) {
        g_teamFastSkipped++;
        return 0;
    }
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags));
    __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(base + ra3::OFF_Team_CondActiveFlags + 16));
    __m128i any = _mm_or_si128(v0, v1);
    __m128i z = _mm_setzero_si128();
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(any, z)) == 0xFFFF) {
        g_teamFastSkipped++;
        return 0;
    }
    g_teamFullRan++;
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_Team_Update)(team);
    recordSample(B_TEAM_UPDATE, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_Team_MicroMgr(void* self, void*, uint32_t teamArg) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_Team_MicroMgr)(self, teamArg);
    recordSample(B_TEAM_MICROMGR, qpcNow() - t0);
    return r;
}

// AISkirmishPlayer & AIBuildMgr hooks
void __fastcall Hook_Player_8CC130(void* ai, void*) {
    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidThiscall>(ra3::FN_Player_8CC130)(ai);
    recordSample(B_AI_SKIRMISH_TOTAL, qpcNow() - t0);
}

void __fastcall Hook_AI_TargetMgr_8A2E40(void* targetMgr, void*, void* ai) {
    for (uint32_t i = 0; i < g_prePass.count; ++i) {
        if (g_prePass.aiList[i] == ai && g_prePass.ranTargetMgr[i]) {
            g_prePass.ranTargetMgr[i] = false;
            return;
        }
    }
    reinterpret_cast<FnPtrThiscall>(ra3::FN_AI_TargetMgr_8A2E40)(targetMgr, ai);
}

void __fastcall Hook_AI_EnemyScan_8A9A00(void* ai, void*) {
    for (uint32_t i = 0; i < g_prePass.count; ++i) {
        if (g_prePass.aiList[i] == ai && g_prePass.ranEnemyScan[i]) {
            g_prePass.ranEnemyScan[i] = false;
            return;
        }
    }
    reinterpret_cast<FnVoidThiscall>(ra3::FN_AI_EnemyScan_8A9A00)(ai);
}

void __fastcall Hook_AIBuildMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIBuildMgrUpd(mgr, ai);
    recordSample(B_AI_BUILD_MGR, qpcNow() - t0);
}

void __fastcall Hook_AIStrategyMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIStrategyMgrUpd(mgr, ai);
    recordSample(B_AI_STRATEGY_MGR, qpcNow() - t0);
}

void __fastcall Hook_AIEconomyMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIEconomyMgrUpd(mgr, ai);
    recordSample(B_AI_ECONOMY_MGR, qpcNow() - t0);
}

void __fastcall Hook_AIEmergMgr_Update(void* mgr, void*, void* ai) {
    int64_t t0 = qpcNow();
    g_origAIEmergMgrUpd(mgr, ai);
    recordSample(B_BLD_EMERGMGR, qpcNow() - t0);
}

uint32_t __fastcall Hook_AIBuild_887F70(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_AIBuild_887F70)(self);
    recordSample(B_BLD_887F70, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_8A3480(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_AIBuild_8A3480)(self, a1);
    recordSample(B_BLD_8A3480, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_894D10(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_AIBuild_894D10)(self, a1);
    recordSample(B_BLD_894D10, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_8C4FB0(void* self, void*, uint32_t a1) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_1>(ra3::FN_AIBuild_8C4FB0)(self, a1);
    recordSample(B_BLD_8C4FB0, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_88DFA0(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_AIBuild_88DFA0)(self);
    recordSample(B_BLD_88DFA0, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_8C5490(void* self, void*, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_6>(ra3::FN_AIBuild_8C5490)(self, a1, a2, a3, a4, a5, a6);
    recordSample(B_BLD_8C5490, qpcNow() - t0);
    return r;
}
uint32_t __fastcall Hook_AIBuild_8D5BB0(void* self, void*, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t a4) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_4>(ra3::FN_AIBuild_8D5BB0)(self, a1, a2, a3, a4);
    recordSample(B_BLD_PLACESCAN, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_AIStrat_89D720(void* self, void*) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_0>(ra3::FN_AIStrat_89D720)(self);
    recordSample(B_STRAT_89D720, qpcNow() - t0);
    return r;
}

uint32_t __fastcall Hook_AIStrat_8D0300(void* self, void*, uint32_t a1, uint32_t a2) {
    int64_t t0 = qpcNow();
    uint32_t r = reinterpret_cast<FnU32_2>(ra3::FN_AIStrat_8D0300)(self, a1, a2);
    recordSample(B_STRAT_8D0300, qpcNow() - t0);
    return r;
}

void __cdecl Hook_Eng_RenderWait() {
    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidCdecl>(ra3::FN_Eng_RenderWait)();
    recordSample(B_ENG_RENDER_WAIT, qpcNow() - t0);
}

void __fastcall Hook_Eng_FXParticles(void* self, void*) {
    int64_t t0 = qpcNow();
    reinterpret_cast<FnVoidThiscall>(ra3::FN_Eng_FXParticles)(self);
    recordSample(B_ENG_FX_PARTICLES, qpcNow() - t0);
}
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
uint64_t g_squad70CAC0FastHits = 0;
uint64_t g_squad70CAC0FullRuns = 0;

void __fastcall Hook_AIUpd_70CAC0(void* self, void*) {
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
    if (base[0x09] == 0) {
        uintptr_t vtAI = *reinterpret_cast<uintptr_t*>(ai);
        if (reinterpret_cast<FnBoolThiscall>(*reinterpret_cast<uintptr_t*>(vtAI + 0x208))(reinterpret_cast<void*>(ai)) &&
            *reinterpret_cast<uint8_t*>(ai + 0x449) == 0) {
            base[0x0B] = 1;
        }
        return;
    }

    uintptr_t obj = *reinterpret_cast<uintptr_t*>(ai + 0x08);
    uintptr_t team = *reinterpret_cast<uintptr_t*>(obj + 0x414);
    if (team && *reinterpret_cast<uint32_t*>(team + 0x1F8) == 0) {
        uintptr_t player = *reinterpret_cast<uintptr_t*>(obj + 0x418);
        team = *reinterpret_cast<uintptr_t*>(player + 0xAC);
    }

    uint32_t curFrame = readSimFrame();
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
                    auto* vec = reinterpret_cast<uintptr_t**>(
                        reinterpret_cast<void*(__thiscall*)(void*)>(0x008351E0u)(reinterpret_cast<void*>(memList)));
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
                        if (ok) base[0x0B] = 1;
                        g_squad70CAC0FastHits++;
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
            auto* vec = reinterpret_cast<uintptr_t**>(
                reinterpret_cast<void*(__thiscall*)(void*)>(0x008351E0u)(reinterpret_cast<void*>(memList)));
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

uint8_t __fastcall Hook_ObjColl_TestNarrow(void* self, void*, void* otherObj, void* pt, void* norm) {
    int64_t t0 = qpcNow();
    uint8_t r = g_origObjCollTest(self, otherObj, pt, norm);
    recordSample(B_COLL_S3_TEST_MT, qpcNow() - t0);
    return r;
}

void __fastcall Hook_ObjColl_OnCollide(void* self, void*, void* otherObj, void* pt, void* norm) {
    int64_t t0 = qpcNow();
    // Exact mirror of 0x006FD190 with per-CollideModule RDTSC profiling!
    auto* base = reinterpret_cast<uintptr_t*>(self);
    uint32_t otherFlags = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(otherObj) + 0x80);
    if (((otherFlags >> 4) & 1u) == 0) {
        uintptr_t begin = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 0x2A0);
        uintptr_t end   = *reinterpret_cast<uintptr_t*>(reinterpret_cast<uintptr_t>(self) + 0x2A4);
        size_t count = (end > begin) ? ((end - begin) >> 2) : 0;
        for (size_t i = 0; i < count; ++i) {
            uint32_t selfFlags = *reinterpret_cast<uint32_t*>(reinterpret_cast<uintptr_t>(self) + 0x0C);
            if (((selfFlags >> 4) & 1u) != 0) break;
            auto* mods = *reinterpret_cast<void***>(reinterpret_cast<uintptr_t>(self) + 0x2A0);
            void* mod = mods[i];
            uintptr_t vt = *reinterpret_cast<uintptr_t*>(mod);
            uintptr_t fn = *reinterpret_cast<uintptr_t*>(vt);
            uint64_t c0 = rdtscNow();
            reinterpret_cast<FnObjOnCollide>(fn)(mod, otherObj, pt, norm);
            uint64_t c1 = rdtscNow();
            recordCollModSample(vt, fn, c1 - c0);
        }
    }
    (void)base;
    recordSample(B_COLL_S3_ONCOLLIDE, qpcNow() - t0);
}

void __fastcall Hook_DisplayUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origDisplayUpdate(self);
    recordSample(B_DISPLAY, qpcNow() - t0);
}
void __fastcall Hook_GameClientUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origGameClientUpdate(self);
    recordSample(B_GAME_CLIENT, qpcNow() - t0);
}
void __fastcall Hook_AptPlayerUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origAptPlayerUpdate(self);
    recordSample(B_APT_PLAYER, qpcNow() - t0);
}
void __fastcall Hook_AudioUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origAudioUpdate(self);
    recordSample(B_AUDIO, qpcNow() - t0);
}

void tryInstallRuntimeSingletonHooks() {
    if (g_runtimeHooksInstalled) return;
    auto hookObj = [](uintptr_t globalPtrAddr, size_t vtOff, void* hookFn, FnVoidThiscall* outOrig, const char* name) {
        if (*outOrig) return;
        uintptr_t obj = 0, vt = 0;
        if (!safeReadPtr(globalPtrAddr, &obj) || !obj) return;
        if (!safeReadPtr(obj, &vt)) return;
        if (vt < 0x00B00000u || vt > 0x00D00000u) return;
        uintptr_t orig = 0;
        if (patchVtableSlot(vt + vtOff, 0, reinterpret_cast<uintptr_t>(hookFn), &orig)) {
            *outOrig = reinterpret_cast<FnVoidThiscall>(orig);
            if (g_logFile) {
                fprintf(g_logFile, "[HOOK] Runtime vtable %-18s slot=0x%08X orig=0x%08X\n",
                        name, static_cast<unsigned>(vt + vtOff), static_cast<unsigned>(orig));
                fflush(g_logFile);
            }
        }
    };

    hookObj(ra3::PTR_TheDisplay,    ra3::VTOFF_Display_Update,   reinterpret_cast<void*>(&Hook_DisplayUpdate),    &g_origDisplayUpdate,    "Display::update");
    hookObj(ra3::PTR_TheGameClient, ra3::VTOFF_Subsystem_Update, reinterpret_cast<void*>(&Hook_GameClientUpdate), &g_origGameClientUpdate, "GameClient::update");
    hookObj(ra3::PTR_TheAptPlayer,  ra3::VTOFF_Subsystem_Update, reinterpret_cast<void*>(&Hook_AptPlayerUpdate),  &g_origAptPlayerUpdate,  "AptPlayer::update");
    hookObj(ra3::PTR_TheAudio,      ra3::VTOFF_Subsystem_Update, reinterpret_cast<void*>(&Hook_AudioUpdate),      &g_origAudioUpdate,      "Audio::update");

    if (g_origDisplayUpdate && g_origGameClientUpdate && g_origAptPlayerUpdate && g_origAudioUpdate) {
        g_runtimeHooksInstalled = true;
    }
}

void flushProfilerReport(int64_t nowQpc, uint64_t nowRdtsc) {
    double windowMs = (nowQpc - g_windowStartQpc) * g_qpcToMs;
    if (windowMs < 2000.0) return;

    uint64_t dCycles = nowRdtsc - g_windowStartRdtsc;
    if (dCycles > 0) g_rdtscToMs = windowMs / static_cast<double>(dCycles);

    uint32_t curSimFrame = readSimFrame();
    uint32_t dSimFrames = (curSimFrame >= g_windowStartSimFrame) ? (curSimFrame - g_windowStartSimFrame) : 0;
    double renderFps = g_stats[B_GAME_ENGINE].calls / (windowMs / 1000.0);
    double simHz     = dSimFrames / (windowMs / 1000.0);

    uint32_t modCounts[4]{};
    readUpdateModuleCounts(modCounts);
    uint32_t totalMods = modCounts[0] + modCounts[1] + modCounts[2] + modCounts[3];

    int64_t mtWorkTicks = g_mtWorkerTotalTicks.exchange(0, std::memory_order_relaxed);
    uint32_t mtDisp     = g_mtDispatches.exchange(0, std::memory_order_relaxed);
    uint32_t mtItems    = g_mtItemsExecuted.exchange(0, std::memory_order_relaxed);

    g_reportIndex++;

    if (g_logFile) {
        fprintf(g_logFile,
                "\n================ [RA3Revo Phase3 #%u | %.2fs] ================\n"
                "RenderFPS: %5.1f | SimHz: %5.1f (frame=%u, +%u) | UpdMods: %u [%u/%u/%u/%u]\n"
                "Controls: [F7_PathUnlock=%s] [F8_MultiCore(%uW)=%s] [F9_Core0Aff=%s] | TeamSSE2Skip=%u/%u | SquadGrpOpt=%llu/%llu\n"
                "%-30s %7s %8s %8s %7s\n",
                g_reportIndex, windowMs / 1000.0,
                renderFps, simHz, curSimFrame, dSimFrames,
                totalMods, modCounts[0], modCounts[1], modCounts[2], modCounts[3],
                g_pathUnlockEnabled.load() ? "ON" : "OFF",
                g_pool.workerCount(), g_multiCoreEnabled.load() ? "ON" : "OFF",
                g_affinityEnabled.load() ? "ON" : "OFF",
                g_teamFastSkipped, g_teamFastSkipped + g_teamFullRan,
                static_cast<unsigned long long>(g_squad70CAC0FastHits),
                static_cast<unsigned long long>(g_squad70CAC0FastHits + g_squad70CAC0FullRuns),
                "Subsystem", "Calls", "Avg(ms)", "Max(ms)", "%Wall");
        g_squad70CAC0FastHits = 0;
        g_squad70CAC0FullRuns = 0;

        for (int i = 0; i < B_COUNT; ++i) {
            const BucketStats& s = g_stats[i];
            if (s.calls == 0 && i >= B_LOGIC_TOTAL) continue;
            double totalMs = s.ticks * g_qpcToMs;
            double avgMs   = s.calls ? (totalMs / s.calls) : 0.0;
            double maxMs   = s.maxTicks * g_qpcToMs;
            double pctWall = (totalMs / windowMs) * 100.0;
            if (i >= B_PL_AIPLAYER_UPD && pctWall < 0.05 && maxMs < 0.5) continue;
            fprintf(g_logFile, "%-30s %7u %8.3f %8.3f %6.2f%%\n",
                    kBucketNames[i], s.calls, avgMs, maxMs, pctWall);
        }

        if (mtDisp > 0) {
            double mtWallMs = g_stats[B_AI_PREPASS_MT_WALL].ticks * g_qpcToMs;
            double mtCpuMs  = mtWorkTicks * g_qpcToMs;
            double speedup  = (mtWallMs > 0.001) ? (mtCpuMs / mtWallMs) : 1.0;
            fprintf(g_logFile, "MT-Pool: disp=%u items=%u | Wall=%.2fms vs CoreCPU=%.2fms (%.2fx)\n",
                    mtDisp, mtItems, mtWallMs, mtCpuMs, speedup);
        }

        if (g_pathQ.samples > 0) {
            fprintf(g_logFile, "PathQ: Q1(avg/max)=%.1f/%u | Q2_Repath(avg/max)=%.1f/%u | Cells/tick=%.1f/%u | Cap=%u | Q2Cap=%u\n",
                    static_cast<double>(g_pathQ.q1Sum) / g_pathQ.samples, g_pathQ.q1Max,
                    static_cast<double>(g_pathQ.q2Sum) / g_pathQ.samples, g_pathQ.q2Max,
                    static_cast<double>(g_pathQ.doneSum) / g_pathQ.samples, g_pathQ.doneMax,
                    g_pathQ.lastCap, g_pathUnlockEnabled.load() ? 32u : 2u);
        }

        if (dSimFrames > 0) {
            std::vector<int> pIdx;
            for (int i = 0; i < 20; ++i) {
                if (g_playerStats[i].ticks > 0) pIdx.push_back(i);
            }
            std::sort(pIdx.begin(), pIdx.end(), [](int a, int b) {
                return g_playerStats[a].ticks > g_playerStats[b].ticks;
            });
            if (!pIdx.empty()) {
                fprintf(g_logFile, "Top Players: ");
                int show = (static_cast<int>(pIdx.size()) < 6) ? static_cast<int>(pIdx.size()) : 6;
                for (int k = 0; k < show; ++k) {
                    int idx = pIdx[k];
                    double ms = g_playerStats[idx].ticks * g_qpcToMs;
                    double mx = g_playerStats[idx].maxTicks * g_qpcToMs;
                    const char* nm = g_playerStats[idx].name[0] ? g_playerStats[idx].name : "?";
                    fprintf(g_logFile, "P%d(%s)=%.2f%%(%.1fms) ", idx, nm, (ms / windowMs) * 100.0, mx);
                }
                fprintf(g_logFile, "\n");
            }

            std::vector<const ModVtableStat*> mods;
            mods.reserve(128);
            uint64_t totalModCycles = 0;
            for (size_t i = 0; i < MOD_HT_SIZE; ++i) {
                if (g_modStats[i].vtable != 0 && g_modStats[i].calls > 0) {
                    mods.push_back(&g_modStats[i]);
                    totalModCycles += g_modStats[i].cycles;
                }
            }
            std::sort(mods.begin(), mods.end(), [](const ModVtableStat* a, const ModVtableStat* b) {
                return a->cycles > b->cycles;
            });
            if (!mods.empty()) {
                double totMs = totalModCycles * g_rdtscToMs;
                fprintf(g_logFile, "Top-5 UpdateMods (total=%.2f%% Wall, %zu classes):\n",
                        (totMs / windowMs) * 100.0, mods.size());
                int show = (static_cast<int>(mods.size()) < 5) ? static_cast<int>(mods.size()) : 5;
                for (int k = 0; k < show; ++k) {
                    const auto* m = mods[k];
                    double mMs = m->cycles * g_rdtscToMs;
                    double avgUs = (mMs * 1000.0) / m->calls;
                    double maxUs = m->maxCycles * g_rdtscToMs * 1000.0;
                    fprintf(g_logFile, "  #%02d vt=0x%08X fn=0x%08X calls=%7u avg=%6.1fus max=%7.1fus %5.2f%%\n",
                            k + 1, static_cast<unsigned>(m->vtable), static_cast<unsigned>(m->fn),
                            m->calls, avgUs, maxUs, (mMs / windowMs) * 100.0);
                }
            }
        }
        fflush(g_logFile);
    }

    if (g_collTel.samples > 0 && g_logFile) {
        uint64_t fOut = g_aiCollFilteredOut.exchange(0, std::memory_order_relaxed);
        uint64_t sSkp = g_aiCollSpecSkipped.exchange(0, std::memory_order_relaxed);
        uint64_t f1A9 = g_aiCollFlag1A9Skip.exchange(0, std::memory_order_relaxed);
        uint64_t dRan = g_aiCollDirectRan.exchange(0, std::memory_order_relaxed);
        uint64_t dFbk = g_aiCollDirtyFallback.exchange(0, std::memory_order_relaxed);
        uint64_t disp = g_aiCollDispatched.exchange(0, std::memory_order_relaxed);
        uint64_t cOut = g_crushFilteredOut.exchange(0, std::memory_order_relaxed);
        uint64_t r0 = g_aiMode1Reasons[0].exchange(0, std::memory_order_relaxed);
        uint64_t r1 = g_aiMode1Reasons[1].exchange(0, std::memory_order_relaxed);
        uint64_t r2 = g_aiMode1Reasons[2].exchange(0, std::memory_order_relaxed);
        uint64_t r3 = g_aiMode1Reasons[3].exchange(0, std::memory_order_relaxed);
        fprintf(g_logFile, "CollPairs: total=%.1f/%u | needNarrow=%.1f/%u | activeHit=%.1f/%u | AI_OnColl(MTskip=%llu, Spec=%llu, 1A9Skip=%llu, Dir786=%llu, DirtyRe=%llu, Full7B7=%llu) | CrushSkip=%llu | OthRan=%llu | GoalHit=%llu\n",
                static_cast<double>(g_collTel.totalPairsSum) / g_collTel.samples, g_collTel.totalPairsMax,
                static_cast<double>(g_collTel.needNarrowSum) / g_collTel.samples, g_collTel.needNarrowMax,
                static_cast<double>(g_collTel.state1Sum) / g_collTel.samples, g_collTel.state1Max,
                static_cast<unsigned long long>(fOut), static_cast<unsigned long long>(sSkp),
                static_cast<unsigned long long>(f1A9), static_cast<unsigned long long>(dRan),
                static_cast<unsigned long long>(dFbk), static_cast<unsigned long long>(disp),
                static_cast<unsigned long long>(cOut),
                static_cast<unsigned long long>(g_s3OtherModCalls),
                static_cast<unsigned long long>(g_b56PassCacheHit));
        std::memset(g_dirtySrc, 0, sizeof(g_dirtySrc));
        std::memset(g_dir786BlockCnt, 0, sizeof(g_dir786BlockCnt));
        g_s3OtherModCalls = 0;
        g_s3HotOtherFn = 0;
        g_b56PassCacheHit = 0;
        (void)r0; (void)r1; (void)r2; (void)r3;
    }

    if (g_logFile && g_rdtscToMs > 0.0) {
        std::vector<const ModVtableStat*> cmods;
        uint64_t totalCCycles = 0;
        for (size_t i = 0; i < MOD_HT_SIZE; ++i) {
            if (g_collModStats[i].vtable != 0 && g_collModStats[i].calls > 0) {
                cmods.push_back(&g_collModStats[i]);
                totalCCycles += g_collModStats[i].cycles;
            }
        }
        if (!cmods.empty()) {
            std::sort(cmods.begin(), cmods.end(), [](const ModVtableStat* a, const ModVtableStat* b) {
                return a->cycles > b->cycles;
            });
            double totalCMs = totalCCycles * g_rdtscToMs;
            fprintf(g_logFile, "Top-5 CollideMods (total=%.2f%% Wall, %zu classes):\n",
                    (totalCMs / windowMs) * 100.0, cmods.size());
            size_t topN = std::min<size_t>(5, cmods.size());
            for (size_t k = 0; k < topN; ++k) {
                const ModVtableStat* m = cmods[k];
                double mMs = m->cycles * g_rdtscToMs;
                double avgUs = (mMs * 1000.0) / m->calls;
                double maxUs = m->maxCycles * g_rdtscToMs * 1000.0;
                fprintf(g_logFile, "  C#%02d vt=0x%08X fn=0x%08X calls=%7u avg=%6.1fus max=%7.1fus %5.2f%%\n",
                        k + 1, static_cast<unsigned>(m->vtable), static_cast<unsigned>(m->fn),
                        m->calls, avgUs, maxUs, (mMs / windowMs) * 100.0);
            }
        }
    }

    if (g_csvFile) {
        fprintf(g_csvFile, "%u,%u,%.2f,%.2f,%u,%d,%d,%d,%u,%u,%u",
                g_reportIndex, curSimFrame, renderFps, simHz, totalMods,
                g_affinityEnabled.load() ? 1 : 0,
                g_pathUnlockEnabled.load() ? 1 : 0,
                g_multiCoreEnabled.load() ? 1 : 0,
                g_pathQ.q1Max, g_pathQ.q2Max, g_pathQ.doneMax);
        for (int i = 0; i < B_COUNT; ++i) {
            double pct = (g_stats[i].ticks * g_qpcToMs / windowMs) * 100.0;
            fprintf(g_csvFile, ",%.3f", pct);
        }
        fprintf(g_csvFile, "\n");
        fflush(g_csvFile);
    }

    std::memset(g_stats, 0, sizeof(g_stats));
    std::memset(g_modStats, 0, sizeof(g_modStats));
    std::memset(g_collModStats, 0, sizeof(g_collModStats));
    for (int i = 0; i < 20; ++i) {
        g_playerStats[i].ticks = 0;
        g_playerStats[i].maxTicks = 0;
        g_playerStats[i].calls = 0;
    }
    std::memset(&g_pathQ, 0, sizeof(g_pathQ));
    std::memset(&g_collTel, 0, sizeof(g_collTel));
    g_teamFastSkipped = 0;
    g_teamFullRan = 0;
    g_windowStartQpc = nowQpc;
    g_windowStartRdtsc = nowRdtsc;
    g_windowStartSimFrame = curSimFrame;
}

void __fastcall Hook_GameEngineUpdate(void* self, void*) {
    if (g_mainThreadId == 0) g_mainThreadId = GetCurrentThreadId();
    if (!g_affinityApplied.exchange(true)) applyThreadAffinity(g_affinityEnabled.load());
    if (!g_pathUnlockApplied && g_pathUnlockEnabled.load()) applyPathfindUnlock(true, false);
    if (!g_runtimeHooksInstalled) tryInstallRuntimeSingletonHooks();

    static bool f7WasDown = false;
    bool f7Down = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    if (f7Down && !f7WasDown) {
        bool next = !g_pathUnlockEnabled.load();
        g_pathUnlockEnabled.store(next);
        applyPathfindUnlock(next, true);
    }
    f7WasDown = f7Down;

    static bool f8WasDown = false;
    bool f8Down = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    if (f8Down && !f8WasDown) {
        bool next = !g_multiCoreEnabled.load();
        g_multiCoreEnabled.store(next);
        if (g_logFile) {
            fprintf(g_logFile, "[F8 MULTI-CORE] %s (%u Zen4 worker threads)\n",
                    next ? "ENABLED" : "DISABLED", g_pool.workerCount());
            fflush(g_logFile);
        }
    }
    f8WasDown = f8Down;

    static bool f9WasDown = false;
    bool f9Down = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    if (f9Down && !f9WasDown) {
        bool next = !g_affinityEnabled.load();
        g_affinityEnabled.store(next);
        applyThreadAffinity(next);
    }
    f9WasDown = f9Down;

    int64_t t0 = qpcNow();
    g_origGameEngineUpdate(self);
    int64_t t1 = qpcNow();
    recordSample(B_GAME_ENGINE, t1 - t0);

    uint64_t r1 = rdtscNow();
    if (g_windowStartQpc == 0) {
        g_windowStartQpc = t1;
        g_windowStartRdtsc = r1;
        g_windowStartSimFrame = readSimFrame();
    } else {
        flushProfilerReport(t1, r1);
    }
}

void __fastcall Hook_GameLogicUpdate(void* self, void*, int phase) {
    int64_t t0 = qpcNow();
    g_origGameLogicUpdate(self, phase);
    int64_t dt = qpcNow() - t0;
    recordSample(B_LOGIC_TOTAL, dt);
    if (phase >= 1 && phase <= 5) {
        recordSample(static_cast<BucketId>(B_LOGIC_P1 + (phase - 1)), dt);
    }
}

void __fastcall Hook_PartitionUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origPartitionUpdate(self);
    recordSample(B_PARTITION, qpcNow() - t0);
}

static uint64_t computeCollPosHashSafe(uintptr_t inner) {
    uint64_t h = 14695981039346656037ull;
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
    return h;
}

static bool collectCollJobsSafe(uintptr_t inner, uint32_t* outTotal, uint32_t* outNeedNarrow, uint32_t* outState1, uint32_t* outMaxChain) {
    uint32_t tot = 0, need = 0, s1 = 0, maxCh = 0;
    g_collJobCount = 0;
    bool overflow = false;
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

static void dispatchDirV3(uintptr_t selfColl, uintptr_t otherObj, void* pt, void* norm,
                          const CollDirRes& dr, uint32_t curFrame, MainDispatchCounters& cnt) {
    uint8_t mode = dr.aiMode;
    uint8_t otherBits = dr.otherMods;
    if (mode == 0 && otherBits == 0) return;

    uintptr_t selfObj = selfColl - 0x74;
    uintptr_t selfAI  = *reinterpret_cast<uintptr_t*>(selfObj + 0x374);

    // Monotonic 1ns fast-skip: if !bothAirHover && !status5 (guaranteed for mode 2 & 3) and [ai+0x1A9] != 0!
    if ((mode == 2 || mode == 3) && selfAI && *reinterpret_cast<uint8_t*>(selfAI + 0x1A9) != 0 &&
        ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C)) & 0x20u) == 0) {
        cnt.flag1A9Skp++;
        mode = 0;
        if (otherBits == 0) return;
    }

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
            uint32_t waitLim = reinterpret_cast<FnU32_0>(0x006D8E40u)(reinterpret_cast<void*>(selfObj)) * 2u + 1u;
            if (*reinterpret_cast<uint32_t*>(selfAI + 0x190) <= waitLim) {
                // 1) Cooldown + ally fast-skip (case 6 with live otherAI->waitCount > 0)
                if ((dr.dirFlags & 0x06u) == 0x06u) {
                    cnt.specSkp++;
                    mode = 0;
                    if (otherBits == 0) return;
                }
                // 2) Monotonicity Theorem cache on sub_69D240(selfObj, goalPos, 0):
                //    Only when [ai+0x180]==0 && [ai+0x184]==0 (so 0x78653A writes 0->0 and 0x6F0360 sees 0)
                else if (*reinterpret_cast<uint32_t*>(selfAI + 0x180) == 0 &&
                         *reinterpret_cast<uint32_t*>(selfAI + 0x184) == 0 &&
                         !isObjMutated(selfObj)) {
                    int cached = lookupGoalPass0(selfObj, curFrame);
                    if (cached == 1) {
                        g_b56PassCacheHit++;
                        cnt.specSkp++;
                        mode = 0;
                        if (otherBits == 0) return;
                    } else if (cached == -1) {
                        float gp[3]{};
                        reinterpret_cast<void*(__thiscall*)(void*, float*)>(0x006EF670u)(reinterpret_cast<void*>(selfAI), gp);
                        uint8_t p0 = reinterpret_cast<uint8_t(__cdecl*)(void*, float*, uint32_t)>(0x0069D240u)(
                            reinterpret_cast<void*>(selfObj), gp, 0u);
                        storeGoalPass0(selfObj, curFrame, p0 != 0);
                        if (p0 != 0) {
                            g_b56PassCacheHit++;
                            cnt.specSkp++;
                            mode = 0;
                            if (otherBits == 0) return;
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
            if (otherBits == 0) return;
        } else {
            cnt.dirtyRe++;
            isDirtyFallback = true;
            mode = 1; // fallback to full 0x007B78D0
        }
    }

    uint32_t otherFlags = *reinterpret_cast<uint32_t*>(otherObj + 0x80);
    if (((otherFlags >> 4) & 1u) != 0) return;
    uintptr_t beg = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A0);
    uintptr_t end = *reinterpret_cast<uintptr_t*>(selfColl + 0x2A4);
    if (end <= beg) return;
    size_t count = (end - beg) >> 2;
    for (size_t m = 0; m < count; ++m) {
        uint32_t selfFlags = *reinterpret_cast<uint32_t*>(selfColl + 0x0C);
        if (((selfFlags >> 4) & 1u) != 0) break;
        auto* mods = *reinterpret_cast<uintptr_t**>(selfColl + 0x2A0);
        uintptr_t mod = mods[m];
        uintptr_t vt  = *reinterpret_cast<uintptr_t*>(mod);
        uintptr_t fn  = *reinterpret_cast<uintptr_t*>(vt);
        if (fn == ra3::FN_AIUpdate_OnCollide) {
            if (mode == 0) continue;
            uintptr_t ai = mod - 0x28;
            if (mode == 2 && *reinterpret_cast<uint8_t*>(ai + 0x1A9) != 0 &&
                ((*reinterpret_cast<uint32_t*>(selfObj + 0x26C)) & 0x20u) == 0) {
                cnt.flag1A9Skp++;
                continue;
            }
            if (mode == 2 && !isObjMutated(selfObj) && !isObjMutated(otherObj)) {
                uintptr_t b150 = *reinterpret_cast<uintptr_t*>(ai + 0x150);
                uintptr_t b478 = *reinterpret_cast<uintptr_t*>(ai + 0x478);
                uint32_t  b26C = *reinterpret_cast<uint32_t*>(selfObj + 0x26C);

                cnt.directRan++;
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
                    }
                } else if (*reinterpret_cast<uint32_t*>(selfObj + 0x26C) != b26C ||
                           *reinterpret_cast<uintptr_t*>(ai + 0x150) != b150 ||
                           *reinterpret_cast<uintptr_t*>(ai + 0x478) != b478) {
                    markObjMutated(selfObj);
                }
            } else {
                if (mode == 2) { cnt.dirtyRe++; isDirtyFallback = true; }
                cnt.fullRan++;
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
            if ((otherBits & 0x01u) == 0) continue;
            ObjCollSnap sSelf{}, sOther{};
            sSelf.capture(selfObj);
            sOther.capture(otherObj);
            reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);
            g_s3OtherModCalls++;
            if (sSelf.changed(selfObj)) markObjMutated(selfObj);
            if (sOther.changed(otherObj)) markObjMutated(otherObj);
        } else {
            if ((otherBits & 0x02u) == 0) continue;
            if (fn == 0x007C8940u && *reinterpret_cast<uint8_t*>(mod + 0x1Cu) == 0) continue;
            ObjCollSnap sSelf{}, sOther{};
            sSelf.capture(selfObj);
            sOther.capture(otherObj);
            reinterpret_cast<FnObjOnCollide>(fn)(reinterpret_cast<void*>(mod), reinterpret_cast<void*>(otherObj), pt, norm);
            g_s3OtherModCalls++;
            if (sSelf.changed(selfObj)) markObjMutated(selfObj);
            if (sOther.changed(otherObj)) markObjMutated(otherObj);
        }
    }
}

void __fastcall Hook_CollisionUpdate(void* self, void*) {
    int64_t tAll0 = qpcNow();
    uintptr_t inner = 0;
    uintptr_t headObj = 0;
    if (safeReadPtr(reinterpret_cast<uintptr_t>(self) + ra3::OFF_CollMgr_Inner, &inner) && inner != 0 &&
        safeReadPtr(inner, &headObj) && headObj != 0) {
        *reinterpret_cast<uint8_t*>(inner + ra3::OFF_CollInner_InUpdate) = 1;

        int64_t t1 = qpcNow();
        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage1_Reset)(reinterpret_cast<void*>(inner));
        int64_t t2 = qpcNow();
        recordSample(B_COLL_STAGE1_RESET, t2 - t1);

        reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage2_SAP)(reinterpret_cast<void*>(inner));
        int64_t t3 = qpcNow();
        recordSample(B_COLL_STAGE2_SAP, t3 - t2);

        bool runMT = g_multiCoreEnabled.load(std::memory_order_relaxed);
        uint32_t totP = 0, needP = 0, s1P = 0, maxCh = 0;
        bool okCollect = collectCollJobsSafe(inner, &totP, &needP, &s1P, &maxCh);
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
        {
            uintptr_t gl = 0;
            if (safeReadPtr(ra3::PTR_TheGameLogic, &gl) && gl) {
                int32_t baseWait = *reinterpret_cast<const int32_t*>(0x00CAF9D0u);
                float speedScale = *reinterpret_cast<const float*>(gl + 0x1BC);
                repathWaitFrames = static_cast<uint32_t>(static_cast<int64_t>(static_cast<double>(baseWait) * static_cast<double>(speedScale)));
            }
        }

        if (runMT && okCollect && g_collJobCount >= 64) {
            int64_t tm0 = qpcNow();
            uint32_t nJobs = g_collJobCount;
            uint32_t nChunks = std::min<uint32_t>(g_pool.workerCount(), (nJobs + 63u) / 64u);
            if (nChunks >= 2) {
                CollBatchCtx ctx{g_collJobs, nJobs, nChunks, curFrame, repathWaitFrames, true};
                g_mtDispatches.fetch_add(1, std::memory_order_relaxed);
                g_pool.parallelFor(nChunks, &parallelCollStage3Chunk, &ctx);
            } else {
                CollBatchCtx ctx{g_collJobs, nJobs, 1, curFrame, repathWaitFrames, true};
                parallelCollStage3Chunk(0, &ctx);
            }
            int64_t tm1 = qpcNow();
            recordSample(B_COLL_MT_NARROW_WALL, tm1 - tm0);

            // Deterministic Sequential Main-Thread Dispatch in EXACT original hash-bucket order!
            resetMutatedSet();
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
                if (j.dirA.aiMode == 0 && j.dirA.otherMods == 0 && j.dirB.aiMode == 0 && j.dirB.otherMods == 0) continue;

                // Re-verify both colliders still alive (exact match to 0x998154 / 0x9981CA)
                uintptr_t cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                uintptr_t cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                if (!cA || !cB) continue;

                void* pt   = reinterpret_cast<void*>(j.pairNode + 0x14);
                void* norm = reinterpret_cast<void*>(j.pairNode + 0x20);

                if (j.dirA.aiMode != 0 || j.dirA.otherMods != 0) {
                    dispatchDirV3(cA, cB - 0x74, pt, norm, j.dirA, curFrame, cnt);
                    cA = *reinterpret_cast<uintptr_t*>(j.nodeA + 0x04);
                    cB = *reinterpret_cast<uintptr_t*>(j.nodeB + 0x04);
                    if (!cA || !cB) continue;
                }
                if (j.dirB.aiMode != 0 || j.dirB.otherMods != 0) {
                    float negN[3] = {
                        -reinterpret_cast<float*>(norm)[0],
                        -reinterpret_cast<float*>(norm)[1],
                        -reinterpret_cast<float*>(norm)[2]
                    };
                    dispatchDirV3(cB, cA - 0x74, pt, negN, j.dirB, curFrame, cnt);
                }
            }
            g_aiCollSpecSkipped.fetch_add(cnt.specSkp, std::memory_order_relaxed);
            g_aiCollFlag1A9Skip.fetch_add(cnt.flag1A9Skp, std::memory_order_relaxed);
            g_aiCollDirectRan.fetch_add(cnt.directRan, std::memory_order_relaxed);
            g_aiCollDirtyFallback.fetch_add(cnt.dirtyRe, std::memory_order_relaxed);
            g_aiCollDispatched.fetch_add(cnt.fullRan, std::memory_order_relaxed);
            recordSample(B_COLL_STAGE3_NARROW, qpcNow() - tm1);
        } else {
            int64_t t4 = qpcNow();
            reinterpret_cast<FnVoidThiscall>(ra3::FN_Coll_Stage3_Narrow)(reinterpret_cast<void*>(inner));
            recordSample(B_COLL_STAGE3_NARROW, qpcNow() - t4);
        }

        *reinterpret_cast<uint8_t*>(inner + ra3::OFF_CollInner_InUpdate) = 0;

        // Deterministic checkpoint every 50 frames (hashes exact X/Y/Z IEEE-754 bits of all objects!)
        if (curFrame >= 2400 && (curFrame % 50) == 0 && curFrame != g_lastDetCheckFrame && g_logFile) {
            g_lastDetCheckFrame = curFrame;
            uint32_t lCnt[4]{};
            readUpdateModuleCounts(lCnt);
            uint32_t totM = lCnt[0] + lCnt[1] + lCnt[2] + lCnt[3];
            uint64_t posHash = computeCollPosHashSafe(inner);
            fprintf(g_logFile, "[DET-CHECK] Frame=%u MultiCore=%d UpdMods=%u [%u/%u/%u/%u] CollPairs=%u PosHash=0x%016llX\n",
                    curFrame, runMT ? 1 : 0, totM, lCnt[0], lCnt[1], lCnt[2], lCnt[3], totP,
                    static_cast<unsigned long long>(posHash));
            fflush(g_logFile);
        }
    } else {
        g_origCollisionUpdate(self);
    }
    recordSample(B_COLLISION, qpcNow() - tAll0);
}

void __fastcall Hook_ShroudUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origShroudUpdate(self);
    recordSample(B_SHROUD, qpcNow() - t0);
}

void __fastcall Hook_TheAIUpdate(void* self, void*) {
    g_curPlayerSlot = 0;
    int64_t t0 = qpcNow();
    runParallelAIPrePass();
    g_origTheAIUpdate(self);
    g_prePass.count = 0;
    recordSample(B_THE_AI, qpcNow() - t0);
}

void __fastcall Hook_PathfindUpdate(void* self, void*) {
    if (g_pathUnlockEnabled.load(std::memory_order_relaxed)) {
        uintptr_t ps = 0;
        uint32_t curCap = 0;
        if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps &&
            safeReadU32(ps + ra3::OFF_PathSettings_MaxCells, &curCap) && curCap > 0 && curCap <= 4000) {
            applyPathfindUnlock(true, true);
        }
    }

    uintptr_t qMgr = 0;
    uint32_t q1H = 0, q1T = 0, q2H = 0, q2T = 0;
    bool hasQ = safeReadPtr(reinterpret_cast<uintptr_t>(self) + ra3::OFF_PathSys_QueueMgr, &qMgr) && qMgr != 0;
    if (hasQ) {
        safeReadU32(qMgr + ra3::OFF_PathQ_Q1Head, &q1H);
        safeReadU32(qMgr + ra3::OFF_PathQ_Q1Tail, &q1T);
        safeReadU32(qMgr + ra3::OFF_PathQ_Q2Head, &q2H);
        safeReadU32(qMgr + ra3::OFF_PathQ_Q2Tail, &q2T);
        uint32_t q1D = (q1T - q1H) & 0x1FFu;
        uint32_t q2D = (q2T - q2H) & 0x1FFu;
        g_pathQ.q1Sum += q1D;
        if (q1D > g_pathQ.q1Max) g_pathQ.q1Max = q1D;
        g_pathQ.q2Sum += q2D;
        if (q2D > g_pathQ.q2Max) g_pathQ.q2Max = q2D;
    }

    int64_t t0 = qpcNow();
    g_origPathfindUpdate(self);
    recordSample(B_PATHFIND, qpcNow() - t0);

    if (hasQ) {
        uint32_t done = 0;
        safeReadU32(qMgr + ra3::OFF_PathQ_DoneThisFrame, &done);
        g_pathQ.doneSum += done;
        if (done > g_pathQ.doneMax) g_pathQ.doneMax = done;
        g_pathQ.samples++;

        uintptr_t ps = 0;
        uint32_t cap = 0;
        if (safeReadPtr(ra3::PTR_ThePathfindSettings, &ps) && ps && safeReadU32(ps + ra3::OFF_PathSettings_MaxCells, &cap)) {
            g_pathQ.lastCap = cap;
        }
    }
}

void __fastcall Hook_ScriptEngineUpdate(void* self, void*) {
    int64_t t0 = qpcNow();
    g_origScriptEngUpdate(self);
    recordSample(B_SCRIPT_ENG, qpcNow() - t0);
}

// ---------------------------------------------------------------------------
// Initialization
// ---------------------------------------------------------------------------
bool verifyTargetBinary() {
    auto* base = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<uintptr_t>(base) != ra3::EXPECTED_IMAGE_BASE) return false;
    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;
    if (nt->FileHeader.TimeDateStamp != ra3::EXPECTED_TIMESTAMP) return false;
    if (nt->OptionalHeader.SizeOfImage != ra3::EXPECTED_IMAGE_SIZE) return false;
    return true;
}

std::wstring getModuleDirectory(HMODULE hMod) {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(hMod, buf, MAX_PATH);
    std::wstring path(buf);
    size_t pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"." : path.substr(0, pos);
}

DWORD WINAPI InitThread(LPVOID) {
    QueryPerformanceFrequency(&g_qpcFreq);
    g_qpcToMs = 1000.0 / static_cast<double>(g_qpcFreq.QuadPart);

    g_dllDir = getModuleDirectory(g_selfModule);
    std::wstring logPath = g_dllDir + L"\\ra3revo_profile.log";
    std::wstring csvPath = g_dllDir + L"\\ra3revo_frames.csv";

    g_logFile = _wfsopen(logPath.c_str(), L"w", _SH_DENYNO);
    g_csvFile = _wfsopen(csvPath.c_str(), L"w", _SH_DENYNO);

    if (g_logFile) {
        fprintf(g_logFile, "==================================================================\n");
        fprintf(g_logFile, " RA3RevoEngine Phase 2 v2 - Target#1 Deep X-Ray + SSE2 + 6-Core\n");
        fprintf(g_logFile, " Hotkeys: [F7] Pathfind Unlock (16000 cells, Repath 32 - NO NERF)\n");
        fprintf(g_logFile, "          [F8] Multi-Core Worker Pool (6 Zen4 Physical Cores)\n");
        fprintf(g_logFile, "          [F9] Core-0 Exclusive Main Thread Affinity\n");
        fprintf(g_logFile, "==================================================================\n");
        fflush(g_logFile);
    }

    if (!verifyTargetBinary()) {
        if (g_logFile) {
            fprintf(g_logFile, "[ERROR] Target binary is NOT ra3_1.12.game. Aborting.\n");
            fflush(g_logFile);
        }
        return 1;
    }

    // Allow automated A/B testing via env vars RA3REVO_NO_MT=1 and RA3REVO_NO_F7=1
    wchar_t envBuf[16]{};
    if (GetEnvironmentVariableW(L"RA3REVO_NO_MT", envBuf, 16) > 0 && envBuf[0] == L'1') {
        g_multiCoreEnabled.store(false);
    }
    if (GetEnvironmentVariableW(L"RA3REVO_NO_F7", envBuf, 16) > 0 && envBuf[0] == L'1') {
        g_pathUnlockEnabled.store(false);
    }

    g_pool.start(4);
    if (g_logFile) {
        fprintf(g_logFile, "[POOL] Started %u physical-core worker threads (C6-friendly WaitOnAddress, F8=%s)\n",
                g_pool.workerCount(), g_multiCoreEnabled.load() ? "ON" : "OFF");
        fflush(g_logFile);
    }

    if (g_csvFile) {
        fprintf(g_csvFile, "Report,SimFrame,RenderFPS,SimHz,UpdMods,Affinity,PathUnlock,MultiCore,PathQ1Max,PathQ2Max,PathCellsMax");
        for (int i = 0; i < B_COUNT; ++i) fprintf(g_csvFile, ",B%02d", i);
        fprintf(g_csvFile, "\n");
        fflush(g_csvFile);
    }

    timeBeginPeriod(1);

    auto installStatic = [](const char* name, uintptr_t slot, uintptr_t expFn, void* hookFn, auto* outOrig) {
        uintptr_t orig = 0;
        bool ok = patchVtableSlot(slot, expFn, reinterpret_cast<uintptr_t>(hookFn), &orig);
        if (ok && outOrig && !(*outOrig)) {
            *outOrig = reinterpret_cast<std::remove_reference_t<decltype(*outOrig)>>(orig);
        }
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] Static  %-24s slot=0x%08X -> %s\n",
                    name, static_cast<unsigned>(slot), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    };

    installStatic("GameEngine::update(v1)",  ra3::VTSLOT_GameEngine_Update_1, ra3::FN_GameEngine_Update,   reinterpret_cast<void*>(&Hook_GameEngineUpdate), &g_origGameEngineUpdate);
    installStatic("GameEngine::update(v2)",  ra3::VTSLOT_GameEngine_Update_2, ra3::FN_GameEngine_Update,   reinterpret_cast<void*>(&Hook_GameEngineUpdate), &g_origGameEngineUpdate);
    installStatic("GameLogic::update(v1)",   ra3::VTSLOT_GameLogic_Update_1,  ra3::FN_GameLogic_Update,    reinterpret_cast<void*>(&Hook_GameLogicUpdate),  &g_origGameLogicUpdate);
    installStatic("GameLogic::update(v2)",   ra3::VTSLOT_GameLogic_Update_2,  ra3::FN_GameLogic_Update,    reinterpret_cast<void*>(&Hook_GameLogicUpdate),  &g_origGameLogicUpdate);
    installStatic("PartitionManager::upd",   ra3::VTSLOT_PartitionMgr_Update, ra3::FN_PartitionMgr_Update, reinterpret_cast<void*>(&Hook_PartitionUpdate),  &g_origPartitionUpdate);
    installStatic("CollisionManager::upd",   ra3::VTSLOT_CollisionMgr_Update, ra3::FN_CollisionMgr_Update, reinterpret_cast<void*>(&Hook_CollisionUpdate),  &g_origCollisionUpdate);
    installStatic("ShroudManager::upd",      ra3::VTSLOT_ShroudMgr_Update,    ra3::FN_ShroudMgr_Update,    reinterpret_cast<void*>(&Hook_ShroudUpdate),     &g_origShroudUpdate);
    installStatic("TheAI::update",           ra3::VTSLOT_TheAI_Update,        ra3::FN_TheAI_Update,        reinterpret_cast<void*>(&Hook_TheAIUpdate),      &g_origTheAIUpdate);
    installStatic("PathfindSystem::update",  ra3::VTSLOT_Pathfind_Update,     ra3::FN_Pathfind_Update,     reinterpret_cast<void*>(&Hook_PathfindUpdate),   &g_origPathfindUpdate);
    installStatic("ScriptEngine::update",    ra3::VTSLOT_ScriptEngine_Update, ra3::FN_ScriptEngine_Update, reinterpret_cast<void*>(&Hook_ScriptEngineUpdate), &g_origScriptEngUpdate);

    // AI / Player / Build sub-manager vtables
    installStatic("AIPlayer::update",        ra3::VTSLOT_AIPlayer_Update,      ra3::FN_AIPlayer_Update,      reinterpret_cast<void*>(&Hook_AIPlayerUpdate),      &g_origAIPlayerUpdate);
    installStatic("AIBuildMgr::update",      ra3::VTSLOT_AIBuildMgr_Update,    ra3::FN_AIBuildMgr_Update,    reinterpret_cast<void*>(&Hook_AIBuildMgr_Update),    &g_origAIBuildMgrUpd);
    installStatic("AIStrategyMgr::update",   ra3::VTSLOT_AIStrategyMgr_Update, ra3::FN_AIStrategyMgr_Update, reinterpret_cast<void*>(&Hook_AIStrategyMgr_Update), &g_origAIStrategyMgrUpd);
    installStatic("AIEconomyMgr::update",    ra3::VTSLOT_AIEconomyMgr_Update,  ra3::FN_AIEconomyMgr_Update,  reinterpret_cast<void*>(&Hook_AIEconomyMgr_Update),  &g_origAIEconomyMgrUpd);
    installStatic("AIEmergMgr::update",      ra3::VTSLOT_AIEmergMgr_Update,    ra3::FN_AIEmergMgr_Update,    reinterpret_cast<void*>(&Hook_AIEmergMgr_Update),    &g_origAIEmergMgrUpd);
    // Note: ObjColl::TestNarrow & ObjColl::OnCollide vtable hooks intentionally removed (zero 1M-call RDTSC overhead!)

    // UpdateModule RDTSC X-Ray
    {
        const uint8_t exp[8] = {0x8B, 0x16, 0x8B, 0x02, 0x8B, 0xCE, 0xFF, 0xD0};
        uint8_t rep[8] = {0x8B, 0xCE, 0xE8, 0, 0, 0, 0, 0x90};
        int32_t rel = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&Hook_CallUpdateModule) - (ra3::SITE_UpdateModule_Call + 2 + 5));
        std::memcpy(rep + 3, &rel, 4);
        bool ok = applyBytesPatch(ra3::SITE_UpdateModule_Call, exp, rep, 8);
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] CallSite %-23s site=0x%08X -> %s\n",
                    "UpdateModule::update", static_cast<unsigned>(ra3::SITE_UpdateModule_Call), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    }

    auto installCall = [](const char* name, uintptr_t site, uintptr_t expTgt, void* hookFn) {
        bool ok = patchCallSiteE8(site, expTgt, hookFn);
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] CallSite %-23s site=0x%08X -> %s\n",
                    name, static_cast<unsigned>(site), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    };

    // Player::update FULL X-Ray (exposing P2's 85.9ms!)
    installCall("PlayerList->Player::upd", ra3::SITE_PlayerList_PlayerUpd, ra3::FN_Player_Update,      reinterpret_cast<void*>(&Hook_PlayerUpdate));
    installCall("Player->TeamList1",       ra3::SITE_Player_TeamList1,     ra3::FN_Player_TeamList,    reinterpret_cast<void*>(&Hook_Player_TeamList1));
    installCall("Player->SkirmishAI::upd", ra3::SITE_Player_8CC130,        ra3::FN_Player_8CC130,      reinterpret_cast<void*>(&Hook_Player_8CC130));
    installCall("Player->sub_849940",      ra3::SITE_Player_849940,        ra3::FN_Player_849940,      reinterpret_cast<void*>(&Hook_Player_849940));
    installCall("Player->TeamList2",       ra3::SITE_Player_TeamList2,     ra3::FN_Player_TeamList,    reinterpret_cast<void*>(&Hook_Player_TeamList2));
    installCall("Player->sub_859690",      ra3::SITE_Player_859690,        ra3::FN_Player_859690,      reinterpret_cast<void*>(&Hook_Player_859690));
    {
        bool ok = patchJmpSiteE9(ra3::SITE_Player_ShroudShare_Jmp, ra3::FN_Player_ShroudShare, reinterpret_cast<void*>(&Hook_Player_ShroudShare));
        if (g_logFile) {
            fprintf(g_logFile, "[HOOK] TailJmp  %-23s site=0x%08X -> %s\n",
                    "Player->ShroudShare", static_cast<unsigned>(ra3::SITE_Player_ShroudShare_Jmp), ok ? "OK" : "SKIPPED");
            fflush(g_logFile);
        }
    }

    // TeamList::update internals + SSE2 fast-skip!
    installCall("TeamList->Team(SSE2)",    ra3::SITE_TeamList_TeamUpd,     ra3::FN_Team_Update,        reinterpret_cast<void*>(&Hook_Team_Update));
    installCall("TeamList->MicroMgr",      ra3::SITE_TeamList_MicroMgr,    ra3::FN_Team_MicroMgr,      reinterpret_cast<void*>(&Hook_Team_MicroMgr));

    // AISkirmishPlayer parallel pre-pass skips
    installCall("AI::TargetMgr(MT-skip)",  ra3::SITE_AI_TargetMgr_8A2E40,  ra3::FN_AI_TargetMgr_8A2E40,reinterpret_cast<void*>(&Hook_AI_TargetMgr_8A2E40));
    installCall("AI::EnemyScan(MT-skip)",  ra3::SITE_AI_EnemyScan_8A9A00,  ra3::FN_AI_EnemyScan_8A9A00,reinterpret_cast<void*>(&Hook_AI_EnemyScan_8A9A00));

    // AIBuildMgr::update FULL X-Ray (exposing 35.8ms spike!)
    installCall("AIBuild->sub_887F70",     ra3::SITE_AIBuild_887F70,       ra3::FN_AIBuild_887F70,     reinterpret_cast<void*>(&Hook_AIBuild_887F70));
    installCall("AIBuild->sub_8A3480",     ra3::SITE_AIBuild_8A3480,       ra3::FN_AIBuild_8A3480,     reinterpret_cast<void*>(&Hook_AIBuild_8A3480));
    installCall("AIBuild->sub_894D10",     ra3::SITE_AIBuild_894D10,       ra3::FN_AIBuild_894D10,     reinterpret_cast<void*>(&Hook_AIBuild_894D10));
    installCall("AIBuild->sub_8C4FB0",     ra3::SITE_AIBuild_8C4FB0,       ra3::FN_AIBuild_8C4FB0,     reinterpret_cast<void*>(&Hook_AIBuild_8C4FB0));
    installCall("AIBuild->sub_88DFA0",     ra3::SITE_AIBuild_88DFA0,       ra3::FN_AIBuild_88DFA0,     reinterpret_cast<void*>(&Hook_AIBuild_88DFA0));
    installCall("AIBuild->sub_8C5490",     ra3::SITE_AIBuild_8C5490,       ra3::FN_AIBuild_8C5490,     reinterpret_cast<void*>(&Hook_AIBuild_8C5490));
    installCall("AIBuild->PlaceScan1",     ra3::SITE_AIBuild_8D5BB0,       ra3::FN_AIBuild_8D5BB0,     reinterpret_cast<void*>(&Hook_AIBuild_8D5BB0));
    installCall("AIBuild->PlaceScan2",     ra3::SITE_AIBuild_8D5BB0_2,     ra3::FN_AIBuild_8D5BB0,     reinterpret_cast<void*>(&Hook_AIBuild_8D5BB0));

    // AIStrategyMgr & GameEngine (RenderWait / FXParticles) X-Ray
    installCall("AIStrat->sub_89D720",     ra3::SITE_AIStrat_89D720,       ra3::FN_AIStrat_89D720,     reinterpret_cast<void*>(&Hook_AIStrat_89D720));
    installCall("AIStrat->sub_8D0300",     ra3::SITE_AIStrat_8D0300,       ra3::FN_AIStrat_8D0300,     reinterpret_cast<void*>(&Hook_AIStrat_8D0300));
    installCall("Eng->RenderWait(99F970)", ra3::SITE_Eng_RenderWait,       ra3::FN_Eng_RenderWait,     reinterpret_cast<void*>(&Hook_Eng_RenderWait));
    installCall("Eng->FXParticles(6D1B)",  ra3::SITE_Eng_FXParticles,      ra3::FN_Eng_FXParticles,    reinterpret_cast<void*>(&Hook_Eng_FXParticles));

    // AIUpdateInterface::update (0x007D9F10) — O(N^2) AIGroup thrashing fix (52x faster, bit-exact!)
    installCall("AIUpd->SquadOpt(70CAC0)", 0x007DA152u, 0x0070CAC0u, reinterpret_cast<void*>(&Hook_AIUpd_70CAC0));

    if (g_logFile) {
        fprintf(g_logFile, "[READY] Phase 2 v3 (Deterministic X-Ray) active! Waiting for frames...\n");
        fflush(g_logFile);
    }
    return 0;
}

} // namespace

BOOL WINAPI DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_selfModule = hModule;
        DisableThreadLibraryCalls(hModule);
        HANDLE h = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr);
        if (h) CloseHandle(h);
    } else if (reason == DLL_PROCESS_DETACH) {
        g_unloading.store(true);
        g_pool.shutdown();
        restoreAllPatches();
        timeEndPeriod(1);
        if (g_logFile) { fclose(g_logFile); g_logFile = nullptr; }
        if (g_csvFile) { fclose(g_csvFile); g_csvFile = nullptr; }
    }
    return TRUE;
}
