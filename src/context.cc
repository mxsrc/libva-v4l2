/*
 * Copyright (C) 2007 Intel Corporation
 * Copyright (C) 2016 Florent Revest <florent.revest@free-electrons.com>
 * Copyright (C) 2018 Paul Kocialkowski <paul.kocialkowski@bootlin.com>
 * Copyright (C) 2023 Max Schettler <max.schettler@posteo.de>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a
 * copy of this software and associated documentation files (the
 * "Software"), to deal in the Software without restriction, including
 * without limitation the rights to use, copy, modify, merge, publish,
 * distribute, sub license, and/or sell copies of the Software, and to
 * permit persons to whom the Software is furnished to do so, subject to
 * the following conditions:
 *
 * The above copyright notice and this permission notice (including the
 * next paragraph) shall be included in all copies or substantial portions
 * of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
 * OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
 * MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
 * IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
 * ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
 * TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
 * SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */

#include "context.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>

extern "C" {
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <va/va.h>
}

#include "config.h"
#include "driver.h"
#include "h264.h"
#include "mpeg2.h"
#include "surface.h"
#include "utils.h"
#include "v4l2.h"
#include "vp8.h"
#ifdef ENABLE_VP9
#include "vp9.h"
#endif

namespace {

// Initial pool size: a full H.264 DPB, the frame being decoded, and a few frames held by the client. Clients may pass
// no render targets to vaCreateContext and may hold more surfaces (FFmpeg uses 23 for typical x264 streams), so the
// pool grows on demand.
constexpr size_t MIN_CAPTURE_BUFFERS = 16 + 1 + 3;

} // namespace

std::set<VAProfile> Context::supported_profiles(const std::vector<V4L2M2MDevice>& devices)
{
    std::set<VAProfile> result;
    for (auto&& device : devices) {
        for (auto&& profile : MPEG2Context::supported_profiles(device)) {
            result.insert(profile);
        }
        for (auto&& profile : H264Context::supported_profiles(device)) {
            result.insert(profile);
        }
        for (auto&& profile : VP8Context::supported_profiles(device)) {
            result.insert(profile);
        }
#ifdef ENABLE_VP9
        for (auto&& profile : VP9Context::supported_profiles(device)) {
            result.insert(profile);
        }
#endif
    }
    return result;
}

Context* Context::create(DriverData* driver_data, VAProfile profile, int picture_width, int picture_height,
    std::span<VASurfaceID> surface_ids)
{
    for (auto&& device : driver_data->devices) {
        if (MPEG2Context::supported_profiles(device).contains(profile)) {
            return new MPEG2Context(driver_data, device, picture_width, picture_height, surface_ids);
        }
        if (H264Context::supported_profiles(device).contains(profile)) {
            return new H264Context(driver_data, device, profile, picture_width, picture_height, surface_ids);
        }
        if (VP8Context::supported_profiles(device).contains(profile)) {
            return new VP8Context(driver_data, device, picture_width, picture_height, surface_ids);
        }
#ifdef ENABLE_VP9
        if (VP9Context::supported_profiles(device).contains(profile)) {
            return new VP9Context(driver_data, device, picture_width, picture_height, surface_ids);
        }
#endif
    }

    throw std::invalid_argument("Unimplemented profile");
}

Context::Context(DriverData* driver_data, V4L2M2MDevice& dev, fourcc pixelformat, int picture_width, int picture_height,
    std::span<VASurfaceID> surface_ids)
    : render_surface_id(VA_INVALID_ID)
    , picture_width(picture_width)
    , picture_height(picture_height)
    , driver_data(driver_data)
    , device(dev)
{
    device.set_format(device.output_buf_type, pixelformat, picture_width, picture_height);

    // The capture formats offered depend on the output format.
    const auto format = matching_format(device, VA_RT_FORMAT_YUV420);
    if (format == formats.end()) {
        throw std::invalid_argument("No supported capture format");
    }
    device.set_format(device.capture_buf_type, format->v4l2.format, picture_width, picture_height);

    const auto& driver_format = device.capture_format.fmt.pix_mp;
    if (format->v4l2.derive_layout) { // (logical) single plane
        destination_layout = format->v4l2.derive_layout(driver_format.width, driver_format.height);
    } else {
        for (unsigned i = 0; i < driver_format.num_planes; i += 1) {
            destination_layout.push_back({
                i,
                driver_format.plane_fmt[i].sizeimage,
                driver_format.plane_fmt[i].bytesperline,
                (i > 0) ? (destination_layout[i - 1].offset + destination_layout[i - 1].size) : 0,
            });
        }
    }

    try {
        capture_bindings.resize(
            device.request_buffers(device.capture_buf_type, std::max(surface_ids.size(), MIN_CAPTURE_BUFFERS)),
            VA_INVALID_SURFACE);

        for (auto surface_id : surface_ids) {
            bind_surface(surface_id);
        }

        // Decoding completes within vaEndPicture, so one bitstream buffer suffices.
        device.request_buffers(device.output_buf_type, 1);

        device.set_streaming(true);
    } catch (...) {
        release();
        throw;
    }
}

Context::~Context()
{
    release();
}

void Context::release()
{
    for (auto surface_id : capture_bindings) {
        if (surface_id != VA_INVALID_SURFACE) {
            auto& surface = driver_data->surfaces.at(surface_id);
            surface.destination_buffer.reset();
            surface.logical_destination_layout.clear();
        }
    }
    if (driver_data->surfaces.contains(render_surface_id)) {
        driver_data->surfaces.at(render_surface_id).source_buffer.reset();
    }

    device.set_streaming(false);
    device.request_buffers(device.capture_buf_type, 0);
    device.request_buffers(device.output_buf_type, 0);
}

void Context::bind_surface(VASurfaceID surface_id)
{
    if (std::ranges::find(capture_bindings, surface_id) != capture_bindings.end()) {
        return;
    }

    auto& surface = driver_data->surfaces.at(surface_id);
    if (surface.destination_buffer) {
        throw std::runtime_error("Surface is bound to another context");
    }

    auto free = std::ranges::find(capture_bindings, VA_INVALID_SURFACE);
    if (free == capture_bindings.end()) {
        const auto size = capture_bindings.size();
        if (!device.create_buffers(device.capture_buf_type, 1)) {
            throw std::runtime_error("No free CAPTURE buffer, queue limit reached");
        }
        capture_bindings.resize(size + 1, VA_INVALID_SURFACE);
        free = capture_bindings.begin() + size;
    }
    *free = surface_id;

    surface.destination_buffer = std::cref(device.buffer(device.capture_buf_type, free - capture_bindings.begin()));
    surface.logical_destination_layout = destination_layout;
}

void Context::unbind_surface(VASurfaceID surface_id)
{
    std::ranges::replace(capture_bindings, surface_id, VA_INVALID_SURFACE);
}

VAStatus createContext(VADriverContextP va_context, VAConfigID config_id, int picture_width, int picture_height,
    int flags, VASurfaceID* surface_ids, int surfaces_count, VAContextID* context_id)
{
    // FIXME: Should create own V4L2M2MDevice to localize settings?
    auto driver_data = static_cast<DriverData*>(va_context->pDriverData);

    if (!driver_data->configs.contains(config_id)) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    const auto& config = driver_data->configs.at(config_id);

    auto surfaces = std::span(surface_ids, surfaces_count);
    for (auto&& surface : surfaces) {
        if (!driver_data->surfaces.contains(surface)) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    try {
        *context_id = smallest_free_key(driver_data->contexts);
        auto [context, inserted] = driver_data->contexts.emplace(std::make_pair(
            *context_id, Context::create(driver_data, config.profile, picture_width, picture_height, surfaces)));
        if (!inserted) {
            error_log(va_context, "Failed to create context\n");
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
    } catch (std::exception& e) {
        error_log(va_context, "Failed to create context: %s\n", e.what());
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    return VA_STATUS_SUCCESS;
}

VAStatus destroyContext(VADriverContextP va_context, VAContextID context_id)
{
    auto driver_data = static_cast<DriverData*>(va_context->pDriverData);

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    if (!driver_data->contexts.contains(context_id)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    driver_data->contexts.erase(context_id);

    return VA_STATUS_SUCCESS;
}
