// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "common/stb.h"
#include "core/frontend/graphics_context.h"
#include "video_core/capture.h"
#include "video_core/gpu.h"
#include "video_core/present.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/present/window_adapt_pass.h"
#include "video_core/renderer_vulkan/renderer_vulkan.h"
#include "video_core/renderer_vulkan/vk_blit_screen.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_swapchain.h"
#include "video_core/textures/decoders.h"
#include "video_core/vulkan_common/vulkan_debug_callback.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_surface.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

extern bool g_dbg_render_crash_log;

namespace {

constexpr VkExtent2D CaptureImageSize{
    .width = VideoCore::Capture::LinearWidth,
    .height = VideoCore::Capture::LinearHeight,
};

constexpr VkExtent3D CaptureImageExtent{
    .width = VideoCore::Capture::LinearWidth,
    .height = VideoCore::Capture::LinearHeight,
    .depth = VideoCore::Capture::LinearDepth,
};

constexpr VkFormat CaptureFormat = VK_FORMAT_A8B8G8R8_UNORM_PACK32;

u32 DiagnosticPixelSize(VkFormat format) {
    switch (format) {
    case VK_FORMAT_R16G16B16A16_SFLOAT:
        return 8;
    case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
    case VK_FORMAT_A8B8G8R8_UNORM_PACK32:
    case VK_FORMAT_A8B8G8R8_SRGB_PACK32:
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
        return 4;
    case VK_FORMAT_R5G6B5_UNORM_PACK16:
    case VK_FORMAT_B5G6R5_UNORM_PACK16:
        return 2;
    default:
        return 0;
    }
}

float DiagnosticFloat(u32 bits, u32 mantissa_bits, bool is_signed = false) {
    const auto exponent = (bits >> mantissa_bits) & 31;
    const auto mantissa = bits & ((1U << mantissa_bits) - 1);
    const float sign = is_signed && (bits & 0x8000) ? -1.0f : 1.0f;
    if (exponent == 31) {
        return mantissa == 0 && sign > 0 ? 1.0f : 0.0f;
    }
    const auto significand = mantissa + (exponent ? 1U << mantissa_bits : 0);
    const int power = static_cast<int>(exponent ? exponent : 1) - 15 -
                      static_cast<int>(mantissa_bits);
    return sign * std::ldexp(static_cast<float>(significand), power);
}

u8 DiagnosticByte(float value) {
    return static_cast<u8>(std::clamp(value, 0.0f, 1.0f) * 255.0f + 0.5f);
}

void SavePresentDiagnosticImage(const std::filesystem::path& path, const PresentImageSource& image,
                                vk::Buffer& buffer, const char* command = "presentdiag") {
    buffer.Invalidate();
    const auto mapped = buffer.Mapped();
    const size_t count = static_cast<size_t>(image.extent.width) * image.extent.height;
    std::vector<u8> rgba(count * 4);
    size_t nonblack = 0;
    size_t alpha_zero = 0;
    const bool bgra = image.storage_format == VK_FORMAT_B8G8R8A8_UNORM ||
                      image.storage_format == VK_FORMAT_B8G8R8A8_SRGB;
    const bool bgr565 = image.storage_format == VK_FORMAT_B5G6R5_UNORM_PACK16;
    const u32 pixel_size = DiagnosticPixelSize(image.storage_format);
    for (size_t i = 0; i < count; ++i) {
        const auto* src = mapped.data() + i * pixel_size;
        auto* dst = rgba.data() + i * 4;
        if (image.storage_format == VK_FORMAT_R16G16B16A16_SFLOAT) {
            for (size_t channel = 0; channel < 4; ++channel) {
                const auto bits = static_cast<u32>(src[channel * 2] | (src[channel * 2 + 1] << 8));
                dst[channel] = DiagnosticByte(DiagnosticFloat(bits, 10, true));
            }
        } else if (image.storage_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                   image.storage_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ||
                   image.storage_format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) {
            const u32 pixel = static_cast<u32>(src[0]) | (static_cast<u32>(src[1]) << 8) |
                              (static_cast<u32>(src[2]) << 16) | (static_cast<u32>(src[3]) << 24);
            if (image.storage_format == VK_FORMAT_B10G11R11_UFLOAT_PACK32) {
                dst[0] = DiagnosticByte(DiagnosticFloat(pixel & 0x7ff, 6));
                dst[1] = DiagnosticByte(DiagnosticFloat((pixel >> 11) & 0x7ff, 6));
                dst[2] = DiagnosticByte(DiagnosticFloat(pixel >> 22, 5));
                dst[3] = 255;
            } else {
                dst[0] = static_cast<u8>((pixel & 1023) * 255 / 1023);
                dst[1] = static_cast<u8>(((pixel >> 10) & 1023) * 255 / 1023);
                dst[2] = static_cast<u8>(((pixel >> 20) & 1023) * 255 / 1023);
                dst[3] = static_cast<u8>((pixel >> 30) * 85);
                if (image.storage_format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) {
                    std::swap(dst[0], dst[2]);
                }
            }
        } else if (pixel_size == 2) {
            const u16 pixel = static_cast<u16>(src[0] | (src[1] << 8));
            dst[0] = static_cast<u8>((pixel >> 11) * 255 / 31);
            dst[1] = static_cast<u8>(((pixel >> 5) & 63) * 255 / 63);
            dst[2] = static_cast<u8>((pixel & 31) * 255 / 31);
            if (bgr565) {
                std::swap(dst[0], dst[2]);
            }
            dst[3] = 255;
        } else {
            dst[0] = src[bgra ? 2 : 0];
            dst[1] = src[1];
            dst[2] = src[bgra ? 0 : 2];
            dst[3] = src[3];
        }
        nonblack += (dst[0] | dst[1] | dst[2]) != 0;
        alpha_zero += dst[3] == 0;
    }
    const auto filename = Common::FS::PathToUTF8String(path);
    if (!stbi_write_png(filename.c_str(), image.extent.width, image.extent.height, 4, rgba.data(),
                        image.extent.width * 4)) {
        LOG_ERROR(Render_Vulkan, "{}: cannot write {}", command, filename);
        return;
    }
    LOG_INFO(Render_Vulkan, "{}: {} ({}x{}, preview RGB nonzero {}/{}, alpha zero {})", command,
             filename, image.extent.width, image.extent.height, nonblack, count, alpha_zero);
}
} // Anonymous namespace

struct RendererVulkan::SceneDiagnostic {
    static constexpr u32 Active = 0xffffffffU;
    static constexpr u32 Reserved = Active - 1;
    static constexpr u32 MaxPasses = 2048;
    static constexpr size_t MaxImages = 12;
    static constexpr u32 MaxBindingPasses = 32;
    static constexpr u32 MaxConfigurationsPerPass = 32;
    static constexpr u32 MaxBindingRows = 8192;
    static constexpr VkDeviceSize MaxBytes = 128 * 1024 * 1024;

    struct Readback {
        std::string name;
        PresentImageSource image;
        vk::Buffer buffer;
        GPUVAddr address{};
        u32 pass{};
    };

    std::filesystem::path directory;
    std::string prefix;
    std::string manifest;
    std::string binding_rows;
    std::vector<Readback> readbacks;
    std::optional<Readback> sample_readback;
    std::string sample_result;
    u32 first_pass{};
    u32 pass_count{};
    u32 configurations_in_pass{};
    u32 binding_count{};
    u32 skipped_configurations{};
    VkDeviceSize bytes{};
};

Device CreateDevice(const vk::Instance& instance, const vk::InstanceDispatch& dld,
                    VkSurfaceKHR surface) {
    const std::vector<VkPhysicalDevice> devices = instance.EnumeratePhysicalDevices();
    const s32 device_index = Settings::values.vulkan_device.GetValue();
    if (device_index < 0 || device_index >= static_cast<s32>(devices.size())) {
        LOG_ERROR(Render_Vulkan, "Invalid device index {}!", device_index);
        throw vk::Exception(VK_ERROR_INITIALIZATION_FAILED);
    }
    const vk::PhysicalDevice physical_device(devices[device_index], dld);
    return Device(*instance, physical_device, surface, dld);
}

RendererVulkan::RendererVulkan(Core::Frontend::EmuWindow& emu_window,
                               Tegra::MaxwellDeviceMemoryManager& device_memory_, Tegra::GPU& gpu_,
                               std::unique_ptr<Core::Frontend::GraphicsContext> context_) try
    : RendererBase(emu_window, std::move(context_)), device_memory(device_memory_), gpu(gpu_),
      library(OpenLibrary(context.get())),
      instance(CreateInstance(*library, dld, VK_API_VERSION_1_1, render_window.GetWindowInfo().type,
                              Settings::values.renderer_debug.GetValue(),
                              Settings::values.enable_renderdoc_hotkey.GetValue())),
      debug_messenger(Settings::values.renderer_debug || Settings::values.enable_renderdoc_hotkey ? CreateDebugUtilsCallback(instance)
                                                      : vk::DebugUtilsMessenger{}),
      surface(CreateSurface(instance, render_window.GetWindowInfo())),
      device(CreateDevice(instance, dld, *surface)), memory_allocator(device), state_tracker(),
      scheduler(device, state_tracker),
      swapchain(*surface, device, scheduler, render_window.GetFramebufferLayout().width,
                render_window.GetFramebufferLayout().height),
      present_manager(instance, render_window, device, memory_allocator, scheduler, swapchain,
                      surface),
      blit_swapchain(device_memory, device, memory_allocator, present_manager, scheduler,
                     PresentFiltersForDisplay),
      blit_capture(device_memory, device, memory_allocator, present_manager, scheduler,
                   PresentFiltersForDisplay),
      blit_applet(device_memory, device, memory_allocator, present_manager, scheduler,
                  PresentFiltersForAppletCapture),
      rasterizer(render_window, gpu, device_memory, device, memory_allocator, state_tracker,
                 scheduler),
      applet_frame() {
    if (Settings::values.renderer_force_max_clock.GetValue() && device.ShouldBoostClocks()) {
        turbo_mode.emplace(instance, dld);
        scheduler.RegisterOnSubmit([this] { turbo_mode->QueueSubmitted(); });
    }
} catch (const vk::Exception& exception) {
    LOG_ERROR(Render_Vulkan, "Vulkan initialization failed with error: {}", exception.what());
    throw std::runtime_error{fmt::format("Vulkan initialization error {}", exception.what())};
}

RendererVulkan::~RendererVulkan() {
    if (scene_diagnostic) {
        scheduler.SetSceneBindingCallback({});
        scheduler.SetScenePassCallback({});
        scheduler.WaitWorker();
    }
    scheduler.RegisterOnSubmit([] {});
    void(device.GetLogical().WaitIdle());
}

void RendererVulkan::Composite(std::span<const Tegra::FramebufferConfig> framebuffers) {
    if (framebuffers.empty()) {
        return;
    }

    SCOPE_EXIT {
        render_window.OnFrameDisplayed();
    };

    RenderAppletCaptureLayer(framebuffers);

    if (!render_window.IsShown()) {
        return;
    }

    RenderScreenshot(framebuffers);
    Frame* frame = present_manager.GetRenderFrame();
    const bool capture = present_diagnostic_pending.load(std::memory_order_relaxed);
    std::vector<PresentLayerSource> sources(capture || scene_diagnostic ? framebuffers.size() : 0);
    std::vector<PresentDrawInfo> draws;
    blit_swapchain.DrawToFrame(rasterizer, frame, framebuffers,
                               render_window.GetFramebufferLayout(), swapchain.GetImageCount(),
                               swapchain.GetImageViewFormat(), false, sources,
                               capture ? &draws : nullptr);
    if (capture) {
        SCOPE_EXIT { present_diagnostic_pending.store(false, std::memory_order_relaxed); };
        CapturePresentDiagnostic(*frame, framebuffers, sources, draws);
    }
    if (scene_diagnostic) {
        FinishSceneDiagnostic(sources);
    }
    scheduler.Flush(*frame->render_ready);
    present_manager.Present(frame);

    gpu.RendererFrameEndNotify();
    if (g_dbg_render_crash_log) {
        fprintf(stderr, "[YUZU-DBG] Composite: WaitWorker start\n");
    }
    scheduler.WaitWorker();
    if (g_dbg_render_crash_log) {
        fprintf(stderr, "[YUZU-DBG] Composite: WaitWorker done, TickFrame start\n");
    }
    rasterizer.TickFrame();
    if (g_dbg_render_crash_log) {
        fprintf(stderr, "[YUZU-DBG] Composite: TickFrame done\n");
    }

    if (VideoCore::g_LineModeLogFrameIndex >= VideoCore::g_LineModeLogFrameCount) {
        VideoCore::g_LineModeLogFrameIndex = -1;
    }
    else if (VideoCore::g_LineModeLogFrameIndex >= 0) {
        ++VideoCore::g_LineModeLogFrameIndex;
    }
    if (VideoCore::g_LineModeLogRequest) {
        VideoCore::g_LineModeLogFrameIndex = 0;
        VideoCore::g_LineModeLogRequest = false;
    }

    if (const u32 first_pass = scene_diagnostic_request.load(std::memory_order_acquire);
        first_pass != 0 && first_pass <= SceneDiagnostic::MaxPasses) {
        scene_diagnostic_request.store(SceneDiagnostic::Active, std::memory_order_relaxed);
        BeginSceneDiagnostic(first_pass);
    }
}

bool RendererVulkan::RequestPresentDiagnostic() {
    return !present_diagnostic_pending.exchange(true, std::memory_order_relaxed);
}

bool RendererVulkan::RequestSceneDiagnostic(u32 first_pass, u64 fragment_hash, u32 descriptor) {
    u32 expected = 0;
    if (first_pass == 0 || first_pass > SceneDiagnostic::MaxPasses ||
        !scene_diagnostic_request.compare_exchange_strong(expected, SceneDiagnostic::Reserved,
                                                          std::memory_order_acquire)) {
        return false;
    }
    scene_diagnostic_fragment_hash = fragment_hash;
    scene_diagnostic_descriptor = descriptor;
    scene_diagnostic_request.store(first_pass, std::memory_order_release);
    return true;
}

void RendererVulkan::BeginSceneDiagnostic(u32 first_pass) {
    const auto directory = Common::FS::GetYuzuPath(Common::FS::YuzuPath::ScreenshotsDir);
    if (!Common::FS::CreateDirs(directory)) {
        LOG_ERROR(Render_Vulkan, "scenediag: cannot create screenshots directory");
        scene_diagnostic_request.store(0, std::memory_order_release);
        return;
    }
    const auto stamp = std::chrono::system_clock::now().time_since_epoch() /
                       std::chrono::nanoseconds{1};
    scene_diagnostic = std::make_unique<SceneDiagnostic>();
    auto& capture = *scene_diagnostic;
    capture.directory = directory;
    capture.prefix = fmt::format("scenediag_{}", stamp);
    capture.first_pass = first_pass;
    capture.readbacks.reserve(SceneDiagnostic::MaxImages);
    capture.manifest = fmt::format("first_pass={}\npass\tslot\tdepth\tsamples\taddress\timage\t"
                                   "storage\tview\twidth\theight\tmip\tlayer\tpreview\n", first_pass);
    scheduler.SetScenePassCallback([this, &capture](VkExtent2D area, VkSampleCountFlagBits samples,
                                                   bool depth, auto attachments) {
        const u32 pass = ++capture.pass_count;
        capture.configurations_in_pass = 0;
        if (pass > SceneDiagnostic::MaxPasses) {
            return;
        }
        if (attachments.empty()) {
            fmt::format_to(std::back_inserter(capture.manifest), "{}\t-\t{}\t{}\t-\n", pass,
                           depth, static_cast<u32>(samples));
        }
        for (const auto& attachment : attachments) {
            auto image = attachment.source;
            image.extent.width = std::min(image.extent.width, area.width);
            image.extent.height = std::min(image.extent.height, area.height);
            const auto size = DiagnosticPixelSize(image.storage_format);
            const auto bytes = static_cast<VkDeviceSize>(image.extent.width) * image.extent.height * size;
            std::string status;
            if (!image.can_download || samples != VK_SAMPLE_COUNT_1_BIT || !image.image || !bytes) {
                status = "unsupported";
            } else if (pass < capture.first_pass || capture.readbacks.size() >= SceneDiagnostic::MaxImages ||
                       bytes > SceneDiagnostic::MaxBytes - capture.bytes) {
                status = "outside_page_or_budget";
            } else {
                status = fmt::format("{}_p{:04}_rt{}.png", capture.prefix, pass, attachment.slot);
                vk::Buffer buffer;
                try {
                    buffer = CreateWrappedBuffer(memory_allocator, bytes, MemoryUsage::Download);
                } catch (const vk::Exception& error) {
                    if (error.GetResult() == VK_ERROR_DEVICE_LOST) {
                        throw;
                    }
                    LOG_WARNING(Render_Vulkan, "scenediag: readback allocation failed: {}", error.what());
                    status = "allocation_failed";
                }
                if (buffer) {
                    capture.readbacks.push_back({status, image, std::move(buffer), attachment.address, pass});
                    capture.bytes += bytes;
                    scheduler.Record([image, buffer = *capture.readbacks.back().buffer](vk::CommandBuffer cmdbuf) {
                        DownloadColorImage(cmdbuf, image.image, buffer,
                                           {image.extent.width, image.extent.height, 1},
                                           image.mip, image.layer);
                    });
                }
            }
            fmt::format_to(std::back_inserter(capture.manifest),
                           "{}\t{}\t{}\t{}\t{:#x}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", pass,
                           attachment.slot, depth, static_cast<u32>(samples), attachment.address,
                           fmt::ptr(image.image), static_cast<int>(image.storage_format),
                           static_cast<int>(image.view_format), image.extent.width,
                           image.extent.height, image.mip, image.layer, status);
        }
    });
    if (const u64 target = scene_diagnostic_fragment_hash; target != 0) {
        const u32 descriptor = scene_diagnostic_descriptor;
        capture.sample_result = fmt::format("sample_target={:#x} descriptor={} element=0\n",
                                            target, descriptor);
        scheduler.SetSceneSampleCallback([this, &capture, target, descriptor](
                                              u64 fragment_hash, auto samples) {
            const u32 pass = capture.pass_count + 1;
            if (capture.sample_readback || fragment_hash != target || pass < capture.first_pass ||
                pass > SceneDiagnostic::MaxPasses ||
                pass - capture.first_pass >= SceneDiagnostic::MaxBindingPasses) {
                return;
            }
            const auto match = std::ranges::find_if(samples, [descriptor](const auto& sample) {
                return sample.descriptor == descriptor && sample.element == 0;
            });
            if (match == samples.end()) {
                return;
            }
            const auto& sample = *match;
            const PresentImageSource image{
                .image = sample.image,
                .storage_format = sample.storage_format,
                .view_format = sample.view_format,
                .extent = sample.extent,
                .mip = sample.range.baseMipLevel,
                .layer = sample.range.baseArrayLayer,
                .can_download = sample.can_download,
            };
            const auto bytes = static_cast<VkDeviceSize>(image.extent.width) * image.extent.height *
                               DiagnosticPixelSize(image.storage_format);
            const auto report = [&](std::string_view status) {
                fmt::format_to(std::back_inserter(capture.sample_result),
                               "sample_before_pass={} address={:#x} image={} view={} "
                               "storage={} view_format={} size={}x{} mip={} layer={} status={}\n",
                               pass, sample.address, fmt::ptr(image.image), fmt::ptr(sample.view),
                               static_cast<int>(image.storage_format), static_cast<int>(image.view_format),
                               image.extent.width, image.extent.height, image.mip, image.layer, status);
            };
            if (!image.can_download || !image.image || !bytes) {
                report("unsupported");
                return;
            }
            if (bytes > SceneDiagnostic::MaxBytes - capture.bytes) {
                report("outside_budget");
                return;
            }
            vk::Buffer buffer;
            try {
                buffer = CreateWrappedBuffer(memory_allocator, bytes, MemoryUsage::Download);
            } catch (const vk::Exception& error) {
                if (error.GetResult() == VK_ERROR_DEVICE_LOST) {
                    throw;
                }
                report("allocation_failed");
                return;
            }
            if (!buffer) {
                report("allocation_failed");
                return;
            }
            const auto name = fmt::format("{}_p{:04}_fs{}.png", capture.prefix, pass, descriptor);
            report(name);
            capture.sample_readback.emplace(
                SceneDiagnostic::Readback{name, image, std::move(buffer), sample.address, pass});
            capture.bytes += bytes;
            scheduler.Record([image, buffer = *capture.sample_readback->buffer](vk::CommandBuffer cmdbuf) {
                DownloadColorImage(cmdbuf, image.image, buffer,
                                   {image.extent.width, image.extent.height, 1}, image.mip, image.layer);
            });
        });
    }
    scheduler.SetSceneBindingCallback([&capture](size_t pipeline_hash, u64 fragment_hash, bool vtg,
                                                 bool line, std::span<const SceneSampledImage> samples) {
        const u32 pass = capture.pass_count + 1;
        if (pass < capture.first_pass || pass > SceneDiagnostic::MaxPasses ||
            pass - capture.first_pass >= SceneDiagnostic::MaxBindingPasses) {
            return;
        }
        const u32 configuration = ++capture.configurations_in_pass;
        const size_t rows = std::max<size_t>(1, samples.size());
        if (configuration > SceneDiagnostic::MaxConfigurationsPerPass ||
            rows > SceneDiagnostic::MaxBindingRows - capture.binding_count) {
            ++capture.skipped_configurations;
            return;
        }
        const auto path = vtg ? "vtg_passthrough" : "graphics";
        const auto prefix = fmt::format("fs\t{}\t{}\t{:#x}\t{:#x}\t{}\t{}\t", pass,
                                        configuration, pipeline_hash, fragment_hash, path, line);
        if (samples.empty()) {
            fmt::format_to(std::back_inserter(capture.binding_rows), "{}-\n", prefix);
        }
        for (const auto& sample : samples) {
            fmt::format_to(std::back_inserter(capture.binding_rows),
                           "{}{}\t{}\t{}\t{:#x}\t{}\t{}\t{}\t{}\t{}\t{:#x}\t{}\t{}\t{}\t{}\n",
                           prefix, sample.descriptor, sample.element, sample.texture_type,
                           sample.address, fmt::ptr(sample.image), fmt::ptr(sample.view),
                           fmt::ptr(sample.sampler), static_cast<int>(sample.storage_format),
                           static_cast<int>(sample.view_format), sample.range.aspectMask,
                           sample.range.baseMipLevel, sample.range.levelCount,
                           sample.range.baseArrayLayer, sample.range.layerCount);
        }
        capture.binding_count += static_cast<u32>(rows);
    });
}

void RendererVulkan::FinishSceneDiagnostic(std::span<const PresentLayerSource> sources) {
    scheduler.SetSceneSampleCallback({});
    scheduler.SetSceneBindingCallback({});
    scheduler.SetScenePassCallback({});
    auto& capture = *scene_diagnostic;
    if (!capture.readbacks.empty() || capture.sample_readback) {
        scheduler.Finish();
    }
    for (size_t i = 0; i < sources.size(); ++i) {
        const auto& source = sources[i];
        fmt::format_to(std::back_inserter(capture.manifest),
                       "display_layer={} path={} image={} mip={} layer={} size={}x{}\n", i,
                       source.accelerated ? "accelerated" : "raw", fmt::ptr(source.source.image),
                       source.source.mip, source.source.layer, source.source.extent.width,
                       source.source.extent.height);
    }
    for (auto& entry : capture.readbacks) {
        SavePresentDiagnosticImage(capture.directory / entry.name, entry.image, entry.buffer,
                                   "scenediag");
    }
    if (auto& sample = capture.sample_readback; sample) {
        SavePresentDiagnosticImage(capture.directory / sample->name, sample->image, sample->buffer,
                                   "scenediag");
        const auto producer = std::find_if(capture.readbacks.rbegin(), capture.readbacks.rend(),
                                           [&](const auto& entry) {
            return entry.pass < sample->pass && entry.address == sample->address &&
                   entry.image.storage_format == sample->image.storage_format &&
                   entry.image.mip == sample->image.mip && entry.image.layer == sample->image.layer;
        });
        if (producer != capture.readbacks.rend()) {
            const u32 width = std::min(producer->image.extent.width, sample->image.extent.width);
            const u32 height = std::min(producer->image.extent.height, sample->image.extent.height);
            const size_t pixel_size = DiagnosticPixelSize(sample->image.storage_format);
            const auto a = producer->buffer.Mapped();
            const auto b = sample->buffer.Mapped();
            size_t different = 0;
            for (u32 y = 0; y < height; ++y) {
                const auto* src = a.data() + y * producer->image.extent.width * pixel_size;
                const auto* dst = b.data() + y * sample->image.extent.width * pixel_size;
                for (u32 x = 0; x < width; ++x) {
                    different += std::memcmp(src + x * pixel_size, dst + x * pixel_size, pixel_size) != 0;
                }
            }
            fmt::format_to(std::back_inserter(capture.sample_result),
                           "sample_compare_candidate={} region={}x{} different_raw_texels={}\n",
                           producer->name, width, height, different);
        } else {
            capture.sample_result += "sample_compare_candidate=not_captured\n";
        }
    } else if (!capture.sample_result.empty()) {
        capture.sample_result += "sample_capture=not_captured\n";
    }
    const auto manifest = capture.directory / (capture.prefix + ".txt");
    const auto filename = Common::FS::PathToUTF8String(manifest);
    const auto summary = fmt::format("passes={} previews={} metadata_limit={} bytes={}\n",
                                     capture.pass_count, capture.readbacks.size(),
                                     SceneDiagnostic::MaxPasses, capture.bytes);
    const auto binding_summary = fmt::format(
        "fs_configurations_skipped={} fs_rows={} fs_pass_limit={} fs_configurations_per_pass={}\n",
        capture.skipped_configurations, capture.binding_count, SceneDiagnostic::MaxBindingPasses,
        SceneDiagnostic::MaxConfigurationsPerPass);
    constexpr std::string_view binding_header =
        "kind\tpass\tconfiguration\tpipeline\tfragment\tpath\tline\ttexture_descriptor\t"
        "element\ttexture_type\taddress\timage\tview\tsampler\tstorage_format\tview_format\t"
        "aspect\tbase_mip\tmip_count\tbase_layer\tlayer_count\n";
    if (!(std::ofstream(manifest) << capture.manifest << binding_header << capture.binding_rows
                                 << capture.sample_result << binding_summary << summary)) {
        LOG_ERROR(Render_Vulkan, "scenediag: cannot write {}", filename);
    } else {
        LOG_INFO(Render_Vulkan, "scenediag: {}: {}", filename, summary);
    }
    scene_diagnostic.reset();
    scene_diagnostic_request.store(0, std::memory_order_release);
}

void RendererVulkan::CapturePresentDiagnostic(const Frame& frame,
                                              std::span<const Tegra::FramebufferConfig> configs,
                                              std::span<const PresentLayerSource> sources,
                                              std::span<const PresentDrawInfo> draws) {
    const auto directory = Common::FS::GetYuzuPath(Common::FS::YuzuPath::ScreenshotsDir);
    if (!Common::FS::CreateDirs(directory)) {
        LOG_ERROR(Render_Vulkan, "presentdiag: cannot create screenshots directory");
        return;
    }
    const auto stamp = std::chrono::system_clock::now().time_since_epoch() /
                       std::chrono::nanoseconds{1};
    const auto prefix = fmt::format("presentdiag_{}", stamp);
    struct Readback {
        std::string name;
        PresentImageSource image;
        vk::Buffer buffer;
    };
    std::vector<Readback> readbacks;
    VkDeviceSize total_bytes = 0;
    constexpr VkDeviceSize MaxReadbackBytes = 128 * 1024 * 1024;
    const auto add_readback = [&](std::string name, const PresentImageSource& image) {
        const auto bytes = static_cast<VkDeviceSize>(image.extent.width) * image.extent.height *
                           DiagnosticPixelSize(image.storage_format);
        if (!image.can_download || !image.image || bytes == 0 ||
            bytes > MaxReadbackBytes - total_bytes) {
            LOG_WARNING(Render_Vulkan, "presentdiag: {} not read (unsupported or exceeds budget)",
                        name);
            return;
        }
        readbacks.push_back({std::move(name), image,
                             CreateWrappedBuffer(memory_allocator, bytes, MemoryUsage::Download)});
        total_bytes += bytes;
    };

    const PresentImageSource output{
        *frame.image, frame.image.Format(), swapchain.GetImageViewFormat(),
        {frame.width, frame.height}, 0, 0, true,
    };
    LOG_INFO(Render_Vulkan, "presentdiag: {} render output storage_format={} view_format={} layers={}",
             prefix, static_cast<int>(output.storage_format), static_cast<int>(output.view_format),
             sources.size());
    try {
        add_readback("composition", output);
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto& [image, accelerated, filtered] = sources[i];
            const auto& config = configs[i];
            LOG_INFO(Render_Vulkan,
                     "presentdiag: {} layer {} path={} storage_format={} view_format={} "
                     "size={}x{} mip={} array_layer={} postprocess={} addr={:#x} stride={} "
                     "guest_format={} blend={} transform={} crop=({},{},{},{})",
                     prefix, i, accelerated ? "accelerated" : "raw",
                     static_cast<int>(image.storage_format), static_cast<int>(image.view_format),
                     image.extent.width, image.extent.height, image.mip, image.layer, filtered,
                     config.address + config.offset, config.stride, static_cast<u32>(config.pixel_format),
                     static_cast<int>(config.blending), static_cast<u32>(config.transform_flags),
                     config.crop_rect.left, config.crop_rect.top, config.crop_rect.right,
                     config.crop_rect.bottom);
            add_readback(fmt::format("layer{}_source", i), image);
        }
    } catch (const vk::Exception& error) {
        LOG_ERROR(Render_Vulkan, "presentdiag: cannot allocate readback buffers: {}", error.what());
        return;
    }
    if (readbacks.empty()) {
        return;
    }

    scheduler.RequestOutsideRenderPassOperationContext();
    for (const auto& entry : readbacks) {
        scheduler.Record([image = entry.image, buffer = *entry.buffer](vk::CommandBuffer cmdbuf) {
            DownloadColorImage(cmdbuf, image.image, buffer,
                               {image.extent.width, image.extent.height, 1}, image.mip, image.layer);
        });
    }
    const auto probe_bytes = static_cast<VkDeviceSize>(frame.width) * frame.height *
                             DiagnosticPixelSize(output.storage_format);
    bool probes_captured = false;
    if (!draws.empty() && probe_bytes != 0 && probe_bytes <= (MaxReadbackBytes - total_bytes) / 2) {
        try {
            auto fixed = blit_swapchain.CreateDiagnosticFrame(frame, output.view_format);
            auto texture = blit_swapchain.CreateDiagnosticFrame(frame, output.view_format);
            auto fixed_buffer = CreateWrappedBuffer(memory_allocator, probe_bytes, MemoryUsage::Download);
            auto texture_buffer = CreateWrappedBuffer(memory_allocator, probe_bytes, MemoryUsage::Download);
            blit_swapchain.CaptureDiagnosticProbes(draws, fixed, texture, *fixed_buffer,
                                                   *texture_buffer);
            probes_captured = true;
            auto probe_output = output;
            probe_output.image = *fixed.image;
            SavePresentDiagnosticImage(directory / fmt::format("{}_fixed_color.png", prefix),
                                       probe_output, fixed_buffer);
            probe_output.image = *texture.image;
            SavePresentDiagnosticImage(directory / fmt::format("{}_known_texture.png", prefix),
                                       probe_output, texture_buffer);
        } catch (const vk::Exception& error) {
            if (error.GetResult() == VK_ERROR_DEVICE_LOST) {
                throw;
            }
            LOG_WARNING(Render_Vulkan, "presentdiag: cannot capture probes: {}", error.what());
        }
    } else {
        LOG_WARNING(Render_Vulkan, "presentdiag: probes skipped (unsupported or exceeds budget)");
    }
    if (!probes_captured) {
        scheduler.Finish();
    }
    for (auto& entry : readbacks) {
        SavePresentDiagnosticImage(directory / fmt::format("{}_{}.png", prefix, entry.name),
                                   entry.image, entry.buffer);
    }
}

vk::Buffer RendererVulkan::RenderToBuffer(std::span<const Tegra::FramebufferConfig> framebuffers,
                                          const Layout::FramebufferLayout& layout, VkFormat format,
                                          VkDeviceSize buffer_size) {
    auto frame = [&]() {
        Frame f{};
        f.width = layout.width;
        f.height = layout.height;
        f.image = CreateWrappedImage(memory_allocator, VkExtent2D{f.width, f.height}, format,
                                     VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        f.image_view = CreateWrappedImageView(device, f.image, format);
        f.framebuffer = blit_capture.CreateFramebuffer(layout, *f.image_view, format);
        return f;
    }();

    const char* marker = std::getenv("YUZU_VK_SCREENSHOT_MARKER");
    const bool mark_screenshot = marker && std::strcmp(marker, "1") == 0;
    auto dst_buffer = CreateWrappedBuffer(memory_allocator, buffer_size, MemoryUsage::Download);
    blit_capture.DrawToFrame(rasterizer, &frame, framebuffers, layout, 1, format, mark_screenshot);

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        DownloadColorImage(cmdbuf, *frame.image, *dst_buffer,
                           VkExtent3D{layout.width, layout.height, 1});
    });

    // Ensure the copy is fully completed before saving the capture
    scheduler.Finish();

    // Copy backing image data to the capture buffer
    dst_buffer.Invalidate();
    return dst_buffer;
}

void RendererVulkan::RenderScreenshot(std::span<const Tegra::FramebufferConfig> framebuffers) {
    if (!renderer_settings.screenshot_requested) {
        return;
    }

    const auto& layout{renderer_settings.screenshot_framebuffer_layout};
    const auto dst_buffer = RenderToBuffer(framebuffers, layout, VK_FORMAT_B8G8R8A8_UNORM,
                                           layout.width * layout.height * 4);

    std::memcpy(renderer_settings.screenshot_bits, dst_buffer.Mapped().data(),
                dst_buffer.Mapped().size());
    renderer_settings.screenshot_complete_callback(false);
    renderer_settings.screenshot_requested = false;
}

std::vector<u8> RendererVulkan::GetAppletCaptureBuffer() {
    using namespace VideoCore::Capture;

    std::vector<u8> out(VideoCore::Capture::TiledSize);

    if (!applet_frame.image) {
        return out;
    }

    const auto dst_buffer =
        CreateWrappedBuffer(memory_allocator, VideoCore::Capture::TiledSize, MemoryUsage::Download);

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        DownloadColorImage(cmdbuf, *applet_frame.image, *dst_buffer, CaptureImageExtent);
    });

    // Ensure the copy is fully completed before writing the capture
    scheduler.Finish();

    // Swizzle image data to the capture buffer
    dst_buffer.Invalidate();
    Tegra::Texture::SwizzleTexture(out, dst_buffer.Mapped(), BytesPerPixel, LinearWidth,
                                   LinearHeight, LinearDepth, BlockHeight, BlockDepth);

    return out;
}

void RendererVulkan::RenderAppletCaptureLayer(
    std::span<const Tegra::FramebufferConfig> framebuffers) {
    if (!applet_frame.image) {
        applet_frame.image = CreateWrappedImage(memory_allocator, CaptureImageSize, CaptureFormat,
                                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
        applet_frame.image_view = CreateWrappedImageView(device, applet_frame.image, CaptureFormat);
        applet_frame.framebuffer = blit_applet.CreateFramebuffer(
            VideoCore::Capture::Layout, *applet_frame.image_view, CaptureFormat);
    }

    blit_applet.DrawToFrame(rasterizer, &applet_frame, framebuffers, VideoCore::Capture::Layout, 1,
                            CaptureFormat);
}

} // namespace Vulkan
