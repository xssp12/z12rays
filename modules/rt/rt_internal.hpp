// Z12RAYS RT module (libz12rays-rt.so): the types, state and functions its source files share.
// Internal to the module: everything is in z12rays::rtmod, and the library is built with hidden visibility.
#pragma once
#include <cstring>
#include "rtcore.hpp"
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace z12rays::rtmod {

// a SPIR-V literal string from words [from, to) of w: bounded by the instruction, so a malformed module cannot run past it
inline std::string spvString(const std::vector<uint32_t>& w, size_t from, size_t to) {
    if (from >= to || to > w.size()) return {};
    const char* p{reinterpret_cast<const char*>(&w[from])};
    return std::string(p, strnlen(p, (to - from) * 4));
}

std::string configString(z12rays::rt::Host* h, const char* key, const std::string& def);   // (module.cpp: a config value as text)
std::string configJson();   // (module.cpp: the settings for the in-game menu, as JSON)
void jsonStr(std::string& o, const std::string& s);   // (module.cpp: s as a JSON string, quoted and escaped, appended to o)



using rt::BoundSet;
using rt::Core;
using rt::Draw;
using rt::Host;
using rt::kSet6TexSlots;

// ---------------------------------------------------------------- vertex shader analysis (SPIR-V)
struct Bind { uint32_t set{UINT32_MAX}, binding{UINT32_MAX}; bool ok() const { return set != UINT32_MAX; } };
enum Mode : uint32_t { Bindless = 0, Classic = 1, Terrain = 2, None = 99 };
struct VsInfo {
    bool parsed{false}, valid{false}; Mode mode{None}; uint32_t stride{0}; bool drawIndex{false};
    Bind arena, instances, meta, compact, pass, cspInstance, cspPrimitive, heightMap, cellData;
    uint32_t w2sOff{UINT32_MAX}, eyeOff{UINT32_MAX}, remOff{UINT32_MAX}, shOff{UINT32_MAX}, pssmOff{UINT32_MAX}, sunDirOff{UINT32_MAX}, sunRadOff{UINT32_MAX}, sunIdOff{UINT32_MAX}, cloudExtOff{UINT32_MAX}, cloudBiasOff{UINT32_MAX};
    std::array<uint32_t, 4> emisOff{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};   // lastFrameExposure, emissiveFallbackIntensity, emissiveExposureStrength, emissiveExposureStartEV
    uint32_t posLoc{UINT32_MAX}, objOff{0}, primOff{0};
    bool posPacked{false}; uint32_t pos2Loc{UINT32_MAX};   // position as 3 x 21 bits in POSITION0 + TEXCOORD0 (uints)
    uint32_t uv1Loc{UINT32_MAX};                           // TEXCOORD1 (the UV when TEXCOORD0 holds packed position bits)
    uint32_t nrmLoc{UINT32_MAX};                           // NORMAL
};

// fragment shader: where classic/terrain materials keep their data (by name)
struct FsInfo { Bind cspMaterial, materialTexture, baseTexMap, layerTex; bool empty{true}; bool v0{false}; uint32_t layers{1}; };   // empty: no outputs (depth-only passes); v0: version 0 materials (defaultMatV0: MaterialUniforms_1_0 layout); layers: material layers (1-4)

// ---------------------------------------------------------------- state
struct Job {
    uint64_t indexAddr, instAddr, argsAddr, countAddr, metaAddr, compactAddr;
    uint64_t vtxAddr, objAddr, primAddr, cellAddr, vtx2Addr;
    uint32_t kind, indexType, firstIndex, indexCount;
    int32_t vertexOffset; uint32_t firstInstance, instanceCount, stride;
    uint32_t primOffset, drawIndexOffset, maxDraws, argStride;
    uint32_t pageSet, category, mode, posFormat;
    uint32_t posOffset, heightIdx, indexed, matRef;
    uint32_t stride2, posOffset2, pad2, pad3{UINT32_MAX};   // pad3: fixed triangle base (dynamic soup), UINT32_MAX = append
    uint32_t instCap{UINT32_MAX}, compactCap{UINT32_MAX}, metaCap{UINT32_MAX}, indexCap{UINT32_MAX};   // (terrain: metaCap = cells)
    uint64_t uvAddr{0}, matAddr{0};
    uint32_t uvStride{0}, uvOffset{0}, uvFormat{0}, texBase{0};
    uint64_t nrmAddr{0};                                   // classic: vertex normal stream (nrmFormat 0 = none, see the decode's fetchNormal)
    uint32_t nrmStride{0}, nrmOffset{0}, nrmFormat{0}, pad5{0};
};
static_assert(sizeof(Job) == 256);   // matches the shader (std430)
// where a job's per-frame inputs live in the game's buffers (snapshotting them for the background static decode)
// where a classic material's texture view was read from: its descriptor set and binding << 16 | element (none: pushed). The game
// destroys views and writes new ones into the same sets as it streams textures: a slot whose view went is read again from there
// (matBuf/matOff/matKey: the material's uniform block in that same set, as the game binds it (cspMaterial and materialTexture
// share set 2): it tells the set still holds that material, and finds the material's new set when the game frees the old one)
struct TexSrc { VkDescriptorSet set{}; uint32_t key{0}; VkBuffer matBuf{}; VkDeviceSize matOff{0}; uint32_t matKey{0}; };
// live descriptor sets by a uniform block they hold (built when first needed; one held by several sets: none)
struct MatIndex { bool built{false}; std::map<std::tuple<VkBuffer, VkDeviceSize, uint32_t>, VkDescriptorSet> m; };
struct JobSrc { VkBuffer args{}, count{}, meta{}, compact{}, obj{}, prim{}, mat{}, inst{}, cell{}; std::array<VkImageView, 32> tex{}; VkImageView baseTex{};
    VkBuffer index{}; std::array<VkBuffer, 4> vb{};   // (classic/terrain: the index and vertex buffers its geometry is read from)
    std::array<TexSrc, 32> texSrc{}; };

struct Buf { VkBuffer b{}; VkDeviceMemory m{}; void* p{}; VkDeviceSize size{}; };

struct M {
    bool init{false};
    std::unordered_map<uint64_t, VsInfo> vs;
    std::unordered_map<uint64_t, FsInfo> fs;
    uint32_t lastTrigger{UINT32_MAX};
    uint64_t fpsFrames{0};
    std::chrono::steady_clock::time_point fpsStart{}, fpsLast{};
    std::vector<float> fpsMs;   // present intervals since the last fps line (percentiles)
    bool fpsOn{false};
    float liveFrameMs{0};   // the mean present interval over the last second (the in-game menu's frame time)
    bool reflect{true}, statusLog{false};
    uint32_t reflectMode{0}; float staticPeriod{3.0f};
    int64_t startNs{0};   // when the module started (system clock, ns): the in-game panel's files from before are stale
    std::chrono::steady_clock::time_point lastRead{};
    VkCommandPool pool{}; VkCommandBuffer cb{}; VkFence fence{};
    VkDescriptorSetLayout dsl{}; VkPipelineLayout pl{}; VkPipeline pipe{}; VkDescriptorPool dp{}; VkDescriptorSet ds{};
    Buf jobs, pages, bbox, image;
    // ray tracing: triangle soup -> one BLAS -> one-instance TLAS; trace pipeline
    VkDescriptorSetLayout tdsl{}; VkPipelineLayout tpl{}; VkPipeline tpipe{}; VkDescriptorPool tdp{}; VkDescriptorSet tds{};
    VkPipelineLayout sortPl{}; VkPipeline sortPipe{};   // the static scene sorted by place before its BLAS pieces (z12rays_rt_sort.comp)
    VkPipelineLayout cullPl{}; VkPipeline cullPipe{};   // the static scene's culling of the game's GPU-driven geometry (z12rays_rt_cull.comp)
    PFN_vkGetAccelerationStructureBuildSizesKHR asSizes{}; PFN_vkCreateAccelerationStructureKHR asCreate{};
    PFN_vkDestroyAccelerationStructureKHR asDestroy{}; PFN_vkCmdBuildAccelerationStructuresKHR asBuild{};
    PFN_vkGetAccelerationStructureDeviceAddressKHR asAddr{}; PFN_vkGetBufferDeviceAddress bufAddr{};
    bool debugJobs{false}, dumpLights{false}, localLights{true}; uint32_t debugFlags{0};   // rt_debug_jobs, rt_dump_lights, rt_local_lights, rt_debug_flags (read once a second)
    bool rtAo{true}, rtSssr{true}, rtTiming{true}, captureFilter{true}, staticDedupe{true}, sharpTemporal{true}, rtGi{true}; float mirrorAlpha{0.01f}, giStrength{1.0f}, giRange{40.0f}; uint32_t giRays{1}; bool giLit{true}; uint32_t sunShadow{1}; float sunCone{0.00465f}; uint32_t localShadows{2}, localRays{2}; uint32_t skyVis{4}; bool emisGi{true}, giHalf{false}; uint32_t rtSkip{0}; float aoRadius{0.5f}; uint32_t aoRays{2}; uint32_t rtCube{0}, cubeDiv{4}, cubeDump{0}, rtFog{1}, rtCache{1}; uint32_t rtTranslucent{1}, fwdRays{1}, fwdKinds{7}, shadowSkip{1}, fwdLocal{2}, own{1}, adoptMask{0x3FFF}, mirrors{1}, glass{1}, glassShare{0}, glassLit{0}, glassAb{0}, glassCheap{1}, aniso{3}, meter{1}, tonemap{2}, mesopic{1}, mirrorQ{5}, perPixel{2}, giVel{1}, giRate{60}, aoScreen{0}, aoAlpha{1}, giSunCache{1}, aoMode{0}; float meterSigma{0.2f}, meterFloor{0.03f}, tmShadow{0.9f}, tmHigh{0.8f}, tmDetail{1.0f}, tmBlur{0.6f}, tmHue{0.6f}, tmRed{0.0f}, expNightLo{-4.0f}, expNightHi{3.0f}, foliageOpen{1.0f}, sunDim{0.02f}, sunTerrain{100.0f}; uint32_t tmProbe{0}, expNight{250}, expProtect{100}, foliageSss{0}, reflSmooth{1}, giMissSky{0}, giYoung{1}, giCutKeep{1}, giDynFast{1}, lampGrate{1}, giDynSky{1}, skyFresh{1}, specAa{0}, reflSunCache{0}; float giSeedAge{2.0f}, locMinD{0.1f};   // rt_ao, rt_sssr (reflections), rt_ao_radius_cm, rt_ao_rays
    float staticRadius{1500.0f};   // rt_static_radius: metres around the camera the static scene keeps
    bool staticProps{true};         // rt_static_props: still "dynamic" objects join the static scene (0: always dynamic, A/B)
    uint32_t staticOpaque{1};       // rt_static_opaque: 1 the decode marks triangles that can't let light through (shadow rays accept them at once), 2 also their own opaque pieces (measured slower: overlap), 0 off
    bool staticSort{true};          // rt_static_sort: the static triangles sorted by place before the BLAS pieces (0: decode order, A/B)
    bool staticCarry{true};         // rt_static_carry: road surfaces the game no longer draws carried between static scenes (0: held, not decoded, A/B)
    bool roadLayer{true};           // rt_road_layer: road surfaces drawn between static plans join the scene in a layer of their own (0: off, A/B)
    uint32_t staticChunks{8};       // rt_static_chunks: the static BLAS in at most this many pieces (1..8), built one per present
    bool staticCull{true};          // rt_static_cull: the static scene's GPU-driven geometry from Z12RAYS's own culling (0: the game's culling outputs, A/B)
    std::map<VkFormat, uint32_t> nrmFormats;   // classic vertex normal formats the decode can't read (logged)
    std::map<uint64_t, uint32_t> noMatFs;      // fragment shaders of classic draws without a cspMaterial (logged)
    uint32_t materialFixes{0};                 // classic jobs that got their material from a later copy (last static build)
    uint32_t terrainJobs{0}, terrainHoleJobs{0};   // terrain jobs, with a layer map for holes (last static build)
};
extern M g;   // (module.cpp)

struct As { VkAccelerationStructureKHR as{}; Buf buf; };

constexpr uint32_t kJobMatV0{1u << 16};   // Job::pad2: the draw's material is version 0 (the decode marks its triangles' category)
// Job::pad2 bits 20-21: the material's layers - 1 (its fragment shader's MaterialLayerUniforms_1_5 array, baked per shader:
// MFT_MATERIAL_LAYER_COUNT); the decode keeps layered triangles' second UV set for the hits' layer blend
constexpr uint32_t kJobLayerShift{20}, kJobLayers{3u << kJobLayerShift};
constexpr uint32_t kJobMatBits{kJobMatV0 | kJobLayers};   // (the material's own bits: kept when a plan drops its own flags)
inline uint32_t jobLayers(const Job& j) { return ((j.pad2 & kJobLayers) >> kJobLayerShift) + 1; }
// a classic material's bytes in the static snapshot: MaterialUniforms_1_5 (80 B) and its layers (256 B each); version 0: 160 + layer to +476
constexpr uint32_t kMatBytes{80 + 256}, kMatV0Bytes{512};
inline uint32_t matBytes(const Job& j) { return (j.pad2 & kJobMatV0) ? kMatV0Bytes : 80 + 256 * jobLayers(j); }
constexpr uint32_t kLightBinding{59};   // clusterLightsFwd (sceneSpace t12 + the t shift 47), checked against the game's SPIR-V

struct JobSet {
    std::vector<Job> jobs;
    std::vector<uint64_t> pages;
    std::map<std::vector<uint64_t>, uint32_t> pageSets;
    uint32_t total{0}, bindless{0}, gpuDriven{0}, failures{0}, noVs{0}, maxSub{1};
    std::map<uint32_t, uint32_t> strides;
    std::map<uint64_t, uint32_t> cams;          // RenderPassConstBuffer address -> draws (one per render pass/view)
    std::map<uint64_t, uint32_t> undecoded;     // vertex shader -> draws we can't decode yet
    std::map<VkFormat, uint32_t> formats;       // unsupported position formats
    std::vector<VkImageView> heightViews;       // terrain heightmaps (module binding 4, slots 0..7)
    std::vector<VkImageView> layerViews;        // their layer maps (same index; module binding 4, slots 8..15)
    uint32_t classicN{0}, terrainN{0}, packedN{0};
    uint32_t w2sOff{UINT32_MAX}, eyeOff{UINT32_MAX}, remOff{UINT32_MAX}, shOff{UINT32_MAX}, pssmOff{UINT32_MAX}, sunDirOff{UINT32_MAX}, sunRadOff{UINT32_MAX}, sunIdOff{UINT32_MAX}, cloudExtOff{UINT32_MAX}, cloudBiasOff{UINT32_MAX};
    VkDescriptorSet bindlessSet{}; uint64_t instAddr{0};   // the game's bindless material set (set 0 of bindless draws)
    std::vector<JobSrc> srcs;                              // per job (same order)
    std::map<uint64_t, std::pair<VkBuffer, VkDeviceSize>> camSrc;   // pass constant buffer address -> buffer, offset
    std::vector<uint64_t> jobCam;                          // per job: its pass constant buffer address (which view drew it)
    std::array<uint32_t, 4> emisOff{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};   // RenderPassConstBuffer exposure/emissive fields
    std::map<uint64_t, std::array<uint64_t, 4>> camLights;   // pass constant buffer address -> clustered light list {address, bytes in range}, forward light buffer {address, bytes}
    std::map<uint64_t, std::array<VkImageView, 9>> camCookies;   // pass constant buffer address -> the lights' cookie textures (clusterCookiesFwd)
    std::map<uint64_t, std::pair<VkDescriptorSet, uint32_t>> camSet;   // pass constant buffer address -> the set it's bound through (+ first dynamic offset)
    std::unordered_map<VkPipeline, uint8_t> pipeClass;   // capture filter (full builds): 1 = the per-frame dynamic build needs its draws, 2 = not
};
// (rt_status_log) roadSequence's view: the pass that gave the order (its pass constants), its pieces in order, the passes' sizes
struct RoadSeqDiag { uint64_t mainCam{0}; size_t main{0}; std::vector<uint64_t> mainKeys; std::vector<std::vector<uint64_t>> passKeys; };

// ---------------------------------------------------------------- ray-traced reflections (rt_reflect=1)
//
// Per frame (slot k of 4 in flight): the module prepares the dynamic jobs (CPU bindless draws: vehicles, props),
// frame constants and descriptor sets at present; when the game then binds its FFX SSSR intersection pipeline, the
// core calls beforeSssr() inside the game's command buffer: dynamic triangle soup -> dynamic BLAS -> TLAS (static +
// dynamic) -> barrier, then binds Z12RAYS's kernel (shaders/kernels) instead of the game's. The static scene (all
// other geometry) is rebuilt in the background every few seconds on Z12RAYS's compute queue.

constexpr uint32_t kSlots{4};
constexpr uint32_t kQueries{12};   // timestamps per slot: build start, decoded, BLAS, TLAS, SSSR start, SSSR end, AO start, AO end, sun mask start, end, cluster shade start, end
constexpr uint32_t kDynCap{1u << 20};      // dynamic triangles per frame (buffer capacity)
constexpr uint32_t kStillFrames{1200};     // a "dynamic" object that has not moved this long goes into the static scene (240 baked
                                           // traffic waiting at a light: when it drove off its stale copy cast a ghost shadow until the rebuild)
constexpr uint32_t kSampleCap{4096};       // calibration samples per frame
constexpr uint32_t kTexSlots{kSet6TexSlots};            // classic/terrain textures for the kernel (set 6 binding 8)
constexpr uint32_t kCookieSlot{kTexSlots - 8};          // the lights' 8 cookie textures: the last slots of set 6 binding 8
constexpr uint32_t kMaxLights{64};                      // local lights per frame for the kernel (nearest the camera)

struct Slot {
    uint32_t aoCntPrev[4]{};   // (the AO screen lane debug counters as last read: rays sampled, BVH fallbacks; cumulative on the GPU)
    Buf jobs, frame, samples, counter, instances, dynTris, dynRecs, scratch, gather;
    std::vector<uint64_t> jobHashes;          // selected jobs (order = soup layout)
    std::vector<uint64_t> probeHashes;        // every dynamic candidate, probed for its position (gather[(i + 1) * 4])
    Buf probeJobs;
    VkDescriptorSet probeSet{};
    Buf lights; VkDescriptorSet lightSet{};   // light selection: [0] count, [1] in range, [2] live, [3] -, [4..] light indices
    uint32_t probeN{0};
    uint64_t listHash{0}; uint32_t updates{0}; bool update{false}, built{false};
    uint32_t texVersion{UINT32_MAX};
    As dynBlas, tlas;
    VkDescriptorSet decodeSet{}, set6{};
    uint32_t dynJobs{0}, dynTriCount{0};
    bool prepared{false}, selected{false}, litBound{false};
    VkImageView aoBound[2]{};   // (the final AO views in this slot's set: kCookieSlot - 2, - 3)
    VkImageView velBound{};     // (the velocity view in this slot's set: kCookieSlot - 4)
    bool recorded{false};   // this frame's scene build is recorded (beforeSssr or beforeAo)
    std::vector<VkBufferCopy> keep;   // soup ranges (bytes) copied from the last frame's slot: selected objects not drawn this frame
    uint32_t keepFrom{UINT32_MAX};    // (that slot)
};
constexpr float kPropNear{20.0f};   // still objects within this of the camera stay dynamic (the player's car)
constexpr uint32_t kPlanFresh{8};   // frames a static plan may wait for the SSR pass that copies its snapshot (inside the core's 16-frame deferred destruction)
constexpr uint32_t kChunks{8};             // the static scene's BLAS in up to 8 pieces, built one per present (one 50 ms build
constexpr uint32_t kChunkTris{1u << 20};   // stalled the game's frame on the shared GPU); ~1 M triangles each
// snap: the snapshot its records point into; blas[i] holds triangles chunkFirst[i] .. + chunkCount[i] (TLAS custom index = first)
struct StaticScene { Buf tris, recs, snap; As blas[kChunks]; uint32_t chunkFirst[kChunks]{}, chunkCount[kChunks]{}; uint32_t chunks{0}, built{0}; uint32_t count{0};
    uint32_t opaque{0}, opaqueChunks{0};   // opaque: the first triangles, opaque to shadow rays (sorted, classified); their pieces: opaque instances
    uint32_t cap{0}, roadBase{0}, roadHalf{0}; };   // triangles its buffers hold; the road layer's two halves at roadBase (the decode stays below)

// a road surface (classic road decal job) of the live static scene, carried into the next plan while the game does not draw it:
// the static scene is planned from one frame's draws, and the game draws road decals only where a view looks, so the road behind
// the car was missing from the mirrors after each rebuild (terrain showed). Its job in offset form (the plan's pad2 flags), where
// its per-frame inputs are in that scene's snapshot, its textures, the game buffers its geometry is read from (still alive:
// same handle, address and size) and where the camera was when the game last drew it
struct Carry {
    Job job{}; uint64_t objOff{0}, primOff{0}, matOff{0}, key{0};
    std::array<VkImageView, 32> tex{}; std::array<TexSrc, 32> texSrc{}; std::array<VkFormat, 32> texFmt{};
    std::array<VkBuffer, 5> bufs{}; std::array<uint64_t, 5> addrs{}; std::array<VkDeviceSize, 5> sizes{};
    std::array<float, 3> seenEye{};
    uint32_t order{0};   // its place in the order the game's road decals were recorded in, the last on top (see planSnapshot)
};
constexpr uint32_t kCarryCap{16384};   // road surfaces carried over at most
constexpr uint32_t kOrderStep{1024};   // road decal orders: the plan's ranks this far apart from 1 x it (room below the lowest), road layer pieces between them
                                       // (64 ran out: pieces in one gap or below rank 0 took one order, and the kernels merge coplanar layers of one order)

// the road layer: road surfaces the game drew since the last plan that the live static scene lacks. A static scene is planned
// from one frame every ~500 m (or minute), and the game draws narrow markings only near the camera: most of the lines the car
// drove over were never in a plan's frame, and the mirrors showed bare asphalt. Pieces are picked from the frames between plans
// (their pipelines are always recorded), their per-frame inputs copied into the pool's buffer in the game's frame, then decoded
// into the live scene's spare triangles (its road halves, in turn) and built into a small BLAS of their own, the TLAS's static
// instance kChunks + 1. The next plan carries them like the live scene's own (Carry) and they leave the pool when it swaps in
struct RoadPiece {
    Carry c;               // (job with absolute geometry addresses; objOff/primOff/matOff: offsets in its pool buffer)
    uint32_t gen{0};       // the pool buffer (generation) its inputs are in
    uint32_t tag{0};       // the copy that brings its inputs (pool flag value once done)
    uint32_t tris{0};      // triangles (indexCount / 3 x instances)
    std::array<VkBuffer, 3> src{};   // the game buffers its inputs are copied from (cspInstance, cspPrimitive, material)
    // where it is: three of its decoded points (first, middle and last triangle), read back after the first build that took it.
    // Before that the camera's place when it was captured stands in (the game draws a piece from ~200 m ahead: the pieces just
    // behind the car were captured furthest back, and by that measure a full layer kept the road ahead instead)
    std::array<std::array<float, 3>, 3> pos{}; bool hasPos{false};
};
struct RoadPool { uint32_t gen{0}; Buf buf; VkDeviceSize used{0};
    std::map<std::pair<VkBuffer, VkDeviceSize>, std::pair<VkDeviceSize, uint32_t>> at; };   // (game buffer, offset) -> (its copy's offset, the copy batch)
constexpr uint32_t kRoadPieces{8192};          // road layer pieces at most
constexpr VkDeviceSize kRoadPoolBytes{4u << 20};   // per pool generation (inputs: ~200 B per piece + shared materials)
constexpr uint32_t kRoadHalfMax{3u << 17};     // triangles per road half (two halves in each static scene's buffers; road pieces: ~1500 each)
constexpr uint32_t kRoadRemapSets{512};        // texture sets per road half in the remap buffer (32 entries each)

// guards everything below between the present thread (reflectFrame) and the game's recording thread (beforeSssr)
extern std::mutex g_reflectMu;   // (lifetime.cpp)

struct R {
    bool init{false}, failed{false}, ready{false}, stopping{false};
    // ray-traced reflection capture: the game's dynamic reflection cubemap (GGX prefilter pipelines read it as cubeSourceTex)
    std::vector<VkPipeline> cubeGamePipes; Bind cubeSrc;
    VkImage cubeImage{}; VkImageView cubeView{}; VkFormat cubeFormat{}; uint32_t cubeSize{0}, cubeLayers{0}; bool cubeStorage{false};
    VkImage cubeSeen{};   // as the last prefilter dispatch bound it
    VkImage faceImage{};  // the 2D image a face's scene renders into (the copy draw into the cube reads it)
    std::unordered_map<uint64_t, Bind> cubeCopyFs;   // fragment shader -> its inputTexTex binding (not a copy: !ok)
    VkDescriptorSetLayout cubeSetLayout{}; VkDescriptorPool cubePool{}; VkDescriptorSet cubeSet{}; VkPipelineLayout cubeLayout{};
    VkPipeline cubePipeRgba16f{}, cubePipeR11g11b10f{};
    Buf cubeStats, cubeDumpBuf;
    uint32_t cubeDumpSeen{0}, cubeDumpAt{0}; bool cubeDumpWant{false};
    std::unordered_map<uint64_t, VsInfo> cubeVs;
    uint32_t cubeMark{UINT32_MAX}, cubeSwitchAt{0}, cubeDbgN{0}, lastBuiltSlot{0}, lastBuiltFrame{UINT32_MAX}, prevBuiltSlot{0}, prevBuiltFrame{UINT32_MAX};
    uint64_t cubeSkipPipesSeen{0}; uint32_t cubeSkipPipesN{0};
    VkQueryPool sqp{}; int sqpKind{-1}; double sqpMax[3]{}, sqpSum[3]{}; uint32_t sqpN[3]{};   // static build steps' GPU time (decode batch, sort, BLAS piece)
    VkQueryPool cubeQp{}; double cubeMs{0}; uint32_t cubeMsN{0};   // the fill's GPU time (2 timestamps per slot)   // scene-geometry pipelines published to the core (skipped in face scenes)
    bool cubeOn{false};
    uint64_t cubeBorrowed{0}, cubeStoredEye{0}; bool cubeEyeStored{false};
    uint64_t cubeFills{0}, cubeFaces{0}, cubeNoDraw{0}, cubeNoPass{0}, cubeNoScene{0}, cubeImageChanges{0}, cubeBinds{0};
    uint32_t stopFrames{0};
    std::vector<VkPipeline> gamePipes;
    VkPipeline pipe{}; VkPipelineLayout layout{}; VkDescriptorSetLayout set6Layout{}, emptyLayout{}; bool set6Own{false};   // (set 6: the core's layout, else the module's own)
    // ray-traced shadows on forward-lit surfaces (the core's forward replacement pipelines): binds per kind this period by
    // which scene they got (this frame's, built earlier in the frame; last frame's, bound before this frame's build; none)
    uint32_t fwdAfter[4]{}, fwdBefore[4]{}, fwdNone[4]{}; bool fwdOn{false}, fwdLayoutWarned{false};
    // the game's sun shadow maps (PSSM atlas, player-vehicle map: as the sun mask pass binds them): their raster draws are
    // skipped (core depthSkip) while nothing reads them: sun mask and every forward reader ray traced, no reader without a
    // replacement or a fallback frame (missing pass constants) for a while
    Bind sunMapBind, sunVehBind, spotAtlasBind; VkImage shadowImg[2]{}, spotAtlasImg{};   // (spot atlas: cluster_shade's; never skipped)
    Bind shadeCookieBind[8];   // cluster_shade's cookieTex0..7: the game's light cookies for this frame's main view (authoritative source)
    uint32_t cookieFromShade{0}, cookieChanges{0};   // (frames the cookies came from cluster_shade; times they changed: status line)
    uint64_t lastOrphans{0}, lastKept{0}; uint32_t orphanFrame{0}, keptFrame{0}, passMissFrame{0};
    uint32_t trafficFrame{0};   // the last frame something moving was seen away from the camera (traffic): the game's shadow passes drawn then
    bool shadowSkipOn{false}; uint32_t skipSwitches{0}; uint64_t lastSkippedDraws{0}, lastSkippedPasses{0};
    VkDescriptorPool pool{}; VkSampler sampler{};
    std::array<Slot, kSlots> slots;
    uint32_t frameNo{0}, recordSlot{0};
    StaticScene stat, next;
    std::vector<std::pair<uint32_t, StaticScene>> retired;   // freed after kSlots frames
    StaticScene spare;
    std::chrono::steady_clock::time_point stageT0{};
    uint32_t decodeCap{0}, decodeBase{0}, decodeBatches{0}; bool decodeDd{false}, decodePre{false};
    uint32_t decodeSub{0}, decodeZ{0}, decLast{0};               // the GPU-driven job in progress: next sub-draw, next slice; the last share (1 classic, 2 GPU-driven)
    Buf jobCost; std::vector<uint32_t> jobCostCpu; bool costsPending{false};   // each static job's cost (64-triangle-instance units, the decode's pass 6)
    double decRate{4e3}, decUsed{0};                             // decode throughput (units per GPU ms, adaptive) and the last present's units   // the static decode in progress (batches over presents)   // (static build stage timing: submit to fence, polled at presents)                                        // a retired scene's triangle/record/BLAS buffers, reused by the next rebuild
    VkCommandBuffer scb{}; VkFence sfence{};
    int staticStage{0};   // 0 idle, 1 decode submitted, 2 BLAS submitted, 3 sort by place submitted (4: building the pieces, within a present)
    Buf staticJobs, staticPages, staticCounter, staticScratch, dedupe;
    Buf terrainCov;   // the static decode's terrain coverage: the finest cell scale over each texel (4 terrains x 512 x 512, decode pass 7)
    Buf sortTris, sortRecs, sortCells;   // the static sort by place: its destination (swapped with the decode's output each rebuild) and cell counts
    VkDescriptorSet staticDecodeSet{};
    std::vector<Job> staticJobList;
    uint32_t staticMaxSub{1};
    std::chrono::steady_clock::time_point lastStatic{};
    Buf cbvTable;   // 8192 x uint64
    uint64_t passAddr{0}, instAddr{0};
    uint32_t instCap{0}, warmFrames{0};
    uint32_t shOff{0}, pssmOff{0}, sunDirOff{UINT32_MAX}, sunRadOff{UINT32_MAX};
    std::vector<uint64_t> pages;
    std::vector<VkImageView> heightViews;
    VkDescriptorSet bindlessSet{}; VkDescriptorSetLayout bindlessLayout{}; uint32_t bindlessMoves{0}, bindlessOtherLayout{0};
    float ks[3]{ 0.0f, 0.0f, 0.0f }, ka[3]{ 1000.0f, 1000.0f, 1000.0f };   // per unit of exposure (see solveCalibration)
    double sBB{0}, sBH{0}, sAA{0}, sAB{0}, sAH{0}, wA{0}, wS{0};   // calibration sums (decaying): shadowed B*B, B*H; lit A*A, A*B, A*H
    uint32_t mode{0};
    std::vector<Job> dynJobList;
    std::vector<uint64_t> dynIds;                                 // jobIds of dynJobList
    std::vector<uint8_t> dynMain;                                 // the view each was numbered in: 1 main, 2 no camera constants (shadow passes), 3 other
    uint32_t copies{0}, nRefit{0}, nBuild{0};
    uint64_t flushed{0}, inFrameDraws{0}; uint32_t selCalls{0};
    std::array<uint32_t, 4> emisOff{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};   // exposure/emissive fields of the pass constants
    std::vector<uint64_t> cbvCpu;                                 // CPU copy of the CBV table (material CBV index -> address)
    std::vector<VkBuffer> cbvBufs;                                // the buffers it points into
    uint32_t cbvRefreshed{0}, cbvRebuilds{0};
    float calExposure{0}, calShDc{0};
    std::vector<float> chkSky, chkSun, chkTer; std::array<std::vector<float>, 16> chkKind; float terScale{1.0f};   // accuracy check: lit pixel / Z12RAYS's model (sky-lit hits, sun-dominated hits)
    double locAA{0}, locAB{0}; uint32_t locN{0};                  // local-light check (logged, then reset)
    std::vector<float> locRatio, locLum, emisRatio;
    std::array<std::vector<float>, 16> locKind;
    uint32_t texCount{0};                                         // descriptors in the game's bindless texture array (set 5 binding 73)
    uint64_t lightAddr{0}, lightBytes{0};                         // the main view's clustered light list (ClusterLight, 160 B each)
    uint64_t sunDataAddr{0}, sunDataBytes{0}; uint32_t sunIdOff{UINT32_MAX};   // its forward light buffer (LightData, 64 B) + offset of sunLightId
    // ray-traced ambient occlusion: replaces XeGTAO's main pass (CSGTAOHigh), bent-normal and visibility-only variants
    std::vector<VkPipeline> aoGamePipes; std::vector<uint8_t> aoGameBent;
    std::vector<VkPipeline> aoPipes; std::vector<VkPipelineLayout> aoLayouts;   // per GTAO pipeline (same order)
    VkDescriptorSet lastPassSet{}; uint32_t passSetChanges{0}, passSetCams{0};
    bool fullPending{false}; uint32_t fullSince{0};
    uint32_t passFrame{UINT32_MAX}, cullFrame{UINT32_MAX}, snapDropped{0};   // frame of the last refresh of the main pass constants / the light list (per-frame buffers: never use older ones)                 // capture filter: a full frame requested for the static plan
    std::unordered_map<VkPipeline, uint8_t> pipeClass;
    uint32_t aoFirst{0}, aoSecond{0}, aoSameCb{0}, aoBinds{0}; double aoMs{0}; uint32_t aoN{0};
    float aoRadius{1.5f}; uint32_t aoRays{2}; bool aoOn{true}; bool timing{true}; uint32_t remOff{UINT32_MAX}; float aoDbg[16]{}; uint32_t hitDbg[10]{}, matDbg[8]{}, stackDbg[49]{}; float sssrInfo[16]{}; float giDbg[16]{}; uint32_t litViewDbg[28]{}; VkCommandBuffer lastSssrCb{}, lastAoCb{}; uint32_t passChanges{0}; uint64_t lastPass{0};
    std::vector<VkPipeline> shadeGamePipes;                       // the clustered light shading pass (cluster_shade.cs): bounce light goes into its lightinfo
    std::vector<VkPipeline> shadePipes; std::vector<VkPipelineLayout> shadeLayouts;   // Z12RAYS's (the game's + bounce light)
    std::vector<VkPipeline> sunGamePipes; std::vector<uint8_t> sunGamePcss;   // the sun shadow mask pass (sunShadowMask.cs; with / without the PCSS radius output)
    std::vector<VkPipeline> sunPipes; std::vector<VkPipelineLayout> sunLayouts;   // Z12RAYS's ray-traced sun shadows
    std::vector<VkPipeline> fogGamePipes, fogPipes; std::vector<VkPipelineLayout> fogLayouts;   // the fog pass (postFx/fog.cs) and Z12RAYS's ray-traced fog lighting
    bool fogOn{false}; uint32_t fogBinds{0};
    std::vector<VkPipeline> meterGamePipes, meterPipes; std::vector<VkPipelineLayout> meterLayouts;   // the auto-exposure histogram (postFx/hdr/localExposureHistogram.cs) and Z12RAYS's fixation-weighted metering
    bool meterOn{false};
    std::vector<VkPipeline> expGamePipes, expPipes; std::vector<VkPipelineLayout> expLayouts;   // the global exposure (postFx/hdr/localExposureGlobalExposure.cs) and Z12RAYS's with the night bias
    bool expOn{false}; float expDbg[8]{}, skyDbg[12]{};
    bool ssMode{false};
    int64_t failedAtNs{0}; uint32_t failPoll{0};   // (a failed start: retried once the in-game switch is turned on after it)
    uint32_t statSwapFrame{0};   // frame the static scene last changed (load, teleport, rebuild)
    float sunSharePrev{-1}; uint32_t sunFlickers{0}; std::chrono::steady_clock::time_point sunFlickerLog{};   // whole-screen sun flicker watch   // the in-game switch (z12rays_rt_mode.txt "0"): the game's own screen-space passes, the RT scene kept built (instant back)
    std::array<uint64_t, 4> passCands{}; uint32_t passCandN{0}, w2sOff{UINT32_MAX};   // this frame's camera constants, most colour draws first
    uint32_t lastCamRefresh{UINT32_MAX}, camRefreshes{0}, lastAoFrame{UINT32_MAX};   // (refreshCams: the frame it ran, how often it changed the cameras; the frame of lastAoCb)
    uint32_t viewFrames{0}, viewNotFirst{0}, viewNone{0}; float viewWorstErr{0};      // the sun pass's view check (z12raysPassForView), per log period
    std::vector<VkPipeline> tmGamePipes, tmPipes; std::vector<VkPipelineLayout> tmLayouts; std::vector<uint8_t> tmGameHdr;   // the HDR combine pass (postFx/hdr/combinePass.cs; SDR / HDR output builds) and Z12RAYS's local adaptation
    bool tmOn{false}; float tmDbg[28]{}, expSet[28]{};
    // the sun blocker recorder (z12rays_rt_sunshadow.hlsl sunRecord, samples buffer +512): worst since the last status line
    struct SunRec { float edge{-1}, t{0}; uint32_t prim{0}, pix{0}; uint32_t rec[4]{}; float corners[8]{}; };
    SunRec sunRecDyn, sunRecSta; uint64_t sunRecBlocked{0}, sunRecTraced{0}, sunRecBigDyn{0}, sunRecSky{0}, sunRecSteps{0}, sunRecCls[4]{}; uint32_t sunRecFrames{0};
    std::chrono::steady_clock::time_point sunRecLast{};
    // the black box: one row per finished frame, the last kTeleRows (~20 s); written to <cache>/../z12rays-debug/<time>/ on request
    // (the file <cache>/../z12rays-debug/request exists) or on an anomaly (30 s apart)
    struct Tele { double ms; uint32_t frame; float exposure, skyDc; uint32_t traced, blocked, bigDyn, sky; float edgeDyn, edgeSta, tDyn, tSta;
        uint32_t dynTris, dynJobs, texVersion, bindlessMoves, adopted; float sunShare, sunFar; };
    static constexpr size_t kTeleRows{1200};
    std::vector<Tele> tele; size_t teleNext{0}; std::chrono::steady_clock::time_point teleT0{std::chrono::steady_clock::now()}, teleLastDump{}, telePoll{};
    std::string teleReason, teleLastDir, liveConfig; uint32_t panelDebug{0};
    float liveGpu[7]{};   // the last 5 s's GPU ms per frame for the in-game menu: dynamic decode, dynamic BLAS, TLAS, kernel, AO, sun shadow mask, cluster shade   // (panelDebug: debug view bits the in-game panel asks for)
    uint32_t sunBinds{0}, sunFirst{0}, sunAfterBuild{0}; bool sunOn{false};
    VkImage giImg[2]{}; VkDeviceMemory giMem[2]{}; VkImageView giView[2]{}; bool giReady{false}, giOn{false}, giClearPending{false}; uint32_t shadeBinds{0};   // bounce light, quarter resolution (ping-pong)
    uint32_t shadeAfterBuild{0}, shadeBeforeBuild{0}; VkCommandBuffer lastShadeCb{}; uint32_t shadeSameCbAsAo{0};
    // the game's GTAO upsample (gtao_upsample.cs): observed; its output is the final AO the material pass reads (own lighting:
    // cluster_shade reads it to take the game's sky light out of the light info). It writes two images in turn (this frame's,
    // and last frame's as its history): both are bound (slots kCookieSlot - 2, - 3), and each cluster_shade dispatch tells
    // the kernel which one the upsample just wrote (frame constant 428)
    std::vector<VkPipeline> aoUpPipes; Bind aoUpOut; VkImageView aoViews[2]{}, aoCur{}; uint32_t aoViewNext{0}; VkCommandBuffer aoUpCb{};
    // its screen velocity input (g_srcVelocity: camera and moving objects, last uv - this uv): bound at kCookieSlot - 4 for the
    // bounce light's history (frame constant 476: 1 when bound and seen in the last frames)
    Bind aoUpVel; VkImageView velView{}; uint32_t velFrame{0}, velChanges{0};
    uint32_t velW{0}, velH{0}, velMip{0}, aoW{0}, aoH{0}; int velFmt{0};
    std::chrono::steady_clock::time_point giLastT{}; double giDt{0}; float giShare{1.0f};
    uint64_t aoScrRays{0}, aoScrBvh{0}, aoScrWaves{0}, aoScrWavesBvh{0};   // (AO screen lane debug: sampled rays, BVH fallbacks since the last status line)   // (rendered frame interval average; bounce light texels traced per frame)   // (the velocity view's mip extent and format, the final AO's extent: status line)
    // game pipelines created after init (the game rebuilds some passes' pipelines when a graphics setting changes): adopted by
    // their shader hash into the list of the pass they belong to, with that pass's replacement (adoptNewPipes)
    std::unordered_map<uint64_t, uint32_t> passMask;                 // compute shader hash -> the passes (bits) it belongs to
    std::map<std::pair<uint64_t, uint8_t>, uint32_t> passRep;        // {hash, pass} -> index of a pipeline of it in that pass's list
    std::map<std::pair<uint64_t, uint8_t>, std::vector<uint32_t>> passSig;   // {hash, pass} -> how that pipeline's layout binds (layoutSig)
    std::unordered_set<VkPipeline> classified; uint64_t pipesSeen{0}; uint32_t adoptFrame{0}, adopted{0};
    uint64_t evSeq{0}, aoUpSeq{0}, shadeSeq{0}; uint32_t aoUpN{0}, aoFinalChanges{0}, aoFinalFrame{UINT32_MAX}, shadeAfterUp{0}, shadeBeforeUp{0}, shadeSameCbAsUp{0};
    std::vector<VkPipeline> resolveGamePipes, resolvePipes;        // SSSR temporal resolve: the game's, Z12RAYS's (short history on near-mirror pixels)
    std::vector<VkPipeline> cullPipes;                            // the game's clustered light culling (observed for the live light count)
    Bind cullCb, cullLights; uint32_t cullCountOff{UINT32_MAX};
    Buf lightCount;                                               // [0]: lightCount of the last culling dispatch (GPU copy)
    Buf cache; bool cacheCleared{false};                          // world light cache (kCacheEntries x 32 B), cleared on the GPU once
    uint64_t cullLightAddr{0}, cullLightBytes{0}; uint32_t cullSeen{0}, cullFail{0}, cullMismatch{0}, lightPasses{0};
    // the game's GPU culling of its persistent instance registry (gpuCullScatter, gpuCullFinalize): observed for the registry's
    // buffers; the static scene culls the registry itself into mirrors of the culling outputs (z12rays_rt_cull.comp)
    struct GpuCull {
        struct In { uint64_t addr{0}; VkDeviceSize bytes{0}; };
        std::vector<VkPipeline> scatterPipes, finalizePipes;
        Bind view, cullData, lodGroups, groupStaticBase, shapeInfos, records;    // scatter's bindings
        Bind batchFirstCmd, drawMeta, drawCmds, batchCount, cmds, meta;          // finalize's
        uint32_t offInstances{UINT32_MAX}, offGroups{UINT32_MAX}, offCmds{UINT32_MAX}, offBatches{UINT32_MAX}, offDistAdjust{UINT32_MAX}, offShadowPass{UINT32_MAX}, offCamPos{UINT32_MAX}, offPixelSize{UINT32_MAX};
        In inCullData, inShapeInfos, inLodGroups, inGroupBase, inDrawCmds, inDrawMeta, inBatchFirst;
        std::unordered_set<VkBuffer> recordBufs, cmdBufs, metaBufs, countBufs;   // the views' output buffers (the game rotates a few)
        VkDeviceSize recordBytes{0}, cmdBytes{0}, metaBytes{0}, countBytes{0};     // the largest of each
        VkDeviceSize recordOff{0}, cmdOff{0}, metaOff{0}, countOff{0};             // the bindings' offsets in them
        bool offsetsDiffer{false};                                                // (the rotating sets disagree: no mirrors)
        Buf outRecords, outCmds, outMeta, outBatchCount, groupWrite, views, args; // mirrors, scratch, the views' constants, kernel arguments
        uint32_t viewCopies{0}, viewFrame{UINT32_MAX}, viewsCopied{0};
        bool planned{false};                                                      // the planned static scene reads the mirrors
        uint32_t scatterSeen{0}, finalizeSeen{0}, mirrored{0}, deduped{0}, unmirrored{0};
    } gc;
    std::array<VkImageView, 8> cookieViews{};                     // the game's light cookie textures (slots kCookieSlot..)
    VkImageView cloudView{};                                      // the cloud shadow cookie (slot kCookieSlot - 1)
    VkImageView litView{}, litDepthView{};                        // the SSSR pass's last-frame HDR scene and its depth (set 6 bindings 11, 12)
    Bind litBind, litDepthBind; uint32_t litTryFrame{UINT32_MAX}; uint32_t litChanges{0}, litFrame{UINT32_MAX};
    uint32_t cloudExtOff{UINT32_MAX}, cloudBiasOff{UINT32_MAX};   // its half extent and snap bias in the pass constants
    bool lightsEnabled{true};                                     // rt_local_lights (default on)
    uint32_t sceneSet1Has{0};                                     // the SSSR layout's set 1 has: bit 0 binding 59 (lights), bit 1 binding 64 (cookies)
    Buf lightDump; int lightDumpState{0}; uint32_t lightDumpFrame{0};   // debug: rt_dump_lights=1 copies the light list to ~/.cache/z12rays-rt/lights.bin
    std::vector<uint64_t> selIds; std::unordered_set<uint64_t> selSet;   // the current dynamic selection (sticky)
    uint32_t selAge{0}, selN{0}, selMissing{0}, selNear{0}, selAbsent{0}, selSubst{0}, selKept{0};
    std::vector<uint32_t> selSeen;   // (per selected object: the last frame it was drawn)
    std::string absDbg, viewDbg; uint32_t absDbgN{0};   // (rt_debug_jobs: per frame, the selection's absent objects and why, logged in runs of 16 frames)
    std::vector<Job> selJobs;                                           // dynamic draws dropped as copies from other views (last frame)
    uint32_t dynMaxSub{1};
    struct Track {
        std::array<float, 3> pos; uint32_t firstSeen, lastMoved, lastSeen;
        uint32_t stillNeed{kStillFrames};   // frames it must stay still to join the static scene (x4 each time it moves out of it again)
        bool still(uint32_t now) const { return now - lastMoved > stillNeed && now - firstSeen > stillNeed; }
    };
    std::unordered_map<uint64_t, Track> track;                    // movement of every dynamic candidate
    std::unordered_set<uint64_t> propsInScene, snapProps;         // still "dynamic" objects inside the live / planned static scene
    std::unordered_set<uint64_t> missedProps;                     // still at the last plan but not baked (near the camera / not drawn in its frame): no replan for them
    uint32_t snapFrame{0};                                        // frame the planned static scene's snapshot was taken
    bool planCull{true};                                          // the planned static scene's rt_static_cull
    bool planCarry{true};                                         // the planned static scene's rt_static_carry
    float planRadius{0};                                          // the planned static scene's radius (sceneRadius() when planned)
    float radiusFit{0};                                           // a radius the static scene fits in after a plan overflowed it (0: rt_static_radius)
    bool fitReplan{false};                                        // the decode found the scene full: replan with radiusFit when it swaps in
    float planConfigRadius{0};                                    // rt_static_radius when planned (a change replans; radiusFit's growth waits for the next plan)
    bool staticDirty{false};                                      // a prop in the static scene started moving
    uint32_t pendingProps{0};
    std::array<float, 3> staticEye{}, planEye{};
    std::array<float, 3> eye{}; bool haveEye{false};
    VkBuffer camBuf{}; VkDeviceSize camOff{0}; uint32_t eyeOff{UINT32_MAX};
    std::chrono::steady_clock::time_point lastLog{};
    double cpuMs{0}, buildMs{0}, prepMs{0}, idsMs{0}, planMs{0}, selMs{0}, staticJobsMs{0}; uint32_t cpuN{0};
    VkQueryPool qp{}; double tsPeriod{1}; double gpuSeg[4]{}; uint32_t gpuN{0}; double sunMs{0}, shadeMs{0}; uint32_t sunN{0}, shadeN{0}; uint32_t tsMark[4]{~0u, ~0u, ~0u, ~0u};   // (frame each of those 4 timestamps was last written: once per frame, no re-write without reset)   // per slot: 5 timestamps (start, decoded, BLAS, TLAS, kernel)
    PFN_vkCmdWriteTimestamp ts{}; PFN_vkCmdResetQueryPool qreset{};
    PFN_vkCmdFillBuffer fill{};
    PFN_vkCmdCopyBuffer copy{};
    // snapshot of the per-frame inputs of the static jobs, taken inside the game's frame (consistent), decoded later
    struct Region { VkBuffer src; VkDeviceSize srcOff, size, dstOff; };
    std::vector<Region> snapRegions;
    std::vector<Job> snapJobs;
    std::vector<uint64_t> snapPages;
    std::vector<VkImageView> snapHeights;
    uint32_t snapMaxSub{1};
    Buf snapBuf, snapFlag;
    std::vector<VkImageView> snapTex;    // texture slots of the snapshot's classic/terrain jobs (slot 0: fallback)
    std::vector<uint32_t> snapRemap;     // 32 slots per classic job
    std::vector<VkImageView> texViews;   // live (swapped in with the static scene)
    std::vector<TexSrc> texSrcs, snapTexSrcs;   // where each slot's view came from (live, planned)
    std::vector<VkFormat> texFmts, snapTexFmts; // and its format (a view read again must have the same)
    std::vector<VkImage> texImgs, snapTexImgs;  // and its image (else another live view of that image)
    std::vector<std::vector<uint32_t>> slotUsers;   // the live remap buffer's entries per slot (a lost slot's point at slot 0: none)
    uint32_t texWhy[6]{};                       // (lost slots not read again, why: no source, set gone, key gone, view gone, other format; [5] from the image)
    Buf remapBuf, nextRemap;
    uint32_t texVersion{0}, texLost{0}, texRelinked{0};   // (since the last status line: classic texture views the game destroyed; read again from their sets)
    int snapState{0};   // 0 idle, 1 copy wanted in the next game frame, 2 copy recorded (waiting for the flag)
    uint32_t snapTag{0};
    uint32_t snapStateFrame{0}, snapTimeouts{0};                  // frame the snapshot state last changed; plans dropped for never completing
    // road surfaces carried between static scenes (Carry): the live scene's, the planned scene's (live when it swaps in), the
    // planned scene's copies of their per-frame inputs from the live scene's snapshot (snapCarrySrc), the heightmaps of the level
    // they belong to (none left: another level, the carried set is dropped)
    std::vector<Carry> carry, snapCarry;
    std::vector<VkBufferCopy> snapCarryCopies; VkBuffer snapCarrySrc{};
    std::vector<VkImageView> carryHeights, snapCarryHeights;
    uint32_t carried{0}, carryHeld{0}, carryGone{0}, carryFar{0};   // (the last plan: carried over, held (rt_static_carry 0), buffers gone, out of range)
    std::unordered_set<uint64_t> carryKeys;                         // (the live scene's road keys: r.carry's)
    std::vector<double> snapOrderVals;                              // the planned scene's road orders before renumbering (rank k -> k x kOrderStep)
    uint32_t statGen{0};                                            // static scenes swapped in so far
    // the road layer (RoadPiece)
    std::vector<RoadPiece> road;                                    // the pool
    std::unordered_set<uint64_t> roadKeys;
    std::vector<RoadPool> roadPools;                                // input buffers by generation (the last takes new pieces)
    uint32_t roadGen{0}, roadPlanGen{0}; bool roadPlanned{false};   // the generation new pieces go to; the newest the planned scene carries
    std::map<std::pair<VkBuffer, VkBuffer>, std::vector<VkBufferCopy>> roadPend;   // (game buffer, pool buffer) -> copies in the next game frame
    std::vector<std::pair<VkBuffer, std::vector<VkBufferCopy>>> snapRoadCopies;   // the plan's copies of carried pool pieces' inputs (pool -> snapshot)
    Buf roadFlag; uint32_t roadTag{0}, roadTagDone{0};             // (copy batches: the flag holds the last one done)
    As roadBlas[2]; Buf roadScratch, roadJobs, roadCounter, roadPages; VkDescriptorSet roadDecodeSet{}; VkCommandBuffer rcb{}; VkFence rfence{};
    int roadLive{-1}, roadBuilding{-1};                             // the half (and its BLAS) in the TLAS; the one being built
    uint32_t roadLiveTris{0}, roadLivePieces{0}, roadBuildTris{0}, roadBuildPieces{0}, roadBuildGen{0};
    uint32_t roadBusyUntil[2]{};                                    // (frames in flight may still trace a half that left the TLAS)
    uint32_t roadRemapBase{UINT32_MAX};                             // the remap buffer's road halves (kRoadRemapSets x 32 entries each)
    uint32_t roadLastCapture{0}, roadLastBuild{0};
    bool roadDirty{false};
    uint32_t roadCaptured{0}, roadBuilds{0}, roadStale{0}, roadDropped{0}, roadNoTex{0};   // (since the last status line)
    // (rt_status_log) road captures whose frame the core put in GPU order (Core::orderSorted), against the same frame in arrival
    // order: compared, with another layering order, piece pairs the other way round, pieces; the core's counters at the last line
    uint32_t roadOrdChecks{0}, roadOrdDiffer{0}; uint64_t roadOrdPairs{0}, roadOrdPieces{0};
    // (the same) each capture's layering order against the last capture's, in GPU and in arrival order: piece pairs the other
    // way round, pairs compared; the last capture's orders
    uint64_t roadStabGpu{0}, roadStabArr{0}, roadStabPairs{0};
    std::vector<uint64_t> roadPrevGpu, roadPrevArr;
    // (the same, by view) the main pass's order against the last capture's; the other passes' orders against the main one;
    // pieces only other passes drew, those that moved between main and other passes since the last capture; passes; a flipped
    // pair of the whole sequence. Always: known orders a road capture / a plan met, and those it overturned (orderAnchors)
    uint64_t roadMainFlip{0}, roadMainPairs{0}, roadCrossFlip{0}, roadCrossPairs{0}, roadSideOnly{0}, roadSideChange{0}, roadPassN{0};
    std::vector<uint64_t> roadPrevMain;
    std::unordered_set<uint64_t> roadPrevMainSet, roadPrevSide;
    std::string roadFlipSample;
    uint64_t roadKnownN{0}, roadContra{0}, planKnownN{0}, planContra{0};
    // (the same) flipped pairs whose pieces share their material (look the same either way): main against the last capture,
    // other passes against main, the whole sequence against the last capture; overturned known orders: a tie with another
    // known piece's, a piece only other passes drew, a main pass piece. Each piece's material (persists across captures)
    uint64_t roadMainSame{0}, roadCrossSame{0}, roadWholeSame{0}, roadContraTie{0}, roadContraSide{0}, roadContraMain{0};
    // (the same) plans: the stored road order against the last plan's (pieces in both, in stored order): pairs the other way
    // round, of them between different materials, pairs compared; known pieces only other passes drew that kept their orders
    uint64_t planFlip{0}, planFlipDiff{0}, planFlipPairs{0}, planKeptSide{0};
    std::vector<uint64_t> planPrevOrder;
    std::unordered_map<uint64_t, uint64_t> roadMatOf;
    std::array<uint64_t, 5> ordLast{};
    uint64_t ordSorts{0}, ordMoved{0}, ordSortUs{0};   // (since the last status line) sortDraws: frames sorted, draws moved, time
    Buf roadPos; std::vector<uint64_t> roadBuildKeys;   // (the last build's pieces' sample points, read back; their keys by job)
    VkQueryPool rqp{}; double roadMsMax{0}, roadMsSum{0}, roadDecMs{0}; uint32_t roadMsN{0};   // its builds' GPU time (decode + BLAS; the decode's part)
};
extern R r;   // (lifetime.cpp)
// the static scene's radius: rt_static_radius, or less while the scene would not fit in it (radiusFit: a plan overflowed the
// triangle buffers, and the decode keeps what fits in its order, the road pieces carried from earlier plans last)
inline float sceneRadius() { return r.radiusFit > 0.0f ? std::min(r.radiusFit, g.staticRadius) : g.staticRadius; }

extern VkImageView g_fillView;   // (gpu.cpp)

constexpr uint32_t kCullViews{32};   // view constants copied per frame at most (512 B each)

// z12rays_rt_cull.comp's arguments (its Args block: same layout)
struct CullArgs {
    uint64_t cullData, shapeInfos, lodGroups, groupStaticBase, drawCmds, drawMeta, batchFirstCmd, views;
    uint64_t records, cmds, meta, batchCount, groupWrite;
    float eyeX, eyeY, eyeZ, radius;
    uint32_t instanceCap, shapeCap, groupCap, cmdCap;
    uint32_t batchCap, recordCap, outCmdCap, viewCount;
    uint32_t offInstances, offGroups, offCmds, offBatches;
    uint32_t offDistAdjust, offShadowPass, offCamPos, viewEye;   // viewEye: cull around the main view's camera (Z12RAYS's eye not known yet)
    uint32_t offPixelSize, pad0, pad1, pad2;
};
static_assert(sizeof(CullArgs) == 200);

// (the static build's CPU work at the present, by part: logged with a long step)
struct StepClock { const char* name[16]{}; double ms[16]{}; int n{0}; std::chrono::steady_clock::time_point t; };
extern StepClock g_sc;   // (static_scene.cpp)

// ---------------------------------------------------------------- functions shared between the module's files

// gpu.cpp
uint32_t memType(Host* h, uint32_t bits, VkMemoryPropertyFlags want, VkMemoryPropertyFlags avoid = 0);   // (the first type with want and none of avoid)
bool makeBuf(Host* h, Buf& b, VkDeviceSize size, VkBufferUsageFlags extra = 0, bool deviceOnly = false, bool readback = false);
bool initGpu(Host* h);
void freeBuf(Host* h, Buf& b);
void freeGpu(Host* h);
void freeAs(Host* h, As& a);
void writeDecodeSet(Host* h, VkDescriptorSet set, Buf& jobs, Buf& pages, Buf& counter, Buf& tris, Buf& recs, const std::vector<VkImageView>& hv, Buf* dedupe = nullptr, Buf* img = nullptr);
void barrier(Host* h, VkCommandBuffer cb, VkPipelineStageFlags2 srcS, VkAccessFlags2 srcA, VkPipelineStageFlags2 dstS, VkAccessFlags2 dstA);
VkDeviceAddress bufAddress(Host* h, const Buf& b);
VkDeviceAddress asAddress(Host* h, const As& a);
bool createAs(Host* h, VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR& geo, uint32_t maxPrims, VkBuildAccelerationStructureFlagsKHR flags,
              As& out, Buf& scratch);
VkAccelerationStructureGeometryKHR triGeometry(Host* h, const Buf& tris, uint32_t count, uint32_t first = 0);
VkAccelerationStructureGeometryKHR instGeometry(Host* h, const Buf& inst);
void recordBuild(Host* h, VkCommandBuffer cb, VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR& geo, uint32_t prims,
                 VkBuildAccelerationStructureFlagsKHR flags, As& as, Buf& scratch, bool update = false);

// spirv.cpp
VsInfo analyse(const std::string& path);
FsInfo analyseFs(const std::string& path);
bool analyseCull(const std::string& path, Bind& cbOut, Bind& lightsOut, uint32_t& countOff);
int analyseGpuCull(const std::string& path);
bool analyseShade(const std::string& path);
int analyseSunMask(const std::string& path);
bool analyseFog(const std::string& path);
bool analyseMeter(const std::string& path);
bool analyseExposure(const std::string& path, const std::string& ours);
std::unordered_set<uint32_t> spvFloatConstants(const std::vector<uint32_t>& w);
std::vector<uint32_t> spvWords(const std::string& path);
int analyseTonemap(const std::string& path, const std::unordered_set<uint32_t>& hdrOnly);
bool analysePrefilter(const std::string& path, Bind& src);
Bind analyseCopyFs(const std::string& path);
bool analyseResolve(const std::string& path);
int analyseAo(const std::string& path);
Bind spvBinding(const std::string& path, const char* name);

// jobs.cpp
uint64_t resolve(Core& c, const Draw& dr, Bind b, uint32_t element, uint32_t* failures, VkBuffer* outBuf = nullptr, VkDeviceSize* remain = nullptr);
VkImageView resolveImage(Core& c, const Draw& dr, Bind b, uint32_t element);
TexSrc imageSource(Core& c, const Draw& dr, Bind b, uint32_t element, Bind mat);
// the view a lost texture's source holds now (c.mu held): its set's, any format while that set still holds the material (else
// the same format); its material's new set's when the game freed the old (with idx; src then points there); none
VkImageView relinkView(Core& c, TexSrc& src, VkFormat fmt, MatIndex* idx = nullptr);
JobSet buildJobs(Core& c, const std::vector<Draw>& draws, bool dynamicOnly, bool roadsOnly = false);
void sortDraws(std::vector<Draw>& draws);   // (a finished frame's draws in the order the GPU ran them: Draw::cb, idx)
// the frame's cameras from its draws so far, as buildJobs votes (colour draws and camera hints): pass constant address ->
// draws, and each one's buffer and offset, and its forward light buffer (address, bytes) when found. (c.mu held)
struct CamVotes { std::map<uint64_t, uint32_t> cams; std::map<uint64_t, std::pair<VkBuffer, VkDeviceSize>> src; std::map<uint64_t, std::pair<uint64_t, uint64_t>> sunData; };
CamVotes frameCamVotes(Core& c, const std::vector<Draw>& draws);   // (roadsOnly: road decal draws only, with sources)
uint64_t fnvHash(const void* p, size_t n);
uint64_t jobIdentity(const Job& j);
std::vector<uint64_t> jobIds(const JobSet& js, uint64_t mainCam, uint32_t* copies, std::vector<uint8_t>* fromMain = nullptr);
std::vector<VkImageView> terrainViews(const JobSet& js);

// passes.cpp
void beforeSun(Host* h, VkCommandBuffer cb);
void beforeFog(Host* h, VkCommandBuffer cb);
void atSunDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
void afterSun(Host* h, VkCommandBuffer cb);
void atShadeDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
void atAoUpDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
void beforeShade(Host* h, VkCommandBuffer cb);
void afterShade(Host* h, VkCommandBuffer cb);
void beforeAo(Host* h, VkCommandBuffer cb);
void afterAo(Host* h, VkCommandBuffer cb);
void afterSssr(Host* h, VkCommandBuffer cb);
void beforeSssr(Host* h, VkCommandBuffer cb);
std::pair<VkPipelineLayout, VkPipeline> pipeOnGameLayout(Host* h, VkPipeline gamePipe, const char* file, const char* entry);
void atSssrDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
VkDescriptorSet fwdSet6(Host* h, VkCommandBuffer cb, uint32_t kind);

// cubemap.cpp
void atCubeDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
void setupCube(Host* h, VkImage img);

// cull.cpp
void atCullDispatch(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
void atGpuCullScatter(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
void atGpuCullFinalize(Host* h, VkCommandBuffer cb, const BoundSet* sets8);
bool prepareStaticCull(Host* h);

// static_scene.cpp
void freeScene(Host* h, StaticScene& s);
void recycleScene(Host* h, StaticScene& s, StaticScene& spare);
bool planSnapshot(Host* h, const JobSet& js, const std::vector<uint64_t>& ids);
void staticStep(Host* h, bool start);

// road_layer.cpp
uint64_t roadKey(const Job& j);   // (a road decal job's geometry: the same piece drawn again)
std::vector<size_t> roadSequence(const JobSet& js, RoadSeqDiag* diag = nullptr);   // (a frame's road pieces in the game's layering order: job indices, one per piece)
std::vector<char> orderAnchors(const std::vector<double>& v, const std::vector<char>& has, const std::vector<double>& w);   // (road_layer.cpp)
std::vector<double> anchorWeights(const std::vector<uint64_t>& seqKeys, const RoadSeqDiag& dg);   // (road_layer.cpp)
void roadCapture(Host* h, std::vector<Draw>& draws);
void roadCopies(Host* h, VkCommandBuffer cb);
void roadStep(Host* h);
void roadSwap(Host* h);
void roadClear(Host* h);
void roadFree(Host* h);
bool roadInstance(Host* h, VkAccelerationStructureInstanceKHR& in);

// dynamic_scene.cpp
void absorbJobSet(Host* h, const JobSet& js, bool full);
void selectDynamic(Host* h, Slot& s);
void refreshCams(Host* h, Slot& s);

// calibration.cpp
void solveCalibration(Host* h, Slot& s);

// frame.cpp
void writeSlotConstants(Host* h, Slot& s);
void teleMaybeDump(Host* h);
void recordFrameBuild(Host* h, VkCommandBuffer cb, Slot& s);
void reflectFrame(Host* h, bool enabled, uint32_t mode, float staticPeriodS);

// lifetime.cpp
bool reflectInit(Host* h);
void reflectInitStart(Host* h);
int reflectInitState();   // 0 none, 1 running (the worker), 2 succeeded, 3 failed (not yet taken by reflectInitFinish)
bool reflectInitFinish(Host* h, bool wait);
VkResult createComputePipe(Host* h, const VkComputePipelineCreateInfo& ci, VkPipeline* out);
void adoptNewPipes(Host* h);
bool livePipe(Core& c, VkPipeline p, uint8_t pass);
void updateCbvTable(Host* h);
bool cbvTableAlive(Core& c);
void reflectStop(Host* h);
void reflectShutdown(Host* h);

// offline_capture.cpp
void process(Host* h);

}   // namespace z12rays::rtmod
