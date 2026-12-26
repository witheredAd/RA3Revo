#pragma once
#include "engine_core.h"

namespace ra3revo {

// Profiler, X-Ray & Auto-ABV interface (implemented in profiler_xray.cpp)
void installProfilerHooks(PatchContext& ctx);
void installXRayHooks(PatchContext& ctx);
void tryInstallRuntimeSingletonHooks();
void updateWindowTitleHud();
void flushProfilerReport(int64_t nowQpc, uint64_t nowRdtsc);
void stepAutoAbvStateMachine(int64_t nowQpc, uint64_t nowTsc);

enum AutoAbvState {
    ABV_IDLE = 0,
    ABV_WAIT_SIM,
    ABV_WARMUP,
    ABV_OFF_1,
    ABV_ON_1,
    ABV_OFF_2,
    ABV_ON_2,
    ABV_OFF_3,
    ABV_VERIFY,
    ABV_DONE
};
extern AutoAbvState g_abvState;
extern int64_t      g_windowStartQpc;
extern uint64_t     g_windowStartRdtsc;
extern uint32_t     g_windowStartSimFrame;

} // namespace ra3revo
