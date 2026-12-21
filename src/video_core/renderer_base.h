// SPDX-FileCopyrightText: 2014 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#include "common/common_funcs.h"
#include "common/common_types.h"
#include "core/frontend/framebuffer_layout.h"
#include "video_core/gpu.h"
#include "video_core/rasterizer_interface.h"

namespace Core::Frontend {
class EmuWindow;
class GraphicsContext;
} // namespace Core::Frontend

namespace VideoCore {

class RendererBase {
public:
    YUZU_NON_COPYABLE(RendererBase);
    YUZU_NON_MOVEABLE(RendererBase);

    explicit RendererBase(Core::Frontend::EmuWindow& window,
                          std::unique_ptr<Core::Frontend::GraphicsContext> context);
    virtual ~RendererBase();

    /// Finalize rendering the guest frame and draw into the presentation texture
    virtual void Composite(std::span<const Tegra::FramebufferConfig> layers) = 0;

    /// Arm a one-shot capture of the next displayed frame's composition inputs and output.
    virtual bool RequestPresentDiagnostic() { return false; }

    /// Arm a one-shot trace of the next complete presentation interval's graphics attachments.
    virtual bool RequestSceneDiagnostic(u32 first_pass, u64 fragment_hash, u32 descriptor) {
        return false;
    }

    virtual bool RequestDrawDiagnostic(u32 pass, u64 fragment_hash, u32 first_draw, u32 count,
                                       u32 slot, u32 texture_descriptor) {
        return false;
    }

    /// Get the tiled applet layer capture buffer
    virtual std::vector<u8> GetAppletCaptureBuffer() = 0;

    [[nodiscard]] virtual RasterizerInterface* ReadRasterizer() = 0;

    [[nodiscard]] virtual std::string GetDeviceVendor() const = 0;

    // Getter/setter functions:
    // ------------------------

    [[nodiscard]] f32 GetCurrentFPS() const {
        return m_current_fps;
    }

    [[nodiscard]] int GetCurrentFrame() const {
        return m_current_frame;
    }

    [[nodiscard]] Core::Frontend::GraphicsContext& Context() {
        return *context;
    }

    [[nodiscard]] const Core::Frontend::GraphicsContext& Context() const {
        return *context;
    }

    [[nodiscard]] Core::Frontend::EmuWindow& GetRenderWindow() {
        return render_window;
    }

    [[nodiscard]] const Core::Frontend::EmuWindow& GetRenderWindow() const {
        return render_window;
    }

    /// Refreshes the settings common to all renderers
    void RefreshBaseSettings();

    /// Returns true if a screenshot is queued or being read back.
    bool IsScreenshotPending() const;

    /// Request a screenshot of the next frame. Returns zero when the slot is busy.
    u64 RequestScreenshot(void* data, std::function<void(bool)> callback,
                          const Layout::FramebufferLayout& layout);
    bool CancelScreenshot(u64 request_id);

protected:
    struct ScreenshotRequest {
        void* data;
        std::function<void(bool)> callback;
        Layout::FramebufferLayout layout;
        u64 id;
    };

    std::optional<ScreenshotRequest> BeginScreenshot();
    void FinishScreenshot(ScreenshotRequest request, bool invert_y);

    Core::Frontend::EmuWindow& render_window; ///< Reference to the render window handle.
    std::unique_ptr<Core::Frontend::GraphicsContext> context;
    f32 m_current_fps = 0.0f; ///< Current framerate, should be set by the renderer
    int m_current_frame = 0;  ///< Current frame, should be set by the renderer

private:
    /// Updates the framebuffer layout of the contained render window handle.
    void UpdateCurrentFramebufferLayout();

    mutable std::mutex screenshot_mutex;
    std::optional<ScreenshotRequest> screenshot_request;
    u64 next_screenshot_id = 0;
    bool screenshot_in_progress = false;
};

} // namespace VideoCore
