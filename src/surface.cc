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

#include "surface.h"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <stdexcept>

extern "C" {
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <libdrm/drm_fourcc.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
}

#include "driver.h"
#include "format.h"
#include "media.h"
#include "utils.h"
#include "v4l2.h"

SurfaceMemory::SurfaceMemory(V4L2M2MDevice& device, fourcc codec, unsigned width, unsigned height)
    : layout(negotiate_decode_format(device, codec, width, height))
    , pixelformat(device.capture_format.fmt.pix_mp.pixelformat)
    , buffer(device.allocate_dmabuf())
{
}

bool SurfaceMemory::fits(fourcc format, const BufferLayout& format_layout, std::span<const unsigned> plane_sizes) const
{
    return pixelformat == format && layout == format_layout && buffer.lengths.size() == plane_sizes.size()
        && std::ranges::equal(buffer.lengths, plane_sizes, std::ranges::greater_equal { });
}

VAStatus createSurfaces2(VADriverContextP context, unsigned int format, unsigned int width, unsigned int height,
    VASurfaceID* surfaces_ids, unsigned int surfaces_count, VASurfaceAttrib* attributes, unsigned int attributes_count)
{
    // TODO inspect attributes

    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (std::ranges::none_of(
            driver_data->devices, [&](auto&& d) { return matching_format(d, format) != formats.end(); })) {
        error_log(context, "No matching render target supported by device.\n");
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    // Surfaces don't name a codec, the memory layout depends on it. Clients create the decoding config first, so
    // allocate for its decoder. Context::prepare_surface replaces memory that does not fit.
    auto profile = driver_data->latest_profile;
    if (!profile) {
        const auto supported = Context::supported_profiles(driver_data->devices);
        if (supported.empty()) {
            error_log(context, "No device decodes a supported profile.\n");
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
        profile = *supported.begin();
    }
    auto [device, codec] = *Context::decoder(driver_data->devices, *profile);

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    for (unsigned i = 0; i < surfaces_count; i++) {
        try {
            surfaces_ids[i] = smallest_free_key(driver_data->surfaces);
            driver_data->surfaces.emplace(std::make_pair(surfaces_ids[i],
                Surface {
                    .status = VASurfaceReady,
                    .width = width,
                    .height = height,
                    .memory = SurfaceMemory(device, codec, width, height),
                    .format = format,
                    .request_fd = -1,
                }));
        } catch (std::exception& e) {
            error_log(context, "Failed to allocate surface memory: %s\n", e.what());
            for (unsigned j = 0; j < i; j++) {
                driver_data->surfaces.erase(surfaces_ids[j]);
            }
            return VA_STATUS_ERROR_ALLOCATION_FAILED;
        }
    }

    return VA_STATUS_SUCCESS;
}

VAStatus createSurfaces(
    VADriverContextP context, int width, int height, int format, int surfaces_count, VASurfaceID* surfaces_ids)
{
    return createSurfaces2(context, format, width, height, surfaces_ids, surfaces_count, NULL, 0);
}

VAStatus destroySurfaces(VADriverContextP context, VASurfaceID* surfaces_ids, int surfaces_count)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    for (int i = 0; i < surfaces_count; i++) {
        if (!driver_data->surfaces.contains(surfaces_ids[i])) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        auto& surface = driver_data->surfaces.at(surfaces_ids[i]);

        for (auto&& [id, ctx] : driver_data->contexts) {
            ctx->unbind_surface(surfaces_ids[i]);
        }

        if (surface.request_fd > 0)
            close(surface.request_fd);

        driver_data->surfaces.erase(surfaces_ids[i]);
    }

    return VA_STATUS_SUCCESS;
}

VAStatus syncSurface(VADriverContextP context, VASurfaceID surface_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->surfaces.contains(surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }

    // vaEndPicture completes decoding synchronously.
    return VA_STATUS_SUCCESS;
}

VAStatus querySurfaceAttributes(
    VADriverContextP context, VAConfigID config, VASurfaceAttrib* attributes, unsigned int* attributes_count)
{
    VASurfaceAttrib* attributes_list;
    unsigned int attributes_list_size = Config::max_attributes * sizeof(*attributes);
    int memory_types;
    unsigned int i = 0;

    attributes_list = static_cast<VASurfaceAttrib*>(malloc(attributes_list_size));
    memset(attributes_list, 0, attributes_list_size);

    attributes_list[i].type = VASurfaceAttribPixelFormat;
    attributes_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
    attributes_list[i].value.type = VAGenericValueTypeInteger;
    attributes_list[i].value.value.i = VA_FOURCC_NV12;
    i++;

    attributes_list[i].type = VASurfaceAttribMinWidth;
    attributes_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attributes_list[i].value.type = VAGenericValueTypeInteger;
    attributes_list[i].value.value.i = 32;
    i++;

    attributes_list[i].type = VASurfaceAttribMaxWidth;
    attributes_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attributes_list[i].value.type = VAGenericValueTypeInteger;
    attributes_list[i].value.value.i = 2048;
    i++;

    attributes_list[i].type = VASurfaceAttribMinHeight;
    attributes_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attributes_list[i].value.type = VAGenericValueTypeInteger;
    attributes_list[i].value.value.i = 32;
    i++;

    attributes_list[i].type = VASurfaceAttribMaxHeight;
    attributes_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE;
    attributes_list[i].value.type = VAGenericValueTypeInteger;
    attributes_list[i].value.value.i = 2048;
    i++;

    attributes_list[i].type = VASurfaceAttribMemoryType;
    attributes_list[i].flags = VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE;
    attributes_list[i].value.type = VAGenericValueTypeInteger;

    memory_types = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;

    attributes_list[i].value.value.i = memory_types;
    i++;

    attributes_list_size = i * sizeof(*attributes);

    if (attributes != NULL)
        memcpy(attributes, attributes_list, attributes_list_size);

    free(attributes_list);

    *attributes_count = i;

    return VA_STATUS_SUCCESS;
}

VAStatus querySurfaceStatus(VADriverContextP context, VASurfaceID surface_id, VASurfaceStatus* status)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->surfaces.contains(surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    *status = driver_data->surfaces.at(surface_id).status;

    return VA_STATUS_SUCCESS;
}

VAStatus putSurface(VADriverContextP context, VASurfaceID surface_id, void* draw, short src_x, short src_y,
    unsigned short src_width, unsigned short src_height, short dst_x, short dst_y, unsigned short dst_width,
    unsigned short dst_height, VARectangle* cliprects, unsigned int cliprects_count, unsigned int flags)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus lockSurface(VADriverContextP context, VASurfaceID surface_id, unsigned int* fourcc, unsigned int* luma_stride,
    unsigned int* chroma_u_stride, unsigned int* chroma_v_stride, unsigned int* luma_offset,
    unsigned int* chroma_u_offset, unsigned int* chroma_v_offset, unsigned int* buffer_name, void** buffer)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus unlockSurface(VADriverContextP context, VASurfaceID surface_id)
{
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

VAStatus exportSurfaceHandle(
    VADriverContextP context, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void* descriptor)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);
    auto surface_descriptor = static_cast<VADRMPRIMESurfaceDescriptor*>(descriptor);

    if (mem_type != VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }

    if (!driver_data->surfaces.contains(surface_id)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    auto& surface = driver_data->surfaces.at(surface_id);
    const auto& memory = surface.memory;

    // The duplicates share the surface's read-write access mode.
    std::vector<int> export_fds;
    for (auto fd : memory.buffer.fds) {
        const int duplicate = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (duplicate < 0) {
            error_log(context, "Failed to duplicate dma-buf: %s\n", strerror(errno));
            std::ranges::for_each(export_fds, close);
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        export_fds.push_back(duplicate);
    }
    surface.exported = true;

    surface_descriptor->fourcc = VA_FOURCC_NV12;
    surface_descriptor->width = surface.width;
    surface_descriptor->height = surface.height;
    surface_descriptor->num_objects = export_fds.size();

    const auto& drm = lookup_format(memory.pixelformat).drm;
    for (unsigned i = 0; i < export_fds.size(); i += 1) {
        surface_descriptor->objects[i].drm_format_modifier = drm.modifier;
        surface_descriptor->objects[i].fd = export_fds[i];
        surface_descriptor->objects[i].size = memory.buffer.lengths[i];
    }

    // One layer per plane unless the client asks for a single composed layer.
    if (flags & VA_EXPORT_SURFACE_COMPOSED_LAYERS) {
        surface_descriptor->num_layers = 1;
        surface_descriptor->layers[0].drm_format = drm.format;
        surface_descriptor->layers[0].num_planes = memory.layout.size();
        for (unsigned i = 0; i < memory.layout.size(); i++) {
            surface_descriptor->layers[0].object_index[i] = memory.layout[i].physical_plane_index;
            surface_descriptor->layers[0].pitch[i] = memory.layout[i].pitch;
            surface_descriptor->layers[0].offset[i] = memory.layout[i].offset;
        }
    } else {
        surface_descriptor->num_layers = memory.layout.size();
        for (unsigned i = 0; i < memory.layout.size(); i++) {
            surface_descriptor->layers[i].drm_format = drm.planes[i];
            surface_descriptor->layers[i].num_planes = 1;
            surface_descriptor->layers[i].object_index[0] = memory.layout[i].physical_plane_index;
            surface_descriptor->layers[i].pitch[0] = memory.layout[i].pitch;
            surface_descriptor->layers[i].offset[0] = memory.layout[i].offset;
        }
    }

    return VA_STATUS_SUCCESS;
}
