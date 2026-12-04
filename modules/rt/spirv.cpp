// SPIR-V analysis of the game's shaders: what a vertex/fragment shader reads and from where, which game pass a compute
// shader is, and where its resources are bound.
#include "rt_internal.hpp"
#include <cstring>
#include <fstream>
#include <iterator>

using namespace z12rays::rt;

namespace z12rays::rtmod {

VsInfo analyse(const std::string& path) {
    VsInfo v;
    v.parsed = true;
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return v;
    std::unordered_map<uint32_t, std::string> names;
    std::unordered_map<uint64_t, std::string> memberNames;   // struct id << 32 | member
    std::unordered_map<uint64_t, uint32_t> memberOffsets;
    std::unordered_map<uint32_t, uint32_t> sets, bindings, builtins, consts, locations;
    std::unordered_set<uint32_t> fromVertex;
    uint32_t vertexIndexVar{0};
    std::vector<std::pair<size_t, uint16_t>> insts;
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        insts.push_back({ i, op });
        if (op == 5 && len >= 3) names[w[i + 1]] = spvString(w, i + 2, i + len);          // OpName
        if (op == 71 && len >= 4) {                                                                             // OpDecorate
            if (w[i + 2] == 34) sets[w[i + 1]] = w[i + 3];
            if (w[i + 2] == 33) bindings[w[i + 1]] = w[i + 3];
            if (w[i + 2] == 11) builtins[w[i + 1]] = w[i + 3];
            if (w[i + 2] == 30) locations[w[i + 1]] = w[i + 3];
        }
        if (op == 43 && len >= 4) consts[w[i + 2]] = w[i + 3];                                                  // OpConstant
        if (op == 6 && len >= 4) memberNames[(uint64_t(w[i + 1]) << 32) | w[i + 2]] = spvString(w, i + 3, i + len);
        if (op == 72 && len >= 5 && w[i + 3] == 35) memberOffsets[(uint64_t(w[i + 1]) << 32) | w[i + 2]] = w[i + 4];   // Offset
        i += len;
    }
    for (auto& [id, b] : builtins) {
        if (b == 42) vertexIndexVar = id;   // VertexIndex
        if (b == 4426) v.drawIndex = true;  // DrawIndex
    }
    for (auto& [id, n] : names) {
        Bind b{ sets.count(id) ? sets[id] : UINT32_MAX, bindings.count(id) ? bindings[id] : UINT32_MAX };
        if (n == "materialsBytes") v.arena = b;
        else if (n == "instancesBuffer") v.instances = b;
        else if (n == "gpuDrawMeta") v.meta = b;
        else if (n == "gpuCompactedInstanceIndex") v.compact = b;
        else if (n == "RenderPassConstBuffer") v.pass = b;
        else if (n == "cspInstance") v.cspInstance = b;
        else if (n == "cspPrimitive") v.cspPrimitive = b;
        else if (n == "heightMap") v.heightMap = b;
        else if (n == "terrainCellDataBuffer") v.cellData = b;
        else if ((n == "in.var.POSITION0" || n == "in.var.POSITION") && locations.count(id)) v.posLoc = locations[id];
        else if (n == "in.var.TEXCOORD0" && locations.count(id)) v.pos2Loc = locations[id];
        else if (n == "in.var.TEXCOORD1" && locations.count(id)) v.uv1Loc = locations[id];
        else if ((n == "in.var.NORMAL" || n == "in.var.NORMAL0") && locations.count(id)) v.nrmLoc = locations[id];
    }
    bool groundCover{false};
    for (auto& [id, n] : names) if (n == "groundCoverBillboards" || n == "GCVertex") groundCover = true;
    for (auto& [key, n] : memberNames) {   // camera fields of RenderPassConstBuffer (struct "type.RenderPassConstBuffer")
        const auto sn{names.find(uint32_t(key >> 32))};
        if (sn == names.end() || sn->second != "type.RenderPassConstBuffer" || !memberOffsets.count(key)) continue;
        if (n == "worldToScreenPos0") v.w2sOff = memberOffsets[key];
        if (n == "eyePosWorld") v.eyeOff = memberOffsets[key];
        if (n == "cameraRemainder") v.remOff = memberOffsets[key];
        if (n == "ambientSH9") v.shOff = memberOffsets[key];
        if (n == "pssm") v.pssmOff = memberOffsets[key];   // LightDataPSSM: worldToLightProj first
        if (n == "fogSunDirection") v.sunDirOff = memberOffsets[key];
        if (n == "fogSunRadiance") v.sunRadOff = memberOffsets[key];
        if (n == "sunLightId") v.sunIdOff = memberOffsets[key];   // the sun's record in the forward light buffer (LightDataBuffer)
        if (n == "lastFrameExposure") v.emisOff[0] = memberOffsets[key];
        if (n == "emissiveFallbackIntensity") v.emisOff[1] = memberOffsets[key];
        if (n == "emissiveExposureStrength") v.emisOff[2] = memberOffsets[key];
        if (n == "emissiveExposureStartEV") v.emisOff[3] = memberOffsets[key];
    }
    for (auto& [key, n] : memberNames) {   // the cloud shadow cookie's placement in LightDataPSSM (offsets inside pssm)
        const auto sn{names.find(uint32_t(key >> 32))};
        if (sn == names.end() || sn->second != "LightDataPSSM" || !memberOffsets.count(key)) continue;
        if (n == "cloudCookieHalfExtentM") v.cloudExtOff = memberOffsets[key];
        if (n == "cloudCookieSnapBias") v.cloudBiasOff = memberOffsets[key];
    }
    for (auto& [key, n] : memberNames) {   // uObjectTrans in cbuffer cspInstance, cspPrimBuffer (localTrans first) in cspPrimitive
        const auto sn{names.find(uint32_t(key >> 32))};
        if (sn == names.end() || !memberOffsets.count(key)) continue;
        if (sn->second == "type.cspInstance" && n == "uObjectTrans") v.objOff = memberOffsets[key];
        if (sn->second == "type.cspPrimitive" && n == "cspPrimBuffer") v.primOff = memberOffsets[key];
    }
    // vertex stride: the constant in the first integer multiply fed by gl_VertexIndex (data-flow forward from its load)
    for (auto [i, op] : insts) {
        const uint16_t len{uint16_t(w[i] >> 16)};
        if (op == 61 && len >= 4 && w[i + 3] == vertexIndexVar) { fromVertex.insert(w[i + 2]); continue; }   // OpLoad
        if (len < 4) continue;
        // generic: result id at i+2 for most value instructions; propagate if any operand is tainted
        bool tainted{false};
        for (uint16_t k = 3; k < len; k++) if (fromVertex.count(w[i + k])) tainted = true;
        if (!tainted) continue;
        if (op == 132 /*OpIMul*/ && len == 5) {
            const uint32_t a{w[i + 3]}, b{w[i + 4]};
            const uint32_t c{fromVertex.count(a) ? b : a};
            if (consts.count(c) && (consts[c] == 32 || consts[c] == 48 || consts[c] == 16 || consts[c] == 64)) { v.stride = consts[c]; break; }
        }
        fromVertex.insert(w[i + 2]);
    }
    if (v.arena.ok() && v.instances.ok() && v.stride != 0) v.mode = Bindless;
    else if (v.heightMap.ok() && v.cellData.ok() && v.instances.ok() && v.cspPrimitive.ok() && v.posLoc != UINT32_MAX) v.mode = Terrain;
    else if (!groundCover && v.cspInstance.ok() && v.cspPrimitive.ok() && v.posLoc != UINT32_MAX) v.mode = Classic;
    v.valid = v.mode != None;
    return v;
}

FsInfo analyseFs(const std::string& path) {
    FsInfo f;
    std::ifstream in(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(in)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return f;
    std::unordered_map<uint32_t, std::string> names;
    std::unordered_map<uint32_t, uint32_t> sets, bindings, consts;
    std::vector<std::pair<uint32_t, uint32_t>> arrays;   // OpTypeArray: element type, length (a constant's id)
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 5 && len >= 3) names[w[i + 1]] = spvString(w, i + 2, i + len);
        if (op == 71 && len >= 4) { if (w[i + 2] == 34) sets[w[i + 1]] = w[i + 3]; if (w[i + 2] == 33) bindings[w[i + 1]] = w[i + 3]; }
        if (op == 59 && len >= 4 && w[i + 3] == 3) f.empty = false;   // OpVariable, storage class Output
        if (op == 43 && len >= 4) consts[w[i + 2]] = w[i + 3];          // OpConstant (32-bit)
        if (op == 28 && len >= 4) arrays.emplace_back(w[i + 2], w[i + 3]);
        i += len;
    }
    for (auto& [id, n] : names) if (n == "MaterialLayerUniforms_1_0" || n == "MaterialUniforms_1_0") f.v0 = true;
    // the material's layer count: its layer array's length (materialLayerUniforms_[MFT_MATERIAL_LAYER_COUNT] in cspMaterial, or the
    // bindless material block's layers[]; every shader naming the layer type has one)
    for (const auto& [el, lenId] : arrays) {
        const auto n{names.find(el)};
        const auto c{consts.find(lenId)};
        if (n != names.end() && n->second == "MaterialLayerUniforms_1_5" && c != consts.end() && c->second >= 1 && c->second <= 4) f.layers = c->second;
    }
    for (auto& [id, n] : names) {
        if (!sets.count(id) || !bindings.count(id)) continue;
        const Bind b{ sets[id], bindings[id] };
        if (n == "cspMaterial") f.cspMaterial = b;
        else if (n == "materialTexture") f.materialTexture = b;
        else if (n == "baseTexMap") f.baseTexMap = b;
        else if (n == "layerTex") f.layerTex = b;   // terrain material layers; 1.0 = empty (a hole the fragment shader discards)
    }
    return f;
}

// the light-culling compute shader (cluster_cull.cs): its constant buffer (lightCount) and light list bindings
bool analyseCull(const std::string& path, Bind& cbOut, Bind& lightsOut, uint32_t& countOff) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::unordered_map<uint32_t, std::string> names;
    std::unordered_map<uint32_t, uint32_t> sets, bindings;
    std::unordered_map<uint64_t, std::string> memberNames;
    std::unordered_map<uint64_t, uint32_t> memberOffsets;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;                                              // OpEntryPoint GLCompute
        if (op == 5 && len >= 3) names[w[i + 1]] = spvString(w, i + 2, i + len);
        if (op == 71 && len >= 4) { if (w[i + 2] == 34) sets[w[i + 1]] = w[i + 3]; if (w[i + 2] == 33) bindings[w[i + 1]] = w[i + 3]; }
        if (op == 6 && len >= 4) memberNames[(uint64_t(w[i + 1]) << 32) | w[i + 2]] = spvString(w, i + 3, i + len);
        if (op == 72 && len >= 5 && w[i + 3] == 35) memberOffsets[(uint64_t(w[i + 1]) << 32) | w[i + 2]] = w[i + 4];
        i += len;
    }
    if (!compute) return false;
    Bind cb, lights;
    bool haveIndices{false};
    for (auto& [id, n] : names) {
        if (n == "bufferdata" && sets.count(id) && bindings.count(id)) cb = { sets[id], bindings[id] };
        if (n == "clusterLights" && sets.count(id) && bindings.count(id)) lights = { sets[id], bindings[id] };
        if (n == "clusterLightIndices") haveIndices = true;   // (the culling pass writes them; the shading pass only reads)
    }
    uint32_t off{UINT32_MAX};
    for (auto& [k, n] : memberNames) if (n == "lightCount" && memberOffsets.count(k)) off = memberOffsets[k];
    if (!cb.ok() || !lights.ok() || off == UINT32_MAX || !haveIndices) return false;
    cbOut = cb; lightsOut = lights; countOff = off;
    return true;
}

// a member's byte offset in a named struct type of a SPIR-V module (UINT32_MAX: not found)
static uint32_t spvMemberOffset(const std::string& path, const char* typeName, const char* member) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return UINT32_MAX;
    uint32_t type{UINT32_MAX}, index{UINT32_MAX};
    std::unordered_map<uint64_t, uint32_t> offsets;
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 5 && len >= 3 && spvString(w, i + 2, i + len) == typeName) type = w[i + 1];                    // OpName
        if (op == 6 && len >= 4 && w[i + 1] == type && spvString(w, i + 3, i + len) == member) index = w[i + 2];   // OpMemberName
        if (op == 72 && len >= 5 && w[i + 3] == 35) offsets[(uint64_t(w[i + 1]) << 32) | w[i + 2]] = w[i + 4];                                // OpMemberDecorate Offset
        i += len;
    }
    const auto it{offsets.find((uint64_t(type) << 32) | index)};
    return type == UINT32_MAX || index == UINT32_MAX || it == offsets.end() ? UINT32_MAX : it->second;
}

// the game's GPU culling passes (gpuCull/gpuCullScatter.cs, gpuCullFinalize.cs): 1 scatter, 2 finalize, 0 neither. Their
// bindings and the view constants' layout go into r.gc
int analyseGpuCull(const std::string& path) {
    R::GpuCull& gc{r.gc};
    const Bind groupBase{spvBinding(path, "groupStaticBase")}, view{spvBinding(path, "view")};
    if (!groupBase.ok() || !view.ok()) return 0;
    const Bind cull{spvBinding(path, "cullData")}, lod{spvBinding(path, "lodGroups")}, shapes{spvBinding(path, "shapeInfos")}, recs{spvBinding(path, "compactedRecords")};
    const Bind first{spvBinding(path, "batchFirstCmd")}, dmeta{spvBinding(path, "drawMeta")}, dcmds{spvBinding(path, "drawCmds")},
        bcount{spvBinding(path, "batchDrawCount")}, ccmds{spvBinding(path, "compactedCmds")}, cmeta{spvBinding(path, "compactedDrawMeta")};
    const bool scatter{cull.ok() && lod.ok() && shapes.ok() && recs.ok()}, finalize{first.ok() && dmeta.ok() && dcmds.ok() && bcount.ok() && ccmds.ok() && cmeta.ok()};
    if (scatter == finalize) return 0;
    auto off = [&](const char* m) { return spvMemberOffset(path, "type.ConstantBuffer.GpuCullView", m); };
    gc.offInstances = off("instanceCount"); gc.offGroups = off("groupCount"); gc.offCmds = off("cmdCount"); gc.offBatches = off("batchCount");
    gc.offDistAdjust = off("distanceAdjust"); gc.offShadowPass = off("shadowPass"); gc.offCamPos = off("camPos"); gc.offPixelSize = off("smallestPixelSize");
    gc.view = view; gc.groupStaticBase = groupBase;
    if (scatter) { gc.cullData = cull; gc.lodGroups = lod; gc.shapeInfos = shapes; gc.records = recs; return 1; }
    gc.batchFirstCmd = first; gc.drawMeta = dmeta; gc.drawCmds = dcmds; gc.batchCount = bcount; gc.cmds = ccmds; gc.meta = cmeta;
    return 2;
}

// the clustered local-light shading pass (cluster_shade.cs.hlsl): writes the deferred diffuse/specular light info
bool analyseShade(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::unordered_set<std::string> names;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        i += len;
    }
    for (const char* n : { "lightinfoOut", "prepassDepth", "prepassRT0", "clusterGrid", "clusterLights" })
        if (!names.count(n)) return false;
    return compute;
}

// the screen-space sun shadow mask pass (sunShadowMask.cs.hlsl): 0 not it, 1 with the PCSS radius output, 2 without
int analyseSunMask(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return 0;
    std::unordered_set<std::string> names;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        i += len;
    }
    for (const char* n : { "outMask", "prepassDepth", "prepassRT0", "type.MaskGenConstants", "type.PssmConstants", "VehicleShadowMapTex" })
        if (!names.count(n)) return 0;
    return compute ? (names.count("outRadius") ? 1 : 2) : 0;
}

// the height/aerial fog pass (postFx/fog.cs.hlsl, compute)
bool analyseFog(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::unordered_set<std::string> names;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        i += len;
    }
    for (const char* n : { "skyCameraVolumeTex", "pfxOut", "prepassDepthTexTex", "backbufferTex", "perDraw" }) if (!names.count(n)) return false;
    return compute;
}

// the auto-exposure histogram pass (postFx/hdr/localExposureHistogram.cs, compute) with the bindings Z12RAYS's metering kernel
// is built for (scene texture, histogram, constants: set 0 bindings 47, 31, 16)
bool analyseMeter(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::unordered_set<std::string> names;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        i += len;
    }
    for (const char* n : { "sceneTex", "histogramOut", "sharedWeight", "sharedLogSum", "SettingsCBuffer" }) if (!names.count(n)) return false;
    const Bind st{spvBinding(path, "sceneTex")}, ho{spvBinding(path, "histogramOut")}, cb{spvBinding(path, "SettingsCBuffer")};
    return compute && st.set == 0 && st.binding == 47 && ho.set == 0 && ho.binding == 31 && cb.set == 0 && cb.binding == 16;
}

// the global exposure pass (postFx/hdr/localExposureGlobalExposure.cs, compute): binds as Z12RAYS's build of it does (histogram in,
// exposure out, settings), which is compiled from the game's own source with the game's flags
bool analyseExposure(const std::string& path, const std::string& ours) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::unordered_set<std::string> names;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        i += len;
    }
    for (const char* n : { "histogramIn", "exposureOut", "darkWeights", "SettingsCBuffer" }) if (!names.count(n)) return false;
    for (const char* n : { "histogramIn", "exposureOut", "SettingsCBuffer" }) {
        const Bind a{spvBinding(path, n)}, b{spvBinding(ours, n)};
        if (!a.ok() || !b.ok() || a.set != b.set || a.binding != b.binding) return false;
    }
    return compute;
}

// the 32-bit float constants of a SPIR-V module (OpConstant of an OpTypeFloat 32)
std::unordered_set<uint32_t> spvFloatConstants(const std::vector<uint32_t>& w) {
    std::unordered_set<uint32_t> floatTypes, out;
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 22 && len == 3 && w[i + 2] == 32) floatTypes.insert(w[i + 1]);
        if (op == 43 && len == 4 && floatTypes.count(w[i + 1])) out.insert(w[i + 3]);
        i += len;
    }
    return out;
}
std::vector<uint32_t> spvWords(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    return w.size() >= 5 && w[0] == 0x07230203 ? w : std::vector<uint32_t>{};
}

// the HDR combine pass (postFx/hdr/combinePass.cs, BNG_COCONUT build) with the bindings Z12RAYS's tone mapping kernel is built
// for: 0 not it, 1 the SDR output build, 2 the HDR output build (it holds float constants only Z12RAYS's HDR build has)
int analyseTonemap(const std::string& path, const std::unordered_set<uint32_t>& hdrOnly) {
    const std::vector<uint32_t> w{spvWords(path)};
    if (w.empty()) return 0;
    std::unordered_set<std::string> names;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        i += len;
    }
    if (!compute) return 0;
    for (const char* n : { "backbuffer", "bloomFinal", "localExposureBlurredLogLum", "localExposureBilateralGrid", "destTex", "RuntimeSettingsCBuffer" })
        if (!names.count(n)) return 0;
    const std::pair<const char*, uint32_t> binds[]{ { "backbuffer", 47 }, { "bloomFinal", 49 }, { "localExposureBlurredLogLum", 51 },
        { "localExposureBilateralGrid", 52 }, { "destTex", 31 }, { "RuntimeSettingsCBuffer", 16 }, { "samplerLinear", 0 } };
    for (const auto& [n, b] : binds) { const Bind x{spvBinding(path, n)}; if (x.set != 0 || x.binding != b) return 0; }
    if (hdrOnly.empty()) return 0;
    const std::unordered_set<uint32_t> fc{spvFloatConstants(w)};
    size_t hits{0};
    for (uint32_t v : hdrOnly) hits += fc.count(v);
    return hits * 2 > hdrOnly.size() ? 2 : 1;   // (most of the HDR build's own constants present: the HDR build)
}

// the game's GGX cubemap prefilter (dynamic reflection capture -> its mip chain): the binding of its source cube
bool analysePrefilter(const std::string& path, Bind& src) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::unordered_map<std::string, uint32_t> ids;
    std::unordered_map<uint32_t, uint32_t> sets, binds;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) ids[spvString(w, i + 2, i + len)] = w[i + 1];
        if (op == 71 && len >= 4 && w[i + 2] == 34) sets[w[i + 1]] = w[i + 3];    // DescriptorSet
        if (op == 71 && len >= 4 && w[i + 2] == 33) binds[w[i + 1]] = w[i + 3];   // Binding
        i += len;
    }
    for (const char* n : { "cubeSourceTex", "ggxSamples", "img_output" }) if (!ids.count(n)) return false;
    const uint32_t id{ids["cubeSourceTex"]};
    if (!compute || !sets.count(id) || !binds.count(id)) return false;
    src.set = sets[id]; src.binding = binds[id];
    return true;
}

// a full-screen copy's fragment shader (inputTexTex only): the binding of its source
Bind analyseCopyFs(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    Bind b;
    if (w.size() < 5 || w[0] != 0x07230203) return b;
    std::unordered_map<std::string, uint32_t> ids;
    std::unordered_map<uint32_t, uint32_t> sets, binds;
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 5 && len >= 3) ids[spvString(w, i + 2, i + len)] = w[i + 1];
        if (op == 71 && len >= 4 && w[i + 2] == 34) sets[w[i + 1]] = w[i + 3];
        if (op == 71 && len >= 4 && w[i + 2] == 33) binds[w[i + 1]] = w[i + 3];
        i += len;
    }
    if (!ids.count("inputTexTex")) return b;
    const uint32_t id{ids["inputTexTex"]};
    if (sets.count(id) && binds.count(id)) { b.set = sets[id]; b.binding = binds[id]; }
    return b;
}

// the SSSR denoiser's temporal resolve (ResolveTemporal.hlsl)
bool analyseResolve(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return false;
    std::unordered_set<std::string> names;
    bool compute{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        i += len;
    }
    for (const char* n : { "g_in_reprojected_radiance", "g_in_sample_count", "g_out_variance", "g_denoiser_tile_list", "g_ffx_dnsr_shared_0" })
        if (!names.count(n)) return false;
    return compute;
}

// XeGTAO's main pass (CSGTAOHigh): 0 not it, 1 visibility only (r8 output), 2 bent visibility (rgba16f output)
int analyseAo(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    if (w.size() < 5 || w[0] != 0x07230203) return 0;
    std::unordered_set<std::string> names;
    bool compute{false}, rgba16f{false};
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 15 && len >= 2 && w[i + 1] == 5) compute = true;
        if (op == 5 && len >= 3) names.insert(spvString(w, i + 2, i + len));
        if (op == 25 && len >= 9 && w[i + 8] == 2) rgba16f = true;   // OpTypeImage, format Rgba16f
        i += len;
    }
    for (const char* n : { "g_outWorkingAOTerm", "g_srcWorkingDepth", "g_srcNormalmap", "g_fullResDepth", "g_blueNoise", "GTAOExtraConsts" })
        if (!names.count(n)) return 0;
    return compute ? (rgba16f ? 2 : 1) : 0;
}

// a compute shader's resource by name: its set and binding (SPIR-V names and decorations)
Bind spvBinding(const std::string& path, const char* name) {
    std::ifstream f(path, std::ios::binary);
    const std::vector<char> bytes((std::istreambuf_iterator<char>(f)), {});
    std::vector<uint32_t> w(bytes.size() / 4);
    std::memcpy(w.data(), bytes.data(), w.size() * 4);
    Bind b;
    if (w.size() < 5 || w[0] != 0x07230203) return b;
    uint32_t id{UINT32_MAX};
    std::unordered_map<uint32_t, uint32_t> sets, bindings;
    for (size_t i = 5; i < w.size();) {
        const uint16_t op{uint16_t(w[i] & 0xFFFF)}, len{uint16_t(w[i] >> 16)};
        if (!len || i + len > w.size()) break;
        if (op == 5 && len >= 3 && spvString(w, i + 2, i + len) == name) id = w[i + 1];
        if (op == 71 && len >= 4) { if (w[i + 2] == 34) sets[w[i + 1]] = w[i + 3]; if (w[i + 2] == 33) bindings[w[i + 1]] = w[i + 3]; }
        i += len;
    }
    if (id != UINT32_MAX && sets.count(id) && bindings.count(id)) b = Bind{ sets[id], bindings[id] };
    return b;
}

}   // namespace z12rays::rtmod
