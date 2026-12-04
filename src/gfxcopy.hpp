// A graphics pipeline create info copied together with everything it points to, so that a pipeline can be created from it
// after the call that passed it has returned (the forward replacements are compiled on worker threads).
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <deque>
#include <vector>

namespace z12rays::rt {

class GraphicsPipelineCopy {
public:
    // false if the create info uses something this copy does not know (a pNext structure, a module given inline): the caller
    // then creates the pipeline inside the original call instead. The copy keeps the handles it was given (layout, render
    // pass, shader modules); the caller replaces or keeps them alive
    bool copy(const VkGraphicsPipelineCreateInfo& src);
    VkGraphicsPipelineCreateInfo info{};
    std::vector<VkPipelineShaderStageCreateInfo> stages;   // info.pStages points here

private:
    template <class T> T* keep(const T* p, size_t n = 1);
    bool chain(const void* next, const void** out, bool top);
    std::deque<std::vector<uint8_t>> blobs_;   // stable storage for everything copied
};

}   // namespace z12rays::rt
