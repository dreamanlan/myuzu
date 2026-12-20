// SPDX-FileCopyrightText: Copyright 2024 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <list>
#include <vector>

#include "video_core/renderer_vulkan/present/present_push_constants.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Layout {
struct FramebufferLayout;
}

namespace Tegra {
enum class BlendMode;
struct FramebufferConfig;
}

namespace Vulkan {

class Device;
struct Frame;
class Layer;
class MemoryAllocator;
class Scheduler;
class RasterizerVulkan;
struct PresentLayerSource;

struct PresentDrawInfo {
    PresentPushConstants push_constants;
    VkDescriptorSet descriptor_set;
    VkPipeline pipeline;
    Tegra::BlendMode blending;
};

class WindowAdaptPass final {
public:
    explicit WindowAdaptPass(const Device& device, VkFormat frame_format, vk::Sampler&& sampler,
                             vk::ShaderModule&& fragment_shader);
    ~WindowAdaptPass();

    void Draw(RasterizerVulkan& rasterizer, Scheduler& scheduler, size_t image_index,
              std::list<Layer>& layers, std::span<const Tegra::FramebufferConfig> configs,
              const Layout::FramebufferLayout& layout, Frame* dst, bool mark_screenshot,
              std::span<PresentLayerSource> diagnostics,
              std::vector<PresentDrawInfo>* diagnostic_draws);
    void CaptureDiagnosticProbes(MemoryAllocator& allocator, Scheduler& scheduler,
                                 std::span<const PresentDrawInfo> draws, const Frame& fixed_color,
                                 const Frame& known_texture, VkBuffer fixed_readback,
                                 VkBuffer texture_readback);

    VkDescriptorSetLayout GetDescriptorSetLayout();
    VkRenderPass GetRenderPass();

private:
    void CreateDescriptorSetLayout();
    void CreatePipelineLayout();
    void CreateVertexShader();
    void CreateRenderPass(VkFormat frame_format);
    void CreatePipelines();

private:
    const Device& device;
    vk::DescriptorSetLayout descriptor_set_layout;
    vk::PipelineLayout pipeline_layout;
    vk::Sampler sampler;
    vk::ShaderModule vertex_shader;
    vk::ShaderModule fragment_shader;
    vk::RenderPass render_pass;
    vk::Pipeline opaque_pipeline;
    vk::Pipeline premultiplied_pipeline;
    vk::Pipeline coverage_pipeline;
};

} // namespace Vulkan
