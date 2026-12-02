/* vispot_precompile.exe (MIT OR Apache-2.0): offline pipeline warming.
 * Loads d3d12_xs.dll and compiles the recorded RDNA2 compute corpus (.cjob +
 * game shaders.rpf / FidelityFX) and mesh PSO corpus (.mjob) into the
 * per-pipeline stores, so the title's next boot finds pipelines already
 * compiled. Set VISPOT_PRECOMPILE_ONLY=compute|mesh to restrict to one class.
 * Run through scripts/precompile.sh (scripts/run.sh sets up the prefix,
 * DLLs and cache paths). Usage: vispot_precompile.exe [threads] */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int threads = argc > 1 ? atoi(argv[1]) : 0;
    HMODULE d = LoadLibraryA("d3d12_xs.dll");
    int(WINAPI * run)(int) = d ? (int(WINAPI *)(int))(void *)GetProcAddress(d, "VispotPrecompileAll") : NULL;
    if (!run && d) run = (int(WINAPI *)(int))(void *)GetProcAddress(d, "VispotPrecompileMesh");
    if (!run) {
        fprintf(stderr, "FAIL vispot precompile: d3d12_xs.dll has no VispotPrecompileAll\n");
        return 2;
    }
    int failed = run(threads);
    printf("%s vispot precompile (%d failed)\n", failed == 0 ? "PASS" : "FAIL", failed);
    return failed == 0 ? 0 : 1;
}
