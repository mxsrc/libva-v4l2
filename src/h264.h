/*
 * Copyright (C) 2007 Intel Corporation
 * Copyright (C) 2016 Florent Revest <florent.revest@free-electrons.com>
 * Copyright (C) 2018 Paul Kocialkowski <paul.kocialkowski@bootlin.com>
 * Copyright (C) 2018 Bootlin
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

#include <linux/v4l2-controls.h>
#include <set>

extern "C" {
#include <va/va.h>
}

#include "context.h"
#include "surface.h"

struct Buffer;
struct DriverData;
class V4L2M2MDevice;

#define H264_DPB_SIZE 16

// Reference frames of the picture being decoded, rebuilt from VAPictureParameterBufferH264::ReferenceFrames.
struct h264_dpb {
    VAPictureH264 entries[H264_DPB_SIZE];
    unsigned int count;
};

class H264Context : public Context {
public:
    static constexpr fourcc bitstream_format = V4L2_PIX_FMT_H264_SLICE;
    static std::set<VAProfile> supported_profiles(const V4L2M2MDevice& device);

    H264Context(DriverData* driver_data, V4L2M2MDevice& device, VAProfile profile, int picture_width,
        int picture_height, std::span<VASurfaceID> surface_ids);
    VAStatus store_buffer(const Buffer& buffer) const override;
    int set_controls() override;
    std::vector<VASurfaceID> reference_surfaces(const Surface& surface) const override;

    uint8_t profile;
    struct h264_dpb dpb;
    const v4l2_stateless_h264_decode_mode mode;
    const v4l2_stateless_h264_start_code start_code;
};
