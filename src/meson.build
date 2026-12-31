# Copyright (C) 2019 Bootlin
#
# Permission is hereby granted, free of charge, to any person obtaining a
# copy of this software and associated documentation files (the
# "Software"), to deal in the Software without restriction, including
# without limitation the rights to use, copy, modify, merge, publish,
# distribute, sub license, and/or sell copies of the Software, and to
# permit persons to whom the Software is furnished to do so, subject to
# the following conditions:
#
# The above copyright notice and this permission notice (including the
# next paragraph) shall be included in all copies or substantial portions
# of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS
# OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
# MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NON-INFRINGEMENT.
# IN NO EVENT SHALL PRECISION INSIGHT AND/OR ITS SUPPLIERS BE LIABLE FOR
# ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
# TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
# SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

sources = [
	'buffer.cc',
	'config.cc',
	'context.cc',
	'driver.cc',
	'format.cc',
	'h264.cc',
	'image.cc',
	'media.cc',
	'mpeg2.cc',
	'picture.cc',
	'subpicture.cc',
	'surface.cc',
	'utils.cc',
	'v4l2.cc',
	'vp8.cc',
]

headers = [
	'buffer.h',
	'config.h',
	'context.h',
	'driver.h',
	'format.h',
	'h264.h',
	'image.h',
	'media.h',
	'mpeg2.h',
	'picture.h',
	'subpicture.h',
	'surface.h',
	'utils.h',
	'v4l2.h',
	'vp8.h',
]
cpp_args = [
	'-Wall',
	'-fvisibility=hidden',
	'-DVA_DRIVER_INIT_FUNC=' + va_driver_init_func,
	'-D__STDC_WANT_LIB_EXT2__',
	'-DGST_USE_UNSTABLE_API',
	'-std=c++20',
]

link_with = []
if libgstcodecparsers_dep.found() and libgstbase_dep.found()
	sources += 'vp9.cc'
	headers += 'vp9.h'
	# Empty GST_CODECS_API keeps the vendored symbols local, GStreamer clients may load libgstcodecs as well.
	cpp_args += ['-DENABLE_VP9', '-DGST_CODECS_API=']
	link_with += static_library('gstvp9statefulparser',
		'gst/codecs/gstvp9statefulparser.c',
		c_args: ['-DGST_USE_UNSTABLE_API', '-DGST_CODECS_API=', '-fvisibility=hidden'],
		include_directories: include_directories('.'),
		dependencies: [libgstcodecparsers_dep, libgstbase_dep],
		pic: true,
	)
endif

v4l2_drv_video = shared_module('v4l2_drv_video',
	name_prefix: '',
	install: true,
	install_dir: join_paths(get_option('libdir'), 'dri'),
	cpp_args: cpp_args,
	sources: [ sources, headers ],
	include_directories: include_directories('.'),
	link_with: link_with,
	dependencies: [
		libva_dep,
		libdrm_dep,
		libgstcodecparsers_dep,
		libgstbase_dep,
		libudev_dep,
		kernel_dep,
	])
