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

#pragma once

#include <functional>
#include <optional>
#include <span>

extern "C" {
#include <linux/videodev2.h>

#include <va/va_backend.h>
}

#include "context.h"
#include "format.h"
#include "v4l2.h"

struct DriverData;

// Decoded frames live in memory allocated by the decoder device and exported as dma-bufs, so it exists before any
// context and outlives contexts. Contexts queue it into their CAPTURE slots.
struct SurfaceMemory {
    // Allocates memory in the format the device writes when decoding the codec at this size.
    SurfaceMemory(V4L2M2MDevice& device, fourcc codec, unsigned width, unsigned height);

    // Whether a decoder with this CAPTURE format can write into the memory.
    bool fits(fourcc format, const BufferLayout& format_layout, std::span<const unsigned> plane_sizes) const;

    BufferLayout layout;
    fourcc pixelformat; // V4L2 CAPTURE format
    Dmabuf buffer;
};

struct Surface {
    VASurfaceStatus status;
    unsigned width;
    unsigned height;

    std::optional<std::reference_wrapper<const V4L2M2MDevice::Buffer>> source_buffer;
    unsigned int source_size_used;

    SurfaceMemory memory;
    // Memory the client holds as dma-bufs or through derived images can't be replaced.
    bool exported;
    unsigned derived_images;
    uint32_t format;

    timeval timestamp;

    union {
        struct {
            VAPictureParameterBufferMPEG2* picture;
            VASliceParameterBufferMPEG2* slice;
            VAIQMatrixBufferMPEG2* iqmatrix;
        } mpeg2;
        struct {
            VAIQMatrixBufferH264* matrix;
            VAPictureParameterBufferH264* picture;
            VASliceParameterBufferH264* slice;
        } h264;
        struct {
            VAPictureParameterBufferVP8* picture;
            VASliceParameterBufferVP8* slice;
            VAProbabilityDataBufferVP8* probabilities;
            VAIQMatrixBufferVP8* iqmatrix;
        } vp8;
        struct {
            VADecPictureParameterBufferVP9* picture;
            VASliceParameterBufferVP9* slice;
        } vp9;
    } params;

    int request_fd;
};

VAStatus createSurfaces2(VADriverContextP context, unsigned int format, unsigned int width, unsigned int height,
    VASurfaceID* surfaces_ids, unsigned int surfaces_count, VASurfaceAttrib* attributes, unsigned int attributes_count);
VAStatus createSurfaces(
    VADriverContextP context, int width, int height, int format, int surfaces_count, VASurfaceID* surfaces_ids);
VAStatus destroySurfaces(VADriverContextP context, VASurfaceID* surfaces_ids, int surfaces_count);
VAStatus syncSurface(VADriverContextP context, VASurfaceID surface_id);
VAStatus querySurfaceAttributes(
    VADriverContextP context, VAConfigID config, VASurfaceAttrib* attributes, unsigned int* attributes_count);
VAStatus querySurfaceStatus(VADriverContextP context, VASurfaceID surface_id, VASurfaceStatus* status);
VAStatus putSurface(VADriverContextP context, VASurfaceID surface_id, void* draw, short src_x, short src_y,
    unsigned short src_width, unsigned short src_height, short dst_x, short dst_y, unsigned short dst_width,
    unsigned short dst_height, VARectangle* cliprects, unsigned int cliprects_count, unsigned int flags);
VAStatus lockSurface(VADriverContextP context, VASurfaceID surface_id, unsigned int* fourcc, unsigned int* luma_stride,
    unsigned int* chroma_u_stride, unsigned int* chroma_v_stride, unsigned int* luma_offset,
    unsigned int* chroma_u_offset, unsigned int* chroma_v_offset, unsigned int* buffer_name, void** buffer);
VAStatus unlockSurface(VADriverContextP context, VASurfaceID surface_id);
VAStatus exportSurfaceHandle(
    VADriverContextP context, VASurfaceID surface_id, uint32_t mem_type, uint32_t flags, void* descriptor);
