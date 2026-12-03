/* vispot_precompile.exe (MIT OR Apache-2.0): offline pipeline warming.
 * Loads d3d12_xs.dll and compiles the recorded RDNA2 compute corpus (.cjob) and
 * mesh PSO corpus (.mjob) into the
 * per-pipeline stores, so the title's next boot finds pipelines already
 * compiled. Set VISPOT_PRECOMPILE_ONLY=compute|mesh to restrict to one class.
 * Run through scripts/precompile.sh (scripts/run.sh sets up the prefix,
 * DLLs and cache paths). Usage: vispot_precompile.exe [threads]
 *        vispot_precompile.exe probe N KEEP   (pipeline memory probe, story-loading 12.24) */
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "probe")) {
        HMODULE d = LoadLibraryA("d3d12_xs.dll");
        int(WINAPI * probe)(int, int) = d ? (int(WINAPI *)(int, int))(void *)GetProcAddress(d, "VispotPipelineProbe") : NULL;
        if (!probe) { fprintf(stderr, "FAIL pipeline probe: no VispotPipelineProbe\n"); return 2; }
        int rc = probe(argc > 2 ? atoi(argv[2]) : 100000, argc > 3 ? atoi(argv[3]) : 1);
        printf("%s pipeline probe\n", rc == 0 ? "PASS" : "FAIL");
        return rc == 0 ? 0 : 1;
    }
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
