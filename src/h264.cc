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

#include "h264.h"
#include "linux/v4l2-controls.h"

#include <cassert>
#include <climits>
#include <cstring>
#include <ctime>

extern "C" {
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <va/va.h>
}

#include "buffer.h"
#include "driver.h"
#include "surface.h"
#include "v4l2.h"

enum h264_slice_type {
    H264_SLICE_P = 0,
    H264_SLICE_B = 1,
};

enum h264_profile {
    H264_PROFILE_BASELINE = 66,
    H264_PROFILE_MAIN = 77,
    H264_PROFILE_SCALABLE_BASELINE = 83,
    H264_PROFILE_SCALABLE_HIGH = 86,
    H264_PROFILE_EXTENDED = 88,
    H264_PROFILE_HIGH = 100,
    H264_PROFILE_HIGH10 = 110,
    H264_PROFILE_HIGH_422 = 122,
    H264_PROFILE_MULTIVIEW_HIGH = 118,
    H264_PROFILE_STEREO_HIGH = 128,
    H264_PROFILE_HIGH_444 = 244,
};

namespace {

uint8_t va_profile_to_profile_idc(VAProfile profile)
{
    switch (profile) {
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    case VAProfileH264Baseline:
#pragma GCC diagnostic pop
        return H264_PROFILE_BASELINE;
    case VAProfileH264High:
        return H264_PROFILE_HIGH;
    case VAProfileH264Main:
        return H264_PROFILE_MAIN;
    case VAProfileH264MultiviewHigh:
        return H264_PROFILE_MULTIVIEW_HIGH;
    case VAProfileH264StereoHigh:
        return H264_PROFILE_STEREO_HIGH;
    default:
        return 0;
    }
}

// Clients pass every reference frame with each picture, so the DPB needs no state across pictures.
void dpb_update(H264Context& context, const VAPictureParameterBufferH264* parameters)
{
    context.dpb.count = 0;
    for (const auto& pic : parameters->ReferenceFrames) {
        if (pic.picture_id == VA_INVALID_SURFACE || (pic.flags & VA_PICTURE_H264_INVALID)) {
            continue;
        }
        context.dpb.entries[context.dpb.count++] = pic;
    }
}

bool dpb_lookup(const H264Context& context, const VAPictureH264* pic, v4l2_h264_reference* ref)
{
    for (unsigned i = 0; i < context.dpb.count; i++) {
        if (context.dpb.entries[i].picture_id != pic->picture_id) {
            continue;
        }

        ref->index = i;
        if (pic->flags & VA_PICTURE_H264_BOTTOM_FIELD) {
            ref->fields |= V4L2_H264_BOTTOM_FIELD_REF;
        }
        if (pic->flags & VA_PICTURE_H264_TOP_FIELD) {
            ref->fields |= V4L2_H264_TOP_FIELD_REF;
        }
        return true;
    }

    return false;
}

void h264_fill_dpb(DriverData* data, const H264Context& context, v4l2_ctrl_h264_decode_params* decode)
{
    for (unsigned i = 0; i < context.dpb.count; i++) {
        const auto& pic = context.dpb.entries[i];
        v4l2_h264_dpb_entry* dpb = &decode->dpb[i];

        const auto surface = data->surfaces.find(pic.picture_id);
        if (surface != data->surfaces.end()) {
            dpb->reference_ts = v4l2_timeval_to_ns(&surface->second.timestamp);
        }

        dpb->frame_num = pic.frame_idx;
        dpb->top_field_order_cnt = pic.TopFieldOrderCnt;
        dpb->bottom_field_order_cnt = pic.BottomFieldOrderCnt;

        // VA marks a single referenced field, a frame or complementary field pair carries neither flag.
        dpb->fields = ((pic.flags & VA_PICTURE_H264_TOP_FIELD) ? V4L2_H264_TOP_FIELD_REF : 0)
            | ((pic.flags & VA_PICTURE_H264_BOTTOM_FIELD) ? V4L2_H264_BOTTOM_FIELD_REF : 0);
        if (!dpb->fields) {
            dpb->fields = V4L2_H264_FRAME_REF;
        }

        dpb->flags = V4L2_H264_DPB_ENTRY_FLAG_VALID | V4L2_H264_DPB_ENTRY_FLAG_ACTIVE;
        if (pic.flags & VA_PICTURE_H264_LONG_TERM_REFERENCE)
            dpb->flags |= V4L2_H264_DPB_ENTRY_FLAG_LONG_TERM;
    }
}

void h264_va_picture_to_v4l2(DriverData* driver_data, H264Context& context, VAPictureParameterBufferH264* VAPicture,
    v4l2_ctrl_h264_decode_params* decode, v4l2_ctrl_h264_pps* pps, v4l2_ctrl_h264_sps* sps)
{
    h264_fill_dpb(driver_data, context, decode);

    decode->top_field_order_cnt = VAPicture->CurrPic.TopFieldOrderCnt;
    decode->bottom_field_order_cnt = VAPicture->CurrPic.BottomFieldOrderCnt;
    // The kernel's reference list builder needs frame_num to resolve frame_num wrap-around of the references.
    decode->frame_num = VAPicture->frame_num;
    // VA only tells whether the picture is a reference, not its nal_ref_idc.
    decode->nal_ref_idc = VAPicture->pic_fields.bits.reference_pic_flag ? 1 : 0;
    if (VAPicture->pic_fields.bits.field_pic_flag) {
        decode->flags |= V4L2_H264_DECODE_PARAM_FLAG_FIELD_PIC;
        if (VAPicture->CurrPic.flags & VA_PICTURE_H264_BOTTOM_FIELD) {
            decode->flags |= V4L2_H264_DECODE_PARAM_FLAG_BOTTOM_FIELD;
        }
    }

    pps->weighted_bipred_idc = VAPicture->pic_fields.bits.weighted_bipred_idc;
    pps->pic_init_qs_minus26 = VAPicture->pic_init_qs_minus26;
    pps->pic_init_qp_minus26 = VAPicture->pic_init_qp_minus26;
    pps->chroma_qp_index_offset = VAPicture->chroma_qp_index_offset;
    pps->second_chroma_qp_index_offset = VAPicture->second_chroma_qp_index_offset;

    if (VAPicture->pic_fields.bits.entropy_coding_mode_flag)
        pps->flags |= V4L2_H264_PPS_FLAG_ENTROPY_CODING_MODE;

    if (VAPicture->pic_fields.bits.weighted_pred_flag)
        pps->flags |= V4L2_H264_PPS_FLAG_WEIGHTED_PRED;

    if (VAPicture->pic_fields.bits.transform_8x8_mode_flag)
        pps->flags |= V4L2_H264_PPS_FLAG_TRANSFORM_8X8_MODE;

    if (VAPicture->pic_fields.bits.constrained_intra_pred_flag)
        pps->flags |= V4L2_H264_PPS_FLAG_CONSTRAINED_INTRA_PRED;

    if (VAPicture->pic_fields.bits.pic_order_present_flag)
        pps->flags |= V4L2_H264_PPS_FLAG_BOTTOM_FIELD_PIC_ORDER_IN_FRAME_PRESENT;

    if (VAPicture->pic_fields.bits.deblocking_filter_control_present_flag)
        pps->flags |= V4L2_H264_PPS_FLAG_DEBLOCKING_FILTER_CONTROL_PRESENT;

    if (VAPicture->pic_fields.bits.redundant_pic_cnt_present_flag)
        pps->flags |= V4L2_H264_PPS_FLAG_REDUNDANT_PIC_CNT_PRESENT;

    sps->chroma_format_idc = VAPicture->seq_fields.bits.chroma_format_idc;
    sps->bit_depth_luma_minus8 = VAPicture->bit_depth_luma_minus8;
    sps->bit_depth_chroma_minus8 = VAPicture->bit_depth_chroma_minus8;
    sps->log2_max_frame_num_minus4 = VAPicture->seq_fields.bits.log2_max_frame_num_minus4;
    sps->pic_order_cnt_type = VAPicture->seq_fields.bits.pic_order_cnt_type;
    sps->log2_max_pic_order_cnt_lsb_minus4 = VAPicture->seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4;
    sps->max_num_ref_frames = VAPicture->num_ref_frames;
    sps->pic_width_in_mbs_minus1 = VAPicture->picture_width_in_mbs_minus1;
    sps->pic_height_in_map_units_minus1 = VAPicture->picture_height_in_mbs_minus1;

    if (VAPicture->seq_fields.bits.residual_colour_transform_flag)
        sps->flags |= V4L2_H264_SPS_FLAG_SEPARATE_COLOUR_PLANE;
    if (VAPicture->seq_fields.bits.gaps_in_frame_num_value_allowed_flag)
        sps->flags |= V4L2_H264_SPS_FLAG_GAPS_IN_FRAME_NUM_VALUE_ALLOWED;
    if (VAPicture->seq_fields.bits.frame_mbs_only_flag)
        sps->flags |= V4L2_H264_SPS_FLAG_FRAME_MBS_ONLY;
    if (VAPicture->seq_fields.bits.mb_adaptive_frame_field_flag)
        sps->flags |= V4L2_H264_SPS_FLAG_MB_ADAPTIVE_FRAME_FIELD;
    if (VAPicture->seq_fields.bits.direct_8x8_inference_flag)
        sps->flags |= V4L2_H264_SPS_FLAG_DIRECT_8X8_INFERENCE;
    if (VAPicture->seq_fields.bits.delta_pic_order_always_zero_flag)
        sps->flags |= V4L2_H264_SPS_FLAG_DELTA_PIC_ORDER_ALWAYS_ZERO;
}

void h264_va_matrix_to_v4l2(DriverData* driver_data, const H264Context& context, VAIQMatrixBufferH264* VAMatrix,
    v4l2_ctrl_h264_scaling_matrix* v4l2_matrix)
{
    memcpy(v4l2_matrix->scaling_list_4x4, &VAMatrix->ScalingList4x4, sizeof(VAMatrix->ScalingList4x4));

    /*
     * In YUV422, there's only two matrices involved, while YUV444
     * needs 6. However, in the former case, the two matrices
     * should be placed at the 0 and 3 offsets.
     */
    memcpy(v4l2_matrix->scaling_list_8x8[0], &VAMatrix->ScalingList8x8[0], sizeof(v4l2_matrix->scaling_list_8x8[0]));
    memcpy(v4l2_matrix->scaling_list_8x8[3], &VAMatrix->ScalingList8x8[1], sizeof(v4l2_matrix->scaling_list_8x8[3]));
}

void h264_copy_pred_table(v4l2_h264_weight_factors* factors, unsigned int num_refs, int16_t luma_weight[32],
    int16_t luma_offset[32], int16_t chroma_weight[32][2], int16_t chroma_offset[32][2])
{
    unsigned int i;

    for (i = 0; i < num_refs; i++) {
        unsigned int j;

        factors->luma_weight[i] = luma_weight[i];
        factors->luma_offset[i] = luma_offset[i];

        for (j = 0; j < 2; j++) {
            factors->chroma_weight[i][j] = chroma_weight[i][j];
            factors->chroma_offset[i][j] = chroma_offset[i][j];
        }
    }
}

void h264_va_slice_to_v4l2(DriverData* driver_data, H264Context& context, VASliceParameterBufferH264* VASlice,
    VAPictureParameterBufferH264* VAPicture, v4l2_ctrl_h264_slice_params* slice)
{
    slice->header_bit_size = VASlice->slice_data_bit_offset;
    slice->first_mb_in_slice = VASlice->first_mb_in_slice;
    slice->slice_type = VASlice->slice_type;
    slice->cabac_init_idc = VASlice->cabac_init_idc;
    slice->slice_qp_delta = VASlice->slice_qp_delta;
    slice->disable_deblocking_filter_idc = VASlice->disable_deblocking_filter_idc;
    slice->slice_alpha_c0_offset_div2 = VASlice->slice_alpha_c0_offset_div2;
    slice->slice_beta_offset_div2 = VASlice->slice_beta_offset_div2;

    if (((VASlice->slice_type % 5) == H264_SLICE_P) || ((VASlice->slice_type % 5) == H264_SLICE_B)) {
        slice->num_ref_idx_l0_active_minus1 = VASlice->num_ref_idx_l0_active_minus1;

        for (int i = 0; i < VASlice->num_ref_idx_l0_active_minus1 + 1; i++) {
            v4l2_h264_reference ref = {};
            if (dpb_lookup(context, &VASlice->RefPicList0[i], &ref)) {
                slice->ref_pic_list0[i] = ref;
            }
        }
    }

    if ((VASlice->slice_type % 5) == H264_SLICE_B) {
        slice->num_ref_idx_l1_active_minus1 = VASlice->num_ref_idx_l1_active_minus1;

        for (int i = 0; i < VASlice->num_ref_idx_l1_active_minus1 + 1; i++) {
            v4l2_h264_reference ref = {};
            if (dpb_lookup(context, &VASlice->RefPicList1[i], &ref)) {
                slice->ref_pic_list1[i] = ref;
            }
        }
    }

    if (VASlice->direct_spatial_mv_pred_flag)
        slice->flags |= V4L2_H264_SLICE_FLAG_DIRECT_SPATIAL_MV_PRED;
}

void h264_va_slice_to_predicted_weights(
    VASliceParameterBufferH264* VASlice, v4l2_ctrl_h264_slice_params* slice, v4l2_ctrl_h264_pred_weights* weights)
{

    weights->chroma_log2_weight_denom = VASlice->chroma_log2_weight_denom;
    weights->luma_log2_weight_denom = VASlice->luma_log2_weight_denom;

    if (((VASlice->slice_type % 5) == H264_SLICE_P) || ((VASlice->slice_type % 5) == H264_SLICE_B))
        h264_copy_pred_table(&weights->weight_factors[0], slice->num_ref_idx_l0_active_minus1 + 1,
            VASlice->luma_weight_l0, VASlice->luma_offset_l0, VASlice->chroma_weight_l0, VASlice->chroma_offset_l0);

    if ((VASlice->slice_type % 5) == H264_SLICE_B)
        h264_copy_pred_table(&weights->weight_factors[1], slice->num_ref_idx_l1_active_minus1 + 1,
            VASlice->luma_weight_l1, VASlice->luma_offset_l1, VASlice->chroma_weight_l1, VASlice->chroma_offset_l1);
}

} // namespace

H264Context::H264Context(DriverData* driver_data, V4L2M2MDevice& device, VAProfile profile, int picture_width,
    int picture_height, std::span<VASurfaceID> surface_ids)
    : Context(driver_data, device, bitstream_format, picture_width, picture_height, surface_ids)
    , profile(va_profile_to_profile_idc(profile))
    , mode(static_cast<v4l2_stateless_h264_decode_mode>(device.get_control(V4L2_CID_STATELESS_H264_DECODE_MODE)))
    , start_code(static_cast<v4l2_stateless_h264_start_code>(device.get_control(V4L2_CID_STATELESS_H264_START_CODE)))
{
}

VAStatus H264Context::store_buffer(const Buffer& buffer) const
{
    auto& surface = driver_data->surfaces.at(render_surface_id);

    const auto source_data = surface.source_buffer->get().mapping()[0];
    switch (buffer.type) {
    case VASliceDataBufferType:
        if (start_code == static_cast<v4l2_stateless_h264_start_code>(V4L2_STATELESS_H264_START_CODE_ANNEX_B)) {
            surface.source_size_used = std::ranges::copy(std::initializer_list<uint8_t>{0, 0, 1}, source_data.data() + surface.source_size_used).out - source_data.data();
        }

        if (surface.source_size_used + buffer.size * buffer.count > source_data.size()) {
            return VA_STATUS_ERROR_NOT_ENOUGH_BUFFER;
        }
        memcpy(source_data.data() + surface.source_size_used, buffer.data.get(), buffer.size * buffer.count);
        surface.source_size_used += buffer.size * buffer.count;
        break;

    case VAPictureParameterBufferType:
        surface.params.h264.picture = reinterpret_cast<VAPictureParameterBufferH264*>(buffer.data.get());
        break;

    case VASliceParameterBufferType:
        surface.params.h264.slice = reinterpret_cast<VASliceParameterBufferH264*>(buffer.data.get());
        break;

    case VAIQMatrixBufferType:
        surface.params.h264.matrix = reinterpret_cast<VAIQMatrixBufferH264*>(buffer.data.get());
        break;

    default:
        return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
    }

    return VA_STATUS_SUCCESS;
}

int H264Context::set_controls()
{
    auto& surface = driver_data->surfaces.at(render_surface_id);

    v4l2_ctrl_h264_scaling_matrix matrix = {};
    v4l2_ctrl_h264_decode_params decode = {};
    v4l2_ctrl_h264_slice_params slice = {};
    v4l2_ctrl_h264_pps pps = {};
    v4l2_ctrl_h264_sps sps = {};

    dpb_update(*this, surface.params.h264.picture);

    h264_va_picture_to_v4l2(driver_data, *this, surface.params.h264.picture, &decode, &pps, &sps);
    h264_va_matrix_to_v4l2(driver_data, *this, surface.params.h264.matrix, &matrix);
    h264_va_slice_to_v4l2(driver_data, *this, surface.params.h264.slice, surface.params.h264.picture, &slice);

    // VA does not pass the PPS defaults, but the slice's active counts already equal them unless the slice overrides
    // them. Hardware that parses slice headers itself (rkvdec) falls back to the PPS values only for slices without
    // override, so the slice counts are correct either way. Slices of one picture that disagree are not handled.
    pps.num_ref_idx_l0_default_active_minus1 = surface.params.h264.slice->num_ref_idx_l0_active_minus1;
    pps.num_ref_idx_l1_default_active_minus1 = surface.params.h264.slice->num_ref_idx_l1_active_minus1;

    sps.profile_idc = profile;
    switch (surface.params.h264.slice->slice_type % 5) {
    case H264_SLICE_P:
        decode.flags |= V4L2_H264_DECODE_PARAM_FLAG_PFRAME;
        break;
    case H264_SLICE_B:
        decode.flags |= V4L2_H264_DECODE_PARAM_FLAG_BFRAME;
        break;
    }

    std::vector<v4l2_ext_control> controls = {
        {
            .id = V4L2_CID_STATELESS_H264_DECODE_PARAMS,
            .size = sizeof(decode),
            .ptr = &decode,
        },

        {
            .id = V4L2_CID_STATELESS_H264_PPS,
            .size = sizeof(pps),
            .ptr = &pps,
        },

        {
            .id = V4L2_CID_STATELESS_H264_SPS,
            .size = sizeof(sps),
            .ptr = &sps,
        },
        {
            .id = V4L2_CID_STATELESS_H264_SCALING_MATRIX,
            .size = sizeof(matrix),
            .ptr = &matrix,
        },
    };

    // Slice-level controls. Frame-based decoders parse slice headers, including prediction weights, themselves and do
    // not expose these controls, so sending them fails the whole request (rkvdec).
    v4l2_ctrl_h264_pred_weights weights = { };
    if (mode == static_cast<v4l2_stateless_h264_decode_mode>(V4L2_STATELESS_H264_DECODE_MODE_SLICE_BASED)) {
        controls.push_back({
            .id = V4L2_CID_STATELESS_H264_SLICE_PARAMS,
            .size = sizeof(slice),
            .ptr = &slice,
        });

        if (V4L2_H264_CTRL_PRED_WEIGHTS_REQUIRED(&pps, &slice)) {
            h264_va_slice_to_predicted_weights(surface.params.h264.slice, &slice, &weights);
            controls.push_back({
                .id = V4L2_CID_STATELESS_H264_PRED_WEIGHTS,
                .size = sizeof(weights),
                .ptr = &weights,
            });
        }
    }

    try {
        device.set_ext_controls(surface.request_fd, std::span(controls));
    } catch (std::runtime_error& e) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }

    return VA_STATUS_SUCCESS;
}

std::vector<VASurfaceID> H264Context::reference_surfaces(const Surface& surface) const
{
    std::vector<VASurfaceID> result;
    for (const auto& pic : surface.params.h264.picture->ReferenceFrames) {
        if (pic.picture_id != VA_INVALID_SURFACE && !(pic.flags & VA_PICTURE_H264_INVALID)) {
            result.push_back(pic.picture_id);
        }
    }
    return result;
}

std::set<VAProfile> H264Context::supported_profiles(const V4L2M2MDevice& device)
{
    // TODO: query `h264_profile` control for more details
    return (device.format_supported(device.output_buf_type, V4L2_PIX_FMT_H264_SLICE))
        ? std::set<VAProfile>({ VAProfileH264Main, VAProfileH264High, VAProfileH264ConstrainedBaseline,
              VAProfileH264MultiviewHigh, VAProfileH264StereoHigh })
        : std::set<VAProfile>();
};
