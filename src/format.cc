/*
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

#include "format.h"

#include <algorithm>
#include <stdexcept>

extern "C" {
#include <linux/videodev2.h>

#include <libdrm/drm_fourcc.h>
#include <va/va.h>
}

namespace {

BufferLayout nv12_derive_layout(unsigned width, unsigned height)
{
    auto base_size = width * height;
    return BufferLayout {
        { 0, base_size, width, 0 },
        { 0, base_size / 2, width, base_size },
    };
}

} // namespace

const std::array<Format, 2> formats = {
    Format { { V4L2_PIX_FMT_NV12, &nv12_derive_layout }, { VA_FOURCC_NV12, VA_RT_FORMAT_YUV420 },
        { DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR, { DRM_FORMAT_R8, DRM_FORMAT_GR88 } } },
    Format { { V4L2_PIX_FMT_NV12M, nullptr }, { VA_FOURCC_NV12, VA_RT_FORMAT_YUV420 },
        { DRM_FORMAT_NV12, DRM_FORMAT_MOD_LINEAR, { DRM_FORMAT_R8, DRM_FORMAT_GR88 } } },
};

const Format& lookup_format(fourcc v4l2_fourcc)
{
    auto it = std::ranges::find_if(formats, [&](auto&& f) { return f.v4l2.format == v4l2_fourcc; });
    if (it == formats.end()) {
        throw std::invalid_argument("Format not specified");
    }
    return *it;
}

std::array<Format, 2>::const_iterator matching_format(const V4L2M2MDevice& device, uint32_t rt_format)
{
    return std::ranges::find_if(formats, [&](auto&& f) {
        return f.va.rt_format == rt_format && device.format_supported(device.capture_buf_type, f.v4l2.format);
    });
}

BufferLayout negotiate_decode_format(V4L2M2MDevice& device, fourcc codec, unsigned width, unsigned height)
{
    device.set_format(device.output_buf_type, codec, width, height);

    // The capture formats offered depend on the output format.
    const auto format = matching_format(device, VA_RT_FORMAT_YUV420);
    if (format == formats.end()) {
        throw std::invalid_argument("No supported capture format");
    }
    device.set_format(device.capture_buf_type, format->v4l2.format, width, height);

    const auto& driver_format = device.capture_format.fmt.pix_mp;
    if (format->v4l2.derive_layout) { // (logical) single plane
        return format->v4l2.derive_layout(driver_format.width, driver_format.height);
    }

    BufferLayout layout;
    for (unsigned i = 0; i < driver_format.num_planes; i += 1) {
        layout.push_back({
            i,
            driver_format.plane_fmt[i].sizeimage,
            driver_format.plane_fmt[i].bytesperline,
            (i > 0) ? (layout[i - 1].offset + layout[i - 1].size) : 0,
        });
    }
    return layout;
}
