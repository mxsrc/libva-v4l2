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

std::optional<std::pair<std::reference_wrapper<V4L2M2MDevice>, fourcc>> Context::decoder(
    std::vector<V4L2M2MDevice>& devices, VAProfile profile)
{
    for (auto&& device : devices) {
        if (MPEG2Context::supported_profiles(device).contains(profile)) {
            return std::pair { std::ref(device), MPEG2Context::bitstream_format };
        }
        if (H264Context::supported_profiles(device).contains(profile)) {
            return std::pair { std::ref(device), H264Context::bitstream_format };
        }
        if (VP8Context::supported_profiles(device).contains(profile)) {
            return std::pair { std::ref(device), VP8Context::bitstream_format };
        }
#ifdef ENABLE_VP9
        if (VP9Context::supported_profiles(device).contains(profile)) {
            return std::pair { std::ref(device), VP9Context::bitstream_format };
        }
#endif
    }
    return std::nullopt;
}

Context* Context::create(DriverData* driver_data, VAProfile profile, int picture_width, int picture_height,
    std::span<VASurfaceID> surface_ids)
{
    const auto decoder = Context::decoder(driver_data->devices, profile);
    if (!decoder) {
        throw std::invalid_argument("Unimplemented profile");
    }
    auto& [device, codec] = *decoder;

    switch (codec) {
    case MPEG2Context::bitstream_format:
        return new MPEG2Context(driver_data, device, picture_width, picture_height, surface_ids);
    case H264Context::bitstream_format:
        return new H264Context(driver_data, device, profile, picture_width, picture_height, surface_ids);
    case VP8Context::bitstream_format:
        return new VP8Context(driver_data, device, picture_width, picture_height, surface_ids);
#ifdef ENABLE_VP9
    case VP9Context::bitstream_format:
        return new VP9Context(driver_data, device, picture_width, picture_height, surface_ids);
#endif
    }
    throw std::invalid_argument("Unimplemented profile");
}

Context::Context(DriverData* driver_data, V4L2M2MDevice& dev, fourcc codec, int picture_width, int picture_height,
    std::span<VASurfaceID> surface_ids)
    : render_surface_id(VA_INVALID_ID)
    , picture_width(picture_width)
    , picture_height(picture_height)
    , driver_data(driver_data)
    , device(dev.video_path, dev.media_path)
    , allocator(dev)
    , codec(codec)
    , destination_layout(negotiate_decode_format(device, codec, picture_width, picture_height))
    , destination_sizes(device.plane_sizes(device.capture_buf_type))
{
    try {
        // Slots hold no memory, so take as many as the queue allows.
        capture_bindings.resize(device.request_capture_slots(VIDEO_MAX_FRAME), VA_INVALID_SURFACE);

        for (auto surface_id : surface_ids) {
            prepare_surface(surface_id);
        }

        // Decoding completes within vaEndPicture, so one bitstream buffer suffices.
        device.request_output_buffers(1);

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
    if (driver_data->surfaces.contains(render_surface_id)) {
        driver_data->surfaces.at(render_surface_id).source_buffer.reset();
    }

    device.set_streaming(false);
    device.request_capture_slots(0);
    device.request_output_buffers(0);
}

void Context::prepare_surface(VASurfaceID surface_id)
{
    auto& surface = driver_data->surfaces.at(surface_id);
    const auto pixelformat = device.capture_format.fmt.pix_mp.pixelformat;
    if (surface.memory.fits(pixelformat, destination_layout, destination_sizes)) {
        return;
    }

    if (surface.exported || surface.derived_images > 0) {
        throw std::runtime_error("Surface memory does not fit the decoder and the client holds it");
    }
    surface.memory = SurfaceMemory(allocator, codec, picture_width, picture_height);
    if (!surface.memory.fits(pixelformat, destination_layout, destination_sizes)) {
        throw std::runtime_error("Allocated surface memory does not fit the decoder");
    }
}

void Context::unbind_surface(VASurfaceID surface_id)
{
    std::ranges::replace(capture_bindings, surface_id, VA_INVALID_SURFACE);
}

void Context::queue_destination(VASurfaceID surface_id)
{
    const auto& surface = driver_data->surfaces.at(surface_id);

    auto slot = std::ranges::find(capture_bindings, surface_id);
    if (slot == capture_bindings.end()) {
        slot = std::ranges::find(capture_bindings, VA_INVALID_SURFACE);
    }
    if (slot == capture_bindings.end()) {
        const auto references = reference_surfaces(surface);
        slot = std::ranges::find_if(
            capture_bindings, [&](auto bound) { return std::ranges::find(references, bound) == references.end(); });
    }
    if (slot == capture_bindings.end()) {
        throw std::runtime_error("Every CAPTURE slot holds a reference frame");
    }

    *slot = surface_id;
    device.queue_dmabuf(slot - capture_bindings.begin(), surface.memory.buffer);
}

bool Context::dequeue_destination() const
{
    return device.dequeue(device.capture_buf_type, V4L2_MEMORY_DMABUF);
}

VAStatus createContext(VADriverContextP va_context, VAConfigID config_id, int picture_width, int picture_height,
    int flags, VASurfaceID* surface_ids, int surfaces_count, VAContextID* context_id)
{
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
