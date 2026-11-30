/* vispot_precompile.exe (MIT OR Apache-2.0): offline pipeline warming.
 * Loads d3d12_xs.dll and compiles the recorded mesh PSO corpus
 * (<VKD3D_SHADER_CACHE_PATH>/corpus) into the per-pipeline store, so the
 * title's next boot finds every pipeline it creates already compiled.
 * Run through scripts/precompile.sh (scripts/run.sh sets up the prefix,
 * DLLs and cache paths). Usage: vispot_precompile.exe [threads] */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int threads = argc > 1 ? atoi(argv[1]) : 0;
    HMODULE d = LoadLibraryA("d3d12_xs.dll");
    int(WINAPI * run)(int) = d ? (int(WINAPI *)(int))(void *)GetProcAddress(d, "VispotPrecompileMesh") : NULL;
    if (!run) {
        fprintf(stderr, "FAIL vispot precompile: d3d12_xs.dll has no VispotPrecompileMesh\n");
        return 2;
    }
    int failed = run(threads);
    printf("%s vispot precompile (%d failed)\n", failed == 0 ? "PASS" : "FAIL", failed);
    return failed == 0 ? 0 : 1;
}
