// The RT core, part of the layer: on the game's device (rt_prepare=1, at game start)
//   - every buffer the game creates gets SHADER_DEVICE_ADDRESS | AS_BUILD_INPUT_READ_ONLY | TRANSFER_SRC usage and every
//     allocation the DEVICE_ADDRESS flag, so its geometry can feed acceleration structures without copies;
//   - buffers, images and views, descriptor set layouts, descriptor sets, update templates, shader modules (hash + SPIR-V
//     saved to ~/.cache/z12rays-rt/spv), pipelines and the draws recorded in command buffers are tracked;
//   - compute pipelines the module names are substituted at bind and dispatch time (Substitute), and forward graphics
//     pipelines get ray-traced replacements (GfxSub, compiled on background threads).
// rt_module=1 (live) loads libz12rays-rt.so from the layer's folder and calls it on every present; the module is reloaded when the
// file changes.
//
// The module is built from the same headers (C++ ABI, same compiler): it reads these structures directly under `mu`.
// kAbi below names this contract (and DeviceData's, dispatch.hpp): bump it on any change to either.
#pragma once
#include "dispatch.hpp"
#include "z12raysdefs.hpp"
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace z12rays::rt {

struct BufferInfo { VkDeviceSize size{}; VkBufferUsageFlags usage{}; VkDeviceAddress addr{}; };
struct LayoutBinding { uint32_t binding; VkDescriptorType type; uint32_t count; };
struct BufRange { VkBuffer buffer{}; VkDeviceSize offset{}; VkDeviceSize range{}; };
struct SetInfo {   // key: binding << 16 | element
    VkDescriptorSetLayout layout{}; VkDescriptorPool pool{};
    std::unordered_map<uint32_t, BufRange> bufs;
    std::unordered_map<uint32_t, VkImageView> imgs;   // sampled / storage / combined image descriptors
};
struct ImageInfo { VkExtent3D extent{}; VkFormat format{}; uint32_t mips{}, layers{}; VkImageUsageFlags usage{}; VkImageCreateFlags flags{}; };
struct ViewInfo { VkImage image{}; VkFormat format{}; VkImageViewType type{}; uint32_t baseMip{}, baseLayer{}, layers{}; };
struct VertexAttr { uint32_t location, binding; VkFormat format; uint32_t offset; };
struct VertexBinding { uint32_t binding, stride; VkVertexInputRate rate; };
struct TemplateInfo {
    std::vector<VkDescriptorUpdateTemplateEntry> entries;
    VkDescriptorUpdateTemplateType type{};
    VkDescriptorSetLayout layout{};
};
struct PipeInfo { VkPipelineBindPoint bp{}; VkPipelineLayout layout{}; uint64_t vs{}, fs{}, cs{};
    std::vector<VertexAttr> attrs; std::vector<VertexBinding> vbinds; };

struct Pushed { std::unordered_map<uint32_t, BufRange> bufs; std::unordered_map<uint32_t, VkImageView> imgs; };
using PushedSet = std::shared_ptr<const Pushed>;   // push descriptor writes
struct PipeLayoutInfo { std::vector<VkDescriptorSetLayout> sets; std::vector<VkPushConstantRange> push;
    std::array<uint8_t, 8> dyn{}; };   // dynamic descriptors per set index (counted at creation)
// a compute pipeline of the game replaced by the module's: `before` records module work into the game's command buffer
// (core restores the game's compute bindings afterwards), then `pipe` is bound in place of the game's and, at each
// dispatch with it, `extraSets` are bound from `firstExtraSet` with `layout` (compatible with the game's lower sets)
struct BoundSet { VkDescriptorSet set{}; std::vector<uint32_t> dyn; PushedSet pushed; };
struct Host;
struct Substitute {
    VkPipeline pipe{}; VkPipelineLayout layout{};
    uint32_t firstExtraSet{}; std::vector<VkDescriptorSet> extraSets;
    void (*before)(Host*, VkCommandBuffer){};   // called whenever the game binds the pipeline (also while not replacing)
    void (*after)(Host*, VkCommandBuffer){};    // after each dispatch with the replacement (timestamps)
    bool enabled{true};                         // replace the game's pipeline
    // called before each dispatch with the game's pipeline (replaced or only observed), with the game's compute descriptor
    // sets bound at that point (set + dynamic offsets, or pushed writes); may record commands into cb
    void (*atDispatch)(Host*, VkCommandBuffer, const BoundSet* sets8){};
    bool atDispatchRecords{false};   // atDispatch may bind its own pipeline/sets: the core rebinds the game's pipeline, sets and push constants after it
};

// a game graphics pipeline with a forward-shader replacement (see Core::gfxSubs)
struct GfxSub { VkPipeline pipe{}; VkPipelineLayout layout{}; uint32_t kind{}; };
// Z12RAYS's descriptor set 6 (shaders/kernels/z12rays_rt_common.hlsli: acceleration structure, sampler, triangle and position
// buffers, frame constants, samples, texture slots, remap, bounce light images, last-frame scene + depth, light cache), shared
// by the RT kernels (compute) and the forward shaders (vertex + fragment). The core creates it: the forward replacement
// pipelines are built with it at game start, before the module exists.
inline constexpr uint32_t kSet6TexSlots{4096};
using GfxSet6Fn = VkDescriptorSet (*)(Host*, VkCommandBuffer, uint32_t kind);

struct Draw {
    enum Kind : uint8_t { Indexed, IndexedIndirect, IndexedIndirectCount, Direct, DirectIndirect, DirectIndirectCount } kind{};
    VkPipeline pipe{};
    std::shared_ptr<const std::array<BoundSet, 8>> sets;   // shared between draws with the same bindings
    VkBuffer index{}; VkDeviceSize indexOffset{}; VkIndexType indexType{};
    std::array<uint32_t, 8> push{};          // first 32 bytes of push constants
    std::array<VkBuffer, 4> vb{}; std::array<VkDeviceSize, 4> vbOffset{}; std::array<uint32_t, 4> vbStride{};   // stride 0 = pipeline's
    // direct (non-indexed: indexCount = vertex count, vertexOffset = first vertex)
    uint32_t indexCount{}, instanceCount{}, firstIndex{}, firstInstance{}; int32_t vertexOffset{};
    // indirect
    VkBuffer args{}; VkDeviceSize argsOffset{}; uint32_t drawCount{}, stride{};
    VkBuffer count{}; VkDeviceSize countOffset{};
    // a camera hint (not a recorded draw): the first draw of a pipeline the capture filter leaves out, under each new binding of
    // the sets in Core::camHintMask (the views' pass constants) in a render pass; hintDraws counts the draws under it. The
    // module takes this frame's cameras from these when no recorded draw names one (no vehicle or road decal in view)
    bool camHint{false}; uint32_t hintDraws{0};
    // where the GPU runs it: its command buffer's recording (cb, numbered at each begin) and its place there (idx; a secondary's
    // draws take the primary's that executes them). At each present the core turns cb into the command buffer's submit rank
    // (UINT32_MAX: not submitted by then, idx its arrival): a frame sorted by (cb, idx) is in the order the GPU runs it. The
    // list itself is in arrival order: flushDraws (mid-frame, command buffers not submitted yet) appends in hash-map order, and
    // road decals of one view recorded in two command buffers came out in the wrong layering order. arrival: its place in it
    uint32_t cb{0}, idx{0}, arrival{0};
};

struct Core {
    DeviceData* d{};
    std::mutex mu;   // everything below
    std::unordered_map<VkBuffer, BufferInfo> buffers;
    std::unordered_map<VkDescriptorSetLayout, std::vector<LayoutBinding>> layouts;
    std::unordered_map<VkDescriptorSet, SetInfo> sets;
    std::unordered_map<VkDescriptorUpdateTemplate, TemplateInfo> templates;
    std::unordered_map<VkShaderModule, uint64_t> modules;
    std::unordered_map<VkPipeline, PipeInfo> pipes;
    std::atomic<uint64_t> pipesCreated{0};   // pipelines the game has created so far (the module adopts rebuilt passes when it moves)
    std::unordered_map<VkPipelineLayout, PipeLayoutInfo> pipeLayouts;
    std::unordered_map<VkImage, ImageInfo> images;
    std::unordered_map<VkImageView, ViewInfo> views;
    std::unordered_map<VkImageView, VkImageLayout> viewLayout;   // the layout the last image descriptor of each view declared
    std::string spvDir;
    // one-frame capture
    std::atomic<bool> recording{false};
    std::atomic<int> captureState{0};   // 0 idle, 1 armed (starts at next present), 2 recording, 3 done (frameDraws valid)
    std::vector<Draw> frameDraws;
    uint64_t frame{0};
    // continuous capture (captureState 4): at each present the finished frame's draws move to readyDraws
    std::vector<Draw> readyDraws;
    uint64_t readyFrame{0};
    // pipeline substitution (module-owned entries)
    std::unordered_map<VkPipeline, Substitute> subs;
    std::atomic<bool> anySubs{false};
    uint64_t substitutions{0};
    // capture filter: while captureAll is off, draws are recorded only for pipelines whose class is 1 (or that have no
    // class yet); class 2 = skip. The module publishes classes through Host::setCaptureClass: the map is allocated by
    // the core, never by the module (a reloaded module's code must not end up owning objects the core keeps)
    std::atomic<bool> captureAll{true};
    std::atomic<uint32_t> camHintMask{0};   // set indices whose bindings camera hints follow (Draw::camHint; 0: none)
    std::mutex classMu;
    std::shared_ptr<const std::unordered_map<VkPipeline, uint8_t>> captureClass;
    std::atomic<uint32_t> classVersion{0};
    // the game's descriptor set of one layout as it binds it (any bind point, at record time): the module names the layout
    // (its bindless set); the core binds the latest such set in place of a substitution's extra set of that layout, so the
    // module's kernels read the set the game uses in the same frame (the game rotates and rewrites them)
    std::atomic<VkDescriptorSetLayout> watchLayout{VK_NULL_HANDLE};
    std::atomic<VkDescriptorSet> watchSet{VK_NULL_HANDLE};
    std::atomic<uint64_t> watchSwaps{0};
    // render-target skipping: draws inside a render pass (or dynamic rendering) with an attachment that is a view of
    // `skipImage` are not issued (their capture is kept: the game's culling still tells the module what that view saw);
    // the module fills the image itself. Per such pass the core sets the view's base layer in `skipLayers` (bit per
    // layer, the module clears them) and keeps that layer's first draw of the frame in `layerDraw` (under layerMu: the
    // pipeline and descriptor sets the game bound, e.g. for the pass constants of a cube face)
    // (BeamNG: the scene of a cube face renders into a 2D image, `skipImage`; one full-screen draw then copies it into the
    // cube's layer, a pass into `trackImage`.) Skipped passes: every secondary command buffer they execute is dropped, and
    // their primary draws with pipelines in `skipPipes` (all when unset); the first draw of the pass and of each secondary
    // become pending candidates. Tracked passes: drawn; the view's layer is set in `skipLayers` and the pending candidates,
    // then the tracked pass's own first draw, become that layer's `layerDraw` candidates (pipeline + sets: its pass constants)
    std::atomic<VkImage> skipImage{VK_NULL_HANDLE}, trackImage{VK_NULL_HANDLE};
    std::atomic<bool> skipKeep{false};   // skipped passes are drawn anyway (module checks), still tracked
    std::atomic<uint32_t> skipLayers{0};
    std::atomic<uint64_t> skippedDraws{0}, skippedPasses{0}, trackedPasses{0};
    std::mutex skipPipesMu;
    std::shared_ptr<const std::unordered_set<VkPipeline>> skipPipes;
    std::atomic<uint32_t> skipPipesVersion{0};
    std::mutex layerMu;
    std::array<Draw, 4> pendingDraw; uint32_t pendingN{0};
    std::array<std::array<Draw, 6>, 8> layerDraw;
    std::array<uint32_t, 8> layerDrawN{};
    std::array<uint64_t, 8> layerDrawFrame{};   // core frame counter when noted
    std::unordered_map<VkFramebuffer, std::vector<VkImageView>> framebuffers;   // (under mu) attachment views
    // cube-compatible colour targets get STORAGE usage at creation (rt_prepare), so the module can write them
    std::atomic<uint32_t> storageCubes{0};
    // forward-shader substitution (ray-traced shadows on forward-lit surfaces): at game start the core reads <libDir>/fwd/index.txt
    // (the game's forward shaders recompiled by tools/build-forward.py) and creates, next to every game
    // graphics pipeline whose fragment shader is listed (plus its vertex shader, for kinds that need both), a replacement
    // with Z12RAYS's shaders on the game's layout + set 5 (heapLayout, the game's bindless set) + set 6 (set6Layout). While
    // gfxEnable has the pipeline's kind bit, a bind of the game's pipeline binds the replacement and sets 5/6 (set 5: the
    // game's current set of watchLayout, else gfxSet5; set 6: what gfxSet6 returns for that command buffer, VK_NULL_HANDLE =
    // the game's pipeline this time), again after each of the game's descriptor binds while it is bound
    std::mutex gfxMu;   // gfxSubs (copy on write: binds read a thread-local snapshot)
    std::shared_ptr<const std::unordered_map<VkPipeline, GfxSub>> gfxSubs;
    std::atomic<uint32_t> gfxVersion{0};
    std::atomic<uint32_t> gfxEnable{0};                 // bit per kind (module)
    std::atomic<GfxSet6Fn> gfxSet6{nullptr};             // (module code: cleared before the module unloads)
    std::atomic<VkDescriptorSet> gfxSet5{VK_NULL_HANDLE};
    VkDescriptorSetLayout set6Layout{}, emptyLayout{};   // created by the core (rt_prepare devices)
    std::atomic<VkDescriptorSetLayout> heapLayout{VK_NULL_HANDLE};   // the first bindless texture layout the game created
    std::atomic<uint64_t> gfxBinds{0}, gfxSkips{0};
    std::atomic<uint32_t> gfxCreated{0}, gfxFailed{0}, gfxIndexed{0};   // replacements made / failed, shaders in the index
    std::atomic<uint64_t> gfxCreateUs{0};                // time spent creating them (inside the game's pipeline creation)
    // shadow-map readers without a replacement (fragment shaders that name the sun's shadow maps, by SPIR-V name): bound this
    // many times (the module keeps the game's shadow maps while any such pipeline is in use)
    std::atomic<uint64_t> gfxOrphanBinds{0};
    // depth-target skipping: draws inside render passes with an attachment that is a view of one of these images are not
    // issued (their capture is kept); the module sets them to the sun's shadow maps once every reader is ray traced
    std::array<std::atomic<VkImage>, 4> depthSkip{};
    std::atomic<bool> depthSkipOn{false};
    std::atomic<uint64_t> depthSkippedDraws{0}, depthSkippedPasses{0};
    // the frames' GPU-order keys (Draw::cb/idx, at present): frames seen, frames whose list was out of that order, draws of
    // command buffers not submitted by the present (last, in arrival order), secondary command buffers' draws executed, the time
    // the keys took
    std::atomic<uint64_t> orderFrames{0}, orderSorted{0}, orderUnranked{0}, orderSecDraws{0}, orderUs{0};
};

// the module's view (ABI shared with libz12rays-rt.so; bump kAbi on any change to the structures above)
constexpr uint32_t kAbi{17};
struct Host {
    uint32_t abi{kAbi};
    Core* core{};
    DeviceData* d{};
    void (*log)(const char* fmt, ...) Z12RAYS_PRINTF(1, 2){};   // (printf-checked: a wrong argument crashed the game once)
    std::string configPath;
    std::string cacheDir;   // ~/.cache/z12rays-rt (Windows %LOCALAPPDATA%\z12rays\cache\z12rays-rt; '/' joins work on both)
    std::string libDir;     // the layer's folder, with its trailing separator: the RT kernels (*.spv) are read from here
    // move every command buffer's draws recorded so far into core->frameDraws (they would move there at submit);
    // returns how many moved. Takes the shard locks and core->mu: call without holding core->mu.
    size_t (*flushDraws)(){};
    // replace the capture classes (see Core::captureClass) with these n (pipeline, class) pairs
    void (*setCaptureClass)(const std::pair<VkPipeline, uint8_t>* pairs, size_t n){};
    // replace Core::skipPipes with these n pipelines (n = 0: unset, every primary draw of a skipped pass is dropped)
    void (*setSkipPipes)(const VkPipeline* pipes, size_t n){};
};
using PFN_z12raysRtFrame = void (*)(Host*);      // every present (game thread)
using PFN_z12raysRtShutdown = void (*)(Host*);   // before unload (device idle)
using PFN_z12raysRtSubmit = void (*)(Host*, const VkCommandBuffer* cbs, uint32_t n);   // each game queue submit (its thread), after the core took
                                                                                  // the batch's draws, before the driver's submit (optional)

// layer side
PFN_vkVoidFunction hook(const char* name);   // the RT core's hook for `name` (nullptr: not hooked)
void deviceCreated(DeviceData* d, VkDevice device, PFN_vkGetDeviceProcAddr gdpa);
void deviceDestroyed(DeviceData* d);
bool tracksDevice(const DeviceData* d);   // the device the core tracks (the first created with rt_prepare), or none yet
void onSubmit(DeviceData* d, uint32_t n, const VkSubmitInfo* s);
void onSubmit2(DeviceData* d, uint32_t n, const VkSubmitInfo2* s);
void onPresent(DeviceData* d);
}
