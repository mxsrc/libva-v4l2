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

#include "buffer.h"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <stdexcept>

extern "C" {
#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <va/va.h>
#include <va/va_drmcommon.h>
}

#include "driver.h"
#include "utils.h"
#include "v4l2.h"

Buffer::Buffer(VABufferType type, unsigned count, unsigned size, VASurfaceID derived_surface_id = VA_INVALID_ID)
    : type(type)
    , count(count)
    , data(static_cast<uint8_t*>(calloc(size, count)))
    , mapped(nullptr)
    , size(size)
    , derived_surface_id(derived_surface_id)
{
}

Buffer::Buffer(VABufferType type, std::span<uint8_t> memory, VASurfaceID derived_surface_id)
    : type(type)
    , count(1)
    , mapped(memory.data())
    , size(memory.size())
    , derived_surface_id(derived_surface_id)
{
}

VAStatus createBuffer(VADriverContextP context, VAContextID context_id, VABufferType type, unsigned int size,
    unsigned int count, void* data, VABufferID* buffer_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    switch (type) {
    case VAPictureParameterBufferType:
    case VAIQMatrixBufferType:
    case VASliceParameterBufferType:
    case VASliceDataBufferType:
    case VAImageBufferType:
    case VAProbabilityBufferType:
        break;

    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    *buffer_id = smallest_free_key(driver_data->buffers);
    auto [buffer, inserted] = driver_data->buffers.emplace(std::make_pair(*buffer_id, Buffer(type, count, size)));
    if (!inserted || !buffer->second.data) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    if (data) {
        std::copy_n(static_cast<uint8_t*>(data), size * count, buffer->second.data.get());
    }

    return VA_STATUS_SUCCESS;
}

VAStatus createMappedBuffer(VADriverContextP context, VABufferType type, std::span<uint8_t> memory,
    VASurfaceID derived_surface_id, VABufferID* buffer_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    *buffer_id = smallest_free_key(driver_data->buffers);
    auto [buffer, inserted]
        = driver_data->buffers.emplace(std::make_pair(*buffer_id, Buffer(type, memory, derived_surface_id)));
    if (!inserted) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }

    return VA_STATUS_SUCCESS;
}

VAStatus destroyBuffer(VADriverContextP context, VABufferID buffer_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    std::lock_guard<std::mutex> guard(driver_data->mutex);
    auto buffer_it = driver_data->buffers.find(buffer_id);
    if (buffer_it == driver_data->buffers.end()) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (buffer_it->second.handle) {
        close(buffer_it->second.handle->handle);
    }
    driver_data->buffers.erase(buffer_it);

    return VA_STATUS_SUCCESS;
}

VAStatus mapBuffer(VADriverContextP context, VABufferID buffer_id, void** data_map)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->buffers.contains(buffer_id)) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    /* Our buffers are always mapped. */
    *data_map = driver_data->buffers.at(buffer_id).memory();

    return VA_STATUS_SUCCESS;
}

VAStatus unmapBuffer(VADriverContextP context, VABufferID buffer_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    /* Our buffers are always mapped. */
    if (!driver_data->buffers.contains(buffer_id)) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }

    return VA_STATUS_SUCCESS;
}

VAStatus bufferSetNumElements(VADriverContextP context, VABufferID buffer_id, unsigned int count)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->buffers.contains(buffer_id)) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    auto& buffer = driver_data->buffers.at(buffer_id);

    buffer.data.reset(static_cast<uint8_t*>(reallocarray(buffer.data.release(), buffer.size, count)));
    buffer.count = count;

    return VA_STATUS_SUCCESS;
}

VAStatus bufferInfo(
    VADriverContextP context, VABufferID buffer_id, VABufferType* type, unsigned int* size, unsigned int* count)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->buffers.contains(buffer_id)) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    auto& buffer = driver_data->buffers.at(buffer_id);

    *type = buffer.type;
    *size = buffer.size;
    *count = buffer.count;

    return VA_STATUS_SUCCESS;
}

VAStatus acquireBufferHandle(VADriverContextP context, VABufferID buffer_id, VABufferInfo* buffer_info)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->buffers.contains(buffer_id)) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    auto& buffer = driver_data->buffers.at(buffer_id);

    // Only images derived from a surface map its dma-buf, other buffers live in ordinary memory.
    if (!buffer.mapped || !driver_data->surfaces.contains(buffer.derived_surface_id)) {
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }
    // A zero mem_type leaves the choice to the driver.
    if (buffer_info->mem_type != 0 && !(buffer_info->mem_type & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME)) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }

    if (!buffer.handle) {
        const auto& memory = driver_data->surfaces.at(buffer.derived_surface_id).memory;
        const int fd = fcntl(memory.buffer.fds[0], F_DUPFD_CLOEXEC, 0);
        if (fd < 0) {
            error_log(context, "Failed to duplicate dma-buf: %s\n", strerror(errno));
            return VA_STATUS_ERROR_OPERATION_FAILED;
        }
        buffer.handle = VABufferInfo {
            .handle = static_cast<uintptr_t>(fd),
            .type = buffer.type,
            .mem_type = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME,
            .mem_size = buffer.size,
        };
    }
    *buffer_info = *buffer.handle;

    return VA_STATUS_SUCCESS;
}

VAStatus releaseBufferHandle(VADriverContextP context, VABufferID buffer_id)
{
    auto driver_data = static_cast<DriverData*>(context->pDriverData);

    if (!driver_data->buffers.contains(buffer_id)) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    auto& buffer = driver_data->buffers.at(buffer_id);

    if (!buffer.handle) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    close(buffer.handle->handle);
    buffer.handle.reset();

    return VA_STATUS_SUCCESS;
}
