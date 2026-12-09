// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2025 lsfg-vk
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Ported from Eden (eden-emu PR #4263), src/video_core/renderer_vulkan/present/lsfg_chain.cpp.
// The wiring is unchanged: which mip level feeds which gamma/delta instance, and the order the
// stages are recorded in, is the shader contract rather than style, so this stays verbatim and
// diffable against upstream. Only the includes are remapped onto the PCSX2 shim.
// See LsfgVkCompat.h.

#include <algorithm>

#include "LsfgChain.h"
#include "LsfgShaders.h"
#include "LsfgVkCompat.h"

namespace Vulkan {

namespace {

constexpr u32 FIXED_DESCRIPTOR_SETS = 64;
constexpr u32 DESCRIPTOR_SETS_PER_SLOT = 112;
constexpr size_t FIRST_DELTA_LEVEL = 4;

} // Anonymous namespace

LsfgChain::LsfgChain(const Device& device, MemoryAllocator& memory_allocator,
                     const LsfgShaders& shaders, VkExtent2D extent, VkFormat format,
                     f32 flow_scale)
    : resources{device, memory_allocator, flow_scale},
      descriptor_pool{CreateLsfgDescriptorPool(
          device, FIXED_DESCRIPTOR_SETS +
                      DESCRIPTOR_SETS_PER_SLOT * static_cast<u32>(LSFG_GENERATION_SLOTS))} {
    for (auto& image : frames) {
        image = LsfgImage(device, memory_allocator, extent, format);
    }
    null_image = LsfgImage(device, memory_allocator, extent, format);

    mipmaps = LsfgMipmaps(device, memory_allocator, shaders, resources, descriptor_pool, frames,
                          flow_scale);

    alpha_passes = LsfgAlphaPasses(device, shaders);
    for (size_t i = 0; i < LSFG_MIP_LEVELS; ++i) {
        alpha[i] = LsfgAlpha(device, memory_allocator, alpha_passes, resources, descriptor_pool,
                             mipmaps.Output(i));
    }

    beta = LsfgBeta(device, memory_allocator, shaders, resources, descriptor_pool,
                    alpha[0].Outputs());

    for (size_t i = 0; i < LSFG_MIP_LEVELS; ++i) {
        const size_t level = LSFG_MIP_LEVELS - 1 - i;
        gamma[i] = LsfgGamma(device, memory_allocator, shaders, resources, descriptor_pool,
                             alpha[level].Outputs(),
                             beta.Output(std::min(level, LSFG_BETA_OUTPUTS - 1)),
                             i == 0 ? &null_image : &gamma[i - 1].Output());

        if (i < FIRST_DELTA_LEVEL) {
            continue;
        }

        const size_t index = i - FIRST_DELTA_LEVEL;
        delta[index] = LsfgDelta(
            device, memory_allocator, shaders, resources, descriptor_pool, alpha[level].Outputs(),
            beta.Output(level), i == FIRST_DELTA_LEVEL ? &null_image : &gamma[i - 1].Output(),
            i == FIRST_DELTA_LEVEL ? &null_image : &delta[index - 1].Output1(),
            i == FIRST_DELTA_LEVEL ? &null_image : &delta[index - 1].Output2());
    }

    generate = LsfgGenerate(device, shaders, resources, descriptor_pool, frames,
                            gamma[LSFG_MIP_LEVELS - 1].Output(),
                            delta[LSFG_DELTA_INSTANCES - 1].Output1(),
                            delta[LSFG_DELTA_INSTANCES - 1].Output2());
}

void LsfgChain::DispatchShared(vk::CommandBuffer cmdbuf, u64 frame_count) {
    if (!null_image_cleared) {
        // One-time zero fill of the null stand-in (see LsfgChain.h). The
        // passes keep every chain image in GENERAL and a clear is legal in
        // that layout, so this is one barrier in, the clear, one out.
        const VkImageSubresourceRange range{
            .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
            .baseMipLevel = 0,
            .levelCount = 1,
            .baseArrayLayer = 0,
            .layerCount = 1,
        };
        const VkImageMemoryBarrier to_clear{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = null_image.Layout(),
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = null_image.Handle(),
            .subresourceRange = range,
        };
        vkCmdPipelineBarrier(*cmdbuf, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1,
                             &to_clear);
        const VkClearColorValue zero{};
        vkCmdClearColorImage(*cmdbuf, null_image.Handle(), VK_IMAGE_LAYOUT_GENERAL, &zero, 1,
                             &range);
        const VkImageMemoryBarrier to_read{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = null_image.Handle(),
            .subresourceRange = range,
        };
        vkCmdPipelineBarrier(*cmdbuf, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr, 0, nullptr,
                             1, &to_read);
        null_image.SetLayout(VK_IMAGE_LAYOUT_GENERAL);
        null_image_cleared = true;
    }

    mipmaps.Dispatch(cmdbuf, frame_count);

    for (size_t stage = 0; stage < LSFG_ALPHA_STAGES; ++stage) {
        LsfgBarriers barriers(cmdbuf);
        for (auto& level : alpha) {
            level.PushBarriers(barriers, frame_count, stage);
        }
        barriers.Build();

        alpha_passes.Get(stage).BindPipeline(cmdbuf);
        for (auto& level : alpha) {
            level.DispatchStage(cmdbuf, frame_count, stage);
        }
    }

    beta.Dispatch(cmdbuf, frame_count);
}

void LsfgChain::DispatchGeneration(vk::CommandBuffer cmdbuf, u64 frame_count,
                                   size_t generation_count, size_t generation, u32 target,
                                   VkImage image, VkExtent2D extent) {
    const size_t slot = LsfgGenerationSlot(generation_count, generation);
    for (size_t i = 0; i < LSFG_MIP_LEVELS; ++i) {
        gamma[i].Dispatch(cmdbuf, frame_count, slot);
        if (i >= FIRST_DELTA_LEVEL) {
            delta[i - FIRST_DELTA_LEVEL].Dispatch(cmdbuf, frame_count, slot);
        }
    }
    generate.Dispatch(cmdbuf, frame_count, slot, target, image, extent);
}

} // namespace Vulkan
