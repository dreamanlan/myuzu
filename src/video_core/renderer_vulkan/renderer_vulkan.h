// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <variant>

#include "common/dynamic_library.h"
#include "video_core/host1x/gpu_device_memory_manager.h"
#include "video_core/renderer_base.h"
#include "video_core/renderer_vulkan/vk_blit_screen.h"
#include "video_core/renderer_vulkan/vk_present_manager.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/renderer_vulkan/vk_turbo_mode.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Core {
class TelemetrySession;
}

namespace Core::Memory {
class Memory;
}

namespace Tegra {
class GPU;
}

namespace Vulkan {

Device CreateDevice(const vk::Instance& instance, const vk::InstanceDispatch& dld,
                    VkSurfaceKHR surface);

class RendererVulkan final : public VideoCore::RendererBase {
public:
    explicit RendererVulkan(Core::Frontend::EmuWindow& emu_window,
                            Tegra::MaxwellDeviceMemoryManager& device_memory_, Tegra::GPU& gpu_,
                            std::unique_ptr<Core::Frontend::GraphicsContext> context_);
    ~RendererVulkan() override;

    void Composite(std::span<const Tegra::FramebufferConfig> framebuffers) override;
    bool RequestPresentDiagnostic() override;
    bool RequestSceneDiagnostic(u32 first_pass, u64 fragment_hash, u32 descriptor) override;
    bool RequestDrawDiagnostic(u32 pass, u64 fragment_hash, u32 first_draw, u32 count, u32 slot,
                               u32 texture_descriptor) override;

    std::vector<u8> GetAppletCaptureBuffer() override;

    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &rasterizer;
    }

    [[nodiscard]] std::string GetDeviceVendor() const override {
        return device.GetDriverName();
    }

private:
    vk::Buffer RenderToBuffer(std::span<const Tegra::FramebufferConfig> framebuffers,
                              const Layout::FramebufferLayout& layout, VkFormat format,
                              VkDeviceSize buffer_size);
    void RenderScreenshot(std::span<const Tegra::FramebufferConfig> framebuffers);
    void RenderAppletCaptureLayer(std::span<const Tegra::FramebufferConfig> framebuffers);
    void CapturePresentDiagnostic(const Frame& frame,
                                  std::span<const Tegra::FramebufferConfig> configs,
                                  std::span<const PresentLayerSource> sources,
                                  std::span<const PresentDrawInfo> draws);

    struct SceneDiagnostic;
    void BeginSceneDiagnostic(u32 first_pass);
    void BeginDrawDiagnostic(SceneDiagnostic& capture, u32 pass, u64 hash, u32 first, u32 count,
                             u32 slot, u32 texture_descriptor);
    void FinishDrawDiagnostic(SceneDiagnostic& capture, std::span<const PresentLayerSource> sources);
    void FinishSceneDiagnostic(std::span<const PresentLayerSource> sources);

    Tegra::MaxwellDeviceMemoryManager& device_memory;
    Tegra::GPU& gpu;

    std::shared_ptr<Common::DynamicLibrary> library;
    vk::InstanceDispatch dld;

    vk::Instance instance;
    vk::DebugUtilsMessenger debug_messenger;
    vk::SurfaceKHR surface;

    Device device;
    MemoryAllocator memory_allocator;
    StateTracker state_tracker;
    Scheduler scheduler;
    Swapchain swapchain;
    PresentManager present_manager;
    BlitScreen blit_swapchain;
    BlitScreen blit_capture;
    BlitScreen blit_applet;
    RasterizerVulkan rasterizer;
    std::optional<TurboMode> turbo_mode;

    Frame applet_frame;
    std::atomic_bool present_diagnostic_pending{false};
    std::atomic<u32> scene_diagnostic_request{0};
    u64 scene_diagnostic_fragment_hash{};
    u32 scene_diagnostic_descriptor{};
    u32 scene_diagnostic_first_draw{};
    u32 scene_diagnostic_draw_count{};
    u32 scene_diagnostic_draw_texture{};
    std::unique_ptr<SceneDiagnostic> scene_diagnostic;
};

} // namespace Vulkan
