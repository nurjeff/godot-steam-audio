// A/B benchmark: loads a given phonon library and times what the game does with it.
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <unistd.h>
using HMODULE = void*;
#define LoadLibraryA(p) dlopen(p, RTLD_NOW)
#define GetProcAddress dlsym
#define GetLastError() 0ul
#define ExitProcess _exit
#endif
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <vector>
#include "phonon.h"

static HMODULE dll;
template <class T> T get(const char* n) { auto p = GetProcAddress(dll, n); if (!p) { printf("missing %s\n", n); exit(2); } return reinterpret_cast<T>(p); }
#define F(name) auto name##_ = get<decltype(&name)>(#name)
using Clock = std::chrono::steady_clock;
static double ms(Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); }
template <class Fn> void bench(const char* label, int n, Fn fn) {
    std::vector<double> t; fn();
    for (int i = 0; i < n; i++) { auto a = Clock::now(); fn(); t.push_back(ms(a)); }
    std::sort(t.begin(), t.end());
    printf("%-34s median %9.4f ms   p10 %9.4f   p90 %9.4f\n", label, t[n / 2], t[n / 10], t[n * 9 / 10]);
}
static void IPLCALL logcb(IPLLogLevel, const char* m) { printf("log: %s", m); }

int main(int argc, char** argv) {
    dll = LoadLibraryA(argv[1]); if (!dll) { printf("load failed %lu\n", GetLastError()); return 1; }
    int threads = argc > 2 ? atoi(argv[2]) : 8;
    F(iplContextCreate); F(iplEmbreeDeviceCreate); F(iplSceneCreate); F(iplStaticMeshCreate); F(iplStaticMeshAdd); F(iplSceneCommit);
    F(iplSimulatorCreate); F(iplSimulatorSetScene); F(iplSimulatorSetSharedInputs); F(iplSimulatorCommit); F(iplSourceCreate); F(iplSourceAdd);
    F(iplSourceSetInputs); F(iplSimulatorRunDirect); F(iplSimulatorRunReflections); F(iplSourceGetOutputs); F(iplHRTFCreate); F(iplBinauralEffectCreate);
    F(iplBinauralEffectApply); F(iplAudioBufferAllocate); F(iplReflectionEffectCreate); F(iplReflectionEffectApply); F(iplAmbisonicsDecodeEffectCreate);
    F(iplAmbisonicsDecodeEffectApply); F(iplInstancedMeshCreate); F(iplInstancedMeshAdd); F(iplInstancedMeshUpdateTransform);

    IPLContextSettings cs{}; cs.version = STEAMAUDIO_VERSION; cs.logCallback = logcb; cs.simdLevel = (IPLSIMDLevel)(argc > 3 ? atoi(argv[3]) : 3);
    IPLContext ctx{}; if (iplContextCreate_(&cs, &ctx)) { puts("ctx"); return 1; }
    IPLEmbreeDeviceSettings es{}; IPLEmbreeDevice dev{}; if (iplEmbreeDeviceCreate_(ctx, &es, &dev)) { puts("embree"); return 1; }
    IPLSceneSettings ss{}; ss.type = IPL_SCENETYPE_EMBREE; ss.embreeDevice = dev; IPLScene scene{}; iplSceneCreate_(ctx, &ss, &scene);

    // 600 boxes of furniture in a 40x40x8 m house with floors and walls: about the size of Main.
    std::mt19937 rng(7); auto r = [&](float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); };
    IPLMaterial mat{{0.1f, 0.15f, 0.2f}, 0.05f, {0.1f, 0.05f, 0.03f}};
    auto box = [&](IPLScene s, float cx, float cy, float cz, float hx, float hy, float hz) {
        IPLVector3 v[8]; for (int i = 0; i < 8; i++) v[i] = {cx + (i & 1 ? hx : -hx), cy + (i & 2 ? hy : -hy), cz + (i & 4 ? hz : -hz)};
        static const int q[12][3] = {{0,2,1},{1,2,3},{4,5,6},{5,7,6},{0,1,4},{1,5,4},{2,6,3},{3,6,7},{0,4,2},{2,4,6},{1,3,5},{3,7,5}};
        IPLTriangle t[12]; IPLint32 mi[12]{}; for (int i = 0; i < 12; i++) for (int k = 0; k < 3; k++) t[i].indices[k] = q[i][k];
        IPLStaticMeshSettings ms{}; ms.numVertices = 8; ms.numTriangles = 12; ms.numMaterials = 1; ms.vertices = v; ms.triangles = t; ms.materialIndices = mi; ms.materials = &mat;
        IPLStaticMesh m{}; iplStaticMeshCreate_(s, &ms, &m); iplStaticMeshAdd_(m, s); };
    for (float y : {0.f, 4.f, 8.f}) box(scene, 0, y, 0, 20, 0.1f, 20);
    for (int i = 0; i <= 4; i++) { float p = -20 + 10 * i; for (int k = 0; k < 4; k++) { float c = -15 + 10 * k; box(scene, p, 4, c, 0.1f, 4, 3.5f); box(scene, c, 4, p, 3.5f, 4, 0.1f); } }
    for (int i = 0; i < 560; i++) { float y = r(0, 1) < .5f ? 0.5f : 4.5f; box(scene, r(-19, 19), y, r(-19, 19), r(.05f, .6f), r(.05f, .4f), r(.05f, .6f)); }
    IPLScene sub{}; iplSceneCreate_(ctx, &ss, &sub); box(sub, 0, 1, 0, 0.5f, 1, 0.03f); iplSceneCommit_(sub);
    IPLInstancedMeshSettings is{}; is.subScene = sub; is.transform = {{{1,0,0,5},{0,1,0,0},{0,0,1,9},{0,0,0,1}}}; IPLInstancedMesh door{}; iplInstancedMeshCreate_(scene, &is, &door); iplInstancedMeshAdd_(door, scene);
    iplSceneCommit_(scene);
    float a = 0; bench("scene commit after a door moved", 150, [&] { a += .01f; is.transform.elements[0][3] = 5 + a; iplInstancedMeshUpdateTransform_(door, scene, is.transform); iplSceneCommit_(scene); });

    const int fs = 512, sr = 48000, N = 16; IPLAudioSettings as{sr, fs};
    IPLSimulationSettings st{}; st.flags = (IPLSimulationFlags)(IPL_SIMULATIONFLAGS_DIRECT | IPL_SIMULATIONFLAGS_REFLECTIONS); st.sceneType = ss.type; st.reflectionType = IPL_REFLECTIONEFFECTTYPE_HYBRID;
    st.maxNumOcclusionSamples = 32; st.maxNumRays = 2048; st.numDiffuseSamples = 32; st.maxDuration = 1; st.maxOrder = 1; st.maxNumSources = N; st.numThreads = threads; st.rayBatchSize = 1; st.numVisSamples = 8; st.samplingRate = sr; st.frameSize = fs;
    IPLSimulator sim{}; iplSimulatorCreate_(ctx, &st, &sim); iplSimulatorSetScene_(sim, scene);
    auto space = [](float x, float y, float z) { IPLCoordinateSpace3 c{}; c.right = {1,0,0}; c.up = {0,1,0}; c.ahead = {0,0,-1}; c.origin = {x,y,z}; return c; };
    std::vector<IPLSource> src(N);
    for (auto& s : src) { IPLSourceSettings o{}; o.flags = st.flags; iplSourceCreate_(sim, &o, &s); iplSourceAdd_(s, sim);
        IPLSimulationInputs in{}; in.flags = st.flags; in.directFlags = (IPLDirectSimulationFlags)(1 | 8 | 16); in.source = space(r(-18, 18), r(0, 1) < .5f ? 1.5f : 5.5f, r(-18, 18));
        in.occlusionType = IPL_OCCLUSIONTYPE_VOLUMETRIC; in.occlusionRadius = 1; in.numOcclusionSamples = 32; in.numTransmissionRays = 16; in.reverbScale[0] = in.reverbScale[1] = in.reverbScale[2] = 1; in.hybridReverbTransitionTime = .5f; in.hybridReverbOverlapPercent = .25f;
        in.distanceAttenuationModel.type = IPL_DISTANCEATTENUATIONTYPE_DEFAULT; in.airAbsorptionModel.type = IPL_AIRABSORPTIONTYPE_DEFAULT;
        iplSourceSetInputs_(s, st.flags, &in); }
    IPLSimulationSharedInputs sh{}; sh.listener = space(1.3f, 1.6f, 2.2f); sh.numRays = 2048; sh.numBounces = 64; sh.duration = 1; sh.order = 1; sh.irradianceMinDistance = .3f; iplSimulatorSetSharedInputs_(sim, st.flags, &sh); iplSimulatorCommit_(sim);
    bench("direct sound, 16 sources", 400, [&] { iplSimulatorRunDirect_(sim); });
    bench("reflections, 16 src 2048x64", 40, [&] { iplSimulatorRunReflections_(sim); });

    double occ = 0, trans = 0, rt = 0; for (auto s : src) { IPLSimulationOutputs o{}; iplSourceGetOutputs_(s, st.flags, &o); occ += o.direct.occlusion; trans += o.direct.transmission[0]; rt += o.reflections.reverbTimes[1]; }
    printf("check: occlusion %.4f  transmission %.4f  mean reverb time %.4f s\n", occ / N, trans / N, rt / N);

    IPLHRTFSettings hs{}; hs.type = IPL_HRTFTYPE_DEFAULT; hs.volume = 1; IPLHRTF hrtf{}; iplHRTFCreate_(ctx, &as, &hs, &hrtf);
    IPLBinauralEffectSettings bs{hrtf}; IPLBinauralEffect be{}; iplBinauralEffectCreate_(ctx, &as, &bs, &be);
    IPLAudioBuffer mono{}, stereo{}, amb{}; iplAudioBufferAllocate_(ctx, 1, fs, &mono); iplAudioBufferAllocate_(ctx, 2, fs, &stereo); iplAudioBufferAllocate_(ctx, 4, fs, &amb);
    for (int i = 0; i < fs; i++) mono.data[0][i] = std::sin(i * .05f) * .3f + r(-.1f, .1f);
    IPLBinauralEffectParams bp{}; bp.direction = {.7f, .1f, -.7f}; bp.interpolation = IPL_HRTFINTERPOLATION_BILINEAR; bp.spatialBlend = 1; bp.hrtf = hrtf;
    bench("HRTF, one voice, 512 samples", 4000, [&] { iplBinauralEffectApply_(be, &bp, &mono, &stereo); });
    double e = 0; for (int c = 0; c < 2; c++) for (int i = 0; i < fs; i++) e += stereo.data[c][i] * stereo.data[c][i]; printf("check: HRTF energy %.5f\n", e);
    IPLReflectionEffectSettings rs{}; rs.type = IPL_REFLECTIONEFFECTTYPE_HYBRID; rs.irSize = sr; rs.numChannels = 4; IPLReflectionEffect re{}; iplReflectionEffectCreate_(ctx, &as, &rs, &re);
    IPLSimulationOutputs o{}; for (auto x : src) { IPLSimulationOutputs c{}; iplSourceGetOutputs_(x, st.flags, &c); if (c.reflections.reverbTimes[1] > o.reflections.reverbTimes[1]) o = c; } o.reflections.type = rs.type; o.reflections.numChannels = 4; o.reflections.irSize = sr;
    bench("reverb convolution, one voice", 3000, [&] { iplReflectionEffectApply_(re, &o.reflections, &mono, &amb, nullptr); });
    e = 0; for (int c = 0; c < 4; c++) for (int i = 0; i < fs; i++) e += amb.data[c][i] * amb.data[c][i]; printf("check: reverb energy %g\n", e);
    fflush(stdout); ExitProcess(0);
}
