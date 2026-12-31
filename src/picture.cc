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

#include "picture.h"

#include <cassert>
#include <cstring>
#include <functional>
#include <system_error>

extern "C" {
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <va/va.h>
}

#include "context.h"
#include "driver.h"
#include "media.h"
#include "surface.h"
#include "utils.h"
#include "v4l2.h"

using fourcc = uint32_t;

namespace {

// Makes the surface available for the next vaBeginPicture, whether decoding succeeded or not.
void finish_picture(Context& context, Surface& surface)
{
    surface.status = VASurfaceReady;
    surface.source_buffer.reset();
    surface.source_size_used = 0;

    context.render_surface_id = VA_INVALID_ID;
    memset(&surface.params, 0, sizeof(surface.params));
}

// Buffers left queued after a failure would be paired with the next request, so restarting the stream returns them.
// The request may be in any state, a new one is allocated for the next picture.
VAStatus abort_picture(VADriverContextP va_context, Context& context, Surface& surface, VAStatus status, bool queued)
{
    if (queued) {
        try {
            context.device.set_streaming(false);
            context.device.set_streaming(true);
        } catch (std::system_error& e) {
            error_log(va_context, "Failed to restart streaming: %s\n", e.what());
        }
    }
    if (surface.request_fd >= 0) {
        close(surface.request_fd);
        surface.request_fd = -1;
    }
    finish_picture(context, surface);
    return status;
}

} // namespace

VAStatus beginPicture(VADriverContextP va_context, VAContextID context_id, VASurfaceID surface_id)
{
    auto driver_data = static_cast<DriverData*>(va_context->pDriverData);

    if (!driver_data->contexts.contains(context_id)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    auto& context = *driver_data->contexts.at(context_id);

    if (!driver_data->surfaces.contains(surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    auto& surface = driver_data->surfaces.at(surface_id);

    if (surface.status == VASurfaceRendering) {
        return VA_STATUS_ERROR_SURFACE_BUSY;
    }

    try {
        context.bind_surface(surface_id);
    } catch (std::runtime_error& e) {
        error_log(va_context, "Failed to bind surface: %s\n", e.what());
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    surface.source_buffer = std::cref(context.source_buffer());

    surface.status = VASurfaceRendering;
    context.render_surface_id = surface_id;

    return VA_STATUS_SUCCESS;
}

VAStatus renderPicture(VADriverContextP va_context, VAContextID context_id, VABufferID* buffers_ids, int buffers_count)
{
    auto driver_data = static_cast<DriverData*>(va_context->pDriverData);
    int rc;
    int i;

    if (!driver_data->contexts.contains(context_id)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    const auto& context = *driver_data->contexts.at(context_id);

    if (!driver_data->surfaces.contains(context.render_surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    for (i = 0; i < buffers_count; i++) {
        if (!driver_data->buffers.contains(buffers_ids[i])) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }

        rc = context.store_buffer(driver_data->buffers.at(buffers_ids[i]));
        if (rc != VA_STATUS_SUCCESS)
            return rc;
    }

    return VA_STATUS_SUCCESS;
}

VAStatus endPicture(VADriverContextP va_context, VAContextID context_id)
{
    auto driver_data = static_cast<DriverData*>(va_context->pDriverData);
    VAStatus status;

    if (!driver_data->contexts.contains(context_id)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    auto& context = *driver_data->contexts.at(context_id);

    // vaBeginPicture may have failed, then there is no picture to end.
    if (!driver_data->surfaces.contains(context.render_surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    auto& surface = driver_data->surfaces.at(context.render_surface_id);

    gettimeofday(&surface.timestamp, NULL);

    if (context.device.media_fd >= 0) {
        if (surface.request_fd < 0) {
            surface.request_fd = media_request_alloc(context.device.media_fd);
        }

        status = context.set_controls();
        if (status != VA_STATUS_SUCCESS) {
            error_log(va_context, "Failed to set controls\n");
            return abort_picture(va_context, context, surface, status, false);
        }
    }

    try {
        surface.destination_buffer->get().queue();
        surface.source_buffer->get().queue(surface.request_fd, &surface.timestamp, surface.source_size_used);
    } catch (std::system_error& e) {
        error_log(va_context, "Unable to queue buffer: %s\n", e.what());
        return abort_picture(va_context, context, surface, VA_STATUS_ERROR_OPERATION_FAILED, true);
    }

    if (surface.request_fd >= 0) {
        try {
            media_request_queue(surface.request_fd);
            media_request_wait_completion(surface.request_fd);
            media_request_reinit(surface.request_fd);
        } catch (std::runtime_error& e) {
            error_log(va_context, "Failed to process request: %s\n", e.what());
            return abort_picture(va_context, context, surface, VA_STATUS_ERROR_OPERATION_FAILED, true);
        }
    }

    bool decoded;
    try {
        decoded = surface.source_buffer->get().dequeue();
        decoded = surface.destination_buffer->get().dequeue() && decoded;
    } catch (std::system_error& e) {
        error_log(va_context, "Failed to dequeue buffer: %s\n", e.what());
        return abort_picture(va_context, context, surface, VA_STATUS_ERROR_OPERATION_FAILED, true);
    }

    finish_picture(context, surface);
    if (!decoded) {
        error_log(va_context, "Driver flagged the decoded buffer as erroneous\n");
        return VA_STATUS_ERROR_DECODING_ERROR;
    }

    return VA_STATUS_SUCCESS;
}
