/*
 * Copyright (C) 2024 Max Schettler <max.schettler@posteo.de>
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

#include <memory>
#include <set>

#include <gst/codecs/gstvp9statefulparser.h>

extern "C" {
#include "linux/videodev2.h"

#include <va/va.h>
}

#include "context.h"

struct Buffer;
struct DriverData;
struct Surface;
class V4L2M2MDevice;

class VP9Context : public Context {
public:
    static constexpr fourcc bitstream_format = V4L2_PIX_FMT_VP9_FRAME;
    static std::set<VAProfile> supported_profiles(const V4L2M2MDevice& device);

    VP9Context(DriverData* driver_data, V4L2M2MDevice& device, int picture_width, int picture_height,
        std::span<VASurfaceID> surface_ids)
        : Context(driver_data, device, bitstream_format, picture_width, picture_height, surface_ids) { };
    VAStatus store_buffer(const Buffer& buffer) const override;
    int set_controls() override;
    // All eight reference slots, later frames may use any of them.
    std::vector<VASurfaceID> reference_surfaces(const Surface& surface) const override;

private:
    // Headers depend on earlier frames (loop filter deltas, segmentation, reference sizes), so one parser per stream.
    std::unique_ptr<GstVp9StatefulParser, decltype(&gst_vp9_stateful_parser_free)> parser {
        gst_vp9_stateful_parser_new(), &gst_vp9_stateful_parser_free
    };
};
