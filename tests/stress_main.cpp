// Standalone entry point for the opt-in executor stress test.
// Build & run explicitly: xmake build ppo_stress && xmake run ppo_stress
// (kept out of the default ppo_tests target so core tests need no LL checkout).

#include <cstdio>

bool runExecutorRaceTests();

int main() {
    bool ok = false;
    try {
        ok = runExecutorRaceTests();
    } catch (...) {
        ok = false;
    }
    std::printf("%s: executor_noLostTasks\n", ok ? "ok" : "FAIL");
    return ok ? 0 : 1;
}
