# Copyright (C) 2019 Bootlin
# Copyright (C) 2023 Max Schettler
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

project('libva-v4l2', 'cpp', 'c',
	version: run_command(['git', 'rev-parse', '--short', 'HEAD'], check: true).stdout().strip(),
	license: ['MIT', 'LGPL-2.0-or-later', 'BSD-3-Clause'],
	meson_version: '>= 0.56.0')

cc = meson.get_compiler('cpp')

libva_dep = dependency('libva', version : '>= 1.1.0')
libdrm_dep = dependency('libdrm', version : '>= 2.4.52')
# VP9 header parsing. The stateful parser is vendored in src/gst/codecs, GStreamer does not install its headers.
libgstcodecparsers_dep = dependency('gstreamer-codecparsers-1.0', version : '>= 1.20', required: false)
libgstbase_dep = dependency('gstreamer-base-1.0', version : '>= 1.20', required: false)
libudev_dep = dependency('libudev', version : '>= 247')
kernel_dep = declare_dependency(include_directories : get_option('kernel_headers'))

va_api_version_array = libva_dep.version().split('.')
va_api_major_version = va_api_version_array[0]
va_api_minor_version = va_api_version_array[1]

va_driver_init_func = '__vaDriverInit_@0@_@1@'.format(va_api_major_version, va_api_minor_version)

subdir('src')
