#pragma once
#include <cstdint>

namespace ra3revo {

// ---------------------------------------------------------------------------
// Cross-module shared POD layouts & read-only AI / Spatial snapshot APIs
// ---------------------------------------------------------------------------

// RA3 PartitionManager QuadTree iterator vector layout (used by opt_unit_events & opt_spatial_target)
struct QtIterVec {
    uintptr_t begin;     // +0x00 (array of {Object*, float distSq}, 8 bytes each)
    uintptr_t end;       // +0x04
    uintptr_t cap;       // +0x08
    uint32_t  pad0C;     // +0x0C
    uintptr_t cur;       // +0x10
    uint32_t  refCount;  // +0x14
};

// Provided by opt_ai_build.cpp, consumed by opt_ai_strategy.cpp
struct CachedPlayerUnit {
    uintptr_t obj;
    uint32_t  tmplId;
    float     x;
    float     y;
    float     z;
};

struct CachedPlayerStructHist {
    uint32_t tmplId;
    uint32_t count;
    uint32_t countAlive;
};

struct PlayerCompSnap {
    int32_t  playerId;
    uint32_t unitOff;
    uint32_t unitCnt;
    uint32_t structOff;
    uint32_t structCnt;
    uint32_t gen;
};

constexpr uint32_t MAX_PL_UNIT_CACHE  = 32768;
constexpr uint32_t MAX_PL_STRUCT_HIST = 4096;

extern CachedPlayerUnit       g_plUnits[MAX_PL_UNIT_CACHE];
extern CachedPlayerStructHist g_plStructs[MAX_PL_STRUCT_HIST];
extern bool                   g_plSnapOverflow;

const PlayerCompSnap* getOrBuildPlayerCompSnap(int32_t playerId);

// Provided by opt_spatial_target.cpp, consumed by opt_ai_build.cpp & dll_main.cpp
struct SpatialRelCache {
    uint32_t  frame;
    bool      valid;
    uint32_t  activeCnt;
    uintptr_t plPtrs[20];
    uintptr_t activePtrs[20];
    uint32_t  activeBits[20];
    uint32_t  rel3[20]; // allies | neutral (mode 3)
    uint32_t  rel4[20]; // enemies (mode 4)
    uint32_t  rel7[20]; // all (mode 7)
    uint32_t  disgStep;
    uint32_t  allDisgMask;
};

extern SpatialRelCache g_spRelCache;
void refreshSpatialRelCache();
void ensureSpatialRelCache();

// Provided by opt_collision.cpp, consumed by profiler_xray.cpp (det-check)
uint64_t computeCollPosHashSafe(uintptr_t inner);

} // namespace ra3revo
