#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace ra3revo {

// ---------------------------------------------------------------------------
// RA3Revo Modular Hook & Optimization Registration Interface
//
// Every optimization subsystem lives in its own `engine/src/opt_<name>.cpp`
// and registers an `OptModuleDesc` via `RA3REVO_REGISTER_OPT(desc)`.
//
// Benefits:
//   - Zero edits to `dll_main.cpp` or `build.ps1` when adding new hooks
//   - All patches installed through `PatchContext` are byte-verified and
//     automatically reverted in reverse order on `DLL_PROCESS_DETACH`
//   - Uniform lifecycle callbacks for F8 toggle cache invalidation,
//     simulation phase boundaries, and `TheAI::update` brackets
// ---------------------------------------------------------------------------

struct PatchContext {
    bool installVtableRaw(const char* name, uintptr_t slot, uintptr_t expectedFn,
                          void* hookFn, uintptr_t* outOrig = nullptr);

    template <typename FnPtr>
    bool installVtable(const char* name, uintptr_t slot, uintptr_t expectedFn,
                       void* hookFn, FnPtr* outOrig) {
        uintptr_t orig = 0;
        bool ok = installVtableRaw(name, slot, expectedFn, hookFn, &orig);
        if (ok && outOrig && !(*outOrig)) {
            *outOrig = reinterpret_cast<FnPtr>(orig);
        }
        return ok;
    }

    bool installCall(const char* name, uintptr_t callSite, uintptr_t expectedTarget, void* hookFn);
    bool installBytes(const char* name, uintptr_t addr,
                      const uint8_t* expectedOrig, const uint8_t* newBytes, size_t len);
};

struct OptModuleDesc {
    const char* name;                  // Unique human-readable module name
    int         priority;              // Deterministic install order (lower = earlier)
    bool (*install)(PatchContext&);    // Required: install vtable / call-site / byte patches
    void (*clearCaches)();             // Optional: invalidate all caches (F8 toggle / Auto-ABV)
    void (*onSimPhaseBoundary)();      // Optional: called at each major sim phase entry
    void (*onTheAIUpdateBegin)();      // Optional: called before TheAI::update executes
    void (*onTheAIUpdateEnd)();        // Optional: called after TheAI::update finishes
};

class OptRegistry {
public:
    static constexpr size_t MAX_MODULES = 64;

    static OptRegistry& instance();

    void registerModule(const OptModuleDesc* desc);
    size_t count() const { return m_count; }

    void installAll(PatchContext& ctx);
    void clearAllCaches();
    void onSimPhaseBoundary();
    void onTheAIUpdateBegin();
    void onTheAIUpdateEnd();

private:
    const OptModuleDesc* m_modules[MAX_MODULES]{};
    size_t m_count = 0;
    bool   m_sorted = false;

    void ensureSorted();
};

struct OptModuleAutoRegistrar {
    explicit OptModuleAutoRegistrar(const OptModuleDesc* desc) {
        OptRegistry::instance().registerModule(desc);
    }
};

#define RA3REVO_CONCAT_INNER(a, b) a##b
#define RA3REVO_CONCAT(a, b) RA3REVO_CONCAT_INNER(a, b)
#define RA3REVO_REGISTER_OPT(descVar) \
    static ::ra3revo::OptModuleAutoRegistrar RA3REVO_CONCAT(_ra3revo_opt_reg_, __LINE__)(&(descVar))

} // namespace ra3revo
