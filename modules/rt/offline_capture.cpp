// Z12RAYS RT module: the old offline debug capture (rt_capture=N), in its own file so a release build can drop it.
// Step 1: decode BeamNG's bindless geometry from its own GPU buffers and draw a top-down height map of it.
// Trigger: rt_capture=N (live, a change to N > 0) in ~/.config/z12rays/z12rays.conf. Output: ~/.cache/z12rays-rt/<time>/.
#include "rt_internal.hpp"
#include "platform.hpp"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

using namespace z12rays::rt;

namespace z12rays::rtmod {

static void writePpm(const std::string& path, const std::vector<uint32_t>& img, uint32_t size) {
    FILE* f{z12rays::plat::fopen(path.c_str(), "wb")};
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", size, size);
    std::vector<unsigned char> row(size * 3);
    for (uint32_t y = 0; y < size; y++) {
        for (uint32_t x = 0; x < size; x++) {
            const uint32_t v{img[y * size + x]};
            unsigned char* p{&row[x * 3]};
            if (!v) { p[0] = p[1] = p[2] = 0; continue; }
            const float hgt{float(v >> 8) / 16777215.0f};
            const uint32_t cat{v & 0xFF};
            const float l{0.25f + 0.75f * hgt};
            // category tint: 1 CPU bindless (white), 2 GPU-driven (blue), 3 classic (green), 4 terrain (tan)
            const float r{cat == 2 ? 0.55f : cat == 3 ? 0.45f : 1.0f}, gg{cat == 2 ? 0.8f : cat == 4 ? 0.8f : 1.0f}, b{cat == 3 ? 0.45f : cat == 4 ? 0.55f : 1.0f};
            p[0] = (unsigned char)(255.0f * l * r); p[1] = (unsigned char)(255.0f * l * gg); p[2] = (unsigned char)(255.0f * l * b);
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

static void submitAndWait(Host* h) {
    DeviceData& d{*h->d};
    VkSubmitInfo si{ VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &g.cb, 0, nullptr };
    {
        std::lock_guard l{d.submitMutex};
        d.QueueSubmit(d.computeQueue, 1, &si, g.fence);
    }
    d.WaitForFences(d.device, 1, &g.fence, VK_TRUE, 5'000'000'000ULL);
    d.ResetFences(d.device, 1, &g.fence);
}

// one pass over all jobs, in chunks (short submissions: never hold the GPU long enough to trip a timeout)
static void runPass(Host* h, uint32_t pc[16], uint32_t nJobs, uint32_t maxSub) {
    DeviceData& d{*h->d};
    const uint32_t chunk{pc[0] == 2 ? 64u : 512u};
    for (uint32_t base = 0; base < nJobs; base += chunk) {
        VkCommandBufferBeginInfo bi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
        d.BeginCommandBuffer(g.cb, &bi);
        d.CmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pipe);
        d.CmdBindDescriptorSets(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.pl, 0, 1, &g.ds, 0, nullptr);
        pc[11] = base;
        d.CmdPushConstants(g.cb, g.pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, pc);
        d.CmdDispatch(g.cb, std::min(chunk, nJobs - base), maxSub, 1);
        d.EndCommandBuffer(g.cb);
        submitAndWait(h);
    }
}

// camera view image (log-distance << 8 | category, 0xFFFFFFFF = nothing) -> PPM, near = bright, coloured by category
static void writeCam(const std::string& fn, const std::vector<uint32_t>& cimg, uint32_t W, uint32_t H) {
    FILE* f{z12rays::plat::fopen(fn.c_str(), "wb")};
    if (!f) return;
    std::fprintf(f, "P6\n%u %u\n255\n", W, H);
    std::vector<unsigned char> row(W * 3);
    for (uint32_t y = 0; y < H; y++) {
        for (uint32_t x = 0; x < W; x++) {
            const uint32_t v{cimg[(H - 1 - y) * W + x]};
            unsigned char* p{&row[x * 3]};
            if (v == 0xFFFFFFFFu) { p[0] = p[1] = p[2] = 0; continue; }
            const float near{1.0f - float(v >> 8) / 16777215.0f};
            const float l{std::pow(near, 3.0f)};
            const uint32_t cat{v & 0xFF};
            const float cr{cat == 1 ? 255.f : cat == 3 ? 90.f : cat == 4 ? 230.f : 200.f};
            const float cg{cat == 1 ? 140.f : cat == 3 ? 230.f : cat == 4 ? 200.f : 220.f};
            const float cb{cat == 1 ? 60.f : cat == 3 ? 90.f : cat == 4 ? 130.f : 255.f};
            p[0] = (unsigned char)(cr * l); p[1] = (unsigned char)(cg * l); p[2] = (unsigned char)(cb * l);
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
}

static bool buildAs(Host* h, VkAccelerationStructureTypeKHR type, const VkAccelerationStructureGeometryKHR& geo, uint32_t prims, As& out) {
    DeviceData& d{*h->d};
    VkAccelerationStructureBuildGeometryInfoKHR bi{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR };
    bi.type = type;
    bi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    bi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bi.geometryCount = 1;
    bi.pGeometries = &geo;
    VkAccelerationStructureBuildSizesInfoKHR sz{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR };
    g.asSizes(d.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR, &bi, &prims, &sz);
    if (!makeBuf(h, out.buf, sz.accelerationStructureSize, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true))
        return false;
    VkAccelerationStructureCreateInfoKHR ci{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR, nullptr, 0, out.buf.b, 0, sz.accelerationStructureSize, type, 0 };
    if (g.asCreate(d.device, &ci, nullptr, &out.as) != VK_SUCCESS) return false;
    Buf scratch;
    if (!makeBuf(h, scratch, sz.buildScratchSize + 256, VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true)) return false;
    const VkBufferDeviceAddressInfo ai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, scratch.b };
    bi.dstAccelerationStructure = out.as;
    bi.scratchData.deviceAddress = (g.bufAddr(d.device, &ai) + 255) & ~VkDeviceAddress(255);
    const VkAccelerationStructureBuildRangeInfoKHR range{ prims, 0, 0, 0 };
    const VkAccelerationStructureBuildRangeInfoKHR* pr{&range};
    VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    d.BeginCommandBuffer(g.cb, &cbi);
    g.asBuild(g.cb, 1, &bi, &pr);
    d.EndCommandBuffer(g.cb);
    submitAndWait(h);
    freeBuf(h, scratch);
    return true;
}

void process(Host* h) {
    Core& c{*h->core};
    DeviceData& d{*h->d};
    const auto t0{std::chrono::steady_clock::now()};
    JobSet js;
    {
        std::lock_guard lk{c.mu};
        js = buildJobs(c, c.frameDraws, false);
        c.frameDraws.clear();
    }
    auto& [jobs, pages, pageSets, total, bindless, gpuDriven, failures, noVs, maxSub, strides, cams, undecoded, formats, heightViews, layerViews,
        classicN, terrainN, packedN, w2sOff, eyeOff, remOff, shOff, pssmOff, sunDirOff, sunRadOff, sunIdOff, cloudExtOff, cloudBiasOff, bindlessSet, instAddr, srcs, camSrc, jobCam, emisOff, camLights, camCookies, camSet, pipeClass] {js};
    h->log("capture: %u draws, %u decodable (%u GPU-driven, %u classic, %u terrain, %zu heightmaps), %u without a known vertex shader, %u binding failures, %zu page sets",
        total, bindless, gpuDriven, classicN, terrainN, heightViews.size(), noVs, failures, pageSets.size());
    for (auto& [f, n] : formats) h->log("  unsupported position format %d: %u draws", int(f), n);
    if (packedN) h->log("  packed 21-bit positions: %u draws", packedN);
    {   uint32_t v0{0}; for (const Job& j : jobs) if (j.pad2 & kJobMatV0) v0++;
        uint32_t fs0{0}; for (auto& [k, f] : g.fs) if (f.v0) fs0++;
        h->log("  version 0 materials: %u jobs (%u of %zu fragment shaders)", v0, fs0, g.fs.size()); }
    for (auto& [s, n] : strides) h->log("  vertex stride %u: %u draws", s, n);
    {   // what is left: by vertex shader, with its descriptor names (terrain, roads, ...)
        std::vector<std::pair<uint32_t, uint64_t>> u;
        for (auto& [vs, n] : undecoded) u.push_back({ n, vs });
        std::sort(u.rbegin(), u.rend());
        for (size_t i = 0; i < u.size() && i < 25; i++) {
            char fn[512];
            std::snprintf(fn, sizeof fn, "%s/%016llx.spv", c.spvDir.c_str(), static_cast<unsigned long long>(u[i].second));
            std::string cmd{"spirv-dis --no-header '" + std::string(fn) + "' 2>/dev/null | grep -oP 'OpName %\\w+ \"\\K[A-Za-z][A-Za-z0-9_]{3,}(?=\")' | grep -v '^type\\|^main$\\|^param\\|^src\\|^out\\.\\|^in\\.' | sort -u | head -14 | tr '\\n' ' '"};
            std::string names;
#ifndef _WIN32
            if (FILE* p{popen(cmd.c_str(), "r")}) { char b[512]; while (fgets(b, sizeof b, p)) names += b; pclose(p); }
#endif
            h->log("  undecoded vs %016llx: %u draws | %s", static_cast<unsigned long long>(u[i].second), u[i].first, names.c_str());
        }
    }
    if (jobs.empty()) return;
    const uint32_t size{2048};
    if (!makeBuf(h, g.jobs, jobs.size() * sizeof(Job)) || !makeBuf(h, g.pages, pages.size() * 8) || !makeBuf(h, g.image, size * size * 4, 0, false, true)) {
        h->log("buffer allocation failed"); return;
    }
    uint32_t triCap{20u << 20};   // 20 M triangles (720 MB) for the acceleration structure
    Buf tris, cats;
    while (triCap >= (1u << 20) && !(makeBuf(h, tris, VkDeviceSize(triCap) * 48,
            VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, true)
            && makeBuf(h, cats, VkDeviceSize(triCap) * 48, 0, true))) { freeBuf(h, tris); freeBuf(h, cats); triCap /= 2; }
    if (!tris.b) { h->log("no memory for the triangle buffer"); return; }
    std::memcpy(g.jobs.p, jobs.data(), jobs.size() * sizeof(Job));
    std::memcpy(g.pages.p, pages.data(), pages.size() * 8);
    uint32_t* bb{static_cast<uint32_t*>(g.bbox.p)};
    for (int i = 0; i < 3; i++) { bb[i] = 0xFFFFFFFFu; bb[3 + i] = 0; }
    for (int i = 6; i < 16; i++) bb[i] = 0;
    std::memset(g.image.p, 0, size * size * 4);
    VkDescriptorBufferInfo infos[7]{ { g.jobs.b, 0, VK_WHOLE_SIZE }, { g.pages.b, 0, VK_WHOLE_SIZE }, { g.bbox.b, 0, VK_WHOLE_SIZE },
        { g.image.b, 0, VK_WHOLE_SIZE }, { tris.b, 0, VK_WHOLE_SIZE }, { cats.b, 0, VK_WHOLE_SIZE }, { g.bbox.b, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet wr[7]{};
    for (uint32_t i = 0; i < 7; i++) wr[i] = { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g.ds, i < 4 ? i : i + 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &infos[i], nullptr };
    d.UpdateDescriptorSets(d.device, 7, wr, 0, nullptr);
    {   // heightmaps: every slot needs a valid view; unused slots repeat the first (or any sampled 2D view of the game)
        VkImageView fill{heightViews.empty() ? VK_NULL_HANDLE : heightViews[0]};
        if (!fill) {
            std::lock_guard lk{c.mu};
            for (auto& [view, vi] : c.views) {
                auto ii{c.images.find(vi.image)};
                if (vi.type == VK_IMAGE_VIEW_TYPE_2D && ii != c.images.end() && (ii->second.usage & VK_IMAGE_USAGE_SAMPLED_BIT) && ii->second.layers == 1
                        && vi.format == VK_FORMAT_R16_UNORM) { fill = view; break; }
            }
        }
        if (fill) {
            VkDescriptorImageInfo ii[16];
            for (uint32_t i = 0; i < 8; i++) {
                ii[i] = { VK_NULL_HANDLE, i < heightViews.size() ? heightViews[i] : fill, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
                ii[8 + i] = { VK_NULL_HANDLE, i < layerViews.size() && layerViews[i] ? layerViews[i] : fill, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            }
            const VkWriteDescriptorSet wi{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g.ds, 4, 0, 16, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, ii, nullptr, nullptr };
            d.UpdateDescriptorSets(d.device, 1, &wi, 0, nullptr);
        } else {
            h->log("no 2D R16 image to fill the heightmap slots: terrain skipped");
            jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [](const Job& jj) { return jj.mode == Terrain; }), jobs.end());
            if (jobs.empty()) return;
        }
    }
    for (uint32_t pass = 0; pass < 2; pass++) {
        uint32_t pc[16]{ pass, size, 4096u, 1u };
        runPass(h, pc, uint32_t(jobs.size()), maxSub);
    }
    auto un = [](uint32_t u) { u = (u & 0x80000000u) ? u & 0x7FFFFFFFu : ~u; float f; std::memcpy(&f, &u, 4); return f; };
    h->log("decoded %u vertices (%u rejected as non-finite/huge) of %u triangles x instances; world box x %.0f..%.0f y %.0f..%.0f z %.0f..%.0f",
        bb[8], bb[9], bb[10], un(bb[0]), un(bb[3]), un(bb[1]), un(bb[4]), un(bb[2]), un(bb[5]));
    std::vector<uint32_t> img(size * size);
    std::memcpy(img.data(), g.image.p, img.size() * 4);
    const std::string dir{h->cacheDir + "/" + std::to_string(std::chrono::system_clock::now().time_since_epoch().count() / 1000000)};
    z12rays::plat::makeDirs(dir);
    writePpm(dir + "/topdown.ppm", img, size);
    if (FILE* f{z12rays::plat::fopen((dir + "/jobs.txt").c_str(), "w")}) {
        for (size_t i = 0; i < jobs.size() && i < 4000; i++) {
            const Job& j{jobs[i]};
            std::fprintf(f, "%zu kind %u stride %u idx32 %u count %u inst %u first %u vo %d finst %u prim %u dio %u maxDraws %u cat %u page %u\n",
                i, j.kind, j.stride, j.indexType, j.indexCount, j.instanceCount, j.firstIndex, j.vertexOffset, j.firstInstance, j.primOffset,
                j.drawIndexOffset, j.maxDraws, j.category, j.pageSet);
        }
        std::fclose(f);
    }
    // camera views: every decoded vertex through the camera of the passes with the most draws
    std::vector<std::pair<uint32_t, uint64_t>> camList;
    for (auto& [a, n] : cams) camList.push_back({ n, a });
    std::sort(camList.rbegin(), camList.rend());
    const uint32_t W{1280}, H{720};
    for (size_t ci = 0; ci < camList.size() && ci < 1; ci++) {
        std::memset(g.image.p, 0xFF, W * H * 4);
        uint32_t pc[16]{ 2, size, 4096u, 1u };
        std::memcpy(&pc[4], &camList[ci].second, 8);
        pc[6] = w2sOff; pc[7] = eyeOff; pc[8] = remOff; pc[9] = W; pc[10] = H;
        runPass(h, pc, uint32_t(jobs.size()), maxSub);
        std::vector<uint32_t> cimg(W * H);
        std::memcpy(cimg.data(), g.image.p, cimg.size() * 4);
        const std::string fn{dir + "/camera" + std::to_string(ci) + ".ppm"};
        writeCam(fn, cimg, W, H);
        // ---- ray tracing: triangle soup -> BLAS -> TLAS -> primary rays from the same camera, compared with the raster
        if (g.tpipe) {
            static_cast<uint32_t*>(g.bbox.p)[11] = 0;   // stats[3]: triangle counter
            uint32_t pt[16]{ 3, triCap, 4096u, 1u };
            const auto tw0{std::chrono::steady_clock::now()};
            runPass(h, pt, uint32_t(jobs.size()), maxSub);
            const uint32_t nt{std::min(static_cast<uint32_t*>(g.bbox.p)[11], triCap)};
            const VkBufferDeviceAddressInfo tai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, tris.b };
            VkAccelerationStructureGeometryKHR geo{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
            geo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            geo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
            geo.geometry.triangles = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR, nullptr, VK_FORMAT_R32G32B32_SFLOAT,
                { g.bufAddr(d.device, &tai) }, 16, nt * 3 - 1, VK_INDEX_TYPE_NONE_KHR, {}, {} };
            As blas, tlas;
            const auto tw1{std::chrono::steady_clock::now()};
            bool ok{nt > 0 && buildAs(h, VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR, geo, nt, blas)};
            const auto tw2{std::chrono::steady_clock::now()};
            Buf inst;
            if (ok) {
                const VkAccelerationStructureDeviceAddressInfoKHR bai{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, blas.as };
                VkAccelerationStructureInstanceKHR in{};
                in.transform.matrix[0][0] = in.transform.matrix[1][1] = in.transform.matrix[2][2] = 1.0f;
                in.mask = 0xFF;
                in.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
                in.accelerationStructureReference = g.asAddr(d.device, &bai);
                ok = makeBuf(h, inst, sizeof in, VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT);
                if (ok) {
                    std::memcpy(inst.p, &in, sizeof in);
                    const VkBufferDeviceAddressInfo iai{ VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, inst.b };
                    VkAccelerationStructureGeometryKHR tg{ VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR };
                    tg.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
                    tg.geometry.instances = { VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR, nullptr, VK_FALSE, { g.bufAddr(d.device, &iai) } };
                    ok = buildAs(h, VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR, tg, 1, tlas);
                }
            }
            const auto tw3{std::chrono::steady_clock::now()};
            if (ok) {
                VkWriteDescriptorSetAccelerationStructureKHR wa{ VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, nullptr, 1, &tlas.as };
                VkDescriptorBufferInfo ci2{ cats.b, 0, VK_WHOLE_SIZE }, ii2{ g.image.b, 0, VK_WHOLE_SIZE };
                VkWriteDescriptorSet tw[3]{ { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, &wa, g.tds, 0, 0, 1, VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, nullptr, nullptr, nullptr },
                    { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g.tds, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ci2, nullptr },
                    { VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, g.tds, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ii2, nullptr } };
                d.UpdateDescriptorSets(d.device, 3, tw, 0, nullptr);
                VkCommandBufferBeginInfo cbi{ VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
                d.BeginCommandBuffer(g.cb, &cbi);
                d.CmdBindPipeline(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.tpipe);
                d.CmdBindDescriptorSets(g.cb, VK_PIPELINE_BIND_POINT_COMPUTE, g.tpl, 0, 1, &g.tds, 0, nullptr);
                uint32_t tpc[8]{};
                std::memcpy(&tpc[0], &camList[ci].second, 8);
                tpc[2] = w2sOff; tpc[3] = eyeOff; tpc[4] = remOff; tpc[5] = W; tpc[6] = H;
                d.CmdPushConstants(g.cb, g.tpl, VK_SHADER_STAGE_COMPUTE_BIT, 0, 32, tpc);
                d.CmdDispatch(g.cb, (W + 7) / 8, (H + 7) / 8, 1);
                d.EndCommandBuffer(g.cb);
                const auto tw4{std::chrono::steady_clock::now()};
                submitAndWait(h);
                const auto tw5{std::chrono::steady_clock::now()};
                std::vector<uint32_t> rimg(W * H);
                std::memcpy(rimg.data(), g.image.p, rimg.size() * 4);
                writeCam(dir + "/camera" + std::to_string(ci) + "_rt.ppm", rimg, W, H);
                uint64_t both{0}, match{0}, rasterOnly{0}, rtOnly{0}, catSame{0};
                for (size_t i = 0; i < rimg.size(); i++) {
                    const bool a2{cimg[i] != 0xFFFFFFFFu}, b2{rimg[i] != 0xFFFFFFFFu};
                    if (a2 && b2) {
                        both++;
                        const double da{double(cimg[i] >> 8) / 16777215.0 * 13.0}, db{double(rimg[i] >> 8) / 16777215.0 * 13.0};
                        if (std::abs(da - db) < 0.05) match++;   // log2 distance within ~3.5 %
                        if ((cimg[i] & 0xFF) == (rimg[i] & 0xFF)) catSame++;
                    } else if (a2) rasterOnly++;
                    else if (b2) rtOnly++;
                }
                auto ms = [](auto a3, auto b3) { return std::chrono::duration<double, std::milli>(b3 - a3).count(); };
                h->log("ray traced: %u triangles%s; soup %.0f ms, BLAS %.0f ms (%.0f MB), TLAS %.0f ms, %ux%u rays %.1f ms",
                    nt, nt >= triCap ? " (capped)" : "", ms(tw0, tw1), ms(tw1, tw2), double(blas.buf.size) / 1048576.0, ms(tw2, tw3), W, H, ms(tw4, tw5));
                h->log("ray traced vs raster: %.1f%% of pixels hit in both; of those %.1f%% at the same distance (+-3.5%%), %.1f%% same category; "
                    "raster only %.1f%%, rays only %.1f%%", 100.0 * double(both) / double(rimg.size()), both ? 100.0 * double(match) / double(both) : 0.0,
                    both ? 100.0 * double(catSame) / double(both) : 0.0, 100.0 * double(rasterOnly) / double(rimg.size()), 100.0 * double(rtOnly) / double(rimg.size()));
            } else h->log("acceleration structure build failed (%u triangles)", nt);
            freeBuf(h, inst);
            freeAs(h, tlas);
            freeAs(h, blas);
        }
        h->log("camera view %zu: pass with %u draws -> %s", ci, camList[ci].first, fn.c_str());
    }
    freeBuf(h, tris);
    freeBuf(h, cats);
    h->log("wrote %s/topdown.ppm (%.0f ms)", dir.c_str(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
}

}   // namespace z12rays::rtmod
