#include "gfxcopy.hpp"

#include <cstring>

namespace z12rays::rt {

template <class T> T* GraphicsPipelineCopy::keep(const T* p, size_t n) {
    if (!p || !n) return nullptr;
    blobs_.emplace_back(sizeof(T) * n);   // (operator new: aligned for any Vulkan structure)
    std::memcpy(blobs_.back().data(), p, sizeof(T) * n);
    return reinterpret_cast<T*>(blobs_.back().data());
}

// a pNext chain: the structures known to be plain values (or with one array, copied) are kept, a creation feedback request
// is dropped (an output), anything else fails the copy. Only the top level takes the pipeline-wide structures
bool GraphicsPipelineCopy::chain(const void* next, const void** out, bool top) {
    *out = nullptr;
    const void** tail{out};
    for (auto* s{static_cast<const VkBaseInStructure*>(next)}; s; s = s->pNext) {
        VkBaseOutStructure* c{};
        switch (s->sType) {
        case VK_STRUCTURE_TYPE_PIPELINE_CREATION_FEEDBACK_CREATE_INFO:
            if (!top) return false;
            continue;
        case VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO: {
            if (!top) return false;
            auto* r{keep(reinterpret_cast<const VkPipelineRenderingCreateInfo*>(s))};
            r->pColorAttachmentFormats = keep(r->pColorAttachmentFormats, r->colorAttachmentCount);
            c = reinterpret_cast<VkBaseOutStructure*>(r);
            break;
        }
        case VK_STRUCTURE_TYPE_PIPELINE_ROBUSTNESS_CREATE_INFO_EXT:
            c = reinterpret_cast<VkBaseOutStructure*>(keep(reinterpret_cast<const VkPipelineRobustnessCreateInfoEXT*>(s)));
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO:
            c = reinterpret_cast<VkBaseOutStructure*>(keep(reinterpret_cast<const VkPipelineShaderStageRequiredSubgroupSizeCreateInfo*>(s)));
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_DEPTH_CLIP_STATE_CREATE_INFO_EXT:
            c = reinterpret_cast<VkBaseOutStructure*>(keep(reinterpret_cast<const VkPipelineRasterizationDepthClipStateCreateInfoEXT*>(s)));
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_CONSERVATIVE_STATE_CREATE_INFO_EXT:
            c = reinterpret_cast<VkBaseOutStructure*>(keep(reinterpret_cast<const VkPipelineRasterizationConservativeStateCreateInfoEXT*>(s)));
            break;
        case VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_LINE_STATE_CREATE_INFO_EXT:
            c = reinterpret_cast<VkBaseOutStructure*>(keep(reinterpret_cast<const VkPipelineRasterizationLineStateCreateInfoEXT*>(s)));
            break;
        default:
            return false;
        }
        c->pNext = nullptr;
        *tail = c;
        tail = const_cast<const void**>(reinterpret_cast<void**>(&c->pNext));
    }
    return true;
}

bool GraphicsPipelineCopy::copy(const VkGraphicsPipelineCreateInfo& src) {
    blobs_.clear();
    info = src;
    // rasterizer discard: the spec lets most fixed-function pointers be anything; not copied (made in the call instead)
    if (src.pRasterizationState && src.pRasterizationState->rasterizerDiscardEnable) return false;
    if (!chain(src.pNext, &info.pNext, true)) return false;
    stages.assign(src.pStages, src.pStages + src.stageCount);
    for (auto& s : stages) {
        if (!s.module) return false;   // (a module given inline in the chain)
        if (!chain(s.pNext, &s.pNext, false)) return false;
        if (s.pName) s.pName = keep(s.pName, std::strlen(s.pName) + 1);
        if (const VkSpecializationInfo* si{s.pSpecializationInfo}) {
            auto* c{keep(si)};
            c->pMapEntries = keep(si->pMapEntries, si->mapEntryCount);
            c->pData = keep(static_cast<const uint8_t*>(si->pData), si->dataSize);
            s.pSpecializationInfo = c;
        }
    }
    info.pStages = stages.data();
    // fixed-function state: no pNext is accepted on these except rasterization (its known extensions)
    auto plain = [](const auto* p) { return !p || !p->pNext; };
    bool tess{false};
    for (const auto& s : stages) tess |= (s.stage & (VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT | VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT)) != 0;
    if (!plain(src.pVertexInputState) || !plain(src.pInputAssemblyState) || (tess && !plain(src.pTessellationState)) || !plain(src.pViewportState)
        || !plain(src.pMultisampleState) || !plain(src.pDepthStencilState) || !plain(src.pColorBlendState) || !plain(src.pDynamicState))
        return false;
    if (auto* v{keep(src.pVertexInputState)}) {
        v->pVertexBindingDescriptions = keep(v->pVertexBindingDescriptions, v->vertexBindingDescriptionCount);
        v->pVertexAttributeDescriptions = keep(v->pVertexAttributeDescriptions, v->vertexAttributeDescriptionCount);
        info.pVertexInputState = v;
    }
    info.pInputAssemblyState = keep(src.pInputAssemblyState);
    // (pointers the spec says are ignored may be anything: the tessellation state without tessellation stages, viewports and
    // scissors that are dynamic)
    bool dynViewport{false}, dynScissor{false};
    if (src.pDynamicState)
        for (uint32_t i = 0; i < src.pDynamicState->dynamicStateCount; i++) {
            const VkDynamicState d{src.pDynamicState->pDynamicStates[i]};
            dynViewport |= d == VK_DYNAMIC_STATE_VIEWPORT || d == VK_DYNAMIC_STATE_VIEWPORT_WITH_COUNT;
            dynScissor |= d == VK_DYNAMIC_STATE_SCISSOR || d == VK_DYNAMIC_STATE_SCISSOR_WITH_COUNT;
        }
    info.pTessellationState = tess ? keep(src.pTessellationState) : nullptr;
    if (auto* v{keep(src.pViewportState)}) {
        v->pViewports = dynViewport ? nullptr : keep(v->pViewports, v->viewportCount);
        v->pScissors = dynScissor ? nullptr : keep(v->pScissors, v->scissorCount);
        info.pViewportState = v;
    }
    if (auto* r{keep(src.pRasterizationState)}) {
        if (!chain(src.pRasterizationState->pNext, &r->pNext, false)) return false;
        info.pRasterizationState = r;
    }
    if (auto* m{keep(src.pMultisampleState)}) {
        m->pSampleMask = keep(m->pSampleMask, (uint32_t(m->rasterizationSamples) + 31) / 32);
        info.pMultisampleState = m;
    }
    info.pDepthStencilState = keep(src.pDepthStencilState);
    if (auto* b{keep(src.pColorBlendState)}) {
        b->pAttachments = keep(b->pAttachments, b->attachmentCount);
        info.pColorBlendState = b;
    }
    if (auto* d{keep(src.pDynamicState)}) {
        d->pDynamicStates = keep(d->pDynamicStates, d->dynamicStateCount);
        info.pDynamicState = d;
    }
    info.basePipelineHandle = VK_NULL_HANDLE;
    info.basePipelineIndex = -1;
    return true;
}

}   // namespace z12rays::rt
