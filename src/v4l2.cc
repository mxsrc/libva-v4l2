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

#include "v4l2.h"

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <utility>

extern "C" {
#include <fcntl.h>
#include <linux/media.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <libudev.h>
}

#include "utils.h"

namespace {

constexpr unsigned SOURCE_SIZE_MIN = 256 * 1024;

uint32_t query_capabilities(int video_fd)
{
    v4l2_capability capability = {};
    errno_wrapper(ioctl, video_fd, VIDIOC_QUERYCAP, &capability);

    if ((capability.capabilities & V4L2_CAP_DEVICE_CAPS) != 0) {
        return capability.device_caps;
    } else {
        return capability.capabilities;
    }
}

v4l2_format get_format(int video_fd, v4l2_buf_type type)
{
    v4l2_format result = { .type = type };
    errno_wrapper(ioctl, video_fd, VIDIOC_G_FMT, &result);
    return result;
}

std::vector<std::span<uint8_t>> map_buffer(int video_fd, v4l2_buf_type type, unsigned index)
{
    v4l2_plane planes[VIDEO_MAX_PLANES] = {};
    v4l2_buffer buffer = {
        .index = index,
        .type = type,
        .m = { .planes = planes },
        .length = VIDEO_MAX_PLANES,
    };
    errno_wrapper(ioctl, video_fd, VIDIOC_QUERYBUF, &buffer);

    if (!V4L2_TYPE_IS_MULTIPLANAR(type)) { // reduce singleplanar API to single-plane in multiplanar buffer
        const auto offset = buffer.m.offset;
        buffer.m.planes = planes;
        buffer.m.planes[0].length = buffer.length;
        buffer.m.planes[0].m.mem_offset = offset;
        buffer.length = 1;
    }

    std::vector<std::span<uint8_t>> result(buffer.length);
    for (unsigned i = 0; i < buffer.length; i++) {
        result[i] = { static_cast<uint8_t*>(mmap(NULL, buffer.m.planes[i].length, PROT_READ | PROT_WRITE, MAP_SHARED,
                          video_fd, buffer.m.planes[i].m.mem_offset)),
            buffer.m.planes[i].length };
        if (result[i].data() == MAP_FAILED) {
            throw std::system_error(errno, std::generic_category());
        }
    }
    return result;
}

std::vector<std::string> enumerate_video_devices(udev* ctx, const std::string& media_device)
{
    int fd = errno_wrapper(open, media_device.c_str(), O_RDONLY);

    media_device_info device_info = {};
    errno_wrapper(ioctl, fd, MEDIA_IOC_DEVICE_INFO, &device_info);

    media_v2_topology topology = {};
    errno_wrapper(ioctl, fd, MEDIA_IOC_G_TOPOLOGY, &topology);

    std::vector<media_v2_entity> entities(topology.num_entities);
    std::vector<media_v2_interface> interfaces(topology.num_interfaces);
    topology.ptr_entities = reinterpret_cast<uint64_t>(entities.data());
    topology.ptr_interfaces = reinterpret_cast<uint64_t>(interfaces.data());

    errno_wrapper(ioctl, fd, MEDIA_IOC_G_TOPOLOGY, &topology);
    close(fd);

    if (std::ranges::find_if(entities, [](auto&& entity) { return entity.function == MEDIA_ENT_F_PROC_VIDEO_DECODER; })
        == entities.end()) {
        return {};
    }

    std::vector<std::string> result;
    for (auto&& interface : interfaces) {
        auto devnum = makedev(interface.devnode.major, interface.devnode.minor);
        std::unique_ptr<udev_device, decltype(&udev_device_unref)> device(
            udev_device_new_from_devnum(ctx, 'c', devnum), &udev_device_unref);
        if (device && interface.intf_type == MEDIA_INTF_T_V4L_VIDEO) {
            result.push_back(udev_device_get_property_value(device.get(), "DEVNAME"));
        }
    }

    return result;
}

std::vector<std::string> enumerate_media_devices(udev* ctx)
{
    std::unique_ptr<udev_enumerate, decltype(&udev_enumerate_unref)> enumerate(
        udev_enumerate_new(ctx), &udev_enumerate_unref);

    udev_enumerate_add_match_subsystem(enumerate.get(), "media");
    udev_enumerate_scan_devices(enumerate.get());

    std::vector<std::string> result;
    for (auto entry = udev_enumerate_get_list_entry(enumerate.get()); entry != nullptr;
         entry = udev_list_entry_get_next(entry)) {
        auto name = udev_list_entry_get_name(entry);

        std::unique_ptr<udev_device, decltype(&udev_device_unref)> device(
            udev_device_new_from_syspath(ctx, name), &udev_device_unref);

        if (device) {
            result.push_back(udev_device_get_property_value(device.get(), "DEVNAME"));
        }
    }

    return result;
}

} // namespace

Dmabuf::Dmabuf(Dmabuf&& other) noexcept
    : fds(std::exchange(other.fds, { }))
    , lengths(std::exchange(other.lengths, { }))
    , mapping(std::exchange(other.mapping, { }))
{
}

Dmabuf& Dmabuf::operator=(Dmabuf&& other) noexcept
{
    if (this != &other) {
        this->~Dmabuf();
        new (this) Dmabuf(std::move(other));
    }
    return *this;
}

Dmabuf::~Dmabuf()
{
    for (auto&& map : mapping) {
        munmap(map.data(), map.size());
    }
    for (auto fd : fds) {
        close(fd);
    }
}

std::span<uint8_t> Dmabuf::map(unsigned plane) const
{
    if (mapping.empty()) {
        std::vector<std::span<uint8_t>> result;
        for (unsigned i = 0; i < fds.size(); i++) {
            auto data = mmap(NULL, lengths[i], PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
            if (data == MAP_FAILED) {
                const auto error = errno;
                for (auto&& map : result) {
                    munmap(map.data(), map.size());
                }
                throw std::system_error(error, std::generic_category());
            }
            result.emplace_back(static_cast<uint8_t*>(data), lengths[i]);
        }
        mapping = std::move(result);
    }
    return mapping[plane];
}

std::vector<std::pair<std::string, std::optional<std::string>>> V4L2M2MDevice::enumerate_devices()
{
    std::vector<std::pair<std::string, std::optional<std::string>>> result;

    std::unique_ptr<udev, decltype(&udev_unref)> ctx(udev_new(), &udev_unref);
    for (auto&& media_device : enumerate_media_devices(ctx.get())) {
        for (auto&& video_device : enumerate_video_devices(ctx.get(), media_device)) {
            int fd = errno_wrapper(open, video_device.c_str(), O_RDONLY);
            if (query_capabilities(fd) & required_capabilities) {
                result.emplace_back(video_device, media_device);
            }
        }
    }

    return result;
}

V4L2M2MDevice::Buffer::Buffer(V4L2M2MDevice& owner, v4l2_buf_type type, unsigned index)
    : owner_(owner)
    , type_(type)
    , index_(index)
    , mapping_(map_buffer(owner.video_fd, type, index))
{
}

V4L2M2MDevice::Buffer::Buffer(V4L2M2MDevice::Buffer&& other)
    : owner_(other.owner_)
    , type_(other.type_)
    , index_(other.index_)
    , mapping_(other.mapping_)
{
    other.mapping_.clear();
}

V4L2M2MDevice::Buffer& V4L2M2MDevice::Buffer::operator=(V4L2M2MDevice::Buffer&& other)
{
    this->~Buffer();
    new (this) V4L2M2MDevice::Buffer(std::move(other));
    return *this;
}

V4L2M2MDevice::Buffer::~Buffer()
{
    for (auto&& map : mapping_) {
        munmap(map.data(), map.size());
    }
}

void V4L2M2MDevice::Buffer::queue(int request_fd, timeval* timestamp, unsigned size) const
{
    struct v4l2_plane planes[VIDEO_MAX_PLANES] = {};
    struct v4l2_buffer buffer = {
        .index = index_,
        .type = type_,
        .memory = V4L2_MEMORY_MMAP,
        .m = { .planes = planes },
        .length = static_cast<uint32_t>(mapping_.size()),
    };

    if (V4L2_TYPE_IS_MULTIPLANAR(type_)) {
        for (unsigned i = 0; i < mapping_.size(); i++) {
            buffer.m.planes[i].bytesused = size;
        }
    } else {
        buffer.bytesused = size;
    }

    if (request_fd >= 0) {
        buffer.flags = V4L2_BUF_FLAG_REQUEST_FD;
        buffer.request_fd = request_fd;
    }

    if (timestamp != NULL)
        buffer.timestamp = *timestamp;

    errno_wrapper(ioctl, owner_.video_fd, VIDIOC_QBUF, &buffer);
}

bool V4L2M2MDevice::Buffer::dequeue() const
{
    return owner_.dequeue(type_, V4L2_MEMORY_MMAP);
}

V4L2M2MDevice::V4L2M2MDevice(const std::string& video_path, const std::optional<std::string>& media_path)
    : video_path(video_path)
    , media_path(media_path)
    , video_fd(errno_wrapper(open, video_path.c_str(), O_RDWR | O_NONBLOCK))
    , media_fd((media_path) ? errno_wrapper(open, media_path->c_str(), O_RDWR | O_NONBLOCK) : -1)
    , capabilities(query_capabilities(video_fd))
    , capture_buf_type(
          (capabilities & V4L2_CAP_VIDEO_M2M) ? V4L2_BUF_TYPE_VIDEO_CAPTURE : V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE)
    , output_buf_type(
          (capabilities & V4L2_CAP_VIDEO_M2M) ? V4L2_BUF_TYPE_VIDEO_OUTPUT : V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
    , capture_format(get_format(video_fd, capture_buf_type))
    , output_format(get_format(video_fd, output_buf_type))
{
    if (!(capabilities & required_capabilities)) {
        throw std::runtime_error("Missing device capabilities");
    }
}

V4L2M2MDevice::V4L2M2MDevice(V4L2M2MDevice&& other)
    : video_path(std::move(other.video_path))
    , media_path(std::move(other.media_path))
    , video_fd(std::move(other.video_fd))
    , media_fd(std::move(other.media_fd))
    , capabilities(std::move(other.capabilities))
    , capture_buf_type(std::move(other.capture_buf_type))
    , output_buf_type(std::move(other.output_buf_type))
    , capture_format(std::move(other.capture_format))
    , output_format(std::move(other.output_format))
    , supported_output_formats(std::move(other.supported_output_formats))
    , supported_capture_formats(std::move(other.supported_capture_formats))
    , output_buffers(std::move(other.output_buffers))
{
    other.output_buffers.clear();
    other.video_fd = -1;
    other.media_fd = -1;
}

V4L2M2MDevice& V4L2M2MDevice::operator=(V4L2M2MDevice&& other)
{
    this->~V4L2M2MDevice();
    new (this) V4L2M2MDevice(std::move(other));
    return *this;
}

V4L2M2MDevice::~V4L2M2MDevice()
{
    if (video_fd >= 0) {
        close(video_fd);
    }
    if (media_fd >= 0) {
        close(media_fd);
    }
}

void V4L2M2MDevice::set_format(v4l2_buf_type type, unsigned int pixelformat, unsigned int width, unsigned int height)
{
    struct v4l2_format* format = V4L2_TYPE_IS_CAPTURE(type) ? &capture_format : &output_format;

    format->type = type;
    format->fmt.pix_mp.pixelformat = pixelformat;
    format->fmt.pix_mp.width = width;
    format->fmt.pix_mp.height = height;

    // Automatic size is insufficient for bitstream buffers. A raw 8-bit 4:2:0 frame bounds a compressed one, the
    // driver may adjust the size.
    format->fmt.pix_mp.plane_fmt[0].sizeimage
        = V4L2_TYPE_IS_OUTPUT(type) ? std::max(SOURCE_SIZE_MIN, width * height * 3 / 2) : 0;

    errno_wrapper(ioctl, video_fd, VIDIOC_S_FMT, format);
}

std::vector<unsigned> V4L2M2MDevice::plane_sizes(v4l2_buf_type type) const
{
    const auto& format = V4L2_TYPE_IS_CAPTURE(type) ? capture_format : output_format;
    if (!V4L2_TYPE_IS_MULTIPLANAR(type)) {
        return { format.fmt.pix.sizeimage };
    }

    std::vector<unsigned> result;
    for (unsigned i = 0; i < format.fmt.pix_mp.num_planes; i++) {
        result.push_back(format.fmt.pix_mp.plane_fmt[i].sizeimage);
    }
    return result;
}

Dmabuf V4L2M2MDevice::allocate_dmabuf()
{
    v4l2_requestbuffers request = {
        .count = 1,
        .type = capture_buf_type,
        .memory = V4L2_MEMORY_MMAP,
    };
    errno_wrapper(ioctl, video_fd, VIDIOC_REQBUFS, &request);

    Dmabuf result;
    try {
        v4l2_plane planes[VIDEO_MAX_PLANES] = { };
        v4l2_buffer buffer = {
            .index = 0,
            .type = capture_buf_type,
            .m = { .planes = planes },
            .length = VIDEO_MAX_PLANES,
        };
        errno_wrapper(ioctl, video_fd, VIDIOC_QUERYBUF, &buffer);

        const bool multiplanar = V4L2_TYPE_IS_MULTIPLANAR(capture_buf_type);
        for (unsigned i = 0; i < (multiplanar ? buffer.length : 1); i++) {
            v4l2_exportbuffer exportbuffer = {
                .type = capture_buf_type,
                .index = 0,
                .plane = i,
                .flags = O_RDWR | O_CLOEXEC,
            };
            errno_wrapper(ioctl, video_fd, VIDIOC_EXPBUF, &exportbuffer);
            result.fds.push_back(exportbuffer.fd);
            result.lengths.push_back(multiplanar ? planes[i].length : buffer.length);
        }
    } catch (...) {
        request.count = 0;
        ioctl(video_fd, VIDIOC_REQBUFS, &request);
        throw;
    }

    request.count = 0;
    errno_wrapper(ioctl, video_fd, VIDIOC_REQBUFS, &request);
    return result;
}

unsigned V4L2M2MDevice::request_output_buffers(unsigned count)
{
    v4l2_requestbuffers request = {
        .count = count,
        .type = output_buf_type,
        .memory = V4L2_MEMORY_MMAP,
    };
    errno_wrapper(ioctl, video_fd, VIDIOC_REQBUFS, &request);

    output_buffers.clear();
    for (unsigned i = 0; i < request.count; i += 1) {
        output_buffers.emplace_back(*this, output_buf_type, i);
    }

    return output_buffers.size(); // Actual amount may differ
}

unsigned V4L2M2MDevice::request_capture_slots(unsigned count)
{
    v4l2_requestbuffers request = {
        .count = count,
        .type = capture_buf_type,
        .memory = V4L2_MEMORY_DMABUF,
    };
    errno_wrapper(ioctl, video_fd, VIDIOC_REQBUFS, &request);
    return request.count;
}

void V4L2M2MDevice::queue_dmabuf(unsigned index, const Dmabuf& memory) const
{
    v4l2_plane planes[VIDEO_MAX_PLANES] = { };
    v4l2_buffer buffer = {
        .index = index,
        .type = capture_buf_type,
        .memory = V4L2_MEMORY_DMABUF,
    };

    if (V4L2_TYPE_IS_MULTIPLANAR(capture_buf_type)) {
        for (unsigned i = 0; i < memory.fds.size(); i++) {
            planes[i].m.fd = memory.fds[i];
            planes[i].length = memory.lengths[i];
        }
        buffer.m.planes = planes;
        buffer.length = memory.fds.size();
    } else {
        buffer.m.fd = memory.fds[0];
        buffer.length = memory.lengths[0];
    }

    errno_wrapper(ioctl, video_fd, VIDIOC_QBUF, &buffer);
}

bool V4L2M2MDevice::dequeue(v4l2_buf_type type, v4l2_memory memory) const
{
    v4l2_plane planes[VIDEO_MAX_PLANES] = { };
    v4l2_buffer buffer = {
        .type = type,
        .memory = memory,
        .m = { .planes = planes },
        .length = VIDEO_MAX_PLANES,
    };

    errno_wrapper(ioctl, video_fd, VIDIOC_DQBUF, &buffer);
    return !(buffer.flags & V4L2_BUF_FLAG_ERROR);
}

bool V4L2M2MDevice::format_supported(v4l2_buf_type type, unsigned pixelformat) const
{
    for (v4l2_fmtdesc fmtdesc = { .type = type }; ioctl(video_fd, VIDIOC_ENUM_FMT, &fmtdesc) >= 0; fmtdesc.index += 1) {
        if (fmtdesc.pixelformat == pixelformat) {
            return true;
        }
    }
    return false;
}

int32_t V4L2M2MDevice::get_control(uint32_t id) const {
    v4l2_control ctrl = {
        .id = id,
    };
    errno_wrapper(ioctl, video_fd, VIDIOC_G_CTRL, &ctrl);
    return ctrl.value;
}

std::optional<std::set<int64_t>> V4L2M2MDevice::menu_values(uint32_t id) const
{
    v4l2_queryctrl query = { .id = id };
    if (ioctl(video_fd, VIDIOC_QUERYCTRL, &query) < 0) {
        if (errno == EINVAL) {
            return std::nullopt;
        }
        throw std::system_error(errno, std::generic_category());
    }

    // Menus may have gaps, QUERYMENU fails with EINVAL for those.
    std::set<int64_t> result;
    for (int64_t value = query.minimum; value <= query.maximum; value += 1) {
        v4l2_querymenu menu = { .id = id, .index = static_cast<uint32_t>(value) };
        if (ioctl(video_fd, VIDIOC_QUERYMENU, &menu) == 0) {
            result.insert(value);
        }
    }
    return result;
}

void V4L2M2MDevice::set_ext_control(int request_fd, unsigned id, void* data, unsigned size)
{
    v4l2_ext_control control = {
        .id = id,
        .size = size,
        .ptr = data,
    };
    set_ext_controls(request_fd, std::span(&control, 1));
}

void V4L2M2MDevice::set_ext_controls(int request_fd, std::span<v4l2_ext_control> controls)
{
    struct v4l2_ext_controls meta = {
        .count = static_cast<uint32_t>(controls.size()),
        .controls = controls.data(),
    };

    if (request_fd >= 0) {
        meta.which = V4L2_CTRL_WHICH_REQUEST_VAL;
        meta.request_fd = request_fd;
    }

    errno_wrapper(ioctl, video_fd, VIDIOC_S_EXT_CTRLS, &meta);
}

void V4L2M2MDevice::set_streaming(bool enable)
{
    errno_wrapper(ioctl, video_fd, enable ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &capture_buf_type);
    errno_wrapper(ioctl, video_fd, enable ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &output_buf_type);
}
