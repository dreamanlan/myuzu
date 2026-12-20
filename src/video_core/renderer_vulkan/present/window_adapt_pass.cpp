// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>

#include "core/frontend/framebuffer_layout.h"
#include "video_core/framebuffer_config.h"
#include "video_core/host_shaders/vulkan_present_diagnostic_frag_spv.h"
#include "video_core/host_shaders/vulkan_present_vert_spv.h"
#include "video_core/renderer_vulkan/present/layer.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/present/window_adapt_pass.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {

namespace {

size_t BlendIndex(Tegra::BlendMode blending) {
    switch (blending) {
    case Tegra::BlendMode::Premultiplied:
        return 1;
    case Tegra::BlendMode::Coverage:
        return 2;
    default:
        return 0;
    }
}

void DrawLayers(vk::CommandBuffer cmdbuf, VkRenderPass render_pass, VkFramebuffer framebuffer,
                VkPipelineLayout pipeline_layout, VkExtent2D extent,
                std::span<const PresentDrawInfo> draws, bool mark_screenshot = false) {
    const f32 bg_red = Settings::values.bg_red.GetValue() / 255.0f;
    const f32 bg_green = Settings::values.bg_green.GetValue() / 255.0f;
    const f32 bg_blue = Settings::values.bg_blue.GetValue() / 255.0f;
    const VkClearAttachment clear_attachment{
        .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
        .colorAttachment = 0,
        .clearValue = {.color = {.float32 = {bg_red, bg_green, bg_blue, 1.0f}}},
    };
    const VkClearRect clear_rect{
        .rect = {.offset = {0, 0}, .extent = extent},
        .baseArrayLayer = 0,
        .layerCount = 1,
    };
    BeginRenderPass(cmdbuf, render_pass, framebuffer, extent);
    cmdbuf.ClearAttachments({clear_attachment}, {clear_rect});
    for (const auto& draw : draws) {
        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_GRAPHICS, draw.pipeline);
        cmdbuf.PushConstants(pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, draw.push_constants);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0,
                                  draw.descriptor_set, {});
        cmdbuf.Draw(4, 1, 0, 0);
    }
    if (mark_screenshot) {
        VkClearAttachment marker_attachment = clear_attachment;
        marker_attachment.clearValue.color = {.float32 = {1.0f, 0.0f, 1.0f, 1.0f}};
        VkClearRect marker_rect = clear_rect;
        marker_rect.rect.extent = {std::min(32U, extent.width), std::min(32U, extent.height)};
        cmdbuf.ClearAttachments({marker_attachment}, {marker_rect});
    }
    cmdbuf.EndRenderPass();
}

} // namespace

WindowAdaptPass::WindowAdaptPass(const Device& device_, VkFormat frame_format,
                                 vk::Sampler&& sampler_, vk::ShaderModule&& fragment_shader_)
    : device(device_), sampler(std::move(sampler_)), fragment_shader(std::move(fragment_shader_)) {
    CreateDescriptorSetLayout();
    CreatePipelineLayout();
    CreateVertexShader();
    CreateRenderPass(frame_format);
    CreatePipelines();
}

WindowAdaptPass::~WindowAdaptPass() = default;

void WindowAdaptPass::Draw(RasterizerVulkan& rasterizer, Scheduler& scheduler, size_t image_index,
                           std::list<Layer>& layers,
                           std::span<const Tegra::FramebufferConfig> configs,
                           const Layout::FramebufferLayout& layout, Frame* dst,
                           bool mark_screenshot, std::span<PresentLayerSource> diagnostics,
                           std::vector<PresentDrawInfo>* diagnostic_draws) {
    const VkFramebuffer framebuffer = *dst->framebuffer;
    const VkRenderPass renderpass = *render_pass;
    const VkPipelineLayout graphics_layout = *pipeline_layout;
    const VkExtent2D extent{dst->width, dst->height};
    const std::array pipelines{*opaque_pipeline, *premultiplied_pipeline, *coverage_pipeline};
    std::vector<PresentDrawInfo> draws(configs.size());

    auto layer_it = layers.begin();
    for (size_t i = 0; i < configs.size(); ++i, ++layer_it) {
        auto& draw = draws[i];
        draw.blending = configs[i].blending;
        draw.pipeline = pipelines[BlendIndex(draw.blending)];
        layer_it->ConfigureDraw(&draw.push_constants, &draw.descriptor_set, rasterizer, *sampler,
                                image_index, configs[i], layout,
                                diagnostics.empty() ? nullptr : &diagnostics[i]);
    }
    if (diagnostic_draws) {
        *diagnostic_draws = draws;
    }
    scheduler.Record([=, draws = std::move(draws)](vk::CommandBuffer cmdbuf) {
        DrawLayers(cmdbuf, renderpass, framebuffer, graphics_layout, extent, draws, mark_screenshot);
    });
}

void WindowAdaptPass::CaptureDiagnosticProbes(
    MemoryAllocator& allocator, Scheduler& scheduler, std::span<const PresentDrawInfo> draws,
    const Frame& fixed_color, const Frame& known_texture, VkBuffer fixed_readback,
    VkBuffer texture_readback) {
    auto fixed_fragment = BuildShader(device, VULKAN_PRESENT_DIAGNOSTIC_FRAG_SPV);
    const auto shaders = std::tie(vertex_shader, fixed_fragment);
    std::array<vk::Pipeline, 3> fixed_pipelines;
    std::vector<PresentDrawInfo> fixed_draws(draws.begin(), draws.end());
    for (auto& draw : fixed_draws) {
        const size_t index = BlendIndex(draw.blending);
        auto& pipeline = fixed_pipelines[index];
        if (!pipeline) {
            switch (draw.blending) {
            case Tegra::BlendMode::Premultiplied:
                pipeline = CreateWrappedPremultipliedBlendingPipeline(device, render_pass,
                                                                     pipeline_layout, shaders);
                break;
            case Tegra::BlendMode::Coverage:
                pipeline = CreateWrappedCoverageBlendingPipeline(device, render_pass,
                                                                pipeline_layout, shaders);
                break;
            default:
                pipeline = CreateWrappedPipeline(device, render_pass, pipeline_layout, shaders);
                break;
            }
        }
        draw.pipeline = *pipeline;
    }

    constexpr auto texture_format = VK_FORMAT_R8G8B8A8_UNORM;
    auto texture = CreateWrappedImage(allocator, {64, 64}, texture_format);
    auto texture_view = CreateWrappedImageView(device, texture, texture_format);
    auto pool = CreateWrappedDescriptorPool(device, 1, 1);
    auto sets = CreateWrappedDescriptorSets(pool, *descriptor_set_layout);
    std::vector<VkDescriptorImageInfo> images;
    images.reserve(1);
    const auto write = CreateWriteDescriptorSet(images, *sampler, *texture_view, sets[0], 0);
    device.GetLogical().UpdateDescriptorSets(std::array{write}, {});
    std::vector<PresentDrawInfo> texture_draws(draws.begin(), draws.end());
    for (auto& draw : texture_draws) {
        draw.descriptor_set = sets[0];
    }

    // Leave the ordinary descriptors untouched; keep probe resources alive through this readback.
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        const VkImageMemoryBarrier prepare_texture{
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = 0,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = *texture,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
        };
        VkImageMemoryBarrier sample_texture = prepare_texture;
        sample_texture.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        sample_texture.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
        sample_texture.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                               0, prepare_texture);
        cmdbuf.ClearColorImage(*texture, VK_IMAGE_LAYOUT_GENERAL,
                               {.float32 = {0.0f, 1.0f, 0.0f, 1.0f}},
                               prepare_texture.subresourceRange);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                               0, sample_texture);

        const VkExtent2D extent{fixed_color.width, fixed_color.height};
        DrawLayers(cmdbuf, *render_pass, *fixed_color.framebuffer, *pipeline_layout, extent,
                   fixed_draws);
        DrawLayers(cmdbuf, *render_pass, *known_texture.framebuffer, *pipeline_layout, extent,
                   texture_draws);
        DownloadColorImage(cmdbuf, *fixed_color.image, fixed_readback,
                           {extent.width, extent.height, 1});
        DownloadColorImage(cmdbuf, *known_texture.image, texture_readback,
                           {extent.width, extent.height, 1});
    });
    scheduler.Finish();
}

VkDescriptorSetLayout WindowAdaptPass::GetDescriptorSetLayout() {
    return *descriptor_set_layout;
}

VkRenderPass WindowAdaptPass::GetRenderPass() {
    return *render_pass;
}

void WindowAdaptPass::CreateDescriptorSetLayout() {
    descriptor_set_layout =
        CreateWrappedDescriptorSetLayout(device, {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER});
}

void WindowAdaptPass::CreatePipelineLayout() {
    const VkPushConstantRange range{
        .stageFlags = VK_SHADER_STAGE_VERTEX_BIT,
        .offset = 0,
        .size = sizeof(PresentPushConstants),
    };

    pipeline_layout = device.GetLogical().CreatePipelineLayout(VkPipelineLayoutCreateInfo{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = descriptor_set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    });
}

void WindowAdaptPass::CreateVertexShader() {
    vertex_shader = BuildShader(device, VULKAN_PRESENT_VERT_SPV);
    if (device.HasDebuggingToolAttached()) {
        vertex_shader.SetObjectNameEXT("Present Vert");
    }
}

void WindowAdaptPass::CreateRenderPass(VkFormat frame_format) {
    render_pass = CreateWrappedRenderPass(device, frame_format, VK_IMAGE_LAYOUT_UNDEFINED);
}

void WindowAdaptPass::CreatePipelines() {
    opaque_pipeline = CreateWrappedPipeline(device, render_pass, pipeline_layout,
                                            std::tie(vertex_shader, fragment_shader));
    premultiplied_pipeline = CreateWrappedPremultipliedBlendingPipeline(
        device, render_pass, pipeline_layout, std::tie(vertex_shader, fragment_shader));
    coverage_pipeline = CreateWrappedCoverageBlendingPipeline(
        device, render_pass, pipeline_layout, std::tie(vertex_shader, fragment_shader));
}

} // namespace Vulkan
