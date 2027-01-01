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

#include "image.h"

#include <algorithm>
#include <cassert>
#include <cstring>
#include <mutex>
#include <span>
#include <system_error>
#include <va/va.h>

extern "C" {
#include <linux/videodev2.h>
}

#include "buffer.h"
#include "driver.h"
#include "format.h"
#include "surface.h"
#include "utils.h"
#include "v4l2.h"

namespace {

VAStatus copy_surface_to_image(DriverData* driver_data, const Surface& surface, VAImage* image)
{
    unsigned int i;

    if (!driver_data->buffers.contains(image->buf)) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    auto& buffer = driver_data->buffers.at(image->buf);

    const auto& layout = surface.memory.layout;
    assert(image->num_planes == layout.size());
    for (i = 0; i < layout.size(); i++) {
        const auto& plane = layout[i];
        std::span<uint8_t> mapping;
        try {
            mapping = surface.memory.buffer.map(plane.physical_plane_index);
        } catch (std::system_error&) {
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        const auto source = mapping.data() + plane.offset;
        const auto dest = buffer.data.get() + image->offsets[i];

        // Image planes may be smaller than buffer due to decoding blocks
        const auto size = ((i < (layout.size() - 1)) ? image->offsets[i + 1] : image->data_size) - image->offsets[i];
        if (plane.pitch == image->pitches[i]) {
            std::copy_n(source, size, dest);
            continue;
        }

        // Drivers may pad rows, e.g. rkvdec aligns the width to 64
        const auto row_size = std::min(plane.pitch, image->pitches[i]);
        for (unsigned row = 0; row < size / image->pitches[i]; row += 1) {
            std::copy_n(source + row * plane.pitch, row_size, dest + row * image->pitches[i]);
        }
    }

    return VA_STATUS_SUCCESS;
}

} // namespace

VAStatus createImage(VADriverContextP context, VAImageFormat* format, int width, int height, VAImage* image)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    memset(image, 0, sizeof(*image));
    image->format = *format;
    image->width = width;
    image->height = height;

    BufferLayout (*derive_layout)(unsigned, unsigned) = nullptr;
    try {
        derive_layout = lookup_format(format->fourcc).v4l2.derive_layout;
    } catch (std::invalid_argument& e) { // TODO decouple planarity from format layout
        error_log(context, "Image format not specified\n");
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }
    if (!derive_layout) {
        error_log(context, "Image format not specified\n");
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }

    const auto layout = derive_layout(width, height);

    image->num_planes = layout.size();
    for (unsigned i = 0; i < image->num_planes; i += 1) {
        image->data_size += layout[i].size;
        image->pitches[i] = layout[i].pitch;
        image->offsets[i] = layout[i].offset;
    }

    VAStatus status = createBuffer(context, 0, VAImageBufferType, image->data_size, 1, NULL, &image->buf);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    image->image_id = smallest_free_key(driver_data->images);
    auto [image_it, inserted] = driver_data->images.emplace(std::make_pair(image->image_id, *image));
    if (!inserted) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    return VA_STATUS_SUCCESS;
}

VAStatus destroyImage(VADriverContextP context, VAImageID image_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->images.contains(image_id)) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }
    auto& image = driver_data->images.at(image_id);

    if (driver_data->buffers.contains(image.buf)) {
        const auto& buffer = driver_data->buffers.at(image.buf);
        if (buffer.mapped && driver_data->surfaces.contains(buffer.derived_surface_id)) {
            driver_data->surfaces.at(buffer.derived_surface_id).derived_images -= 1;
        }
    }

    VAStatus status = destroyBuffer(context, image.buf);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    if (!driver_data->images.erase(image_id)) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }

    return VA_STATUS_SUCCESS;
}

VAStatus deriveImage(VADriverContextP context, VASurfaceID surface_id, VAImage* image)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);
    VAImageFormat format;

    if (!driver_data->surfaces.contains(surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    auto& surface = driver_data->surfaces.at(surface_id);
    const auto& memory = surface.memory;

    // One VA buffer can't span planes in separate dma-bufs (NV12M), those images get a copy.
    if (memory.buffer.fds.size() > 1) {
        format.fourcc = VA_FOURCC_NV12;

        VAStatus status = createImage(context, &format, surface.width, surface.height, image);
        if (status != VA_STATUS_SUCCESS)
            return status;

        status = copy_surface_to_image(driver_data, surface, image);
        if (status != VA_STATUS_SUCCESS)
            return status;

        surface.status = VASurfaceReady;

        if (!driver_data->buffers.contains(image->buf)) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        driver_data->buffers.at(image->buf).derived_surface_id = surface_id;

        return VA_STATUS_SUCCESS;
    }

    std::span<uint8_t> mapping;
    try {
        mapping = memory.buffer.map(0);
    } catch (std::system_error& e) {
        error_log(context, "Failed to map surface: %s\n", e.what());
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    memset(image, 0, sizeof(*image));
    image->format = { .fourcc = VA_FOURCC_NV12, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 12 };
    image->width = surface.width;
    image->height = surface.height;
    image->num_planes = memory.layout.size();
    for (unsigned i = 0; i < image->num_planes; i += 1) {
        image->pitches[i] = memory.layout[i].pitch;
        image->offsets[i] = memory.layout[i].offset;
    }
    image->data_size = mapping.size();

    VAStatus status = createMappedBuffer(context, VAImageBufferType, mapping, surface_id, &image->buf);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    image->image_id = smallest_free_key(driver_data->images);
    auto [image_it, inserted] = driver_data->images.emplace(std::make_pair(image->image_id, *image));
    if (!inserted) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    surface.derived_images += 1;
    surface.status = VASurfaceReady;

    return VA_STATUS_SUCCESS;
}

VAStatus queryImageFormats(VADriverContextP context, VAImageFormat* formats, int* formats_count)
{
    formats[0].fourcc = VA_FOURCC_NV12;
    *formats_count = 1;

    return VA_STATUS_SUCCESS;
}

VAStatus setImagePalette(VADriverContextP context, VAImageID image_id, unsigned char* palette)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus getImage(VADriverContextP context, VASurfaceID surface_id, int x, int y, unsigned int width,
    unsigned int height, VAImageID image_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->surfaces.contains(surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    if (!driver_data->images.contains(image_id)) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }
    auto& image = driver_data->images.at(image_id);

    if (x != 0 || y != 0 || width != image.width || height != image.height)
        return VA_STATUS_ERROR_UNIMPLEMENTED;

    return copy_surface_to_image(driver_data, driver_data->surfaces.at(surface_id), &image);
}

VAStatus putImage(VADriverContextP context, VASurfaceID surface_id, VAImageID image, int src_x, int src_y,
    unsigned int src_width, unsigned int src_height, int dst_x, int dst_y, unsigned int dst_width,
    unsigned int dst_height)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}
