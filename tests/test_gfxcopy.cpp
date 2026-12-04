// GraphicsPipelineCopy: the copy must hold everything the create info pointed to after the original storage is gone, refuse
// what it cannot copy, and leave out what the spec says to ignore.
#include "gfxcopy.hpp"

#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

using z12rays::rt::GraphicsPipelineCopy;

static int g_failed = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); g_failed++; } } while (0)

namespace {

// a create info whose every pointer goes into heap storage that the test frees after copying
struct Source {
    VkGraphicsPipelineCreateInfo ci{ VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    std::unique_ptr<char[]> name{new char[16]};
    std::vector<VkSpecializationMapEntry> entries{ { 7, 0, 4 } };
    std::vector<uint32_t> specData{ 0xDEADBEEF };
    VkSpecializationInfo spec{};
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo subgroup{ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, nullptr, 32 };
    std::vector<VkPipelineShaderStageCreateInfo> stages;
    std::vector<VkVertexInputBindingDescription> bindings{ { 0, 32, VK_VERTEX_INPUT_RATE_VERTEX }, { 1, 16, VK_VERTEX_INPUT_RATE_INSTANCE } };
    std::vector<VkVertexInputAttributeDescription> attrs{ { 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 }, { 1, 1, VK_FORMAT_R8G8B8A8_UNORM, 4 } };
    VkPipelineVertexInputStateCreateInfo vi{ VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia{ VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST };
    std::vector<VkViewport> viewports{ { 0, 0, 640, 480, 0, 1 } };
    std::vector<VkRect2D> scissors{ { { 0, 0 }, { 640, 480 } } };
    VkPipelineViewportStateCreateInfo vp{ VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationDepthClipStateCreateInfoEXT depthClip{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT, nullptr, 0, VK_TRUE };
    VkPipelineRasterizationStateCreateInfo rs{ VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    std::vector<VkSampleMask> mask{ 0x5 };
    VkPipelineMultisampleStateCreateInfo ms{ VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds{ VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO, nullptr, 0, VK_TRUE, VK_TRUE, VK_COMPARE_OP_GREATER_OR_EQUAL };
    std::vector<VkPipelineColorBlendAttachmentState> blend{ 3 };
    VkPipelineColorBlendStateCreateInfo cb{ VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    std::vector<VkDynamicState> dyn{ VK_DYNAMIC_STATE_DEPTH_BIAS };
    VkPipelineDynamicStateCreateInfo dy{ VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    std::vector<VkFormat> colorFormats{ VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_R8G8B8A8_UNORM };
    VkPipelineRenderingCreateInfo rendering{ VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkPipelineCreationFeedbackCreateInfo feedback{ VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO };

    Source() {
        std::strcpy(name.get(), "main");
        spec = { uint32_t(entries.size()), entries.data(), specData.size() * 4, specData.data() };
        stages.push_back({ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT,
                           reinterpret_cast<VkShaderModule>(uintptr_t(0x10)), name.get(), &spec });
        stages.push_back({ VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, &subgroup, 0, VK_SHADER_STAGE_FRAGMENT_BIT,
                           reinterpret_cast<VkShaderModule>(uintptr_t(0x20)), name.get(), nullptr });
        vi.vertexBindingDescriptionCount = uint32_t(bindings.size()); vi.pVertexBindingDescriptions = bindings.data();
        vi.vertexAttributeDescriptionCount = uint32_t(attrs.size()); vi.pVertexAttributeDescriptions = attrs.data();
        vp.viewportCount = 1; vp.pViewports = viewports.data(); vp.scissorCount = 1; vp.pScissors = scissors.data();
        rs.pNext = &depthClip; rs.cullMode = VK_CULL_MODE_BACK_BIT; rs.lineWidth = 1.0f;
        ms.rasterizationSamples = VK_SAMPLE_COUNT_4_BIT; ms.pSampleMask = mask.data();
        cb.attachmentCount = uint32_t(blend.size()); cb.pAttachments = blend.data();
        blend[2].colorWriteMask = 0xF;
        dy.dynamicStateCount = uint32_t(dyn.size()); dy.pDynamicStates = dyn.data();
        rendering.colorAttachmentCount = uint32_t(colorFormats.size()); rendering.pColorAttachmentFormats = colorFormats.data();
        rendering.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;
        feedback.pNext = &rendering;
        ci.pNext = &feedback;
        ci.stageCount = uint32_t(stages.size()); ci.pStages = stages.data();
        ci.pVertexInputState = &vi; ci.pInputAssemblyState = &ia; ci.pViewportState = &vp; ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms; ci.pDepthStencilState = &ds; ci.pColorBlendState = &cb; ci.pDynamicState = &dy;
        ci.layout = reinterpret_cast<VkPipelineLayout>(uintptr_t(0x30));
        ci.basePipelineHandle = reinterpret_cast<VkPipeline>(uintptr_t(0x40)); ci.basePipelineIndex = 3;
    }
};

void copiesEverything() {
    GraphicsPipelineCopy copy;
    {
        Source src;
        CHECK(copy.copy(src.ci));
        std::memset(src.name.get(), 'x', 15);   // (scribble over the source before it goes)
    }
    const VkGraphicsPipelineCreateInfo& c{copy.info};
    CHECK(c.stageCount == 2 && c.pStages == copy.stages.data());
    CHECK(std::strcmp(c.pStages[0].pName, "main") == 0 && std::strcmp(c.pStages[1].pName, "main") == 0);
    CHECK(c.pStages[0].pSpecializationInfo && c.pStages[0].pSpecializationInfo->mapEntryCount == 1);
    CHECK(c.pStages[0].pSpecializationInfo->pMapEntries[0].constantID == 7);
    CHECK(*static_cast<const uint32_t*>(c.pStages[0].pSpecializationInfo->pData) == 0xDEADBEEF);
    const auto* sg{static_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(c.pStages[1].pNext)};
    CHECK(sg && sg->sType == VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO && sg->requiredSubgroupSize == 32 && !sg->pNext);
    CHECK(c.pVertexInputState->vertexBindingDescriptionCount == 2 && c.pVertexInputState->pVertexBindingDescriptions[1].stride == 16);
    CHECK(c.pVertexInputState->pVertexAttributeDescriptions[1].format == VK_FORMAT_R8G8B8A8_UNORM);
    CHECK(c.pInputAssemblyState->topology == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    CHECK(c.pViewportState->pViewports && c.pViewportState->pViewports[0].width == 640.0f && c.pViewportState->pScissors[0].extent.height == 480);
    const auto* dc{static_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT*>(c.pRasterizationState->pNext)};
    CHECK(dc && dc->depthClipEnable == VK_TRUE && c.pRasterizationState->cullMode == VK_CULL_MODE_BACK_BIT);
    CHECK(c.pMultisampleState->pSampleMask && c.pMultisampleState->pSampleMask[0] == 0x5);
    CHECK(c.pDepthStencilState->depthCompareOp == VK_COMPARE_OP_GREATER_OR_EQUAL);
    CHECK(c.pColorBlendState->attachmentCount == 3 && c.pColorBlendState->pAttachments[2].colorWriteMask == 0xF);
    CHECK(c.pDynamicState->dynamicStateCount == 1 && c.pDynamicState->pDynamicStates[0] == VK_DYNAMIC_STATE_DEPTH_BIAS);
    // the creation feedback request (an output) is dropped; the rendering formats are kept
    const auto* r{static_cast<const VkPipelineRenderingCreateInfo*>(c.pNext)};
    CHECK(r && r->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO && !r->pNext);
    CHECK(r->colorAttachmentCount == 2 && r->pColorAttachmentFormats[0] == VK_FORMAT_R16G16B16A16_SFLOAT && r->depthAttachmentFormat == VK_FORMAT_D32_SFLOAT);
    CHECK(c.layout == reinterpret_cast<VkPipelineLayout>(uintptr_t(0x30)));
    CHECK(c.basePipelineHandle == VK_NULL_HANDLE && c.basePipelineIndex == -1);
}

void refusesUnknownChains() {
    Source src;
    VkBaseInStructure unknown{ VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR, nullptr };
    src.rendering.pNext = &unknown;
    GraphicsPipelineCopy copy;
    CHECK(!copy.copy(src.ci));
    Source src2;
    src2.ia.pNext = &unknown;   // (no extension structure is accepted on the input assembly state)
    CHECK(!copy.copy(src2.ci));
    Source src3;
    src3.stages[0].module = VK_NULL_HANDLE;   // (a module given inline in the stage's chain)
    CHECK(!copy.copy(src3.ci));
}

void leavesIgnoredPointers() {
    Source src;
    src.dyn = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    src.dy.dynamicStateCount = 2; src.dy.pDynamicStates = src.dyn.data();
    src.vp.pViewports = reinterpret_cast<const VkViewport*>(uintptr_t(0x1));   // (dynamic: the spec says ignored, may be anything)
    src.vp.pScissors = reinterpret_cast<const VkRect2D*>(uintptr_t(0x1));
    src.ci.pTessellationState = reinterpret_cast<const VkPipelineTessellationStateCreateInfo*>(uintptr_t(0x1));   // (no tessellation stage)
    GraphicsPipelineCopy copy;
    CHECK(copy.copy(src.ci));
    CHECK(copy.info.pViewportState->pViewports == nullptr && copy.info.pViewportState->pScissors == nullptr);
    CHECK(copy.info.pTessellationState == nullptr);
}

}   // namespace

int main() {
    copiesEverything();
    refusesUnknownChains();
    leavesIgnoredPointers();
    if (g_failed) { std::fprintf(stderr, "test_gfxcopy: %d check(s) failed\n", g_failed); return 1; }
    std::puts("test_gfxcopy: ok");
    return 0;
}
