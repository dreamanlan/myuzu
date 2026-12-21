// SPDX-FileCopyrightText: 2015 Citra Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <thread>
#include <utility>

#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "video_core/renderer_base.h"

namespace VideoCore {

RendererBase::RendererBase(Core::Frontend::EmuWindow& window_,
                           std::unique_ptr<Core::Frontend::GraphicsContext> context_)
    : render_window{window_}, context{std::move(context_)} {
    RefreshBaseSettings();
}

RendererBase::~RendererBase() = default;

void RendererBase::RefreshBaseSettings() {
    UpdateCurrentFramebufferLayout();
}

void RendererBase::UpdateCurrentFramebufferLayout() {
    const Layout::FramebufferLayout& layout = render_window.GetFramebufferLayout();

    render_window.UpdateCurrentFramebufferLayout(layout.width, layout.height);
}

bool RendererBase::IsScreenshotPending() const {
    std::scoped_lock lock{screenshot_mutex};
    return screenshot_request.has_value() || screenshot_in_progress;
}

u64 RendererBase::RequestScreenshot(void* data, std::function<void(bool)> callback,
                                    const Layout::FramebufferLayout& layout) {
    std::scoped_lock lock{screenshot_mutex};
    if (screenshot_request || screenshot_in_progress) {
        return 0;
    }
    const u64 id = ++next_screenshot_id;
    screenshot_request.emplace(ScreenshotRequest{data, std::move(callback), layout, id});
    return id;
}

bool RendererBase::CancelScreenshot(u64 request_id) {
    std::scoped_lock lock{screenshot_mutex};
    if (!screenshot_request || screenshot_request->id != request_id) {
        return false;
    }
    screenshot_request.reset();
    return true;
}

std::optional<RendererBase::ScreenshotRequest> RendererBase::BeginScreenshot() {
    std::scoped_lock lock{screenshot_mutex};
    if (!screenshot_request) {
        return std::nullopt;
    }
    screenshot_in_progress = true;
    return std::exchange(screenshot_request, std::nullopt);
}

void RendererBase::FinishScreenshot(ScreenshotRequest request, bool invert_y) {
    {
        std::scoped_lock lock{screenshot_mutex};
        screenshot_in_progress = false;
    }
    std::thread{std::move(request.callback), invert_y}.detach();
}

} // namespace VideoCore
