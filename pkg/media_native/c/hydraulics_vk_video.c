#include "hydraulics_vk_video.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

/* -------------------------------------------------------------------------- */
/* Annex-B Scanner + Emulation Prevention Removal + Bit Reader                */
/* -------------------------------------------------------------------------- */

void hyd_vkbr_init(HydVkBitReader *br, const uint8_t *data, size_t size_bytes) {
    memset(br, 0, sizeof(*br));
    br->data = data;
    br->size_bytes = size_bytes;
    if (size_bytes > SIZE_MAX / 8u) {
        br->total_bits = 0u;
        br->overflow = 1;
    } else {
        br->total_bits = size_bytes * 8u;
    }
}

uint32_t hyd_vkbr_read_bit(HydVkBitReader *br) {
    if (br->overflow || br->bit_pos >= br->total_bits) {
        br->overflow = 1;
        return 0u;
    }
    size_t byte_idx = br->bit_pos >> 3;
    uint32_t bit_off = 7u - (uint32_t)(br->bit_pos & 7u);
    br->bit_pos++;
    return ((uint32_t)br->data[byte_idx] >> bit_off) & 1u;
}

uint32_t hyd_vkbr_read_bits(HydVkBitReader *br, uint32_t n) {
    if (n == 0u) {
        return 0u;
    }
    if (br->overflow || n > 32u || n > br->total_bits - br->bit_pos) {
        br->overflow = 1;
        return 0u;
    }
    uint32_t val = 0u;
    uint32_t rem = n;
    while (rem > 0u) {
        size_t byte_idx = br->bit_pos >> 3;
        uint32_t bit_in_byte = (uint32_t)(br->bit_pos & 7u);
        uint32_t avail = 8u - bit_in_byte;
        uint32_t take = rem < avail ? rem : avail;
        uint32_t shift = avail - take;
        uint32_t mask = (1u << take) - 1u;
        uint32_t chunk = ((uint32_t)br->data[byte_idx] >> shift) & mask;
        val = (val << take) | chunk;
        br->bit_pos += take;
        rem -= take;
    }
    return val;
}

void hyd_vkbr_skip_bits(HydVkBitReader *br, size_t n) {
    if (br->overflow || n > br->total_bits - br->bit_pos) {
        br->overflow = 1;
        return;
    }
    br->bit_pos += n;
}

uint32_t hyd_vkbr_read_ue(HydVkBitReader *br) {
    uint32_t lz = 0u;
    while (!br->overflow && br->bit_pos < br->total_bits) {
        if (hyd_vkbr_read_bit(br) != 0u) {
            break;
        }
        lz++;
        if (lz >= 32u) {
            br->overflow = 1;
            return 0u;
        }
    }
    if (br->overflow) {
        return 0u;
    }
    if (lz == 0u) {
        return 0u;
    }
    uint32_t suffix = hyd_vkbr_read_bits(br, lz);
    if (br->overflow) {
        return 0u;
    }
    uint64_t val = ((1ull << lz) - 1ull) + (uint64_t)suffix;
    if (val > UINT32_MAX) {
        br->overflow = 1;
        return 0u;
    }
    return (uint32_t)val;
}

int32_t hyd_vkbr_read_se(HydVkBitReader *br) {
    uint32_t code = hyd_vkbr_read_ue(br);
    if (br->overflow) {
        return 0;
    }
    if (code == 0u) {
        return 0;
    }
    int64_t v = (code & 1u) != 0u
        ? (int64_t)(((uint64_t)code + 1ull) >> 1)
        : -(int64_t)((uint64_t)code >> 1);
    if (v < INT32_MIN || v > INT32_MAX) {
        br->overflow = 1;
        return 0;
    }
    return (int32_t)v;
}

int hyd_vkbr_more_rbsp_data(const HydVkBitReader *br) {
    if (br->overflow || br->bit_pos >= br->total_bits || br->size_bytes == 0u) {
        return 0;
    }
    size_t idx = br->size_bytes;
    while (idx > 0u) {
        idx--;
        uint8_t b = br->data[idx];
        if (b != 0u) {
            uint32_t lsb = 0u;
            while (((b >> lsb) & 1u) == 0u) {
                lsb++;
            }
            size_t stop_pos = idx * 8u + (size_t)(7u - lsb);
            return br->bit_pos < stop_pos ? 1 : 0;
        }
    }
    return 0;
}

static size_t hyd_find_start_code(const uint8_t *data, size_t len, size_t from, size_t *out_sc_len) {
    if (len < 3u || from >= len - 2u) {
        return SIZE_MAX;
    }
    for (size_t i = from; i + 2u < len; i++) {
        if (data[i] == 0u && data[i + 1u] == 0u) {
            if (data[i + 2u] == 1u) {
                if (i > from && data[i - 1u] == 0u) {
                    *out_sc_len = 4u;
                    return i - 1u;
                }
                *out_sc_len = 3u;
                return i;
            }
            if (i + 3u < len && data[i + 2u] == 0u && data[i + 3u] == 1u) {
                *out_sc_len = 4u;
                return i;
            }
        }
    }
    return SIZE_MAX;
}

int hyd_vkvid_split_annexb(
    const uint8_t *data,
    size_t len,
    HydVkNalSlice *out_nals,
    size_t max_nals,
    size_t *out_count) {
    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (data == NULL && len > 0u) {
        return HYD_VKVID_ERR;
    }
    if (len < 3u || out_nals == NULL || max_nals == 0u || out_count == NULL) {
        return len < 3u ? HYD_VKVID_OK : HYD_VKVID_ERR;
    }

    size_t count = 0u;
    size_t sc_len = 0u;
    size_t sc_pos = hyd_find_start_code(data, len, 0u, &sc_len);
    while (sc_pos != SIZE_MAX) {
        size_t nal_start = sc_pos + sc_len;
        size_t next_sc_len = 0u;
        size_t next_sc = hyd_find_start_code(data, len, nal_start, &next_sc_len);
        size_t nal_end = (next_sc != SIZE_MAX) ? next_sc : len;
        while (nal_end > nal_start && data[nal_end - 1u] == 0u) {
            nal_end--;
        }
        if (nal_end > nal_start) {
            if (count >= max_nals) {
                return HYD_VKVID_ERR;
            }
            out_nals[count].data = data + nal_start;
            out_nals[count].len = nal_end - nal_start;
            out_nals[count].start_offset = sc_pos;
            count++;
        }
        if (next_sc == SIZE_MAX) {
            break;
        }
        sc_pos = next_sc;
        sc_len = next_sc_len;
    }
    *out_count = count;
    return HYD_VKVID_OK;
}

int hyd_vkvid_nal_to_rbsp(
    const uint8_t *src,
    size_t len,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len) {
    if (out_len == NULL || dst == NULL || (src == NULL && len > 0u) || dst_cap < len) {
        return HYD_VKVID_ERR;
    }
    size_t out = 0u;
    size_t zeros = 0u;
    for (size_t i = 0u; i < len; i++) {
        uint8_t b = src[i];
        if (zeros >= 2u && b == 0x03u && i + 1u < len && src[i + 1u] <= 0x03u) {
            zeros = 0u;
            continue;
        }
        dst[out++] = b;
        if (b == 0x00u) {
            zeros++;
        } else {
            zeros = 0u;
        }
    }
    *out_len = out;
    return HYD_VKVID_OK;
}

#if defined(__linux__)

#include <pthread.h>
#include <stdio.h>

uint32_t hyd_vkvid_output_array_layer(int distinct_dpb, int separate_ref_imgs, uint32_t dpb_slot) {
    return (!distinct_dpb && !separate_ref_imgs) ? dpb_slot : 0u;
}

void hyd_vkvid_fill_picture_resource(
    VkVideoPictureResourceInfoKHR *res,
    uint32_t coded_w,
    uint32_t coded_h,
    VkImageView view) {
    memset(res, 0, sizeof(*res));
    res->sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
    res->codedExtent.width = coded_w;
    res->codedExtent.height = coded_h;
    res->baseArrayLayer = 0u;
    res->imageViewBinding = view;
}

static uint32_t hyd_vkvid_ceil_log2(uint32_t v) {
    if (v <= 1u) {
        return 0u;
    }
    uint32_t x = v - 1u;
    uint32_t bits = 0u;
    while (x > 0u) {
        bits++;
        x >>= 1;
    }
    return bits;
}

#define HYD_VKVID_MAX_DIM 16384u
#define HYD_VKVID_OUT_RING 2u
#define HYD_VKVID_MAX_SLICES 256u
#define HYD_VKVID_MIN_BS_CAP (256u * 1024u)
#define HYD_VKVID_MAX_MEM_BINDS 16u

static size_t hyd_vkvid_align_up(size_t val, size_t align) {
    if (align <= 1u) {
        return val;
    }
    size_t rem = val % align;
    if (rem == 0u) {
        return val;
    }
    if (val > SIZE_MAX - (align - rem)) {
        return 0u;
    }
    return val + (align - rem);
}

/* -------------------------------------------------------------------------- */
/* Default Scaling Lists (H.264 zigzag scan, H.265 up-right diagonal scan)    */
/* -------------------------------------------------------------------------- */

static const uint8_t k_h264_default_4x4_intra[16] = {
    6, 13, 13, 20, 20, 20, 28, 28, 28, 28, 32, 32, 32, 37, 37, 42
};
static const uint8_t k_h264_default_4x4_inter[16] = {
    10, 14, 14, 20, 20, 20, 24, 24, 24, 24, 27, 27, 27, 30, 30, 34
};
static const uint8_t k_h264_default_8x8_intra[64] = {
    6, 10, 10, 13, 11, 13, 16, 16,
    16, 16, 18, 18, 18, 18, 18, 23,
    23, 23, 23, 23, 23, 25, 25, 25,
    25, 25, 25, 25, 27, 27, 27, 27,
    27, 27, 27, 27, 29, 29, 29, 29,
    29, 29, 29, 31, 31, 31, 31, 31,
    31, 33, 33, 33, 33, 33, 36, 36,
    36, 36, 38, 38, 38, 40, 40, 42
};
static const uint8_t k_h264_default_8x8_inter[64] = {
    9, 13, 13, 15, 13, 15, 17, 17,
    17, 17, 19, 19, 19, 19, 19, 21,
    21, 21, 21, 21, 21, 22, 22, 22,
    22, 22, 22, 22, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25,
    25, 25, 25, 27, 27, 27, 27, 27,
    27, 28, 28, 28, 28, 28, 30, 30,
    30, 30, 32, 32, 32, 33, 33, 35
};

static const uint8_t k_h265_default_8x8_intra[64] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 17, 16, 17, 16, 17, 18,
    17, 18, 18, 17, 18, 21, 19, 20,
    21, 20, 19, 21, 24, 22, 22, 24,
    24, 22, 22, 24, 25, 25, 27, 30,
    27, 25, 25, 29, 31, 35, 35, 31,
    29, 36, 41, 44, 41, 36, 47, 54,
    54, 47, 65, 70, 65, 88, 88, 115
};
static const uint8_t k_h265_default_8x8_inter[64] = {
    16, 16, 16, 16, 16, 16, 16, 16,
    16, 16, 17, 17, 17, 17, 17, 18,
    18, 18, 18, 18, 18, 20, 20, 20,
    20, 20, 20, 20, 24, 24, 24, 24,
    24, 24, 24, 24, 25, 25, 25, 25,
    25, 25, 25, 28, 28, 28, 28, 28,
    28, 33, 33, 33, 33, 33, 41, 41,
    41, 41, 54, 54, 54, 71, 71, 91
};

/* -------------------------------------------------------------------------- */
/* H.264 Bitstream Parser & DPB                                               */
/* -------------------------------------------------------------------------- */

static int hyd_h264_map_level(uint8_t raw_level, StdVideoH264LevelIdc *out) {
    switch (raw_level) {
        case 9:  *out = STD_VIDEO_H264_LEVEL_IDC_1_1; return HYD_VKVID_OK;
        case 10: *out = STD_VIDEO_H264_LEVEL_IDC_1_0; return HYD_VKVID_OK;
        case 11: *out = STD_VIDEO_H264_LEVEL_IDC_1_1; return HYD_VKVID_OK;
        case 12: *out = STD_VIDEO_H264_LEVEL_IDC_1_2; return HYD_VKVID_OK;
        case 13: *out = STD_VIDEO_H264_LEVEL_IDC_1_3; return HYD_VKVID_OK;
        case 20: *out = STD_VIDEO_H264_LEVEL_IDC_2_0; return HYD_VKVID_OK;
        case 21: *out = STD_VIDEO_H264_LEVEL_IDC_2_1; return HYD_VKVID_OK;
        case 22: *out = STD_VIDEO_H264_LEVEL_IDC_2_2; return HYD_VKVID_OK;
        case 30: *out = STD_VIDEO_H264_LEVEL_IDC_3_0; return HYD_VKVID_OK;
        case 31: *out = STD_VIDEO_H264_LEVEL_IDC_3_1; return HYD_VKVID_OK;
        case 32: *out = STD_VIDEO_H264_LEVEL_IDC_3_2; return HYD_VKVID_OK;
        case 40: *out = STD_VIDEO_H264_LEVEL_IDC_4_0; return HYD_VKVID_OK;
        case 41: *out = STD_VIDEO_H264_LEVEL_IDC_4_1; return HYD_VKVID_OK;
        case 42: *out = STD_VIDEO_H264_LEVEL_IDC_4_2; return HYD_VKVID_OK;
        case 50: *out = STD_VIDEO_H264_LEVEL_IDC_5_0; return HYD_VKVID_OK;
        case 51: *out = STD_VIDEO_H264_LEVEL_IDC_5_1; return HYD_VKVID_OK;
        case 52: *out = STD_VIDEO_H264_LEVEL_IDC_5_2; return HYD_VKVID_OK;
        case 60: *out = STD_VIDEO_H264_LEVEL_IDC_6_0; return HYD_VKVID_OK;
        case 61: *out = STD_VIDEO_H264_LEVEL_IDC_6_1; return HYD_VKVID_OK;
        case 62: *out = STD_VIDEO_H264_LEVEL_IDC_6_2; return HYD_VKVID_OK;
        default: return HYD_VKVID_UNSUPPORTED;
    }
}

static int hyd_h264_parse_scaling_list(HydVkBitReader *br, uint8_t *out, uint32_t size, int *out_use_default) {
    int last_scale = 8;
    int next_scale = 8;
    int use_default = 0;
    for (uint32_t j = 0u; j < size; j++) {
        if (next_scale != 0) {
            int32_t delta = hyd_vkbr_read_se(br);
            if (br->overflow || delta < -128 || delta > 127) {
                return HYD_VKVID_ERR;
            }
            next_scale = (last_scale + delta + 256) % 256;
            use_default = (j == 0u && next_scale == 0);
        }
        out[j] = (uint8_t)(next_scale == 0 ? last_scale : next_scale);
        last_scale = (int)out[j];
    }
    *out_use_default = use_default;
    return HYD_VKVID_OK;
}

static int hyd_h264_parse_scaling_matrix(
    HydVkBitReader *br,
    uint32_t num_8x8_lists,
    StdVideoH264ScalingLists *sl) {
    memset(sl, 0, sizeof(*sl));
    for (uint32_t i = 0u; i < 6u; i++) {
        uint32_t present = hyd_vkbr_read_bit(br);
        if (br->overflow) {
            return HYD_VKVID_ERR;
        }
        if (present) {
            sl->scaling_list_present_mask |= (uint16_t)(1u << i);
            int use_def = 0;
            int rc = hyd_h264_parse_scaling_list(br, sl->ScalingList4x4[i], 16u, &use_def);
            if (rc != HYD_VKVID_OK) {
                return rc;
            }
            if (use_def) {
                sl->use_default_scaling_matrix_mask |= (uint16_t)(1u << i);
                memcpy(sl->ScalingList4x4[i],
                       i < 3u ? k_h264_default_4x4_intra : k_h264_default_4x4_inter,
                       16u);
            }
        } else {
            if (i == 0u) {
                memcpy(sl->ScalingList4x4[i], k_h264_default_4x4_intra, 16u);
            } else if (i == 3u) {
                memcpy(sl->ScalingList4x4[i], k_h264_default_4x4_inter, 16u);
            } else {
                memcpy(sl->ScalingList4x4[i], sl->ScalingList4x4[i - 1u], 16u);
            }
        }
    }
    for (uint32_t j = 0u; j < num_8x8_lists && j < 6u; j++) {
        uint32_t bit = 6u + j;
        uint32_t present = hyd_vkbr_read_bit(br);
        if (br->overflow) {
            return HYD_VKVID_ERR;
        }
        if (present) {
            sl->scaling_list_present_mask |= (uint16_t)(1u << bit);
            int use_def = 0;
            int rc = hyd_h264_parse_scaling_list(br, sl->ScalingList8x8[j], 64u, &use_def);
            if (rc != HYD_VKVID_OK) {
                return rc;
            }
            if (use_def) {
                sl->use_default_scaling_matrix_mask |= (uint16_t)(1u << bit);
                memcpy(sl->ScalingList8x8[j],
                       (j & 1u) == 0u ? k_h264_default_8x8_intra : k_h264_default_8x8_inter,
                       64u);
            }
        } else {
            if (j == 0u) {
                memcpy(sl->ScalingList8x8[j], k_h264_default_8x8_intra, 64u);
            } else if (j == 1u) {
                memcpy(sl->ScalingList8x8[j], k_h264_default_8x8_inter, 64u);
            } else {
                memcpy(sl->ScalingList8x8[j], sl->ScalingList8x8[j - 2u], 64u);
            }
        }
    }
    return HYD_VKVID_OK;
}

static int hyd_h264_parse_hrd(HydVkBitReader *br, StdVideoH264HrdParameters *hrd) {
    uint32_t cpb_cnt_m1 = hyd_vkbr_read_ue(br);
    if (br->overflow || cpb_cnt_m1 >= STD_VIDEO_H264_CPB_CNT_LIST_SIZE) {
        return HYD_VKVID_ERR;
    }
    hrd->cpb_cnt_minus1 = (uint8_t)cpb_cnt_m1;
    hrd->bit_rate_scale = (uint8_t)hyd_vkbr_read_bits(br, 4u);
    hrd->cpb_size_scale = (uint8_t)hyd_vkbr_read_bits(br, 4u);
    for (uint32_t i = 0u; i <= cpb_cnt_m1; i++) {
        hrd->bit_rate_value_minus1[i] = hyd_vkbr_read_ue(br);
        hrd->cpb_size_value_minus1[i] = hyd_vkbr_read_ue(br);
        hrd->cbr_flag[i] = (uint8_t)hyd_vkbr_read_bit(br);
    }
    hrd->initial_cpb_removal_delay_length_minus1 = hyd_vkbr_read_bits(br, 5u);
    hrd->cpb_removal_delay_length_minus1 = hyd_vkbr_read_bits(br, 5u);
    hrd->dpb_output_delay_length_minus1 = hyd_vkbr_read_bits(br, 5u);
    hrd->time_offset_length = hyd_vkbr_read_bits(br, 5u);
    return br->overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
}

static int hyd_h264_parse_vui(HydVkBitReader *br, HydH264SpsSlot *out) {
    StdVideoH264SequenceParameterSetVui *vui = &out->vui;
    memset(vui, 0, sizeof(*vui));
    vui->flags.aspect_ratio_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.aspect_ratio_info_present_flag) {
        uint32_t ar = hyd_vkbr_read_bits(br, 8u);
        vui->aspect_ratio_idc = (StdVideoH264AspectRatioIdc)ar;
        if (ar == 255u) {
            vui->sar_width = (uint16_t)hyd_vkbr_read_bits(br, 16u);
            vui->sar_height = (uint16_t)hyd_vkbr_read_bits(br, 16u);
        }
    }
    vui->flags.overscan_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.overscan_info_present_flag) {
        vui->flags.overscan_appropriate_flag = hyd_vkbr_read_bit(br);
    }
    vui->flags.video_signal_type_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.video_signal_type_present_flag) {
        vui->video_format = (uint8_t)hyd_vkbr_read_bits(br, 3u);
        vui->flags.video_full_range_flag = hyd_vkbr_read_bit(br);
        vui->flags.color_description_present_flag = hyd_vkbr_read_bit(br);
        if (vui->flags.color_description_present_flag) {
            vui->colour_primaries = (uint8_t)hyd_vkbr_read_bits(br, 8u);
            vui->transfer_characteristics = (uint8_t)hyd_vkbr_read_bits(br, 8u);
            vui->matrix_coefficients = (uint8_t)hyd_vkbr_read_bits(br, 8u);
        }
    }
    vui->flags.chroma_loc_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.chroma_loc_info_present_flag) {
        vui->chroma_sample_loc_type_top_field = (uint8_t)hyd_vkbr_read_ue(br);
        vui->chroma_sample_loc_type_bottom_field = (uint8_t)hyd_vkbr_read_ue(br);
    }
    vui->flags.timing_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.timing_info_present_flag) {
        vui->num_units_in_tick = hyd_vkbr_read_bits(br, 32u);
        vui->time_scale = hyd_vkbr_read_bits(br, 32u);
        vui->flags.fixed_frame_rate_flag = hyd_vkbr_read_bit(br);
    }
    vui->flags.nal_hrd_parameters_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.nal_hrd_parameters_present_flag) {
        out->has_hrd = 1;
        if (hyd_h264_parse_hrd(br, &out->hrd) != HYD_VKVID_OK) {
            return HYD_VKVID_ERR;
        }
    }
    vui->flags.vcl_hrd_parameters_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.vcl_hrd_parameters_present_flag) {
        out->has_hrd = 1;
        if (hyd_h264_parse_hrd(br, &out->hrd) != HYD_VKVID_OK) {
            return HYD_VKVID_ERR;
        }
    }
    if (vui->flags.nal_hrd_parameters_present_flag || vui->flags.vcl_hrd_parameters_present_flag) {
        (void)hyd_vkbr_read_bit(br); /* low_delay_hrd_flag */
    }
    (void)hyd_vkbr_read_bit(br); /* pic_struct_present_flag */
    vui->flags.bitstream_restriction_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.bitstream_restriction_flag) {
        (void)hyd_vkbr_read_bit(br); /* motion_vectors_over_pic_boundaries_flag */
        (void)hyd_vkbr_read_ue(br);  /* max_bytes_per_pic_denom */
        (void)hyd_vkbr_read_ue(br);  /* max_bits_per_mb_denom */
        (void)hyd_vkbr_read_ue(br);  /* log2_max_mv_length_horizontal */
        (void)hyd_vkbr_read_ue(br);  /* log2_max_mv_length_vertical */
        uint32_t reorder = hyd_vkbr_read_ue(br);
        uint32_t max_buf = hyd_vkbr_read_ue(br);
        if (reorder > 16u || max_buf > 16u) {
            return HYD_VKVID_ERR;
        }
        vui->max_num_reorder_frames = (uint8_t)reorder;
        vui->max_dec_frame_buffering = (uint8_t)max_buf;
    }
    if (br->overflow) {
        return HYD_VKVID_ERR;
    }
    out->full_range = (vui->flags.video_signal_type_present_flag && vui->flags.video_full_range_flag) ? 1 : 0;
    out->bt709 = (vui->flags.color_description_present_flag && vui->matrix_coefficients == 1u) ? 1 : 0;
    out->has_vui = 1;
    return HYD_VKVID_OK;
}

void hyd_h264_sps_refresh_ptrs(HydH264SpsSlot *slot) {
    slot->std.pOffsetForRefFrame =
        (slot->std.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1 &&
         slot->std.num_ref_frames_in_pic_order_cnt_cycle > 0u)
            ? slot->offset_for_ref_frame
            : NULL;
    slot->std.pScalingLists = slot->has_scaling_lists ? &slot->scaling_lists : NULL;
    if (slot->has_vui) {
        slot->vui.pHrdParameters = slot->has_hrd ? &slot->hrd : NULL;
        slot->std.pSequenceParameterSetVui = &slot->vui;
    } else {
        slot->std.pSequenceParameterSetVui = NULL;
    }
}

void hyd_h264_pps_refresh_ptrs(HydH264PpsSlot *slot) {
    slot->std.pScalingLists = slot->has_scaling_lists ? &slot->scaling_lists : NULL;
}

int hyd_h264_parse_sps(const uint8_t *rbsp, size_t rbsp_len, HydH264SpsSlot *out) {
    if (rbsp == NULL || out == NULL || rbsp_len < 4u) {
        return HYD_VKVID_ERR;
    }
    memset(out, 0, sizeof(*out));

    HydVkBitReader br;
    /* rbsp includes the 1-byte NAL header at rbsp[0]. */
    hyd_vkbr_init(&br, rbsp + 1u, rbsp_len - 1u);

    uint8_t profile_idc = (uint8_t)hyd_vkbr_read_bits(&br, 8u);
    out->raw_profile_idc = profile_idc;
    out->std.flags.constraint_set0_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.constraint_set1_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.constraint_set2_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.constraint_set3_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.constraint_set4_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.constraint_set5_flag = hyd_vkbr_read_bit(&br);
    (void)hyd_vkbr_read_bits(&br, 2u); /* reserved_zero_2bits */
    uint8_t raw_level = (uint8_t)hyd_vkbr_read_bits(&br, 8u);
    out->raw_level_idc = raw_level;

    if (profile_idc == 66u) {
        out->std.profile_idc = STD_VIDEO_H264_PROFILE_IDC_BASELINE;
    } else if (profile_idc == 77u) {
        out->std.profile_idc = STD_VIDEO_H264_PROFILE_IDC_MAIN;
    } else if (profile_idc == 100u) {
        out->std.profile_idc = STD_VIDEO_H264_PROFILE_IDC_HIGH;
    } else {
        return HYD_VKVID_UNSUPPORTED;
    }
    if (hyd_h264_map_level(raw_level, &out->std.level_idc) != HYD_VKVID_OK) {
        return HYD_VKVID_UNSUPPORTED;
    }

    uint32_t sps_id = hyd_vkbr_read_ue(&br);
    if (br.overflow || sps_id >= HYD_VKVID_MAX_H264_SPS) {
        return HYD_VKVID_ERR;
    }
    out->std.seq_parameter_set_id = (uint8_t)sps_id;

    if (profile_idc == 100u) {
        uint32_t chroma = hyd_vkbr_read_ue(&br);
        if (br.overflow) return HYD_VKVID_ERR;
        if (chroma != 1u) return HYD_VKVID_UNSUPPORTED;
        out->std.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        uint32_t bd_luma = hyd_vkbr_read_ue(&br);
        uint32_t bd_chroma = hyd_vkbr_read_ue(&br);
        if (br.overflow) return HYD_VKVID_ERR;
        if (bd_luma != 0u || bd_chroma != 0u) return HYD_VKVID_UNSUPPORTED;
        out->std.bit_depth_luma_minus8 = 0u;
        out->std.bit_depth_chroma_minus8 = 0u;
        out->std.flags.qpprime_y_zero_transform_bypass_flag = hyd_vkbr_read_bit(&br);
        out->std.flags.seq_scaling_matrix_present_flag = hyd_vkbr_read_bit(&br);
        if (out->std.flags.seq_scaling_matrix_present_flag) {
            int rc = hyd_h264_parse_scaling_matrix(&br, 2u, &out->scaling_lists);
            if (rc != HYD_VKVID_OK) {
                return rc;
            }
            out->has_scaling_lists = 1;
        }
    } else {
        out->std.chroma_format_idc = STD_VIDEO_H264_CHROMA_FORMAT_IDC_420;
        out->std.bit_depth_luma_minus8 = 0u;
        out->std.bit_depth_chroma_minus8 = 0u;
    }

    uint32_t log2_fn_m4 = hyd_vkbr_read_ue(&br);
    if (br.overflow || log2_fn_m4 > 12u) {
        return HYD_VKVID_ERR;
    }
    out->std.log2_max_frame_num_minus4 = (uint8_t)log2_fn_m4;

    uint32_t poc_type = hyd_vkbr_read_ue(&br);
    if (br.overflow || poc_type > 2u) {
        return HYD_VKVID_ERR;
    }
    out->std.pic_order_cnt_type = (StdVideoH264PocType)poc_type;
    if (poc_type == 0u) {
        uint32_t log2_poc_m4 = hyd_vkbr_read_ue(&br);
        if (br.overflow || log2_poc_m4 > 12u) {
            return HYD_VKVID_ERR;
        }
        out->std.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)log2_poc_m4;
    } else if (poc_type == 1u) {
        out->std.flags.delta_pic_order_always_zero_flag = hyd_vkbr_read_bit(&br);
        out->std.offset_for_non_ref_pic = hyd_vkbr_read_se(&br);
        out->std.offset_for_top_to_bottom_field = hyd_vkbr_read_se(&br);
        uint32_t cycle = hyd_vkbr_read_ue(&br);
        if (br.overflow || cycle > 255u) {
            return HYD_VKVID_ERR;
        }
        out->std.num_ref_frames_in_pic_order_cnt_cycle = (uint8_t)cycle;
        for (uint32_t i = 0u; i < cycle; i++) {
            out->offset_for_ref_frame[i] = hyd_vkbr_read_se(&br);
        }
    }

    uint32_t max_refs = hyd_vkbr_read_ue(&br);
    if (br.overflow || max_refs > 16u) {
        return HYD_VKVID_ERR;
    }
    out->std.max_num_ref_frames = (uint8_t)max_refs;
    out->std.flags.gaps_in_frame_num_value_allowed_flag = hyd_vkbr_read_bit(&br);

    uint32_t w_mbs_m1 = hyd_vkbr_read_ue(&br);
    uint32_t h_map_m1 = hyd_vkbr_read_ue(&br);
    if (br.overflow || w_mbs_m1 >= HYD_VKVID_MAX_DIM / 16u || h_map_m1 >= HYD_VKVID_MAX_DIM / 16u) {
        return HYD_VKVID_ERR;
    }
    out->std.pic_width_in_mbs_minus1 = w_mbs_m1;
    out->std.pic_height_in_map_units_minus1 = h_map_m1;

    out->std.flags.frame_mbs_only_flag = hyd_vkbr_read_bit(&br);
    if (br.overflow) {
        return HYD_VKVID_ERR;
    }
    if (!out->std.flags.frame_mbs_only_flag) {
        return HYD_VKVID_UNSUPPORTED;
    }

    out->std.flags.direct_8x8_inference_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.frame_cropping_flag = hyd_vkbr_read_bit(&br);

    uint32_t coded_w = (w_mbs_m1 + 1u) * 16u;
    uint32_t coded_h = (h_map_m1 + 1u) * 16u;
    uint32_t crop_l = 0u, crop_r = 0u, crop_t = 0u, crop_b = 0u;
    if (out->std.flags.frame_cropping_flag) {
        crop_l = hyd_vkbr_read_ue(&br);
        crop_r = hyd_vkbr_read_ue(&br);
        crop_t = hyd_vkbr_read_ue(&br);
        crop_b = hyd_vkbr_read_ue(&br);
        if (br.overflow) {
            return HYD_VKVID_ERR;
        }
        /* For 4:2:0 frame_mbs_only: CropUnitX = 2, CropUnitY = 2. */
        if ((uint64_t)crop_l + (uint64_t)crop_r >= coded_w / 2u ||
            (uint64_t)crop_t + (uint64_t)crop_b >= coded_h / 2u) {
            return HYD_VKVID_ERR;
        }
        out->std.frame_crop_left_offset = crop_l;
        out->std.frame_crop_right_offset = crop_r;
        out->std.frame_crop_top_offset = crop_t;
        out->std.frame_crop_bottom_offset = crop_b;
    }

    out->coded_w = coded_w;
    out->coded_h = coded_h;
    out->crop_x = crop_l * 2u;
    out->crop_y = crop_t * 2u;
    out->disp_w = coded_w - (crop_l + crop_r) * 2u;
    out->disp_h = coded_h - (crop_t + crop_b) * 2u;

    out->std.flags.vui_parameters_present_flag = hyd_vkbr_read_bit(&br);
    if (br.overflow) {
        return HYD_VKVID_ERR;
    }
    if (out->std.flags.vui_parameters_present_flag) {
        int rc = hyd_h264_parse_vui(&br, out);
        if (rc != HYD_VKVID_OK) {
            return rc;
        }
    }

    out->valid = 1;
    hyd_h264_sps_refresh_ptrs(out);
    return HYD_VKVID_OK;
}

int hyd_h264_parse_pps(const uint8_t *rbsp, size_t rbsp_len, HydH264PpsSlot *out) {
    if (rbsp == NULL || out == NULL || rbsp_len < 2u) {
        return HYD_VKVID_ERR;
    }
    memset(out, 0, sizeof(*out));

    HydVkBitReader br;
    hyd_vkbr_init(&br, rbsp + 1u, rbsp_len - 1u);

    uint32_t pps_id = hyd_vkbr_read_ue(&br);
    uint32_t sps_id = hyd_vkbr_read_ue(&br);
    if (br.overflow || pps_id >= HYD_VKVID_MAX_H264_PPS || sps_id >= HYD_VKVID_MAX_H264_SPS) {
        return HYD_VKVID_ERR;
    }
    out->std.pic_parameter_set_id = (uint8_t)pps_id;
    out->std.seq_parameter_set_id = (uint8_t)sps_id;
    out->std.flags.entropy_coding_mode_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.bottom_field_pic_order_in_frame_present_flag = hyd_vkbr_read_bit(&br);

    uint32_t num_sg_m1 = hyd_vkbr_read_ue(&br);
    if (br.overflow) {
        return HYD_VKVID_ERR;
    }
    if (num_sg_m1 != 0u) {
        return HYD_VKVID_UNSUPPORTED; /* FMO not supported. */
    }

    uint32_t l0_m1 = hyd_vkbr_read_ue(&br);
    uint32_t l1_m1 = hyd_vkbr_read_ue(&br);
    if (br.overflow || l0_m1 > 31u || l1_m1 > 31u) {
        return HYD_VKVID_ERR;
    }
    out->std.num_ref_idx_l0_default_active_minus1 = (uint8_t)l0_m1;
    out->std.num_ref_idx_l1_default_active_minus1 = (uint8_t)l1_m1;
    out->std.flags.weighted_pred_flag = hyd_vkbr_read_bit(&br);
    uint32_t wbi = hyd_vkbr_read_bits(&br, 2u);
    if (br.overflow || wbi > 2u) {
        return HYD_VKVID_ERR;
    }
    out->std.weighted_bipred_idc = (StdVideoH264WeightedBipredIdc)wbi;

    int32_t init_qp = hyd_vkbr_read_se(&br);
    int32_t init_qs = hyd_vkbr_read_se(&br);
    int32_t chroma_qp = hyd_vkbr_read_se(&br);
    if (br.overflow || init_qp < -26 || init_qp > 25 ||
        init_qs < -26 || init_qs > 25 || chroma_qp < -12 || chroma_qp > 12) {
        return HYD_VKVID_ERR;
    }
    out->std.pic_init_qp_minus26 = (int8_t)init_qp;
    out->std.pic_init_qs_minus26 = (int8_t)init_qs;
    out->std.chroma_qp_index_offset = (int8_t)chroma_qp;
    out->std.second_chroma_qp_index_offset = (int8_t)chroma_qp;

    out->std.flags.deblocking_filter_control_present_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.constrained_intra_pred_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.redundant_pic_cnt_present_flag = hyd_vkbr_read_bit(&br);
    if (br.overflow) {
        return HYD_VKVID_ERR;
    }

    if (hyd_vkbr_more_rbsp_data(&br)) {
        out->std.flags.transform_8x8_mode_flag = hyd_vkbr_read_bit(&br);
        out->std.flags.pic_scaling_matrix_present_flag = hyd_vkbr_read_bit(&br);
        if (out->std.flags.pic_scaling_matrix_present_flag) {
            uint32_t n8x8 = out->std.flags.transform_8x8_mode_flag ? 2u : 0u;
            int rc = hyd_h264_parse_scaling_matrix(&br, n8x8, &out->scaling_lists);
            if (rc != HYD_VKVID_OK) {
                return rc;
            }
            out->has_scaling_lists = 1;
        }
        int32_t second_qp = hyd_vkbr_read_se(&br);
        if (br.overflow || second_qp < -12 || second_qp > 12) {
            return HYD_VKVID_ERR;
        }
        out->std.second_chroma_qp_index_offset = (int8_t)second_qp;
    }

    out->valid = 1;
    hyd_h264_pps_refresh_ptrs(out);
    return HYD_VKVID_OK;
}

static int hyd_h264_skip_ref_pic_list_mod(HydVkBitReader *br, uint32_t slice_type) {
    if (slice_type != STD_VIDEO_H264_SLICE_TYPE_I) {
        uint32_t mod_l0 = hyd_vkbr_read_bit(br);
        if (mod_l0) {
            for (uint32_t k = 0u; k < 64u; k++) {
                uint32_t idc = hyd_vkbr_read_ue(br);
                if (br->overflow || idc > 3u) return HYD_VKVID_ERR;
                if (idc == 3u) break;
                (void)hyd_vkbr_read_ue(br);
                if (k == 63u) return HYD_VKVID_ERR;
            }
        }
    }
    if (slice_type == STD_VIDEO_H264_SLICE_TYPE_B) {
        uint32_t mod_l1 = hyd_vkbr_read_bit(br);
        if (mod_l1) {
            for (uint32_t k = 0u; k < 64u; k++) {
                uint32_t idc = hyd_vkbr_read_ue(br);
                if (br->overflow || idc > 3u) return HYD_VKVID_ERR;
                if (idc == 3u) break;
                (void)hyd_vkbr_read_ue(br);
                if (k == 63u) return HYD_VKVID_ERR;
            }
        }
    }
    return br->overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
}

static int hyd_h264_skip_pred_weight_table(
    HydVkBitReader *br,
    uint32_t slice_type,
    uint32_t l0_active_m1,
    uint32_t l1_active_m1) {
    (void)hyd_vkbr_read_ue(br); /* luma_log2_weight_denom */
    (void)hyd_vkbr_read_ue(br); /* chroma_log2_weight_denom (4:2:0) */
    for (uint32_t i = 0u; i <= l0_active_m1; i++) {
        if (hyd_vkbr_read_bit(br)) {
            (void)hyd_vkbr_read_se(br);
            (void)hyd_vkbr_read_se(br);
        }
        if (hyd_vkbr_read_bit(br)) {
            (void)hyd_vkbr_read_se(br);
            (void)hyd_vkbr_read_se(br);
            (void)hyd_vkbr_read_se(br);
            (void)hyd_vkbr_read_se(br);
        }
    }
    if (slice_type == STD_VIDEO_H264_SLICE_TYPE_B) {
        for (uint32_t i = 0u; i <= l1_active_m1; i++) {
            if (hyd_vkbr_read_bit(br)) {
                (void)hyd_vkbr_read_se(br);
                (void)hyd_vkbr_read_se(br);
            }
            if (hyd_vkbr_read_bit(br)) {
                (void)hyd_vkbr_read_se(br);
                (void)hyd_vkbr_read_se(br);
                (void)hyd_vkbr_read_se(br);
                (void)hyd_vkbr_read_se(br);
            }
        }
    }
    return br->overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
}

int hyd_h264_parse_slice_header(
    const HydH264Parser *p,
    uint8_t nal_hdr,
    const uint8_t *rbsp,
    size_t rbsp_len,
    HydH264SliceHeader *out) {
    if (p == NULL || rbsp == NULL || out == NULL || rbsp_len < 2u) {
        return HYD_VKVID_ERR;
    }
    memset(out, 0, sizeof(*out));
    out->nal_ref_idc = (uint8_t)((nal_hdr >> 5) & 3u);
    out->nal_unit_type = (uint8_t)(nal_hdr & 0x1fu);
    out->idr_pic_flag = (out->nal_unit_type == 5u) ? 1 : 0;

    HydVkBitReader br;
    hyd_vkbr_init(&br, rbsp + 1u, rbsp_len - 1u);

    out->first_mb_in_slice = hyd_vkbr_read_ue(&br);
    uint32_t st_raw = hyd_vkbr_read_ue(&br);
    if (br.overflow || st_raw > 9u) {
        return HYD_VKVID_ERR;
    }
    uint32_t st = st_raw % 5u;
    if (st == 3u || st == 4u) {
        return HYD_VKVID_UNSUPPORTED; /* SP/SI slices not supported. */
    }
    out->slice_type = st; /* 0=P, 1=B, 2=I */

    uint32_t pps_id = hyd_vkbr_read_ue(&br);
    if (br.overflow || pps_id >= HYD_VKVID_MAX_H264_PPS || !p->pps[pps_id].valid) {
        return HYD_VKVID_ERR;
    }
    const HydH264PpsSlot *pps = &p->pps[pps_id];
    uint32_t sps_id = pps->std.seq_parameter_set_id;
    if (sps_id >= HYD_VKVID_MAX_H264_SPS || !p->sps[sps_id].valid) {
        return HYD_VKVID_ERR;
    }
    const HydH264SpsSlot *sps = &p->sps[sps_id];
    out->pps_id = (uint8_t)pps_id;
    out->sps_id = (uint8_t)sps_id;

    uint32_t fn_bits = (uint32_t)sps->std.log2_max_frame_num_minus4 + 4u;
    out->frame_num = (uint16_t)hyd_vkbr_read_bits(&br, fn_bits);

    if (out->idr_pic_flag) {
        uint32_t idr_id = hyd_vkbr_read_ue(&br);
        if (br.overflow || idr_id > 65535u) {
            return HYD_VKVID_ERR;
        }
        out->idr_pic_id = (uint16_t)idr_id;
    }

    if (sps->std.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        uint32_t poc_bits = (uint32_t)sps->std.log2_max_pic_order_cnt_lsb_minus4 + 4u;
        out->pic_order_cnt_lsb = hyd_vkbr_read_bits(&br, poc_bits);
        if (pps->std.flags.bottom_field_pic_order_in_frame_present_flag) {
            out->delta_pic_order_cnt_bottom = hyd_vkbr_read_se(&br);
        }
    } else if (sps->std.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1 &&
               !sps->std.flags.delta_pic_order_always_zero_flag) {
        out->delta_pic_order_cnt[0] = hyd_vkbr_read_se(&br);
        if (pps->std.flags.bottom_field_pic_order_in_frame_present_flag) {
            out->delta_pic_order_cnt[1] = hyd_vkbr_read_se(&br);
        }
    }

    if (pps->std.flags.redundant_pic_cnt_present_flag) {
        out->redundant_pic_cnt = hyd_vkbr_read_ue(&br);
    }

    if (st == STD_VIDEO_H264_SLICE_TYPE_B) {
        (void)hyd_vkbr_read_bit(&br); /* direct_spatial_mv_pred_flag */
    }

    uint32_t l0_active_m1 = pps->std.num_ref_idx_l0_default_active_minus1;
    uint32_t l1_active_m1 = pps->std.num_ref_idx_l1_default_active_minus1;
    if (st == STD_VIDEO_H264_SLICE_TYPE_P || st == STD_VIDEO_H264_SLICE_TYPE_B) {
        if (hyd_vkbr_read_bit(&br)) {
            l0_active_m1 = hyd_vkbr_read_ue(&br);
            if (l0_active_m1 > 31u) return HYD_VKVID_ERR;
            if (st == STD_VIDEO_H264_SLICE_TYPE_B) {
                l1_active_m1 = hyd_vkbr_read_ue(&br);
                if (l1_active_m1 > 31u) return HYD_VKVID_ERR;
            }
        }
    }

    if (hyd_h264_skip_ref_pic_list_mod(&br, st) != HYD_VKVID_OK) {
        return HYD_VKVID_ERR;
    }

    if ((pps->std.flags.weighted_pred_flag && st == STD_VIDEO_H264_SLICE_TYPE_P) ||
        (pps->std.weighted_bipred_idc == STD_VIDEO_H264_WEIGHTED_BIPRED_IDC_EXPLICIT &&
         st == STD_VIDEO_H264_SLICE_TYPE_B)) {
        if (hyd_h264_skip_pred_weight_table(&br, st, l0_active_m1, l1_active_m1) != HYD_VKVID_OK) {
            return HYD_VKVID_ERR;
        }
    }

    if (out->nal_ref_idc != 0u) {
        if (out->idr_pic_flag) {
            out->no_output_of_prior_pics_flag = (int)hyd_vkbr_read_bit(&br);
            out->long_term_reference_flag = (int)hyd_vkbr_read_bit(&br);
        } else {
            out->adaptive_ref_pic_marking_mode_flag = (int)hyd_vkbr_read_bit(&br);
            if (out->adaptive_ref_pic_marking_mode_flag) {
                for (uint32_t k = 0u; k < 64u; k++) {
                    uint32_t op = hyd_vkbr_read_ue(&br);
                    if (br.overflow || op > 6u) {
                        return HYD_VKVID_ERR;
                    }
                    if (op == 0u) {
                        break;
                    }
                    HydH264MmcoOp m = {0};
                    m.op = op;
                    if (op == 1u || op == 3u) {
                        m.diff_pic_num_minus1 = hyd_vkbr_read_ue(&br);
                    }
                    if (op == 2u) {
                        m.long_term_pic_num = hyd_vkbr_read_ue(&br);
                    }
                    if (op == 3u || op == 6u) {
                        m.long_term_frame_idx = hyd_vkbr_read_ue(&br);
                    }
                    if (op == 4u) {
                        m.max_long_term_frame_idx_plus1 = hyd_vkbr_read_ue(&br);
                    }
                    if (br.overflow) {
                        return HYD_VKVID_ERR;
                    }
                    out->mmco[out->mmco_count++] = m;
                }
            }
        }
    }

    return br.overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
}

void hyd_h264_parser_reset_dpb(HydH264Parser *p) {
    memset(p->dpb, 0, sizeof(p->dpb));
    p->have_prev_ref = 0;
    p->prev_ref_mmco5 = 0;
    p->prev_frame_num = 0u;
    p->prev_frame_num_offset = 0;
    p->prev_poc_msb = 0;
    p->prev_poc_lsb = 0;
    p->prev_top_poc = 0;
    p->max_long_term_frame_idx = -1;
}

void hyd_h264_parser_init(HydH264Parser *p, uint32_t max_dpb_slots) {
    memset(p, 0, sizeof(*p));
    if (max_dpb_slots == 0u || max_dpb_slots > HYD_VKVID_MAX_DPB_SLOTS) {
        max_dpb_slots = HYD_VKVID_MAX_DPB_SLOTS;
    }
    p->max_dpb_slots = max_dpb_slots;
    p->max_long_term_frame_idx = -1;
}

int hyd_h264_compute_poc(
    const HydH264Parser *p,
    const HydH264SpsSlot *sps,
    const HydH264SliceHeader *sh,
    int32_t *out_top_poc,
    int32_t *out_bot_poc,
    int32_t *out_poc_msb,
    int32_t *out_frame_num_offset) {
    int32_t max_fn = (int32_t)(1u << ((uint32_t)sps->std.log2_max_frame_num_minus4 + 4u));
    int32_t fn = (int32_t)sh->frame_num;
    int32_t fno = 0;
    if (sh->idr_pic_flag) {
        fno = 0;
    } else if (!p->have_prev_ref || p->prev_ref_mmco5) {
        fno = 0;
    } else if ((uint32_t)fn < p->prev_frame_num) {
        fno = p->prev_frame_num_offset + max_fn;
    } else {
        fno = p->prev_frame_num_offset;
    }

    int32_t top_poc = 0;
    int32_t bot_poc = 0;
    int32_t poc_msb = 0;

    if (sps->std.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_0) {
        int32_t max_lsb = (int32_t)(1u << ((uint32_t)sps->std.log2_max_pic_order_cnt_lsb_minus4 + 4u));
        int32_t lsb = (int32_t)sh->pic_order_cnt_lsb;
        int32_t prev_msb = 0;
        int32_t prev_lsb = 0;
        if (!sh->idr_pic_flag && p->have_prev_ref) {
            if (p->prev_ref_mmco5) {
                prev_msb = 0;
                prev_lsb = p->prev_top_poc;
            } else {
                prev_msb = p->prev_poc_msb;
                prev_lsb = p->prev_poc_lsb;
            }
        }
        if (lsb < prev_lsb && (prev_lsb - lsb) >= (max_lsb / 2)) {
            poc_msb = prev_msb + max_lsb;
        } else if (lsb > prev_lsb && (lsb - prev_lsb) > (max_lsb / 2)) {
            poc_msb = prev_msb - max_lsb;
        } else {
            poc_msb = prev_msb;
        }
        top_poc = poc_msb + lsb;
        bot_poc = top_poc + sh->delta_pic_order_cnt_bottom;
    } else if (sps->std.pic_order_cnt_type == STD_VIDEO_H264_POC_TYPE_1) {
        int32_t abs_fn = 0;
        if (sps->std.num_ref_frames_in_pic_order_cnt_cycle != 0u) {
            abs_fn = fno + fn;
        }
        if (sh->nal_ref_idc == 0u && abs_fn > 0) {
            abs_fn--;
        }
        int32_t expected_poc = 0;
        if (abs_fn > 0) {
            int32_t cycle_len = (int32_t)sps->std.num_ref_frames_in_pic_order_cnt_cycle;
            int32_t cycle_cnt = (abs_fn - 1) / cycle_len;
            int32_t rem = (abs_fn - 1) % cycle_len;
            int32_t expected_cycle = 0;
            for (int32_t i = 0; i < cycle_len; i++) {
                expected_cycle += sps->offset_for_ref_frame[i];
            }
            expected_poc = cycle_cnt * expected_cycle;
            for (int32_t i = 0; i <= rem; i++) {
                expected_poc += sps->offset_for_ref_frame[i];
            }
        }
        if (sh->nal_ref_idc == 0u) {
            expected_poc += sps->std.offset_for_non_ref_pic;
        }
        top_poc = expected_poc + sh->delta_pic_order_cnt[0];
        bot_poc = top_poc + sps->std.offset_for_top_to_bottom_field + sh->delta_pic_order_cnt[1];
    } else {
        int32_t temp_poc = 0;
        if (sh->idr_pic_flag) {
            temp_poc = 0;
        } else if (sh->nal_ref_idc == 0u) {
            temp_poc = 2 * (fno + fn) - 1;
        } else {
            temp_poc = 2 * (fno + fn);
        }
        top_poc = temp_poc;
        bot_poc = temp_poc;
    }

    *out_top_poc = top_poc;
    *out_bot_poc = bot_poc;
    *out_poc_msb = poc_msb;
    *out_frame_num_offset = fno;
    return HYD_VKVID_OK;
}

static int32_t hyd_h264_alloc_dpb_slot(HydH264Parser *p) {
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        if (!p->dpb[i].in_use) {
            return (int32_t)i;
        }
    }
    /* Fallback: evict oldest slot to avoid wedging on malformed streams. */
    uint32_t oldest = 0u;
    uint64_t best_seq = UINT64_MAX;
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        if (p->dpb[i].order_seq < best_seq) {
            best_seq = p->dpb[i].order_seq;
            oldest = i;
        }
    }
    p->dpb[oldest].in_use = 0;
    return (int32_t)oldest;
}

int hyd_h264_begin_picture(
    HydH264Parser *p,
    const HydH264SliceHeader *sh,
    int32_t *out_setup_slot,
    StdVideoDecodeH264PictureInfo *out_pic,
    StdVideoDecodeH264ReferenceInfo out_refs[HYD_VKVID_MAX_DPB_SLOTS],
    uint8_t out_ref_valid[HYD_VKVID_MAX_DPB_SLOTS]) {
    const HydH264SpsSlot *sps = &p->sps[sh->sps_id];
    int32_t top_poc = 0, bot_poc = 0, poc_msb = 0, fno = 0;
    hyd_h264_compute_poc(p, sps, sh, &top_poc, &bot_poc, &poc_msb, &fno);

    if (sh->idr_pic_flag) {
        memset(p->dpb, 0, sizeof(p->dpb));
        p->max_long_term_frame_idx = -1;
    }

    int32_t setup_slot = hyd_h264_alloc_dpb_slot(p);
    *out_setup_slot = setup_slot;

    memset(out_pic, 0, sizeof(*out_pic));
    out_pic->flags.field_pic_flag = 0u;
    out_pic->flags.is_intra = (sh->slice_type == STD_VIDEO_H264_SLICE_TYPE_I) ? 1u : 0u;
    out_pic->flags.IdrPicFlag = sh->idr_pic_flag ? 1u : 0u;
    out_pic->flags.bottom_field_flag = 0u;
    out_pic->flags.is_reference = (sh->nal_ref_idc != 0u) ? 1u : 0u;
    out_pic->flags.complementary_field_pair = 0u;
    out_pic->seq_parameter_set_id = sh->sps_id;
    out_pic->pic_parameter_set_id = sh->pps_id;
    out_pic->frame_num = sh->frame_num;
    out_pic->idr_pic_id = sh->idr_pic_id;
    out_pic->PicOrderCnt[0] = top_poc;
    out_pic->PicOrderCnt[1] = bot_poc;

    memset(out_ref_valid, 0, HYD_VKVID_MAX_DPB_SLOTS);
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        memset(&out_refs[i], 0, sizeof(out_refs[i]));
        if (p->dpb[i].in_use && (int32_t)i != setup_slot) {
            out_ref_valid[i] = 1u;
            out_refs[i].flags.top_field_flag = 0u;
            out_refs[i].flags.bottom_field_flag = 0u;
            out_refs[i].flags.used_for_long_term_reference = p->dpb[i].is_long_term ? 1u : 0u;
            out_refs[i].flags.is_non_existing = p->dpb[i].is_non_existing ? 1u : 0u;
            out_refs[i].FrameNum = p->dpb[i].is_long_term
                ? (uint16_t)p->dpb[i].long_term_frame_idx
                : (uint16_t)p->dpb[i].frame_num;
            out_refs[i].PicOrderCnt[0] = p->dpb[i].poc_top;
            out_refs[i].PicOrderCnt[1] = p->dpb[i].poc_bot;
        }
    }
    return HYD_VKVID_OK;
}

static void hyd_h264_evict_sliding_window(HydH264Parser *p, const HydH264SpsSlot *sps, uint32_t curr_fn) {
    uint32_t max_refs = sps->std.max_num_ref_frames > 0u ? sps->std.max_num_ref_frames : 1u;
    int32_t max_fn = (int32_t)(1u << ((uint32_t)sps->std.log2_max_frame_num_minus4 + 4u));
    for (;;) {
        uint32_t num_st = 0u, num_lt = 0u;
        int32_t lowest_idx = -1;
        int32_t lowest_wrap = INT32_MAX;
        for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
            if (!p->dpb[i].in_use) continue;
            if (p->dpb[i].is_long_term) {
                num_lt++;
            } else {
                num_st++;
                int32_t fn = (int32_t)p->dpb[i].frame_num;
                int32_t wrap = (p->dpb[i].frame_num > curr_fn) ? (fn - max_fn) : fn;
                if (wrap < lowest_wrap) {
                    lowest_wrap = wrap;
                    lowest_idx = (int32_t)i;
                }
            }
        }
        if (num_st + num_lt < max_refs || lowest_idx < 0) {
            break;
        }
        p->dpb[lowest_idx].in_use = 0;
    }
}

void hyd_h264_finish_picture(
    HydH264Parser *p,
    const HydH264SliceHeader *sh,
    int32_t setup_slot,
    int32_t top_poc,
    int32_t bot_poc,
    int32_t poc_msb,
    int32_t frame_num_offset) {
    if (sh->nal_ref_idc == 0u || setup_slot < 0 || (uint32_t)setup_slot >= p->max_dpb_slots) {
        return;
    }
    const HydH264SpsSlot *sps = &p->sps[sh->sps_id];
    uint32_t max_fn = 1u << ((uint32_t)sps->std.log2_max_frame_num_minus4 + 4u);
    int marked_lt = 0;
    int has_mmco5 = 0;

    if (sh->idr_pic_flag) {
        memset(p->dpb, 0, sizeof(p->dpb));
        if (sh->long_term_reference_flag) {
            p->max_long_term_frame_idx = 0;
            marked_lt = 1;
            p->dpb[setup_slot].long_term_frame_idx = 0u;
        } else {
            p->max_long_term_frame_idx = -1;
        }
    } else if (sh->adaptive_ref_pic_marking_mode_flag) {
        for (uint32_t k = 0u; k < sh->mmco_count; k++) {
            const HydH264MmcoOp *m = &sh->mmco[k];
            if (m->op == 1u || m->op == 3u) {
                uint32_t target_fn = (sh->frame_num + max_fn - ((m->diff_pic_num_minus1 + 1u) % max_fn)) % max_fn;
                for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
                    if (p->dpb[i].in_use && !p->dpb[i].is_long_term && p->dpb[i].frame_num == target_fn) {
                        if (m->op == 1u) {
                            p->dpb[i].in_use = 0;
                        } else {
                            for (uint32_t j = 0u; j < p->max_dpb_slots; j++) {
                                if (p->dpb[j].in_use && p->dpb[j].is_long_term &&
                                    p->dpb[j].long_term_frame_idx == m->long_term_frame_idx) {
                                    p->dpb[j].in_use = 0;
                                }
                            }
                            p->dpb[i].is_long_term = 1;
                            p->dpb[i].long_term_frame_idx = m->long_term_frame_idx;
                        }
                        break;
                    }
                }
            } else if (m->op == 2u) {
                for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
                    if (p->dpb[i].in_use && p->dpb[i].is_long_term &&
                        p->dpb[i].long_term_frame_idx == m->long_term_pic_num) {
                        p->dpb[i].in_use = 0;
                    }
                }
            } else if (m->op == 4u) {
                p->max_long_term_frame_idx = (int32_t)m->max_long_term_frame_idx_plus1 - 1;
                for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
                    if (p->dpb[i].in_use && p->dpb[i].is_long_term &&
                        (int32_t)p->dpb[i].long_term_frame_idx > p->max_long_term_frame_idx) {
                        p->dpb[i].in_use = 0;
                    }
                }
            } else if (m->op == 5u) {
                memset(p->dpb, 0, sizeof(p->dpb));
                p->max_long_term_frame_idx = -1;
                has_mmco5 = 1;
            } else if (m->op == 6u) {
                for (uint32_t j = 0u; j < p->max_dpb_slots; j++) {
                    if (p->dpb[j].in_use && p->dpb[j].is_long_term &&
                        p->dpb[j].long_term_frame_idx == m->long_term_frame_idx) {
                        p->dpb[j].in_use = 0;
                    }
                }
                marked_lt = 1;
                p->dpb[setup_slot].long_term_frame_idx = m->long_term_frame_idx;
            }
        }
    } else {
        hyd_h264_evict_sliding_window(p, sps, sh->frame_num);
    }

    p->dpb[setup_slot].in_use = 1;
    p->dpb[setup_slot].is_long_term = marked_lt;
    p->dpb[setup_slot].is_non_existing = 0;
    p->dpb[setup_slot].frame_num = has_mmco5 ? 0u : (uint32_t)sh->frame_num;
    p->dpb[setup_slot].poc_top = has_mmco5 ? 0 : top_poc;
    p->dpb[setup_slot].poc_bot = has_mmco5 ? (bot_poc - top_poc) : bot_poc;
    p->dpb[setup_slot].order_seq = ++p->next_order_seq;

    p->have_prev_ref = 1;
    p->prev_ref_mmco5 = has_mmco5;
    p->prev_frame_num = has_mmco5 ? 0u : (uint32_t)sh->frame_num;
    p->prev_frame_num_offset = has_mmco5 ? 0 : frame_num_offset;
    p->prev_poc_msb = has_mmco5 ? 0 : poc_msb;
    p->prev_poc_lsb = (int32_t)sh->pic_order_cnt_lsb;
    p->prev_top_poc = top_poc;
}

/* -------------------------------------------------------------------------- */
/* H.265 / HEVC Bitstream Parser & DPB                                        */
/* -------------------------------------------------------------------------- */

static int hyd_h265_map_level(uint8_t raw_level, StdVideoH265LevelIdc *out) {
    switch (raw_level) {
        case 30:  *out = STD_VIDEO_H265_LEVEL_IDC_1_0; return HYD_VKVID_OK;
        case 60:  *out = STD_VIDEO_H265_LEVEL_IDC_2_0; return HYD_VKVID_OK;
        case 63:  *out = STD_VIDEO_H265_LEVEL_IDC_2_1; return HYD_VKVID_OK;
        case 90:  *out = STD_VIDEO_H265_LEVEL_IDC_3_0; return HYD_VKVID_OK;
        case 93:  *out = STD_VIDEO_H265_LEVEL_IDC_3_1; return HYD_VKVID_OK;
        case 120: *out = STD_VIDEO_H265_LEVEL_IDC_4_0; return HYD_VKVID_OK;
        case 123: *out = STD_VIDEO_H265_LEVEL_IDC_4_1; return HYD_VKVID_OK;
        case 150: *out = STD_VIDEO_H265_LEVEL_IDC_5_0; return HYD_VKVID_OK;
        case 153: *out = STD_VIDEO_H265_LEVEL_IDC_5_1; return HYD_VKVID_OK;
        case 156: *out = STD_VIDEO_H265_LEVEL_IDC_5_2; return HYD_VKVID_OK;
        case 180: *out = STD_VIDEO_H265_LEVEL_IDC_6_0; return HYD_VKVID_OK;
        case 183: *out = STD_VIDEO_H265_LEVEL_IDC_6_1; return HYD_VKVID_OK;
        case 186: *out = STD_VIDEO_H265_LEVEL_IDC_6_2; return HYD_VKVID_OK;
        default:  return HYD_VKVID_UNSUPPORTED;
    }
}

static int hyd_h265_parse_ptl(
    HydVkBitReader *br,
    uint32_t max_sub_layers_m1,
    StdVideoH265ProfileTierLevel *out,
    uint8_t *out_raw_profile,
    uint8_t *out_raw_level) {
    memset(out, 0, sizeof(*out));
    (void)hyd_vkbr_read_bits(br, 2u); /* general_profile_space */
    out->flags.general_tier_flag = hyd_vkbr_read_bit(br);
    uint32_t profile_idc = hyd_vkbr_read_bits(br, 5u);
    uint32_t compat_flags = hyd_vkbr_read_bits(br, 32u);
    out->flags.general_progressive_source_flag = hyd_vkbr_read_bit(br);
    out->flags.general_interlaced_source_flag = hyd_vkbr_read_bit(br);
    out->flags.general_non_packed_constraint_flag = hyd_vkbr_read_bit(br);
    out->flags.general_frame_only_constraint_flag = hyd_vkbr_read_bit(br);
    hyd_vkbr_skip_bits(br, 44u);
    uint8_t raw_level = (uint8_t)hyd_vkbr_read_bits(br, 8u);
    if (br->overflow) {
        return HYD_VKVID_ERR;
    }
    if (out_raw_profile) *out_raw_profile = (uint8_t)profile_idc;
    if (out_raw_level) *out_raw_level = raw_level;

    int compat_main = ((compat_flags >> (31u - 1u)) & 1u) != 0u;
    if (profile_idc == 1u || (profile_idc == 0u && compat_main)) {
        out->general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN;
    } else if (profile_idc == 3u) {
        out->general_profile_idc = STD_VIDEO_H265_PROFILE_IDC_MAIN_STILL_PICTURE;
    } else {
        return HYD_VKVID_UNSUPPORTED;
    }
    if (hyd_h265_map_level(raw_level, &out->general_level_idc) != HYD_VKVID_OK) {
        return HYD_VKVID_UNSUPPORTED;
    }

    uint8_t sub_profile_present[7] = {0};
    uint8_t sub_level_present[7] = {0};
    for (uint32_t i = 0u; i < max_sub_layers_m1; i++) {
        sub_profile_present[i] = (uint8_t)hyd_vkbr_read_bit(br);
        sub_level_present[i] = (uint8_t)hyd_vkbr_read_bit(br);
    }
    if (max_sub_layers_m1 > 0u) {
        for (uint32_t i = max_sub_layers_m1; i < 8u; i++) {
            (void)hyd_vkbr_read_bits(br, 2u);
        }
    }
    for (uint32_t i = 0u; i < max_sub_layers_m1; i++) {
        if (sub_profile_present[i]) {
            hyd_vkbr_skip_bits(br, 88u);
        }
        if (sub_level_present[i]) {
            hyd_vkbr_skip_bits(br, 8u);
        }
    }
    return br->overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
}

static int hyd_h265_parse_dpb_mgr(
    HydVkBitReader *br,
    uint32_t max_sub_layers_m1,
    int sub_layer_ordering_present,
    StdVideoH265DecPicBufMgr *mgr) {
    memset(mgr, 0, sizeof(*mgr));
    uint32_t start = sub_layer_ordering_present ? 0u : max_sub_layers_m1;
    for (uint32_t i = start; i <= max_sub_layers_m1; i++) {
        uint32_t max_dec = hyd_vkbr_read_ue(br);
        uint32_t max_reord = hyd_vkbr_read_ue(br);
        uint32_t max_lat = hyd_vkbr_read_ue(br);
        if (br->overflow || max_dec > 15u || max_reord > max_dec) {
            return HYD_VKVID_ERR;
        }
        mgr->max_dec_pic_buffering_minus1[i] = (uint8_t)max_dec;
        mgr->max_num_reorder_pics[i] = (uint8_t)max_reord;
        mgr->max_latency_increase_plus1[i] = max_lat;
    }
    return HYD_VKVID_OK;
}

static void hyd_h265_fill_default_scaling_lists(StdVideoH265ScalingLists *sl) {
    memset(sl->ScalingList4x4, 16, sizeof(sl->ScalingList4x4));
    for (uint32_t m = 0u; m < 6u; m++) {
        const uint8_t *src = (m < 3u) ? k_h265_default_8x8_intra : k_h265_default_8x8_inter;
        memcpy(sl->ScalingList8x8[m], src, 64u);
        memcpy(sl->ScalingList16x16[m], src, 64u);
        sl->ScalingListDCCoef16x16[m] = 16u;
    }
    memcpy(sl->ScalingList32x32[0], k_h265_default_8x8_intra, 64u);
    memcpy(sl->ScalingList32x32[1], k_h265_default_8x8_inter, 64u);
    sl->ScalingListDCCoef32x32[0] = 16u;
    sl->ScalingListDCCoef32x32[1] = 16u;
}

static int hyd_h265_parse_scaling_list_data(HydVkBitReader *br, StdVideoH265ScalingLists *sl) {
    hyd_h265_fill_default_scaling_lists(sl);
    for (uint32_t size_id = 0u; size_id < 4u; size_id++) {
        uint32_t count = (size_id == 3u) ? 2u : 6u;
        uint32_t step = (size_id == 3u) ? 3u : 1u;
        for (uint32_t mat_idx = 0u; mat_idx < count; mat_idx++) {
            uint32_t matrix_id = mat_idx * step;
            uint32_t pred_mode = hyd_vkbr_read_bit(br);
            if (br->overflow) return HYD_VKVID_ERR;
            uint8_t *dst = NULL;
            if (size_id == 0u) dst = sl->ScalingList4x4[mat_idx];
            else if (size_id == 1u) dst = sl->ScalingList8x8[mat_idx];
            else if (size_id == 2u) dst = sl->ScalingList16x16[mat_idx];
            else dst = sl->ScalingList32x32[mat_idx];
            uint32_t coef_num = (size_id == 0u) ? 16u : 64u;

            if (!pred_mode) {
                uint32_t delta = hyd_vkbr_read_ue(br);
                if (br->overflow || delta > mat_idx) return HYD_VKVID_ERR;
                if (delta == 0u) {
                    if (size_id == 0u) {
                        memset(dst, 16, 16u);
                    } else {
                        const uint8_t *def = (matrix_id < 3u)
                            ? k_h265_default_8x8_intra
                            : k_h265_default_8x8_inter;
                        memcpy(dst, def, 64u);
                        if (size_id == 2u) sl->ScalingListDCCoef16x16[mat_idx] = 16u;
                        if (size_id == 3u) sl->ScalingListDCCoef32x32[mat_idx] = 16u;
                    }
                } else {
                    uint32_t ref_idx = mat_idx - delta;
                    if (size_id == 0u) {
                        memcpy(dst, sl->ScalingList4x4[ref_idx], 16u);
                    } else if (size_id == 1u) {
                        memcpy(dst, sl->ScalingList8x8[ref_idx], 64u);
                    } else if (size_id == 2u) {
                        memcpy(dst, sl->ScalingList16x16[ref_idx], 64u);
                        sl->ScalingListDCCoef16x16[mat_idx] = sl->ScalingListDCCoef16x16[ref_idx];
                    } else {
                        memcpy(dst, sl->ScalingList32x32[ref_idx], 64u);
                        sl->ScalingListDCCoef32x32[mat_idx] = sl->ScalingListDCCoef32x32[ref_idx];
                    }
                }
            } else {
                int next_coef = 8;
                if (size_id > 1u) {
                    int32_t dc_delta = hyd_vkbr_read_se(br);
                    if (br->overflow || dc_delta < -7 || dc_delta > 247) return HYD_VKVID_ERR;
                    next_coef = dc_delta + 8;
                    if (size_id == 2u) sl->ScalingListDCCoef16x16[mat_idx] = (uint8_t)next_coef;
                    if (size_id == 3u) sl->ScalingListDCCoef32x32[mat_idx] = (uint8_t)next_coef;
                }
                for (uint32_t i = 0u; i < coef_num; i++) {
                    int32_t d = hyd_vkbr_read_se(br);
                    if (br->overflow || d < -128 || d > 127) return HYD_VKVID_ERR;
                    next_coef = (next_coef + d + 256) % 256;
                    dst[i] = (uint8_t)next_coef;
                }
            }
        }
    }
    return HYD_VKVID_OK;
}

static int hyd_h265_parse_st_rps(
    HydVkBitReader *br,
    uint32_t st_rps_idx,
    uint32_t num_st_rps_in_sps,
    const StdVideoH265ShortTermRefPicSet *sps_rps,
    const HydH265DerivedStRps *sps_derived,
    StdVideoH265ShortTermRefPicSet *out_std,
    HydH265DerivedStRps *out_derived,
    uint8_t *out_num_delta_pocs_ref) {
    memset(out_std, 0, sizeof(*out_std));
    memset(out_derived, 0, sizeof(*out_derived));
    if (out_num_delta_pocs_ref) {
        *out_num_delta_pocs_ref = 0u;
    }

    int inter_pred = 0;
    if (st_rps_idx != 0u) {
        inter_pred = (int)hyd_vkbr_read_bit(br);
    }
    out_std->flags.inter_ref_pic_set_prediction_flag = inter_pred ? 1u : 0u;

    if (inter_pred) {
        uint32_t delta_idx_m1 = 0u;
        if (st_rps_idx == num_st_rps_in_sps) {
            delta_idx_m1 = hyd_vkbr_read_ue(br);
            if (br->overflow || delta_idx_m1 >= st_rps_idx) {
                return HYD_VKVID_ERR;
            }
        }
        uint32_t ref_idx = st_rps_idx - (delta_idx_m1 + 1u);
        if (ref_idx >= num_st_rps_in_sps) {
            return HYD_VKVID_ERR;
        }
        const HydH265DerivedStRps *ref = &sps_derived[ref_idx];
        uint32_t num_delta_ref = (uint32_t)ref->num_neg + (uint32_t)ref->num_pos;
        if (num_delta_ref > STD_VIDEO_H265_MAX_DPB_SIZE) {
            return HYD_VKVID_ERR;
        }
        if (out_num_delta_pocs_ref) {
            *out_num_delta_pocs_ref = (uint8_t)num_delta_ref;
        }
        uint32_t sign = hyd_vkbr_read_bit(br);
        uint32_t abs_m1 = hyd_vkbr_read_ue(br);
        if (br->overflow || abs_m1 > 32767u) {
            return HYD_VKVID_ERR;
        }
        out_std->delta_idx_minus1 = delta_idx_m1;
        out_std->flags.delta_rps_sign = sign ? 1u : 0u;
        out_std->abs_delta_rps_minus1 = (uint16_t)abs_m1;

        int32_t delta_rps = (sign ? -1 : 1) * ((int32_t)abs_m1 + 1);
        uint8_t used_curr[17] = {0};
        uint8_t use_delta[17] = {0};
        for (uint32_t j = 0u; j <= num_delta_ref; j++) {
            used_curr[j] = (uint8_t)hyd_vkbr_read_bit(br);
            if (!used_curr[j]) {
                use_delta[j] = (uint8_t)hyd_vkbr_read_bit(br);
            } else {
                use_delta[j] = 1u;
            }
            if (j < 16u) {
                if (used_curr[j]) out_std->used_by_curr_pic_flag |= (uint16_t)(1u << j);
                if (use_delta[j]) out_std->use_delta_flag |= (uint16_t)(1u << j);
            }
        }
        if (br->overflow) {
            return HYD_VKVID_ERR;
        }

        /* Derive S0 (negative delta POCs). */
        uint32_t ni = 0u;
        for (int j = (int)ref->num_pos - 1; j >= 0; j--) {
            int32_t dp = ref->delta_poc_s1[j] + delta_rps;
            uint32_t uj = (uint32_t)ref->num_neg + (uint32_t)j;
            if (dp < 0 && use_delta[uj]) {
                if (ni >= STD_VIDEO_H265_MAX_DPB_SIZE) return HYD_VKVID_ERR;
                out_derived->delta_poc_s0[ni] = dp;
                out_derived->used_s0[ni] = used_curr[uj];
                if (used_curr[uj]) out_std->used_by_curr_pic_s0_flag |= (uint16_t)(1u << ni);
                ni++;
            }
        }
        if (delta_rps < 0 && use_delta[num_delta_ref]) {
            if (ni >= STD_VIDEO_H265_MAX_DPB_SIZE) return HYD_VKVID_ERR;
            out_derived->delta_poc_s0[ni] = delta_rps;
            out_derived->used_s0[ni] = used_curr[num_delta_ref];
            if (used_curr[num_delta_ref]) out_std->used_by_curr_pic_s0_flag |= (uint16_t)(1u << ni);
            ni++;
        }
        for (uint32_t j = 0u; j < (uint32_t)ref->num_neg; j++) {
            int32_t dp = ref->delta_poc_s0[j] + delta_rps;
            if (dp < 0 && use_delta[j]) {
                if (ni >= STD_VIDEO_H265_MAX_DPB_SIZE) return HYD_VKVID_ERR;
                out_derived->delta_poc_s0[ni] = dp;
                out_derived->used_s0[ni] = used_curr[j];
                if (used_curr[j]) out_std->used_by_curr_pic_s0_flag |= (uint16_t)(1u << ni);
                ni++;
            }
        }
        out_derived->num_neg = (uint8_t)ni;
        out_std->num_negative_pics = (uint8_t)ni;
        for (uint32_t k = 0u; k < ni; k++) {
            int32_t m1 = (k == 0u)
                ? (-out_derived->delta_poc_s0[0] - 1)
                : (out_derived->delta_poc_s0[k - 1u] - out_derived->delta_poc_s0[k] - 1);
            if (m1 < 0 || m1 > 65535) return HYD_VKVID_ERR;
            out_std->delta_poc_s0_minus1[k] = (uint16_t)m1;
        }

        /* Derive S1 (positive delta POCs). */
        uint32_t pi = 0u;
        for (int j = (int)ref->num_neg - 1; j >= 0; j--) {
            int32_t dp = ref->delta_poc_s0[j] + delta_rps;
            if (dp > 0 && use_delta[j]) {
                if (pi >= STD_VIDEO_H265_MAX_DPB_SIZE) return HYD_VKVID_ERR;
                out_derived->delta_poc_s1[pi] = dp;
                out_derived->used_s1[pi] = used_curr[j];
                if (used_curr[j]) out_std->used_by_curr_pic_s1_flag |= (uint16_t)(1u << pi);
                pi++;
            }
        }
        if (delta_rps > 0 && use_delta[num_delta_ref]) {
            if (pi >= STD_VIDEO_H265_MAX_DPB_SIZE) return HYD_VKVID_ERR;
            out_derived->delta_poc_s1[pi] = delta_rps;
            out_derived->used_s1[pi] = used_curr[num_delta_ref];
            if (used_curr[num_delta_ref]) out_std->used_by_curr_pic_s1_flag |= (uint16_t)(1u << pi);
            pi++;
        }
        for (uint32_t j = 0u; j < (uint32_t)ref->num_pos; j++) {
            int32_t dp = ref->delta_poc_s1[j] + delta_rps;
            uint32_t uj = (uint32_t)ref->num_neg + j;
            if (dp > 0 && use_delta[uj]) {
                if (pi >= STD_VIDEO_H265_MAX_DPB_SIZE) return HYD_VKVID_ERR;
                out_derived->delta_poc_s1[pi] = dp;
                out_derived->used_s1[pi] = used_curr[uj];
                if (used_curr[uj]) out_std->used_by_curr_pic_s1_flag |= (uint16_t)(1u << pi);
                pi++;
            }
        }
        out_derived->num_pos = (uint8_t)pi;
        out_std->num_positive_pics = (uint8_t)pi;
        for (uint32_t k = 0u; k < pi; k++) {
            int32_t m1 = (k == 0u)
                ? (out_derived->delta_poc_s1[0] - 1)
                : (out_derived->delta_poc_s1[k] - out_derived->delta_poc_s1[k - 1u] - 1);
            if (m1 < 0 || m1 > 65535) return HYD_VKVID_ERR;
            out_std->delta_poc_s1_minus1[k] = (uint16_t)m1;
        }
        (void)sps_rps;
        return HYD_VKVID_OK;
    }

    uint32_t num_neg = hyd_vkbr_read_ue(br);
    uint32_t num_pos = hyd_vkbr_read_ue(br);
    if (br->overflow || num_neg > 15u || num_pos > 15u || num_neg + num_pos > 15u) {
        return HYD_VKVID_ERR;
    }
    out_std->num_negative_pics = (uint8_t)num_neg;
    out_std->num_positive_pics = (uint8_t)num_pos;
    out_derived->num_neg = (uint8_t)num_neg;
    out_derived->num_pos = (uint8_t)num_pos;

    int32_t acc = 0;
    for (uint32_t i = 0u; i < num_neg; i++) {
        uint32_t dm1 = hyd_vkbr_read_ue(br);
        uint32_t used = hyd_vkbr_read_bit(br);
        if (br->overflow || dm1 > 32767u) return HYD_VKVID_ERR;
        out_std->delta_poc_s0_minus1[i] = (uint16_t)dm1;
        if (used) out_std->used_by_curr_pic_s0_flag |= (uint16_t)(1u << i);
        acc -= (int32_t)dm1 + 1;
        out_derived->delta_poc_s0[i] = acc;
        out_derived->used_s0[i] = (uint8_t)used;
    }
    acc = 0;
    for (uint32_t i = 0u; i < num_pos; i++) {
        uint32_t dm1 = hyd_vkbr_read_ue(br);
        uint32_t used = hyd_vkbr_read_bit(br);
        if (br->overflow || dm1 > 32767u) return HYD_VKVID_ERR;
        out_std->delta_poc_s1_minus1[i] = (uint16_t)dm1;
        if (used) out_std->used_by_curr_pic_s1_flag |= (uint16_t)(1u << i);
        acc += (int32_t)dm1 + 1;
        out_derived->delta_poc_s1[i] = acc;
        out_derived->used_s1[i] = (uint8_t)used;
    }
    return HYD_VKVID_OK;
}

static int hyd_h265_parse_vui(HydVkBitReader *br, HydH265SpsSlot *out) {
    StdVideoH265SequenceParameterSetVui *vui = &out->vui;
    memset(vui, 0, sizeof(*vui));
    vui->flags.aspect_ratio_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.aspect_ratio_info_present_flag) {
        uint32_t ar = hyd_vkbr_read_bits(br, 8u);
        vui->aspect_ratio_idc = (StdVideoH265AspectRatioIdc)ar;
        if (ar == 255u) {
            vui->sar_width = (uint16_t)hyd_vkbr_read_bits(br, 16u);
            vui->sar_height = (uint16_t)hyd_vkbr_read_bits(br, 16u);
        }
    }
    vui->flags.overscan_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.overscan_info_present_flag) {
        vui->flags.overscan_appropriate_flag = hyd_vkbr_read_bit(br);
    }
    vui->flags.video_signal_type_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.video_signal_type_present_flag) {
        vui->video_format = (uint8_t)hyd_vkbr_read_bits(br, 3u);
        vui->flags.video_full_range_flag = hyd_vkbr_read_bit(br);
        vui->flags.colour_description_present_flag = hyd_vkbr_read_bit(br);
        if (vui->flags.colour_description_present_flag) {
            vui->colour_primaries = (uint8_t)hyd_vkbr_read_bits(br, 8u);
            vui->transfer_characteristics = (uint8_t)hyd_vkbr_read_bits(br, 8u);
            vui->matrix_coeffs = (uint8_t)hyd_vkbr_read_bits(br, 8u);
        }
    }
    vui->flags.chroma_loc_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.chroma_loc_info_present_flag) {
        vui->chroma_sample_loc_type_top_field = (uint8_t)hyd_vkbr_read_ue(br);
        vui->chroma_sample_loc_type_bottom_field = (uint8_t)hyd_vkbr_read_ue(br);
    }
    vui->flags.neutral_chroma_indication_flag = hyd_vkbr_read_bit(br);
    vui->flags.field_seq_flag = hyd_vkbr_read_bit(br);
    vui->flags.frame_field_info_present_flag = hyd_vkbr_read_bit(br);
    vui->flags.default_display_window_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.default_display_window_flag) {
        vui->def_disp_win_left_offset = (uint16_t)hyd_vkbr_read_ue(br);
        vui->def_disp_win_right_offset = (uint16_t)hyd_vkbr_read_ue(br);
        vui->def_disp_win_top_offset = (uint16_t)hyd_vkbr_read_ue(br);
        vui->def_disp_win_bottom_offset = (uint16_t)hyd_vkbr_read_ue(br);
    }
    vui->flags.vui_timing_info_present_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.vui_timing_info_present_flag) {
        vui->vui_num_units_in_tick = hyd_vkbr_read_bits(br, 32u);
        vui->vui_time_scale = hyd_vkbr_read_bits(br, 32u);
        vui->flags.vui_poc_proportional_to_timing_flag = hyd_vkbr_read_bit(br);
        if (vui->flags.vui_poc_proportional_to_timing_flag) {
            vui->vui_num_ticks_poc_diff_one_minus1 = hyd_vkbr_read_ue(br);
        }
        vui->flags.vui_hrd_parameters_present_flag = hyd_vkbr_read_bit(br);
        /* Note: if HRD is present, leave pHrdParameters NULL; fields below aren't needed for decode. */
        if (vui->flags.vui_hrd_parameters_present_flag) {
            vui->flags.vui_hrd_parameters_present_flag = 0u;
            out->full_range = (vui->flags.video_signal_type_present_flag && vui->flags.video_full_range_flag) ? 1 : 0;
            out->bt709 = (vui->flags.colour_description_present_flag && vui->matrix_coeffs == 1u) ? 1 : 0;
            out->has_vui = 1;
            return br->overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
        }
    }
    vui->flags.bitstream_restriction_flag = hyd_vkbr_read_bit(br);
    if (vui->flags.bitstream_restriction_flag) {
        vui->flags.tiles_fixed_structure_flag = hyd_vkbr_read_bit(br);
        vui->flags.motion_vectors_over_pic_boundaries_flag = hyd_vkbr_read_bit(br);
        vui->flags.restricted_ref_pic_lists_flag = hyd_vkbr_read_bit(br);
        vui->min_spatial_segmentation_idc = (uint16_t)hyd_vkbr_read_ue(br);
        vui->max_bytes_per_pic_denom = (uint8_t)hyd_vkbr_read_ue(br);
        vui->max_bits_per_min_cu_denom = (uint8_t)hyd_vkbr_read_ue(br);
        vui->log2_max_mv_length_horizontal = (uint8_t)hyd_vkbr_read_ue(br);
        vui->log2_max_mv_length_vertical = (uint8_t)hyd_vkbr_read_ue(br);
    }
    if (br->overflow) {
        return HYD_VKVID_ERR;
    }
    out->full_range = (vui->flags.video_signal_type_present_flag && vui->flags.video_full_range_flag) ? 1 : 0;
    out->bt709 = (vui->flags.colour_description_present_flag && vui->matrix_coeffs == 1u) ? 1 : 0;
    out->has_vui = 1;
    return HYD_VKVID_OK;
}

void hyd_h265_vps_refresh_ptrs(HydH265VpsSlot *slot) {
    slot->std.pDecPicBufMgr = &slot->dpb_mgr;
    slot->std.pHrdParameters = NULL;
    slot->std.pProfileTierLevel = &slot->ptl;
}

void hyd_h265_sps_refresh_ptrs(HydH265SpsSlot *slot) {
    slot->std.pProfileTierLevel = &slot->ptl;
    slot->std.pDecPicBufMgr = &slot->dpb_mgr;
    slot->std.pScalingLists = slot->has_scaling_lists ? &slot->scaling_lists : NULL;
    slot->std.pShortTermRefPicSet = slot->std.num_short_term_ref_pic_sets > 0u ? slot->st_rps : NULL;
    slot->std.pLongTermRefPicsSps = slot->std.flags.long_term_ref_pics_present_flag ? &slot->lt_rps : NULL;
    slot->std.pSequenceParameterSetVui = slot->has_vui ? &slot->vui : NULL;
    slot->std.pPredictorPaletteEntries = NULL;
}

void hyd_h265_pps_refresh_ptrs(HydH265PpsSlot *slot) {
    slot->std.pScalingLists = slot->has_scaling_lists ? &slot->scaling_lists : NULL;
    slot->std.pPredictorPaletteEntries = NULL;
}

int hyd_h265_parse_vps(const uint8_t *rbsp, size_t rbsp_len, HydH265VpsSlot *out) {
    if (rbsp == NULL || out == NULL || rbsp_len < 6u) {
        return HYD_VKVID_ERR;
    }
    memset(out, 0, sizeof(*out));
    HydVkBitReader br;
    /* Skip 2-byte HEVC NAL header. */
    hyd_vkbr_init(&br, rbsp + 2u, rbsp_len - 2u);

    uint32_t vps_id = hyd_vkbr_read_bits(&br, 4u);
    (void)hyd_vkbr_read_bits(&br, 2u); /* base_layer_internal + base_layer_available */
    uint32_t max_layers_m1 = hyd_vkbr_read_bits(&br, 6u);
    uint32_t max_sub_m1 = hyd_vkbr_read_bits(&br, 3u);
    uint32_t nesting = hyd_vkbr_read_bit(&br);
    (void)hyd_vkbr_read_bits(&br, 16u); /* vps_reserved_0xffff_16bits */
    if (br.overflow || max_sub_m1 > 6u) {
        return HYD_VKVID_ERR;
    }
    out->std.vps_video_parameter_set_id = (uint8_t)vps_id;
    out->std.vps_max_sub_layers_minus1 = (uint8_t)max_sub_m1;
    out->std.flags.vps_temporal_id_nesting_flag = nesting;

    int rc = hyd_h265_parse_ptl(&br, max_sub_m1, &out->ptl, NULL, NULL);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }
    uint32_t sub_ord = hyd_vkbr_read_bit(&br);
    out->std.flags.vps_sub_layer_ordering_info_present_flag = sub_ord;
    rc = hyd_h265_parse_dpb_mgr(&br, max_sub_m1, (int)sub_ord, &out->dpb_mgr);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }
    uint32_t max_layer_id = hyd_vkbr_read_bits(&br, 6u);
    uint32_t num_layer_sets_m1 = hyd_vkbr_read_ue(&br);
    if (br.overflow || num_layer_sets_m1 > 1023u || max_layers_m1 > 62u) {
        return HYD_VKVID_ERR;
    }
    for (uint32_t i = 1u; i <= num_layer_sets_m1; i++) {
        hyd_vkbr_skip_bits(&br, (size_t)max_layer_id + 1u);
    }
    out->std.flags.vps_timing_info_present_flag = hyd_vkbr_read_bit(&br);
    if (out->std.flags.vps_timing_info_present_flag) {
        out->std.vps_num_units_in_tick = hyd_vkbr_read_bits(&br, 32u);
        out->std.vps_time_scale = hyd_vkbr_read_bits(&br, 32u);
        out->std.flags.vps_poc_proportional_to_timing_flag = hyd_vkbr_read_bit(&br);
        if (out->std.flags.vps_poc_proportional_to_timing_flag) {
            out->std.vps_num_ticks_poc_diff_one_minus1 = hyd_vkbr_read_ue(&br);
        }
    }
    if (br.overflow) {
        return HYD_VKVID_ERR;
    }
    out->valid = 1;
    hyd_h265_vps_refresh_ptrs(out);
    return HYD_VKVID_OK;
}

int hyd_h265_parse_sps(const uint8_t *rbsp, size_t rbsp_len, HydH265SpsSlot *out) {
    if (rbsp == NULL || out == NULL || rbsp_len < 6u) {
        return HYD_VKVID_ERR;
    }
    memset(out, 0, sizeof(*out));
    HydVkBitReader br;
    hyd_vkbr_init(&br, rbsp + 2u, rbsp_len - 2u);

    uint32_t vps_id = hyd_vkbr_read_bits(&br, 4u);
    uint32_t max_sub_m1 = hyd_vkbr_read_bits(&br, 3u);
    uint32_t nesting = hyd_vkbr_read_bit(&br);
    if (br.overflow || max_sub_m1 > 6u) {
        return HYD_VKVID_ERR;
    }
    out->std.sps_video_parameter_set_id = (uint8_t)vps_id;
    out->std.sps_max_sub_layers_minus1 = (uint8_t)max_sub_m1;
    out->std.flags.sps_temporal_id_nesting_flag = nesting;

    int rc = hyd_h265_parse_ptl(&br, max_sub_m1, &out->ptl, &out->raw_profile_idc, &out->raw_level_idc);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    uint32_t sps_id = hyd_vkbr_read_ue(&br);
    if (br.overflow || sps_id >= HYD_VKVID_MAX_H265_SPS) {
        return HYD_VKVID_ERR;
    }
    out->std.sps_seq_parameter_set_id = (uint8_t)sps_id;

    uint32_t chroma = hyd_vkbr_read_ue(&br);
    if (br.overflow) return HYD_VKVID_ERR;
    if (chroma != 1u) {
        return HYD_VKVID_UNSUPPORTED; /* Only 4:2:0 supported. */
    }
    out->std.chroma_format_idc = STD_VIDEO_H265_CHROMA_FORMAT_IDC_420;

    uint32_t w = hyd_vkbr_read_ue(&br);
    uint32_t h = hyd_vkbr_read_ue(&br);
    if (br.overflow || w == 0u || h == 0u || w > HYD_VKVID_MAX_DIM || h > HYD_VKVID_MAX_DIM) {
        return HYD_VKVID_ERR;
    }
    out->std.pic_width_in_luma_samples = w;
    out->std.pic_height_in_luma_samples = h;
    out->coded_w = w;
    out->coded_h = h;

    out->std.flags.conformance_window_flag = hyd_vkbr_read_bit(&br);
    uint32_t cl = 0u, cr = 0u, ct = 0u, cb = 0u;
    if (out->std.flags.conformance_window_flag) {
        cl = hyd_vkbr_read_ue(&br);
        cr = hyd_vkbr_read_ue(&br);
        ct = hyd_vkbr_read_ue(&br);
        cb = hyd_vkbr_read_ue(&br);
        if (br.overflow || (uint64_t)cl + (uint64_t)cr >= w / 2u ||
            (uint64_t)ct + (uint64_t)cb >= h / 2u) {
            return HYD_VKVID_ERR;
        }
        out->std.conf_win_left_offset = cl;
        out->std.conf_win_right_offset = cr;
        out->std.conf_win_top_offset = ct;
        out->std.conf_win_bottom_offset = cb;
    }
    out->crop_x = cl * 2u;
    out->crop_y = ct * 2u;
    out->disp_w = w - (cl + cr) * 2u;
    out->disp_h = h - (ct + cb) * 2u;

    uint32_t bd_luma = hyd_vkbr_read_ue(&br);
    uint32_t bd_chroma = hyd_vkbr_read_ue(&br);
    if (br.overflow) return HYD_VKVID_ERR;
    if (bd_luma != 0u || bd_chroma != 0u) {
        return HYD_VKVID_UNSUPPORTED; /* Only 8-bit supported. */
    }
    out->std.bit_depth_luma_minus8 = 0u;
    out->std.bit_depth_chroma_minus8 = 0u;

    uint32_t log2_poc_m4 = hyd_vkbr_read_ue(&br);
    if (br.overflow || log2_poc_m4 > 12u) {
        return HYD_VKVID_ERR;
    }
    out->std.log2_max_pic_order_cnt_lsb_minus4 = (uint8_t)log2_poc_m4;

    uint32_t sub_ord = hyd_vkbr_read_bit(&br);
    out->std.flags.sps_sub_layer_ordering_info_present_flag = sub_ord;
    rc = hyd_h265_parse_dpb_mgr(&br, max_sub_m1, (int)sub_ord, &out->dpb_mgr);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    uint32_t log2_min_cb_m3 = hyd_vkbr_read_ue(&br);
    uint32_t log2_diff_cb = hyd_vkbr_read_ue(&br);
    uint32_t log2_min_tb_m2 = hyd_vkbr_read_ue(&br);
    uint32_t log2_diff_tb = hyd_vkbr_read_ue(&br);
    uint32_t max_th_inter = hyd_vkbr_read_ue(&br);
    uint32_t max_th_intra = hyd_vkbr_read_ue(&br);
    if (br.overflow || log2_min_cb_m3 > 3u || log2_diff_cb > 3u ||
        log2_min_cb_m3 + 3u + log2_diff_cb > 6u || log2_min_tb_m2 > 3u || log2_diff_tb > 3u) {
        return HYD_VKVID_ERR;
    }
    out->std.log2_min_luma_coding_block_size_minus3 = (uint8_t)log2_min_cb_m3;
    out->std.log2_diff_max_min_luma_coding_block_size = (uint8_t)log2_diff_cb;
    out->std.log2_min_luma_transform_block_size_minus2 = (uint8_t)log2_min_tb_m2;
    out->std.log2_diff_max_min_luma_transform_block_size = (uint8_t)log2_diff_tb;
    out->std.max_transform_hierarchy_depth_inter = (uint8_t)max_th_inter;
    out->std.max_transform_hierarchy_depth_intra = (uint8_t)max_th_intra;

    out->std.flags.scaling_list_enabled_flag = hyd_vkbr_read_bit(&br);
    if (out->std.flags.scaling_list_enabled_flag) {
        out->std.flags.sps_scaling_list_data_present_flag = hyd_vkbr_read_bit(&br);
        if (out->std.flags.sps_scaling_list_data_present_flag) {
            rc = hyd_h265_parse_scaling_list_data(&br, &out->scaling_lists);
            if (rc != HYD_VKVID_OK) return rc;
            out->has_scaling_lists = 1;
        } else {
            hyd_h265_fill_default_scaling_lists(&out->scaling_lists);
            out->has_scaling_lists = 1;
        }
    }

    out->std.flags.amp_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.sample_adaptive_offset_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.pcm_enabled_flag = hyd_vkbr_read_bit(&br);
    if (out->std.flags.pcm_enabled_flag) {
        out->std.pcm_sample_bit_depth_luma_minus1 = (uint8_t)hyd_vkbr_read_bits(&br, 4u);
        out->std.pcm_sample_bit_depth_chroma_minus1 = (uint8_t)hyd_vkbr_read_bits(&br, 4u);
        out->std.log2_min_pcm_luma_coding_block_size_minus3 = (uint8_t)hyd_vkbr_read_ue(&br);
        out->std.log2_diff_max_min_pcm_luma_coding_block_size = (uint8_t)hyd_vkbr_read_ue(&br);
        out->std.flags.pcm_loop_filter_disabled_flag = hyd_vkbr_read_bit(&br);
    }

    uint32_t num_st = hyd_vkbr_read_ue(&br);
    if (br.overflow || num_st > STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS) {
        return HYD_VKVID_ERR;
    }
    out->std.num_short_term_ref_pic_sets = (uint8_t)num_st;
    for (uint32_t i = 0u; i < num_st; i++) {
        rc = hyd_h265_parse_st_rps(
            &br, i, num_st, out->st_rps, out->st_rps_derived,
            &out->st_rps[i], &out->st_rps_derived[i], NULL);
        if (rc != HYD_VKVID_OK) {
            return rc;
        }
    }

    out->std.flags.long_term_ref_pics_present_flag = hyd_vkbr_read_bit(&br);
    if (out->std.flags.long_term_ref_pics_present_flag) {
        uint32_t num_lt = hyd_vkbr_read_ue(&br);
        if (br.overflow || num_lt > STD_VIDEO_H265_MAX_LONG_TERM_REF_PICS_SPS) {
            return HYD_VKVID_ERR;
        }
        out->std.num_long_term_ref_pics_sps = (uint8_t)num_lt;
        uint32_t poc_bits = (uint32_t)out->std.log2_max_pic_order_cnt_lsb_minus4 + 4u;
        for (uint32_t i = 0u; i < num_lt; i++) {
            out->lt_rps.lt_ref_pic_poc_lsb_sps[i] = hyd_vkbr_read_bits(&br, poc_bits);
            if (hyd_vkbr_read_bit(&br)) {
                out->lt_rps.used_by_curr_pic_lt_sps_flag |= (1u << i);
            }
        }
    }

    out->std.flags.sps_temporal_mvp_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.strong_intra_smoothing_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.vui_parameters_present_flag = hyd_vkbr_read_bit(&br);
    if (br.overflow) {
        return HYD_VKVID_ERR;
    }
    if (out->std.flags.vui_parameters_present_flag) {
        rc = hyd_h265_parse_vui(&br, out);
        if (rc != HYD_VKVID_OK) {
            return rc;
        }
    }

    out->valid = 1;
    hyd_h265_sps_refresh_ptrs(out);
    return HYD_VKVID_OK;
}

int hyd_h265_parse_pps(const uint8_t *rbsp, size_t rbsp_len, HydH265PpsSlot *out) {
    if (rbsp == NULL || out == NULL || rbsp_len < 3u) {
        return HYD_VKVID_ERR;
    }
    memset(out, 0, sizeof(*out));
    HydVkBitReader br;
    hyd_vkbr_init(&br, rbsp + 2u, rbsp_len - 2u);

    uint32_t pps_id = hyd_vkbr_read_ue(&br);
    uint32_t sps_id = hyd_vkbr_read_ue(&br);
    if (br.overflow || pps_id >= HYD_VKVID_MAX_H265_PPS || sps_id >= HYD_VKVID_MAX_H265_SPS) {
        return HYD_VKVID_ERR;
    }
    out->std.pps_pic_parameter_set_id = (uint8_t)pps_id;
    out->std.pps_seq_parameter_set_id = (uint8_t)sps_id;
    out->std.flags.dependent_slice_segments_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.output_flag_present_flag = hyd_vkbr_read_bit(&br);
    out->std.num_extra_slice_header_bits = (uint8_t)hyd_vkbr_read_bits(&br, 3u);
    out->std.flags.sign_data_hiding_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.cabac_init_present_flag = hyd_vkbr_read_bit(&br);

    uint32_t l0 = hyd_vkbr_read_ue(&br);
    uint32_t l1 = hyd_vkbr_read_ue(&br);
    if (br.overflow || l0 > 14u || l1 > 14u) return HYD_VKVID_ERR;
    out->std.num_ref_idx_l0_default_active_minus1 = (uint8_t)l0;
    out->std.num_ref_idx_l1_default_active_minus1 = (uint8_t)l1;

    int32_t init_qp = hyd_vkbr_read_se(&br);
    if (br.overflow || init_qp < -26 || init_qp > 25) return HYD_VKVID_ERR;
    out->std.init_qp_minus26 = (int8_t)init_qp;

    out->std.flags.constrained_intra_pred_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.transform_skip_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.cu_qp_delta_enabled_flag = hyd_vkbr_read_bit(&br);
    if (out->std.flags.cu_qp_delta_enabled_flag) {
        out->std.diff_cu_qp_delta_depth = (uint8_t)hyd_vkbr_read_ue(&br);
    }
    int32_t cb_qp = hyd_vkbr_read_se(&br);
    int32_t cr_qp = hyd_vkbr_read_se(&br);
    if (br.overflow || cb_qp < -12 || cb_qp > 12 || cr_qp < -12 || cr_qp > 12) {
        return HYD_VKVID_ERR;
    }
    out->std.pps_cb_qp_offset = (int8_t)cb_qp;
    out->std.pps_cr_qp_offset = (int8_t)cr_qp;

    out->std.flags.pps_slice_chroma_qp_offsets_present_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.weighted_pred_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.weighted_bipred_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.transquant_bypass_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.tiles_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.entropy_coding_sync_enabled_flag = hyd_vkbr_read_bit(&br);

    if (out->std.flags.tiles_enabled_flag) {
        uint32_t cols = hyd_vkbr_read_ue(&br);
        uint32_t rows = hyd_vkbr_read_ue(&br);
        if (br.overflow || cols >= STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_COLS_LIST_SIZE ||
            rows >= STD_VIDEO_H265_CHROMA_QP_OFFSET_TILE_ROWS_LIST_SIZE) {
            return HYD_VKVID_ERR;
        }
        out->std.num_tile_columns_minus1 = (uint8_t)cols;
        out->std.num_tile_rows_minus1 = (uint8_t)rows;
        out->std.flags.uniform_spacing_flag = hyd_vkbr_read_bit(&br);
        if (!out->std.flags.uniform_spacing_flag) {
            for (uint32_t i = 0u; i < cols; i++) {
                out->std.column_width_minus1[i] = (uint16_t)hyd_vkbr_read_ue(&br);
            }
            for (uint32_t i = 0u; i < rows; i++) {
                out->std.row_height_minus1[i] = (uint16_t)hyd_vkbr_read_ue(&br);
            }
        }
        out->std.flags.loop_filter_across_tiles_enabled_flag = hyd_vkbr_read_bit(&br);
    }

    out->std.flags.pps_loop_filter_across_slices_enabled_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.deblocking_filter_control_present_flag = hyd_vkbr_read_bit(&br);
    if (out->std.flags.deblocking_filter_control_present_flag) {
        out->std.flags.deblocking_filter_override_enabled_flag = hyd_vkbr_read_bit(&br);
        out->std.flags.pps_deblocking_filter_disabled_flag = hyd_vkbr_read_bit(&br);
        if (!out->std.flags.pps_deblocking_filter_disabled_flag) {
            out->std.pps_beta_offset_div2 = (int8_t)hyd_vkbr_read_se(&br);
            out->std.pps_tc_offset_div2 = (int8_t)hyd_vkbr_read_se(&br);
        }
    }

    out->std.flags.pps_scaling_list_data_present_flag = hyd_vkbr_read_bit(&br);
    if (out->std.flags.pps_scaling_list_data_present_flag) {
        int rc = hyd_h265_parse_scaling_list_data(&br, &out->scaling_lists);
        if (rc != HYD_VKVID_OK) return rc;
        out->has_scaling_lists = 1;
    }

    out->std.flags.lists_modification_present_flag = hyd_vkbr_read_bit(&br);
    out->std.log2_parallel_merge_level_minus2 = (uint8_t)hyd_vkbr_read_ue(&br);
    out->std.flags.slice_segment_header_extension_present_flag = hyd_vkbr_read_bit(&br);
    out->std.flags.pps_extension_present_flag = hyd_vkbr_read_bit(&br);
    if (br.overflow) {
        return HYD_VKVID_ERR;
    }
    out->valid = 1;
    hyd_h265_pps_refresh_ptrs(out);
    return HYD_VKVID_OK;
}

int hyd_h265_parse_slice_header(
    const HydH265Parser *p,
    uint8_t nal_b0,
    uint8_t nal_b1,
    const uint8_t *rbsp,
    size_t rbsp_len,
    HydH265SliceHeader *out) {
    if (p == NULL || rbsp == NULL || out == NULL || rbsp_len < 3u) {
        return HYD_VKVID_ERR;
    }
    memset(out, 0, sizeof(*out));
    uint8_t nal_type = (uint8_t)((nal_b0 >> 1) & 0x3fu);
    uint8_t tid_plus1 = (uint8_t)(nal_b1 & 0x7u);
    if (tid_plus1 == 0u) {
        return HYD_VKVID_ERR;
    }
    out->nal_unit_type = nal_type;
    out->temporal_id = (uint8_t)(tid_plus1 - 1u);
    out->irap_pic_flag = (nal_type >= 16u && nal_type <= 23u) ? 1 : 0;
    out->idr_pic_flag = (nal_type == 19u || nal_type == 20u) ? 1 : 0;
    out->bla_pic_flag = (nal_type >= 16u && nal_type <= 18u) ? 1 : 0;
    out->is_reference = !(nal_type <= 14u && (nal_type & 1u) == 0u);
    out->pic_output_flag = 1;

    HydVkBitReader br;
    hyd_vkbr_init(&br, rbsp + 2u, rbsp_len - 2u);

    out->first_slice_segment_in_pic_flag = (int)hyd_vkbr_read_bit(&br);
    if (out->irap_pic_flag) {
        out->no_output_of_prior_pics_flag = (int)hyd_vkbr_read_bit(&br);
    }
    uint32_t pps_id = hyd_vkbr_read_ue(&br);
    if (br.overflow || pps_id >= HYD_VKVID_MAX_H265_PPS || !p->pps[pps_id].valid) {
        return HYD_VKVID_ERR;
    }
    const HydH265PpsSlot *pps = &p->pps[pps_id];
    uint32_t sps_id = pps->std.pps_seq_parameter_set_id;
    if (sps_id >= HYD_VKVID_MAX_H265_SPS || !p->sps[sps_id].valid) {
        return HYD_VKVID_ERR;
    }
    const HydH265SpsSlot *sps = &p->sps[sps_id];
    out->pps_id = (uint8_t)pps_id;
    out->sps_id = (uint8_t)sps_id;
    out->vps_id = sps->std.sps_video_parameter_set_id;

    if (!out->first_slice_segment_in_pic_flag) {
        if (pps->std.flags.dependent_slice_segments_enabled_flag) {
            out->dependent_slice_segment_flag = (int)hyd_vkbr_read_bit(&br);
        }
        uint32_t ctb_log2 = (uint32_t)sps->std.log2_min_luma_coding_block_size_minus3 + 3u +
                            (uint32_t)sps->std.log2_diff_max_min_luma_coding_block_size;
        uint32_t ctb_size = 1u << ctb_log2;
        uint32_t pic_w_ctb = (sps->coded_w + ctb_size - 1u) / ctb_size;
        uint32_t pic_h_ctb = (sps->coded_h + ctb_size - 1u) / ctb_size;
        uint32_t addr_bits = hyd_vkvid_ceil_log2(pic_w_ctb * pic_h_ctb);
        (void)hyd_vkbr_read_bits(&br, addr_bits);
    }

    if (out->dependent_slice_segment_flag) {
        return br.overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
    }

    hyd_vkbr_skip_bits(&br, (size_t)pps->std.num_extra_slice_header_bits);
    uint32_t st = hyd_vkbr_read_ue(&br);
    if (br.overflow || st > 2u) {
        return HYD_VKVID_ERR;
    }
    out->slice_type = st; /* 0=B, 1=P, 2=I */

    if (pps->std.flags.output_flag_present_flag) {
        out->pic_output_flag = (int)hyd_vkbr_read_bit(&br);
    }

    if (!out->idr_pic_flag) {
        uint32_t poc_bits = (uint32_t)sps->std.log2_max_pic_order_cnt_lsb_minus4 + 4u;
        out->slice_pic_order_cnt_lsb = hyd_vkbr_read_bits(&br, poc_bits);
        out->short_term_ref_pic_set_sps_flag = (int)hyd_vkbr_read_bit(&br);
        if (!out->short_term_ref_pic_set_sps_flag) {
            size_t st_start = br.bit_pos;
            StdVideoH265ShortTermRefPicSet tmp_std;
            uint8_t num_delta_ref = 0u;
            int rc = hyd_h265_parse_st_rps(
                &br,
                sps->std.num_short_term_ref_pic_sets,
                sps->std.num_short_term_ref_pic_sets,
                sps->st_rps,
                sps->st_rps_derived,
                &tmp_std,
                &out->inline_st_rps,
                &num_delta_ref);
            if (rc != HYD_VKVID_OK) {
                return rc;
            }
            size_t st_bits = br.bit_pos - st_start;
            if (st_bits > UINT16_MAX) {
                return HYD_VKVID_ERR;
            }
            out->num_bits_for_st_rps_in_slice = (uint16_t)st_bits;
            out->num_delta_pocs_of_ref_rps_idx = num_delta_ref;
        } else if (sps->std.num_short_term_ref_pic_sets > 1u) {
            uint32_t idx_bits = hyd_vkvid_ceil_log2(sps->std.num_short_term_ref_pic_sets);
            uint32_t idx = hyd_vkbr_read_bits(&br, idx_bits);
            if (br.overflow || idx >= sps->std.num_short_term_ref_pic_sets) {
                return HYD_VKVID_ERR;
            }
            out->short_term_ref_pic_set_idx = (uint8_t)idx;
        }

        if (sps->std.flags.long_term_ref_pics_present_flag) {
            uint32_t num_lt_sps = 0u;
            if (sps->std.num_long_term_ref_pics_sps > 0u) {
                num_lt_sps = hyd_vkbr_read_ue(&br);
            }
            uint32_t num_lt_pics = hyd_vkbr_read_ue(&br);
            if (br.overflow || num_lt_sps > sps->std.num_long_term_ref_pics_sps ||
                num_lt_sps + num_lt_pics > STD_VIDEO_H265_MAX_LONG_TERM_PICS) {
                return HYD_VKVID_ERR;
            }
            uint32_t total_lt = num_lt_sps + num_lt_pics;
            out->num_lt_pics = total_lt;
            for (uint32_t i = 0u; i < total_lt; i++) {
                if (i < num_lt_sps) {
                    uint32_t idx = 0u;
                    if (sps->std.num_long_term_ref_pics_sps > 1u) {
                        idx = hyd_vkbr_read_bits(&br, hyd_vkvid_ceil_log2(sps->std.num_long_term_ref_pics_sps));
                    }
                    if (br.overflow || idx >= sps->std.num_long_term_ref_pics_sps) {
                        return HYD_VKVID_ERR;
                    }
                    out->lt_poc_lsb[i] = (int32_t)sps->lt_rps.lt_ref_pic_poc_lsb_sps[idx];
                    out->lt_used[i] = ((sps->lt_rps.used_by_curr_pic_lt_sps_flag >> idx) & 1u) ? 1 : 0;
                } else {
                    out->lt_poc_lsb[i] = (int32_t)hyd_vkbr_read_bits(&br, poc_bits);
                    out->lt_used[i] = (int)hyd_vkbr_read_bit(&br);
                }
                uint32_t raw_cycle = 0u;
                out->lt_delta_msb_present[i] = (int)hyd_vkbr_read_bit(&br);
                if (out->lt_delta_msb_present[i]) {
                    raw_cycle = hyd_vkbr_read_ue(&br);
                }
                uint32_t accum = raw_cycle;
                if (i != 0u && i != num_lt_sps) {
                    if (out->lt_delta_msb_cycle[i - 1u] > UINT32_MAX - raw_cycle) {
                        return HYD_VKVID_ERR;
                    }
                    accum = raw_cycle + out->lt_delta_msb_cycle[i - 1u];
                }
                out->lt_delta_msb_cycle[i] = accum;
            }
        }
    }

    return br.overflow ? HYD_VKVID_ERR : HYD_VKVID_OK;
}

void hyd_h265_parser_reset_dpb(HydH265Parser *p) {
    memset(p->dpb, 0, sizeof(p->dpb));
    p->have_prev_tid0 = 0;
    p->prev_tid0_poc_lsb = 0;
    p->prev_tid0_poc_msb = 0;
}

void hyd_h265_parser_init(HydH265Parser *p, uint32_t max_dpb_slots) {
    memset(p, 0, sizeof(*p));
    if (max_dpb_slots == 0u || max_dpb_slots > HYD_VKVID_MAX_DPB_SLOTS) {
        max_dpb_slots = HYD_VKVID_MAX_DPB_SLOTS;
    }
    p->max_dpb_slots = max_dpb_slots;
}

int hyd_h265_compute_poc(
    const HydH265Parser *p,
    const HydH265SpsSlot *sps,
    const HydH265SliceHeader *sh,
    int32_t *out_poc_val,
    int32_t *out_poc_msb) {
    if (sh->idr_pic_flag) {
        *out_poc_val = 0;
        *out_poc_msb = 0;
        return HYD_VKVID_OK;
    }
    int32_t max_lsb = (int32_t)(1u << ((uint32_t)sps->std.log2_max_pic_order_cnt_lsb_minus4 + 4u));
    int32_t lsb = (int32_t)sh->slice_pic_order_cnt_lsb;
    int32_t prev_msb = p->have_prev_tid0 ? p->prev_tid0_poc_msb : 0;
    int32_t prev_lsb = p->have_prev_tid0 ? p->prev_tid0_poc_lsb : 0;
    int32_t msb = prev_msb;
    if (sh->irap_pic_flag && sh->no_output_of_prior_pics_flag) {
        msb = 0;
    } else if (lsb < prev_lsb && (prev_lsb - lsb) >= (max_lsb / 2)) {
        msb = prev_msb + max_lsb;
    } else if (lsb > prev_lsb && (lsb - prev_lsb) > (max_lsb / 2)) {
        msb = prev_msb - max_lsb;
    }
    *out_poc_msb = msb;
    *out_poc_val = msb + lsb;
    return HYD_VKVID_OK;
}

static int32_t hyd_h265_find_dpb_by_poc(const HydH265Parser *p, int32_t poc) {
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        if (p->dpb[i].in_use && p->dpb[i].poc == poc) {
            return (int32_t)i;
        }
    }
    return -1;
}

static int32_t hyd_h265_find_dpb_by_poc_lsb(const HydH265Parser *p, int32_t lsb, int32_t max_lsb) {
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        if (p->dpb[i].in_use) {
            int32_t slot_lsb = p->dpb[i].poc & (max_lsb - 1);
            if (slot_lsb == lsb) {
                return (int32_t)i;
            }
        }
    }
    return -1;
}

static int32_t hyd_h265_alloc_dpb_slot(HydH265Parser *p) {
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        if (!p->dpb[i].in_use) {
            return (int32_t)i;
        }
    }
    uint32_t oldest = 0u;
    uint64_t best = UINT64_MAX;
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        if (p->dpb[i].order_seq < best) {
            best = p->dpb[i].order_seq;
            oldest = i;
        }
    }
    p->dpb[oldest].in_use = 0;
    return (int32_t)oldest;
}

int hyd_h265_begin_picture(
    HydH265Parser *p,
    const HydH265SliceHeader *sh,
    int32_t *out_setup_slot,
    int32_t *out_poc_msb,
    StdVideoDecodeH265PictureInfo *out_pic,
    StdVideoDecodeH265ReferenceInfo out_refs[HYD_VKVID_MAX_DPB_SLOTS],
    uint8_t out_ref_valid[HYD_VKVID_MAX_DPB_SLOTS]) {
    const HydH265SpsSlot *sps = &p->sps[sh->sps_id];
    int32_t poc_val = 0, poc_msb = 0;
    hyd_h265_compute_poc(p, sps, sh, &poc_val, &poc_msb);
    *out_poc_msb = poc_msb;

    memset(out_pic, 0, sizeof(*out_pic));
    out_pic->flags.IrapPicFlag = sh->irap_pic_flag ? 1u : 0u;
    out_pic->flags.IdrPicFlag = sh->idr_pic_flag ? 1u : 0u;
    out_pic->flags.IsReference = sh->is_reference ? 1u : 0u;
    out_pic->flags.short_term_ref_pic_set_sps_flag = sh->short_term_ref_pic_set_sps_flag ? 1u : 0u;
    out_pic->sps_video_parameter_set_id = sh->vps_id;
    out_pic->pps_seq_parameter_set_id = sh->sps_id;
    out_pic->pps_pic_parameter_set_id = sh->pps_id;
    out_pic->NumDeltaPocsOfRefRpsIdx = sh->num_delta_pocs_of_ref_rps_idx;
    out_pic->PicOrderCntVal = poc_val;
    out_pic->NumBitsForSTRefPicSetInSlice = sh->num_bits_for_st_rps_in_slice;

    for (uint32_t i = 0u; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
        out_pic->RefPicSetStCurrBefore[i] = STD_VIDEO_H265_NO_REFERENCE_PICTURE;
        out_pic->RefPicSetStCurrAfter[i] = STD_VIDEO_H265_NO_REFERENCE_PICTURE;
        out_pic->RefPicSetLtCurr[i] = STD_VIDEO_H265_NO_REFERENCE_PICTURE;
    }

    uint8_t keep[HYD_VKVID_MAX_DPB_SLOTS] = {0};
    if (sh->idr_pic_flag || sh->bla_pic_flag) {
        memset(p->dpb, 0, sizeof(p->dpb));
    } else {
        const HydH265DerivedStRps *rps = sh->short_term_ref_pic_set_sps_flag
            ? &sps->st_rps_derived[sh->short_term_ref_pic_set_idx]
            : &sh->inline_st_rps;

        uint32_t nb = 0u, na = 0u, nl = 0u;
        for (uint32_t i = 0u; i < (uint32_t)rps->num_neg; i++) {
            int32_t ref_poc = poc_val + rps->delta_poc_s0[i];
            int32_t slot = hyd_h265_find_dpb_by_poc(p, ref_poc);
            if (slot >= 0) {
                keep[slot] = 1u;
                p->dpb[slot].is_long_term = 0;
                if (rps->used_s0[i] && nb < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) {
                    out_pic->RefPicSetStCurrBefore[nb++] = (uint8_t)slot;
                }
            }
        }
        for (uint32_t i = 0u; i < (uint32_t)rps->num_pos; i++) {
            int32_t ref_poc = poc_val + rps->delta_poc_s1[i];
            int32_t slot = hyd_h265_find_dpb_by_poc(p, ref_poc);
            if (slot >= 0) {
                keep[slot] = 1u;
                p->dpb[slot].is_long_term = 0;
                if (rps->used_s1[i] && na < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) {
                    out_pic->RefPicSetStCurrAfter[na++] = (uint8_t)slot;
                }
            }
        }
        int32_t max_lsb = (int32_t)(1u << ((uint32_t)sps->std.log2_max_pic_order_cnt_lsb_minus4 + 4u));
        for (uint32_t i = 0u; i < sh->num_lt_pics; i++) {
            int32_t slot = -1;
            if (sh->lt_delta_msb_present[i]) {
                int64_t target64 = (int64_t)sh->lt_poc_lsb[i] +
                                   ((int64_t)poc_msb - (int64_t)sh->lt_delta_msb_cycle[i] * (int64_t)max_lsb);
                if (target64 >= INT32_MIN && target64 <= INT32_MAX) {
                    slot = hyd_h265_find_dpb_by_poc(p, (int32_t)target64);
                }
            } else {
                slot = hyd_h265_find_dpb_by_poc_lsb(p, sh->lt_poc_lsb[i], max_lsb);
            }
            if (slot >= 0) {
                keep[slot] = 1u;
                p->dpb[slot].is_long_term = 1;
                if (sh->lt_used[i] && nl < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE) {
                    out_pic->RefPicSetLtCurr[nl++] = (uint8_t)slot;
                }
            }
        }
        for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
            if (!keep[i]) {
                p->dpb[i].in_use = 0;
            }
        }
    }

    int32_t setup_slot = hyd_h265_alloc_dpb_slot(p);
    *out_setup_slot = setup_slot;

    memset(out_ref_valid, 0, HYD_VKVID_MAX_DPB_SLOTS);
    for (uint32_t i = 0u; i < p->max_dpb_slots; i++) {
        memset(&out_refs[i], 0, sizeof(out_refs[i]));
        if (p->dpb[i].in_use && (int32_t)i != setup_slot) {
            out_ref_valid[i] = 1u;
            out_refs[i].flags.used_for_long_term_reference = p->dpb[i].is_long_term ? 1u : 0u;
            out_refs[i].flags.unused_for_reference = 0u;
            out_refs[i].PicOrderCntVal = p->dpb[i].poc;
        }
    }
    return HYD_VKVID_OK;
}

void hyd_h265_finish_picture(
    HydH265Parser *p,
    const HydH265SliceHeader *sh,
    int32_t setup_slot,
    int32_t poc_val,
    int32_t poc_msb) {
    if (sh->temporal_id == 0u &&
        sh->nal_unit_type != 0u && sh->nal_unit_type != 2u &&
        sh->nal_unit_type != 4u && sh->nal_unit_type != 6u &&
        sh->nal_unit_type != 7u && sh->nal_unit_type != 8u &&
        sh->nal_unit_type != 9u && sh->nal_unit_type != 10u &&
        sh->nal_unit_type != 12u && sh->nal_unit_type != 14u) {
        p->have_prev_tid0 = 1;
        p->prev_tid0_poc_lsb = (int32_t)sh->slice_pic_order_cnt_lsb;
        p->prev_tid0_poc_msb = poc_msb;
    }
    if (sh->is_reference && setup_slot >= 0 && (uint32_t)setup_slot < p->max_dpb_slots) {
        p->dpb[setup_slot].in_use = 1;
        p->dpb[setup_slot].is_long_term = 0;
        p->dpb[setup_slot].poc = poc_val;
        p->dpb[setup_slot].order_seq = ++p->next_order_seq;
    }
}

/* -------------------------------------------------------------------------- */
/* Vulkan Video Session + Decode Execution                                    */
/* -------------------------------------------------------------------------- */

typedef struct HydVkVidProcs {
    PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR get_video_caps;
    PFN_vkGetPhysicalDeviceVideoFormatPropertiesKHR get_video_fmts;
    PFN_vkCreateVideoSessionKHR create_session;
    PFN_vkDestroyVideoSessionKHR destroy_session;
    PFN_vkGetVideoSessionMemoryRequirementsKHR get_session_mem_reqs;
    PFN_vkBindVideoSessionMemoryKHR bind_session_mem;
    PFN_vkCreateVideoSessionParametersKHR create_params;
    PFN_vkUpdateVideoSessionParametersKHR update_params;
    PFN_vkDestroyVideoSessionParametersKHR destroy_params;
    PFN_vkCmdBeginVideoCodingKHR cmd_begin_coding;
    PFN_vkCmdEndVideoCodingKHR cmd_end_coding;
    PFN_vkCmdControlVideoCodingKHR cmd_control_coding;
    PFN_vkCmdDecodeVideoKHR cmd_decode;

    PFN_vkCreateBuffer create_buffer;
    PFN_vkDestroyBuffer destroy_buffer;
    PFN_vkGetBufferMemoryRequirements get_buffer_mem_reqs;
    PFN_vkBindBufferMemory bind_buffer_memory;
    PFN_vkCreateImage create_image;
    PFN_vkDestroyImage destroy_image;
    PFN_vkGetImageMemoryRequirements get_image_mem_reqs;
    PFN_vkBindImageMemory bind_image_memory;
    PFN_vkCreateImageView create_image_view;
    PFN_vkDestroyImageView destroy_image_view;
    PFN_vkAllocateMemory allocate_memory;
    PFN_vkFreeMemory free_memory;
    PFN_vkMapMemory map_memory;
    PFN_vkUnmapMemory unmap_memory;
    PFN_vkCreateCommandPool create_cmd_pool;
    PFN_vkDestroyCommandPool destroy_cmd_pool;
    PFN_vkAllocateCommandBuffers alloc_cmd_bufs;
    PFN_vkResetCommandBuffer reset_cmd_buf;
    PFN_vkBeginCommandBuffer begin_cmd_buf;
    PFN_vkEndCommandBuffer end_cmd_buf;
    PFN_vkCmdPipelineBarrier2 cmd_barrier2;
    PFN_vkCmdCopyImageToBuffer cmd_copy_img_to_buf;
    PFN_vkQueueSubmit queue_submit;
    PFN_vkCreateFence create_fence;
    PFN_vkDestroyFence destroy_fence;
    PFN_vkWaitForFences wait_for_fences;
    PFN_vkResetFences reset_fences;
    PFN_vkCreateSemaphore create_semaphore;
    PFN_vkDestroySemaphore destroy_semaphore;
    PFN_vkWaitSemaphores wait_semaphores;
    PFN_vkDeviceWaitIdle device_wait_idle;
} HydVkVidProcs;

struct HydVkVidDecoder {
    uint32_t codec_id;
    HydVkVidHost host;
    HydVkVidProcs p;

    HydH264Parser h264;
    HydH265Parser h265;
    uint32_t params_revision;
    uint32_t uploaded_revision;

    /* Active session configuration. */
    int session_ready;
    int need_reset;
    int distinct_dpb;
    int separate_ref_imgs;
    uint32_t active_profile;
    uint32_t session_coded_w;
    uint32_t session_coded_h;
    uint32_t dpb_count;
    VkDeviceSize min_bs_offset_align;
    VkDeviceSize min_bs_size_align;
    VkExtent2D gran;
    VkExtent2D min_coded;
    VkExtent2D max_coded;

    VkVideoSessionKHR session;
    VkVideoSessionParametersKHR params;
    VkDeviceMemory session_mem[HYD_VKVID_MAX_MEM_BINDS];
    uint32_t session_mem_count;

    /* DPB images (separate images or single layered image). */
    VkImage dpb_imgs[HYD_VKVID_MAX_DPB_SLOTS];
    VkDeviceMemory dpb_mem[HYD_VKVID_MAX_DPB_SLOTS];
    VkImageView dpb_views[HYD_VKVID_MAX_DPB_SLOTS];
    VkImageLayout dpb_layouts[HYD_VKVID_MAX_DPB_SLOTS];
    uint64_t dpb_present_wait_val[HYD_VKVID_MAX_DPB_SLOTS]; /* Coincide-mode per-DPB-slot present sem wait. */

    /* Output NV12 ring (used in DISTINCT mode). */
    VkImage out_imgs[HYD_VKVID_OUT_RING];
    VkDeviceMemory out_mem[HYD_VKVID_OUT_RING];
    VkImageView out_views[HYD_VKVID_OUT_RING];
    VkImageLayout out_layouts[HYD_VKVID_OUT_RING];
    uint64_t out_present_wait_val[HYD_VKVID_OUT_RING];
    int out_dpb_slot_map[HYD_VKVID_OUT_RING]; /* Used in COINCIDE mode. */

    /* Bitstream staging buffers (one per output slot). */
    VkBuffer bs_buf[HYD_VKVID_OUT_RING];
    VkDeviceMemory bs_mem[HYD_VKVID_OUT_RING];
    size_t bs_cap[HYD_VKVID_OUT_RING];
    uint8_t *bs_map[HYD_VKVID_OUT_RING];

    /* Video queue command pool + sync. */
    VkCommandPool vid_pool;
    VkCommandBuffer vid_cb[HYD_VKVID_OUT_RING];
    VkFence vid_fence[HYD_VKVID_OUT_RING];
    int vid_fence_submitted[HYD_VKVID_OUT_RING];

    VkSemaphore decode_sem;
    uint64_t decode_sem_val;
    VkSemaphore present_sem;
    uint64_t present_sem_val;

    /* Graphics queue readback resources (video_family may lack TRANSFER_BIT). */
    VkCommandPool rb_pool;
    VkCommandBuffer rb_cb;
    VkFence rb_fence;
    int rb_fence_submitted;
    VkBuffer rb_buf;
    VkDeviceMemory rb_mem;
    size_t rb_cap;
    uint8_t *rb_map;

    /* Scratch buffers for Annex-B / RBSP parsing. */
    uint8_t *rbsp_scratch;
    size_t rbsp_scratch_cap;

    /* Latest decoded frame state. */
    int has_frame;
    uint32_t next_out_slot;
    uint32_t latest_out_slot;
    uint64_t latest_decode_val;
    HydVkVidFrameInfo latest_info;
    uint64_t frame_index;
};

static uint32_t hyd_vkvid_find_mem_type(
    const VkPhysicalDeviceMemoryProperties *mp,
    uint32_t type_bits,
    VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0u; i < mp->memoryTypeCount; i++) {
        if ((type_bits & (1u << i)) != 0u &&
            (mp->memoryTypes[i].propertyFlags & wanted) == wanted) {
            return i;
        }
    }
    return UINT32_MAX;
}

static int hyd_vkvid_load_procs(const HydVkVidHost *h, HydVkVidProcs *p) {
    memset(p, 0, sizeof(*p));
    PFN_vkGetInstanceProcAddr gipa = h->get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr gdpa = h->get_device_proc_addr;
    if (!gipa || !gdpa || !h->inst || !h->dev) {
        return 0;
    }
#define LOAD_I(f, n) p->f = (PFN_##n)gipa(h->inst, #n); if (!p->f) return 0;
#define LOAD_D(f, n) p->f = (PFN_##n)gdpa(h->dev, #n); if (!p->f) return 0;
    LOAD_I(get_video_caps, vkGetPhysicalDeviceVideoCapabilitiesKHR)
    LOAD_I(get_video_fmts, vkGetPhysicalDeviceVideoFormatPropertiesKHR)
    LOAD_D(create_session, vkCreateVideoSessionKHR)
    LOAD_D(destroy_session, vkDestroyVideoSessionKHR)
    LOAD_D(get_session_mem_reqs, vkGetVideoSessionMemoryRequirementsKHR)
    LOAD_D(bind_session_mem, vkBindVideoSessionMemoryKHR)
    LOAD_D(create_params, vkCreateVideoSessionParametersKHR)
    LOAD_D(update_params, vkUpdateVideoSessionParametersKHR)
    LOAD_D(destroy_params, vkDestroyVideoSessionParametersKHR)
    LOAD_D(cmd_begin_coding, vkCmdBeginVideoCodingKHR)
    LOAD_D(cmd_end_coding, vkCmdEndVideoCodingKHR)
    LOAD_D(cmd_control_coding, vkCmdControlVideoCodingKHR)
    LOAD_D(cmd_decode, vkCmdDecodeVideoKHR)
    LOAD_D(create_buffer, vkCreateBuffer)
    LOAD_D(destroy_buffer, vkDestroyBuffer)
    LOAD_D(get_buffer_mem_reqs, vkGetBufferMemoryRequirements)
    LOAD_D(bind_buffer_memory, vkBindBufferMemory)
    LOAD_D(create_image, vkCreateImage)
    LOAD_D(destroy_image, vkDestroyImage)
    LOAD_D(get_image_mem_reqs, vkGetImageMemoryRequirements)
    LOAD_D(bind_image_memory, vkBindImageMemory)
    LOAD_D(create_image_view, vkCreateImageView)
    LOAD_D(destroy_image_view, vkDestroyImageView)
    LOAD_D(allocate_memory, vkAllocateMemory)
    LOAD_D(free_memory, vkFreeMemory)
    LOAD_D(map_memory, vkMapMemory)
    LOAD_D(unmap_memory, vkUnmapMemory)
    LOAD_D(create_cmd_pool, vkCreateCommandPool)
    LOAD_D(destroy_cmd_pool, vkDestroyCommandPool)
    LOAD_D(alloc_cmd_bufs, vkAllocateCommandBuffers)
    LOAD_D(reset_cmd_buf, vkResetCommandBuffer)
    LOAD_D(begin_cmd_buf, vkBeginCommandBuffer)
    LOAD_D(end_cmd_buf, vkEndCommandBuffer)
    LOAD_D(cmd_barrier2, vkCmdPipelineBarrier2)
    LOAD_D(cmd_copy_img_to_buf, vkCmdCopyImageToBuffer)
    LOAD_D(queue_submit, vkQueueSubmit)
    LOAD_D(create_fence, vkCreateFence)
    LOAD_D(destroy_fence, vkDestroyFence)
    LOAD_D(wait_for_fences, vkWaitForFences)
    LOAD_D(reset_fences, vkResetFences)
    LOAD_D(create_semaphore, vkCreateSemaphore)
    LOAD_D(destroy_semaphore, vkDestroySemaphore)
    LOAD_D(wait_semaphores, vkWaitSemaphores)
    LOAD_D(device_wait_idle, vkDeviceWaitIdle)
#undef LOAD_I
#undef LOAD_D
    return 1;
}

int hyd_vkvid_wait_all_gpu(HydVkVidDecoder *dec) {
    if (dec == NULL) {
        return HYD_VKVID_ERR;
    }
    if (dec->host.dev == VK_NULL_HANDLE) {
        return HYD_VKVID_OK;
    }
    int need_idle = 0;
    for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
        if (dec->vid_fence_submitted[i] && dec->vid_fence[i] != VK_NULL_HANDLE) {
            VkResult wr = dec->p.wait_for_fences(dec->host.dev, 1u, &dec->vid_fence[i], VK_TRUE, 1000000000ull);
            if (wr == VK_SUCCESS) {
                VkResult rr = dec->p.reset_fences(dec->host.dev, 1u, &dec->vid_fence[i]);
                if (rr == VK_SUCCESS) {
                    dec->vid_fence_submitted[i] = 0;
                } else {
                    need_idle = 1;
                }
            } else {
                need_idle = 1;
            }
        }
    }
    if (dec->rb_fence_submitted && dec->rb_fence != VK_NULL_HANDLE) {
        VkResult wr = dec->p.wait_for_fences(dec->host.dev, 1u, &dec->rb_fence, VK_TRUE, 1000000000ull);
        if (wr == VK_SUCCESS) {
            VkResult rr = dec->p.reset_fences(dec->host.dev, 1u, &dec->rb_fence);
            if (rr == VK_SUCCESS) {
                dec->rb_fence_submitted = 0;
            } else {
                need_idle = 1;
            }
        } else {
            need_idle = 1;
        }
    }
    if (dec->decode_sem != VK_NULL_HANDLE && dec->decode_sem_val > 0u) {
        VkSemaphoreWaitInfo wi = {0};
        wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
        wi.semaphoreCount = 1u;
        wi.pSemaphores = &dec->decode_sem;
        wi.pValues = &dec->decode_sem_val;
        VkResult swr = dec->p.wait_semaphores(dec->host.dev, &wi, 1000000000ull);
        if (swr != VK_SUCCESS) {
            need_idle = 1;
        }
    }
    if (dec->present_sem != VK_NULL_HANDLE) {
        uint64_t max_wait = dec->present_sem_val;
        for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
            if (dec->out_present_wait_val[i] > max_wait) {
                max_wait = dec->out_present_wait_val[i];
            }
        }
        for (uint32_t i = 0u; i < HYD_VKVID_MAX_DPB_SLOTS; i++) {
            if (dec->dpb_present_wait_val[i] > max_wait) {
                max_wait = dec->dpb_present_wait_val[i];
            }
        }
        if (max_wait > 0u) {
            VkSemaphoreWaitInfo wi = {0};
            wi.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO;
            wi.semaphoreCount = 1u;
            wi.pSemaphores = &dec->present_sem;
            wi.pValues = &max_wait;
            VkResult swr = dec->p.wait_semaphores(dec->host.dev, &wi, 1000000000ull);
            if (swr != VK_SUCCESS) {
                need_idle = 1;
            }
        }
    }
    if (need_idle) {
        if (dec->p.device_wait_idle == NULL) {
            return HYD_VKVID_ERR;
        }
        /* Vulkan requires external synchronisation on all queues of the device
         * during vkDeviceWaitIdle. Lock gfx_family then video_family to match
         * hyd_vk_device_wait_idle()'s lock order and prevent deadlocks. */
        int locked_gfx = 0;
        int locked_video = 0;
        if (dec->host.lock_q != NULL && dec->host.unlock_q != NULL) {
            if (dec->host.gfx_family != UINT32_MAX) {
                dec->host.lock_q(dec->host.gfx_family);
                locked_gfx = 1;
            }
            if (dec->host.video_family != UINT32_MAX &&
                dec->host.video_family != dec->host.gfx_family) {
                dec->host.lock_q(dec->host.video_family);
                locked_video = 1;
            }
        }
        VkResult ir = dec->p.device_wait_idle(dec->host.dev);
        if (locked_video) {
            dec->host.unlock_q(dec->host.video_family);
        }
        if (locked_gfx) {
            dec->host.unlock_q(dec->host.gfx_family);
        }
        if (ir != VK_SUCCESS) {
            fprintf(stderr, "[hyd_vkvid] GPU wait failed and vkDeviceWaitIdle returned %d\n", (int)ir);
            return HYD_VKVID_ERR;
        }
        for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
            if (dec->vid_fence_submitted[i] && dec->vid_fence[i] != VK_NULL_HANDLE) {
                (void)dec->p.reset_fences(dec->host.dev, 1u, &dec->vid_fence[i]);
                dec->vid_fence_submitted[i] = 0;
            }
        }
        if (dec->rb_fence_submitted && dec->rb_fence != VK_NULL_HANDLE) {
            (void)dec->p.reset_fences(dec->host.dev, 1u, &dec->rb_fence);
            dec->rb_fence_submitted = 0;
        }
    }
    return HYD_VKVID_OK;
}

int hyd_vkvid_is_rb_fence_submitted(const HydVkVidDecoder *dec) {
    return (dec != NULL && dec->rb_fence_submitted) ? 1 : 0;
}

static void hyd_vkvid_destroy_bs_buf(HydVkVidDecoder *dec, uint32_t slot) {
    if (dec->bs_map[slot] && dec->bs_mem[slot] != VK_NULL_HANDLE) {
        dec->p.unmap_memory(dec->host.dev, dec->bs_mem[slot]);
        dec->bs_map[slot] = NULL;
    }
    if (dec->bs_buf[slot] != VK_NULL_HANDLE) {
        dec->p.destroy_buffer(dec->host.dev, dec->bs_buf[slot], NULL);
        dec->bs_buf[slot] = VK_NULL_HANDLE;
    }
    if (dec->bs_mem[slot] != VK_NULL_HANDLE) {
        dec->p.free_memory(dec->host.dev, dec->bs_mem[slot], NULL);
        dec->bs_mem[slot] = NULL;
    }
    dec->bs_cap[slot] = 0u;
}

static int hyd_vkvid_destroy_session_resources(HydVkVidDecoder *dec) {
    if (!dec->session_ready && dec->session == VK_NULL_HANDLE && dec->params == VK_NULL_HANDLE) {
        return HYD_VKVID_OK;
    }
    if (hyd_vkvid_wait_all_gpu(dec) != HYD_VKVID_OK) {
        fprintf(stderr,
                "[hyd_vkvid] error: GPU wait failed; refusing to destroy in-flight session resources\n");
        return HYD_VKVID_ERR;
    }
    for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
        if (dec->out_views[i] != VK_NULL_HANDLE) {
            dec->p.destroy_image_view(dec->host.dev, dec->out_views[i], NULL);
            dec->out_views[i] = VK_NULL_HANDLE;
        }
        if (dec->out_imgs[i] != VK_NULL_HANDLE) {
            dec->p.destroy_image(dec->host.dev, dec->out_imgs[i], NULL);
            dec->out_imgs[i] = VK_NULL_HANDLE;
        }
        if (dec->out_mem[i] != VK_NULL_HANDLE) {
            dec->p.free_memory(dec->host.dev, dec->out_mem[i], NULL);
            dec->out_mem[i] = VK_NULL_HANDLE;
        }
        dec->out_layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        dec->out_present_wait_val[i] = 0u;
        dec->out_dpb_slot_map[i] = -1;
        hyd_vkvid_destroy_bs_buf(dec, i);
    }
    for (uint32_t i = 0u; i < HYD_VKVID_MAX_DPB_SLOTS; i++) {
        if (dec->dpb_views[i] != VK_NULL_HANDLE) {
            dec->p.destroy_image_view(dec->host.dev, dec->dpb_views[i], NULL);
            dec->dpb_views[i] = VK_NULL_HANDLE;
        }
        if (dec->dpb_imgs[i] != VK_NULL_HANDLE) {
            dec->p.destroy_image(dec->host.dev, dec->dpb_imgs[i], NULL);
            dec->dpb_imgs[i] = VK_NULL_HANDLE;
        }
        if (dec->dpb_mem[i] != VK_NULL_HANDLE) {
            dec->p.free_memory(dec->host.dev, dec->dpb_mem[i], NULL);
            dec->dpb_mem[i] = VK_NULL_HANDLE;
        }
        dec->dpb_layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        dec->dpb_present_wait_val[i] = 0u;
    }
    if (dec->params != VK_NULL_HANDLE) {
        dec->p.destroy_params(dec->host.dev, dec->params, NULL);
        dec->params = VK_NULL_HANDLE;
    }
    if (dec->session != VK_NULL_HANDLE) {
        dec->p.destroy_session(dec->host.dev, dec->session, NULL);
        dec->session = VK_NULL_HANDLE;
    }
    for (uint32_t i = 0u; i < dec->session_mem_count; i++) {
        if (dec->session_mem[i] != VK_NULL_HANDLE) {
            dec->p.free_memory(dec->host.dev, dec->session_mem[i], NULL);
            dec->session_mem[i] = VK_NULL_HANDLE;
        }
    }
    dec->session_mem_count = 0u;
    dec->session_ready = 0;
    dec->uploaded_revision = 0u;
    dec->session_coded_w = 0u;
    dec->session_coded_h = 0u;
    dec->has_frame = 0;
    return HYD_VKVID_OK;
}

static void hyd_vkvid_build_profile(
    uint32_t codec_id,
    uint32_t std_profile_idc,
    VkVideoProfileInfoKHR *prof,
    VkVideoDecodeUsageInfoKHR *usage,
    VkVideoDecodeH264ProfileInfoKHR *h264_prof,
    VkVideoDecodeH265ProfileInfoKHR *h265_prof) {
    memset(prof, 0, sizeof(*prof));
    memset(usage, 0, sizeof(*usage));
    memset(h264_prof, 0, sizeof(*h264_prof));
    memset(h265_prof, 0, sizeof(*h265_prof));

    usage->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_USAGE_INFO_KHR;
    usage->videoUsageHints = VK_VIDEO_DECODE_USAGE_STREAMING_BIT_KHR;

    prof->sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR;
    prof->chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    prof->lumaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    prof->chromaBitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    if (codec_id == HYD_CODEC_H264) {
        h264_prof->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PROFILE_INFO_KHR;
        h264_prof->pNext = usage;
        h264_prof->stdProfileIdc = (StdVideoH264ProfileIdc)std_profile_idc;
        h264_prof->pictureLayout = VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR;
        prof->videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        prof->pNext = h264_prof;
    } else {
        h265_prof->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PROFILE_INFO_KHR;
        h265_prof->pNext = usage;
        h265_prof->stdProfileIdc = (StdVideoH265ProfileIdc)std_profile_idc;
        prof->videoCodecOperation = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        prof->pNext = h265_prof;
    }
}

#define HYD_VKVID_PROF_CACHE_CAP 16u

typedef struct HydVkVidProfCacheEntry {
    int valid;
    VkInstance inst;
    VkPhysicalDevice phys;
    uint32_t codec_id;
    uint32_t std_profile_idc;
    uint32_t chroma_subsampling;
    uint32_t luma_bit_depth;
    uint32_t chroma_bit_depth;
    int result;
    VkVideoCapabilitiesKHR caps;
    VkVideoDecodeCapabilitiesKHR dec_caps;
} HydVkVidProfCacheEntry;

static pthread_mutex_t g_vkvid_prof_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static HydVkVidProfCacheEntry g_vkvid_prof_cache[HYD_VKVID_PROF_CACHE_CAP];
static uint32_t g_vkvid_prof_cache_next = 0u;

static int hyd_vkvid_query_profile_support(
    HydVkVidDecoder *dec,
    uint32_t std_profile_idc,
    VkVideoCapabilitiesKHR *out_caps,
    VkVideoDecodeCapabilitiesKHR *out_dec_caps) {
    const uint32_t chroma = (uint32_t)VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    const uint32_t luma_bd = (uint32_t)VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    const uint32_t chroma_bd = (uint32_t)VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;

    pthread_mutex_lock(&g_vkvid_prof_cache_mu);
    for (uint32_t i = 0u; i < HYD_VKVID_PROF_CACHE_CAP; i++) {
        const HydVkVidProfCacheEntry *e = &g_vkvid_prof_cache[i];
        if (e->valid &&
            e->inst == dec->host.inst &&
            e->phys == dec->host.phys &&
            e->codec_id == dec->codec_id &&
            e->std_profile_idc == std_profile_idc &&
            e->chroma_subsampling == chroma &&
            e->luma_bit_depth == luma_bd &&
            e->chroma_bit_depth == chroma_bd) {
            int cached_res = e->result;
            *out_caps = e->caps;
            *out_dec_caps = e->dec_caps;
            out_dec_caps->pNext = NULL;
            out_caps->pNext = out_dec_caps;
            pthread_mutex_unlock(&g_vkvid_prof_cache_mu);
            return cached_res;
        }
    }
    pthread_mutex_unlock(&g_vkvid_prof_cache_mu);

    VkVideoProfileInfoKHR prof;
    VkVideoDecodeUsageInfoKHR usage;
    VkVideoDecodeH264ProfileInfoKHR h264_prof;
    VkVideoDecodeH265ProfileInfoKHR h265_prof;
    hyd_vkvid_build_profile(dec->codec_id, std_profile_idc, &prof, &usage, &h264_prof, &h265_prof);

    VkVideoDecodeH264CapabilitiesKHR h264_caps = {0};
    VkVideoDecodeH265CapabilitiesKHR h265_caps = {0};
    memset(out_dec_caps, 0, sizeof(*out_dec_caps));
    memset(out_caps, 0, sizeof(*out_caps));
    out_dec_caps->sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_CAPABILITIES_KHR;
    if (dec->codec_id == HYD_CODEC_H264) {
        h264_caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_CAPABILITIES_KHR;
        out_dec_caps->pNext = &h264_caps;
    } else {
        h265_caps.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_CAPABILITIES_KHR;
        out_dec_caps->pNext = &h265_caps;
    }
    out_caps->sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR;
    out_caps->pNext = out_dec_caps;

    int res = HYD_VKVID_UNSUPPORTED;
    do {
        if (dec->p.get_video_caps(dec->host.phys, &prof, out_caps) != VK_SUCCESS) {
            break;
        }
        int has_distinct = (out_dec_caps->flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR) != 0u;
        int has_coincide = (out_dec_caps->flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR) != 0u;
        if (!has_distinct && !has_coincide) {
            break;
        }
        if (out_caps->maxDpbSlots < 2u || out_caps->maxActiveReferencePictures < 1u) {
            break;
        }

        VkVideoProfileListInfoKHR plist = {0};
        plist.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR;
        plist.profileCount = 1u;
        plist.pProfiles = &prof;

        VkPhysicalDeviceVideoFormatInfoKHR fi = {0};
        fi.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR;
        fi.pNext = &plist;
        fi.imageUsage = has_distinct
            ? (VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
            : (VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);

        uint32_t fmt_count = 0u;
        if (dec->p.get_video_fmts(dec->host.phys, &fi, &fmt_count, NULL) != VK_SUCCESS || fmt_count == 0u) {
            break;
        }
        VkVideoFormatPropertiesKHR fmts[16];
        if (fmt_count > 16u) fmt_count = 16u;
        for (uint32_t i = 0u; i < fmt_count; i++) {
            memset(&fmts[i], 0, sizeof(fmts[i]));
            fmts[i].sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR;
        }
        if (dec->p.get_video_fmts(dec->host.phys, &fi, &fmt_count, fmts) != VK_SUCCESS) {
            break;
        }
        int found_nv12 = 0;
        for (uint32_t i = 0u; i < fmt_count; i++) {
            if (fmts[i].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
                found_nv12 = 1;
                break;
            }
        }
        if (!found_nv12) {
            break;
        }
        if (has_distinct) {
            fi.imageUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
            fmt_count = 0u;
            if (dec->p.get_video_fmts(dec->host.phys, &fi, &fmt_count, NULL) != VK_SUCCESS || fmt_count == 0u) {
                break;
            }
            if (fmt_count > 16u) fmt_count = 16u;
            for (uint32_t i = 0u; i < fmt_count; i++) {
                memset(&fmts[i], 0, sizeof(fmts[i]));
                fmts[i].sType = VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR;
            }
            if (dec->p.get_video_fmts(dec->host.phys, &fi, &fmt_count, fmts) != VK_SUCCESS) {
                break;
            }
            found_nv12 = 0;
            for (uint32_t i = 0u; i < fmt_count; i++) {
                if (fmts[i].format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) {
                    found_nv12 = 1;
                    break;
                }
            }
            if (!found_nv12) {
                break;
            }
        }
        res = HYD_VKVID_OK;
    } while (0);

    out_dec_caps->pNext = NULL;
    out_caps->pNext = out_dec_caps;

    pthread_mutex_lock(&g_vkvid_prof_cache_mu);
    uint32_t slot = g_vkvid_prof_cache_next % HYD_VKVID_PROF_CACHE_CAP;
    for (uint32_t i = 0u; i < HYD_VKVID_PROF_CACHE_CAP; i++) {
        HydVkVidProfCacheEntry *e = &g_vkvid_prof_cache[i];
        if (e->valid &&
            e->inst == dec->host.inst &&
            e->phys == dec->host.phys &&
            e->codec_id == dec->codec_id &&
            e->std_profile_idc == std_profile_idc &&
            e->chroma_subsampling == chroma &&
            e->luma_bit_depth == luma_bd &&
            e->chroma_bit_depth == chroma_bd) {
            slot = i;
            break;
        }
    }
    if (slot == (g_vkvid_prof_cache_next % HYD_VKVID_PROF_CACHE_CAP)) {
        g_vkvid_prof_cache_next++;
    }
    HydVkVidProfCacheEntry *dst = &g_vkvid_prof_cache[slot];
    dst->valid = 1;
    dst->inst = dec->host.inst;
    dst->phys = dec->host.phys;
    dst->codec_id = dec->codec_id;
    dst->std_profile_idc = std_profile_idc;
    dst->chroma_subsampling = chroma;
    dst->luma_bit_depth = luma_bd;
    dst->chroma_bit_depth = chroma_bd;
    dst->result = res;
    dst->caps = *out_caps;
    dst->caps.pNext = NULL;
    dst->dec_caps = *out_dec_caps;
    dst->dec_caps.pNext = NULL;
    pthread_mutex_unlock(&g_vkvid_prof_cache_mu);
    return res;
}

HydVkVidDecoder *hyd_vkvid_open(uint32_t codec_id, const HydVkVidHost *host) {
    if (host == NULL || host->dev == VK_NULL_HANDLE ||
        host->video_queue == VK_NULL_HANDLE || host->gfx_queue == VK_NULL_HANDLE ||
        host->video_family == UINT32_MAX) {
        return NULL;
    }
    if (codec_id == HYD_CODEC_H264) {
        if ((host->video_caps & VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) == 0u) {
            return NULL;
        }
    } else if (codec_id == HYD_CODEC_H265) {
        if ((host->video_caps & VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) == 0u) {
            return NULL;
        }
    } else {
        return NULL;
    }

    HydVkVidDecoder *dec = (HydVkVidDecoder *)calloc(1, sizeof(*dec));
    if (dec == NULL) {
        return NULL;
    }
    dec->codec_id = codec_id;
    dec->host = *host;
    if (!hyd_vkvid_load_procs(host, &dec->p)) {
        free(dec);
        return NULL;
    }

    uint32_t probe_prof = (codec_id == HYD_CODEC_H264)
        ? (uint32_t)STD_VIDEO_H264_PROFILE_IDC_HIGH
        : (uint32_t)STD_VIDEO_H265_PROFILE_IDC_MAIN;
    VkVideoCapabilitiesKHR caps;
    VkVideoDecodeCapabilitiesKHR dec_caps;
    if (hyd_vkvid_query_profile_support(dec, probe_prof, &caps, &dec_caps) != HYD_VKVID_OK) {
        free(dec);
        return NULL;
    }

    uint32_t max_dpb = caps.maxDpbSlots;
    if (max_dpb > HYD_VKVID_MAX_DPB_SLOTS) max_dpb = HYD_VKVID_MAX_DPB_SLOTS;
    hyd_h264_parser_init(&dec->h264, max_dpb);
    hyd_h265_parser_init(&dec->h265, max_dpb);

    /* Create video queue command pool + command buffers + fences. */
    VkCommandPoolCreateInfo cpci = {0};
    cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpci.queueFamilyIndex = host->video_family;
    if (dec->p.create_cmd_pool(host->dev, &cpci, NULL, &dec->vid_pool) != VK_SUCCESS) {
        hyd_vkvid_close(dec);
        return NULL;
    }
    VkCommandBufferAllocateInfo cbai = {0};
    cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai.commandPool = dec->vid_pool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = HYD_VKVID_OUT_RING;
    if (dec->p.alloc_cmd_bufs(host->dev, &cbai, dec->vid_cb) != VK_SUCCESS) {
        hyd_vkvid_close(dec);
        return NULL;
    }
    VkFenceCreateInfo fci = {0};
    fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
        if (dec->p.create_fence(host->dev, &fci, NULL, &dec->vid_fence[i]) != VK_SUCCESS) {
            hyd_vkvid_close(dec);
            return NULL;
        }
    }

    /* Timeline semaphores: decode_sem (video queue only) and present_sem (gfx queue only). */
    VkSemaphoreTypeCreateInfo tci = {0};
    tci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO;
    tci.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    tci.initialValue = 0u;
    VkSemaphoreCreateInfo sci = {0};
    sci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    sci.pNext = &tci;
    if (dec->p.create_semaphore(host->dev, &sci, NULL, &dec->decode_sem) != VK_SUCCESS ||
        dec->p.create_semaphore(host->dev, &sci, NULL, &dec->present_sem) != VK_SUCCESS) {
        hyd_vkvid_close(dec);
        return NULL;
    }

    /* Graphics queue command pool for CPU NV12 readback. */
    VkCommandPoolCreateInfo rcp = {0};
    rcp.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    rcp.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    rcp.queueFamilyIndex = host->gfx_family;
    if (dec->p.create_cmd_pool(host->dev, &rcp, NULL, &dec->rb_pool) != VK_SUCCESS) {
        hyd_vkvid_close(dec);
        return NULL;
    }
    VkCommandBufferAllocateInfo rcba = {0};
    rcba.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    rcba.commandPool = dec->rb_pool;
    rcba.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    rcba.commandBufferCount = 1u;
    if (dec->p.alloc_cmd_bufs(host->dev, &rcba, &dec->rb_cb) != VK_SUCCESS ||
        dec->p.create_fence(host->dev, &fci, NULL, &dec->rb_fence) != VK_SUCCESS) {
        hyd_vkvid_close(dec);
        return NULL;
    }

    return dec;
}

static int hyd_vkvid_create_video_image(
    HydVkVidDecoder *dec,
    const VkVideoProfileListInfoKHR *plist,
    uint32_t w,
    uint32_t h,
    uint32_t array_layers,
    VkImageUsageFlags usage,
    int concurrent,
    VkImage *out_img,
    VkDeviceMemory *out_mem) {
    uint32_t qfs[2] = { dec->host.video_family, dec->host.gfx_family };
    VkImageCreateInfo ici = {0};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.pNext = plist;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    ici.extent.width = w;
    ici.extent.height = h;
    ici.extent.depth = 1u;
    ici.mipLevels = 1u;
    ici.arrayLayers = array_layers;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = usage;
    if (concurrent && dec->host.video_family != dec->host.gfx_family) {
        ici.sharingMode = VK_SHARING_MODE_CONCURRENT;
        ici.queueFamilyIndexCount = 2u;
        ici.pQueueFamilyIndices = qfs;
    } else {
        ici.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    }
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VkImage img = VK_NULL_HANDLE;
    if (dec->p.create_image(dec->host.dev, &ici, NULL, &img) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }
    VkMemoryRequirements mr = {0};
    dec->p.get_image_mem_reqs(dec->host.dev, img, &mr);
    uint32_t mt = hyd_vkvid_find_mem_type(&dec->host.mem_props, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mt == UINT32_MAX) {
        mt = hyd_vkvid_find_mem_type(&dec->host.mem_props, mr.memoryTypeBits, 0u);
    }
    if (mt == UINT32_MAX) {
        dec->p.destroy_image(dec->host.dev, img, NULL);
        return HYD_VKVID_ERR;
    }
    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (dec->p.allocate_memory(dec->host.dev, &mai, NULL, &mem) != VK_SUCCESS) {
        dec->p.destroy_image(dec->host.dev, img, NULL);
        return HYD_VKVID_NOMEM;
    }
    if (dec->p.bind_image_memory(dec->host.dev, img, mem, 0u) != VK_SUCCESS) {
        dec->p.free_memory(dec->host.dev, mem, NULL);
        dec->p.destroy_image(dec->host.dev, img, NULL);
        return HYD_VKVID_ERR;
    }
    *out_img = img;
    *out_mem = mem;
    return HYD_VKVID_OK;
}

static int hyd_vkvid_create_video_view(
    HydVkVidDecoder *dec,
    VkImage img,
    uint32_t base_layer,
    VkImageView *out_view) {
    VkImageViewCreateInfo vci = {0};
    vci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vci.image = img;
    vci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vci.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    vci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    vci.subresourceRange.baseMipLevel = 0u;
    vci.subresourceRange.levelCount = 1u;
    vci.subresourceRange.baseArrayLayer = base_layer;
    vci.subresourceRange.layerCount = 1u;
    return dec->p.create_image_view(dec->host.dev, &vci, NULL, out_view) == VK_SUCCESS
        ? HYD_VKVID_OK
        : HYD_VKVID_ERR;
}

static int hyd_vkvid_ensure_bs_buf(HydVkVidDecoder *dec, uint32_t slot, size_t need_bytes) {
    if (need_bytes <= dec->bs_cap[slot] && dec->bs_buf[slot] != VK_NULL_HANDLE) {
        return HYD_VKVID_OK;
    }
    size_t new_cap = dec->bs_cap[slot] > 0u ? dec->bs_cap[slot] : HYD_VKVID_MIN_BS_CAP;
    while (new_cap < need_bytes) {
        if (new_cap > SIZE_MAX / 2u) {
            return HYD_VKVID_NOMEM;
        }
        new_cap *= 2u;
    }
    if (dec->vid_fence_submitted[slot]) {
        if (dec->p.wait_for_fences(dec->host.dev, 1u, &dec->vid_fence[slot], VK_TRUE, 1000000000ull) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        if (dec->p.reset_fences(dec->host.dev, 1u, &dec->vid_fence[slot]) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        dec->vid_fence_submitted[slot] = 0;
    }
    hyd_vkvid_destroy_bs_buf(dec, slot);

    VkVideoProfileInfoKHR prof;
    VkVideoDecodeUsageInfoKHR usage;
    VkVideoDecodeH264ProfileInfoKHR h264_prof;
    VkVideoDecodeH265ProfileInfoKHR h265_prof;
    hyd_vkvid_build_profile(dec->codec_id, dec->active_profile, &prof, &usage, &h264_prof, &h265_prof);

    VkVideoProfileListInfoKHR plist = {0};
    plist.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR;
    plist.profileCount = 1u;
    plist.pProfiles = &prof;

    VkBufferCreateInfo bci = {0};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.pNext = &plist;
    bci.size = (VkDeviceSize)new_cap;
    bci.usage = VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    if (dec->p.create_buffer(dec->host.dev, &bci, NULL, &dec->bs_buf[slot]) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }
    VkMemoryRequirements mr = {0};
    dec->p.get_buffer_mem_reqs(dec->host.dev, dec->bs_buf[slot], &mr);
    uint32_t mt = hyd_vkvid_find_mem_type(
        &dec->host.mem_props, mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        hyd_vkvid_destroy_bs_buf(dec, slot);
        return HYD_VKVID_ERR;
    }
    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    if (dec->p.allocate_memory(dec->host.dev, &mai, NULL, &dec->bs_mem[slot]) != VK_SUCCESS ||
        dec->p.bind_buffer_memory(dec->host.dev, dec->bs_buf[slot], dec->bs_mem[slot], 0u) != VK_SUCCESS) {
        hyd_vkvid_destroy_bs_buf(dec, slot);
        return HYD_VKVID_NOMEM;
    }
    void *mapped = NULL;
    if (dec->p.map_memory(dec->host.dev, dec->bs_mem[slot], 0u, (VkDeviceSize)new_cap, 0u, &mapped) != VK_SUCCESS) {
        hyd_vkvid_destroy_bs_buf(dec, slot);
        return HYD_VKVID_ERR;
    }
    dec->bs_map[slot] = (uint8_t *)mapped;
    dec->bs_cap[slot] = new_cap;
    return HYD_VKVID_OK;
}

static int hyd_vkvid_ensure_session(
    HydVkVidDecoder *dec,
    uint32_t std_profile_idc,
    uint32_t raw_coded_w,
    uint32_t raw_coded_h,
    uint32_t min_refs) {
    VkVideoCapabilitiesKHR caps;
    VkVideoDecodeCapabilitiesKHR dec_caps;
    int supp = hyd_vkvid_query_profile_support(dec, std_profile_idc, &caps, &dec_caps);
    if (supp != HYD_VKVID_OK) {
        return supp;
    }

    uint32_t gw = caps.pictureAccessGranularity.width > 0u ? caps.pictureAccessGranularity.width : 1u;
    uint32_t gh = caps.pictureAccessGranularity.height > 0u ? caps.pictureAccessGranularity.height : 1u;
    uint32_t cw = raw_coded_w < caps.minCodedExtent.width ? caps.minCodedExtent.width : raw_coded_w;
    uint32_t ch = raw_coded_h < caps.minCodedExtent.height ? caps.minCodedExtent.height : raw_coded_h;
    cw = (uint32_t)hyd_vkvid_align_up(cw, gw);
    ch = (uint32_t)hyd_vkvid_align_up(ch, gh);
    if (cw == 0u || ch == 0u || cw > caps.maxCodedExtent.width || ch > caps.maxCodedExtent.height) {
        return HYD_VKVID_UNSUPPORTED;
    }

    uint32_t want_dpb = min_refs + 2u;
    if (want_dpb < 4u) want_dpb = 4u;
    if (want_dpb > caps.maxDpbSlots) want_dpb = caps.maxDpbSlots;
    if (want_dpb > HYD_VKVID_MAX_DPB_SLOTS) want_dpb = HYD_VKVID_MAX_DPB_SLOTS;

    if (dec->session_ready && dec->active_profile == std_profile_idc &&
        dec->session_coded_w == cw && dec->session_coded_h == ch &&
        dec->dpb_count >= want_dpb) {
        return HYD_VKVID_OK;
    }

    if (hyd_vkvid_destroy_session_resources(dec) != HYD_VKVID_OK) {
        dec->has_frame = 0;
        return HYD_VKVID_ERR;
    }

    dec->distinct_dpb =
        (dec_caps.flags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR) != 0u ? 1 : 0;
    dec->separate_ref_imgs =
        (caps.flags & VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR) != 0u ? 1 : 0;
    dec->active_profile = std_profile_idc;
    dec->session_coded_w = cw;
    dec->session_coded_h = ch;
    dec->dpb_count = want_dpb;
    dec->min_bs_offset_align = caps.minBitstreamBufferOffsetAlignment > 0u
        ? caps.minBitstreamBufferOffsetAlignment : 1u;
    dec->min_bs_size_align = caps.minBitstreamBufferSizeAlignment > 0u
        ? caps.minBitstreamBufferSizeAlignment : 1u;
    dec->gran = caps.pictureAccessGranularity;
    dec->min_coded = caps.minCodedExtent;
    dec->max_coded = caps.maxCodedExtent;

    uint32_t max_active_refs = dec->dpb_count - 1u;
    if (max_active_refs > caps.maxActiveReferencePictures) {
        max_active_refs = caps.maxActiveReferencePictures;
    }

    VkVideoProfileInfoKHR prof;
    VkVideoDecodeUsageInfoKHR usage;
    VkVideoDecodeH264ProfileInfoKHR h264_prof;
    VkVideoDecodeH265ProfileInfoKHR h265_prof;
    hyd_vkvid_build_profile(dec->codec_id, std_profile_idc, &prof, &usage, &h264_prof, &h265_prof);

    VkExtensionProperties std_ver = {0};
    if (dec->codec_id == HYD_CODEC_H264) {
        strncpy(std_ver.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME,
                sizeof(std_ver.extensionName) - 1u);
        std_ver.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION;
    } else {
        strncpy(std_ver.extensionName, VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME,
                sizeof(std_ver.extensionName) - 1u);
        std_ver.specVersion = VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION;
    }

    VkVideoSessionCreateInfoKHR vsci = {0};
    vsci.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR;
    vsci.queueFamilyIndex = dec->host.video_family;
    vsci.pVideoProfile = &prof;
    vsci.pictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    vsci.referencePictureFormat = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    vsci.maxCodedExtent.width = cw;
    vsci.maxCodedExtent.height = ch;
    vsci.maxDpbSlots = dec->dpb_count;
    vsci.maxActiveReferencePictures = max_active_refs;
    vsci.pStdHeaderVersion = &std_ver;

    if (dec->p.create_session(dec->host.dev, &vsci, NULL, &dec->session) != VK_SUCCESS) {
        (void)hyd_vkvid_destroy_session_resources(dec);
        return HYD_VKVID_UNSUPPORTED;
    }

    uint32_t req_count = 0u;
    if (dec->p.get_session_mem_reqs(dec->host.dev, dec->session, &req_count, NULL) != VK_SUCCESS ||
        req_count > HYD_VKVID_MAX_MEM_BINDS) {
        (void)hyd_vkvid_destroy_session_resources(dec);
        return HYD_VKVID_ERR;
    }
    if (req_count > 0u) {
        VkVideoSessionMemoryRequirementsKHR reqs[HYD_VKVID_MAX_MEM_BINDS];
        VkBindVideoSessionMemoryInfoKHR binds[HYD_VKVID_MAX_MEM_BINDS];
        memset(reqs, 0, sizeof(reqs));
        memset(binds, 0, sizeof(binds));
        for (uint32_t i = 0u; i < req_count; i++) {
            reqs[i].sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR;
        }
        if (dec->p.get_session_mem_reqs(dec->host.dev, dec->session, &req_count, reqs) != VK_SUCCESS) {
            (void)hyd_vkvid_destroy_session_resources(dec);
            return HYD_VKVID_ERR;
        }
        for (uint32_t i = 0u; i < req_count; i++) {
            uint32_t mt = hyd_vkvid_find_mem_type(
                &dec->host.mem_props, reqs[i].memoryRequirements.memoryTypeBits,
                VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
            if (mt == UINT32_MAX) {
                mt = hyd_vkvid_find_mem_type(
                    &dec->host.mem_props, reqs[i].memoryRequirements.memoryTypeBits, 0u);
            }
            if (mt == UINT32_MAX) {
                (void)hyd_vkvid_destroy_session_resources(dec);
                return HYD_VKVID_ERR;
            }
            VkMemoryAllocateInfo mai = {0};
            mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            mai.allocationSize = reqs[i].memoryRequirements.size;
            mai.memoryTypeIndex = mt;
            if (dec->p.allocate_memory(dec->host.dev, &mai, NULL, &dec->session_mem[i]) != VK_SUCCESS) {
                (void)hyd_vkvid_destroy_session_resources(dec);
                return HYD_VKVID_NOMEM;
            }
            dec->session_mem_count = i + 1u;
            binds[i].sType = VK_STRUCTURE_TYPE_BIND_VIDEO_SESSION_MEMORY_INFO_KHR;
            binds[i].memoryBindIndex = reqs[i].memoryBindIndex;
            binds[i].memory = dec->session_mem[i];
            binds[i].memoryOffset = 0u;
            binds[i].memorySize = reqs[i].memoryRequirements.size;
        }
        if (dec->p.bind_session_mem(dec->host.dev, dec->session, req_count, binds) != VK_SUCCESS) {
            (void)hyd_vkvid_destroy_session_resources(dec);
            return HYD_VKVID_ERR;
        }
    }

    VkVideoProfileListInfoKHR plist = {0};
    plist.sType = VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR;
    plist.profileCount = 1u;
    plist.pProfiles = &prof;

    VkImageUsageFlags dpb_usage = dec->distinct_dpb
        ? VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR
        : (VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    int dpb_concurrent = dec->distinct_dpb ? 0 : 1;

    if (dec->separate_ref_imgs) {
        for (uint32_t i = 0u; i < dec->dpb_count; i++) {
            int rc = hyd_vkvid_create_video_image(
                dec, &plist, cw, ch, 1u, dpb_usage, dpb_concurrent,
                &dec->dpb_imgs[i], &dec->dpb_mem[i]);
            if (rc != HYD_VKVID_OK ||
                hyd_vkvid_create_video_view(dec, dec->dpb_imgs[i], 0u, &dec->dpb_views[i]) != HYD_VKVID_OK) {
                (void)hyd_vkvid_destroy_session_resources(dec);
                return HYD_VKVID_ERR;
            }
            dec->dpb_layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        }
    } else {
        int rc = hyd_vkvid_create_video_image(
            dec, &plist, cw, ch, dec->dpb_count, dpb_usage, dpb_concurrent,
            &dec->dpb_imgs[0], &dec->dpb_mem[0]);
        if (rc != HYD_VKVID_OK) {
            (void)hyd_vkvid_destroy_session_resources(dec);
            return rc;
        }
        for (uint32_t i = 0u; i < dec->dpb_count; i++) {
            if (hyd_vkvid_create_video_view(dec, dec->dpb_imgs[0], i, &dec->dpb_views[i]) != HYD_VKVID_OK) {
                (void)hyd_vkvid_destroy_session_resources(dec);
                return HYD_VKVID_ERR;
            }
            dec->dpb_layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
        }
    }

    if (dec->distinct_dpb) {
        VkImageUsageFlags out_usage = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
            int rc = hyd_vkvid_create_video_image(
                dec, &plist, cw, ch, 1u, out_usage, 1,
                &dec->out_imgs[i], &dec->out_mem[i]);
            if (rc != HYD_VKVID_OK ||
                hyd_vkvid_create_video_view(dec, dec->out_imgs[i], 0u, &dec->out_views[i]) != HYD_VKVID_OK) {
                (void)hyd_vkvid_destroy_session_resources(dec);
                return HYD_VKVID_ERR;
            }
            dec->out_layouts[i] = VK_IMAGE_LAYOUT_UNDEFINED;
            dec->out_present_wait_val[i] = 0u;
        }
    }
    for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
        dec->out_dpb_slot_map[i] = -1;
    }
    memset(dec->dpb_present_wait_val, 0, sizeof(dec->dpb_present_wait_val));

    dec->h264.max_dpb_slots = dec->dpb_count;
    dec->h265.max_dpb_slots = dec->dpb_count;
    hyd_h264_parser_reset_dpb(&dec->h264);
    hyd_h265_parser_reset_dpb(&dec->h265);
    dec->session_ready = 1;
    dec->need_reset = 1;
    dec->uploaded_revision = 0u;
    return HYD_VKVID_OK;
}

static int hyd_vkvid_sync_params(HydVkVidDecoder *dec) {
    if (dec->params != VK_NULL_HANDLE && dec->uploaded_revision == dec->params_revision) {
        return HYD_VKVID_OK;
    }
    if (dec->params != VK_NULL_HANDLE) {
        if (hyd_vkvid_wait_all_gpu(dec) != HYD_VKVID_OK) {
            return HYD_VKVID_ERR;
        }
        dec->p.destroy_params(dec->host.dev, dec->params, NULL);
        dec->params = VK_NULL_HANDLE;
    }

    VkVideoSessionParametersCreateInfoKHR pci = {0};
    pci.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_PARAMETERS_CREATE_INFO_KHR;
    pci.videoSession = dec->session;

    if (dec->codec_id == HYD_CODEC_H264) {
        StdVideoH264SequenceParameterSet sps_arr[HYD_VKVID_MAX_H264_SPS];
        StdVideoH264PictureParameterSet pps_arr[HYD_VKVID_MAX_H264_PPS];
        uint32_t nsps = 0u, npps = 0u;
        for (uint32_t i = 0u; i < HYD_VKVID_MAX_H264_SPS; i++) {
            if (dec->h264.sps[i].valid) {
                hyd_h264_sps_refresh_ptrs(&dec->h264.sps[i]);
                sps_arr[nsps++] = dec->h264.sps[i].std;
            }
        }
        for (uint32_t i = 0u; i < HYD_VKVID_MAX_H264_PPS; i++) {
            if (dec->h264.pps[i].valid) {
                hyd_h264_pps_refresh_ptrs(&dec->h264.pps[i]);
                pps_arr[npps++] = dec->h264.pps[i].std;
            }
        }
        if (nsps == 0u || npps == 0u) {
            return HYD_VKVID_ERR;
        }
        VkVideoDecodeH264SessionParametersAddInfoKHR add = {0};
        add.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_ADD_INFO_KHR;
        add.stdSPSCount = nsps;
        add.pStdSPSs = sps_arr;
        add.stdPPSCount = npps;
        add.pStdPPSs = pps_arr;

        VkVideoDecodeH264SessionParametersCreateInfoKHR hci = {0};
        hci.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_SESSION_PARAMETERS_CREATE_INFO_KHR;
        hci.maxStdSPSCount = HYD_VKVID_MAX_H264_SPS;
        hci.maxStdPPSCount = HYD_VKVID_MAX_H264_PPS;
        hci.pParametersAddInfo = &add;
        pci.pNext = &hci;

        if (dec->p.create_params(dec->host.dev, &pci, NULL, &dec->params) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
    } else {
        StdVideoH265VideoParameterSet vps_arr[HYD_VKVID_MAX_H265_VPS];
        StdVideoH265SequenceParameterSet sps_arr[HYD_VKVID_MAX_H265_SPS];
        StdVideoH265PictureParameterSet pps_arr[HYD_VKVID_MAX_H265_PPS];
        uint32_t nvps = 0u, nsps = 0u, npps = 0u;
        for (uint32_t i = 0u; i < HYD_VKVID_MAX_H265_VPS; i++) {
            if (dec->h265.vps[i].valid) {
                hyd_h265_vps_refresh_ptrs(&dec->h265.vps[i]);
                vps_arr[nvps++] = dec->h265.vps[i].std;
            }
        }
        for (uint32_t i = 0u; i < HYD_VKVID_MAX_H265_SPS; i++) {
            if (dec->h265.sps[i].valid) {
                hyd_h265_sps_refresh_ptrs(&dec->h265.sps[i]);
                sps_arr[nsps++] = dec->h265.sps[i].std;
            }
        }
        for (uint32_t i = 0u; i < HYD_VKVID_MAX_H265_PPS; i++) {
            if (dec->h265.pps[i].valid) {
                hyd_h265_pps_refresh_ptrs(&dec->h265.pps[i]);
                pps_arr[npps++] = dec->h265.pps[i].std;
            }
        }
        if (nsps == 0u || npps == 0u) {
            return HYD_VKVID_ERR;
        }
        VkVideoDecodeH265SessionParametersAddInfoKHR add = {0};
        add.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_ADD_INFO_KHR;
        add.stdVPSCount = nvps;
        add.pStdVPSs = nvps > 0u ? vps_arr : NULL;
        add.stdSPSCount = nsps;
        add.pStdSPSs = sps_arr;
        add.stdPPSCount = npps;
        add.pStdPPSs = pps_arr;

        VkVideoDecodeH265SessionParametersCreateInfoKHR hci = {0};
        hci.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_SESSION_PARAMETERS_CREATE_INFO_KHR;
        hci.maxStdVPSCount = HYD_VKVID_MAX_H265_VPS;
        hci.maxStdSPSCount = HYD_VKVID_MAX_H265_SPS;
        hci.maxStdPPSCount = HYD_VKVID_MAX_H265_PPS;
        hci.pParametersAddInfo = &add;
        pci.pNext = &hci;

        if (dec->p.create_params(dec->host.dev, &pci, NULL, &dec->params) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
    }
    dec->uploaded_revision = dec->params_revision;
    return HYD_VKVID_OK;
}

static int hyd_vkvid_ensure_rbsp_scratch(HydVkVidDecoder *dec, size_t need) {
    if (need <= dec->rbsp_scratch_cap && dec->rbsp_scratch != NULL) {
        return HYD_VKVID_OK;
    }
    size_t cap = dec->rbsp_scratch_cap > 0u ? dec->rbsp_scratch_cap : 4096u;
    while (cap < need) {
        if (cap > SIZE_MAX / 2u) return HYD_VKVID_NOMEM;
        cap *= 2u;
    }
    uint8_t *nb = (uint8_t *)realloc(dec->rbsp_scratch, cap);
    if (nb == NULL) {
        return HYD_VKVID_NOMEM;
    }
    dec->rbsp_scratch = nb;
    dec->rbsp_scratch_cap = cap;
    return HYD_VKVID_OK;
}

static int hyd_vkvid_submit_decode(
    HydVkVidDecoder *dec,
    uint32_t out_slot,
    const HydVkNalSlice *slices,
    size_t slice_count,
    uint32_t raw_coded_w,
    uint32_t raw_coded_h,
    int32_t setup_slot,
    int is_reference,
    const void *codec_pic_info,
    const void *codec_dpb_infos,
    const uint8_t *ref_valid) {
    if (dec->vid_fence_submitted[out_slot]) {
        if (dec->p.wait_for_fences(dec->host.dev, 1u, &dec->vid_fence[out_slot], VK_TRUE, 1000000000ull) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        if (dec->p.reset_fences(dec->host.dev, 1u, &dec->vid_fence[out_slot]) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        dec->vid_fence_submitted[out_slot] = 0;
    }
    if (dec->rb_fence_submitted && dec->rb_fence != VK_NULL_HANDLE) {
        if (dec->p.wait_for_fences(dec->host.dev, 1u, &dec->rb_fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        if (dec->p.reset_fences(dec->host.dev, 1u, &dec->rb_fence) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        dec->rb_fence_submitted = 0;
    }

    /* Pack slice NALs into bitstream staging buffer with 00 00 01 prefixes. */
    size_t total = 0u;
    for (size_t i = 0u; i < slice_count; i++) {
        if (slices[i].len > SIZE_MAX - 3u || total > SIZE_MAX - (3u + slices[i].len)) {
            return HYD_VKVID_ERR;
        }
        total += 3u + slices[i].len;
    }
    size_t range = hyd_vkvid_align_up(total, (size_t)dec->min_bs_size_align);
    if (range == 0u) {
        return HYD_VKVID_ERR;
    }
    int rc = hyd_vkvid_ensure_bs_buf(dec, out_slot, range);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }
    uint32_t slice_offsets[HYD_VKVID_MAX_SLICES];
    size_t pos = 0u;
    for (size_t i = 0u; i < slice_count; i++) {
        slice_offsets[i] = (uint32_t)pos;
        dec->bs_map[out_slot][pos++] = 0x00u;
        dec->bs_map[out_slot][pos++] = 0x00u;
        dec->bs_map[out_slot][pos++] = 0x01u;
        memcpy(dec->bs_map[out_slot] + pos, slices[i].data, slices[i].len);
        pos += slices[i].len;
    }
    if (range > pos) {
        memset(dec->bs_map[out_slot] + pos, 0, range - pos);
    }

    /* Determine destination image & view. */
    VkImage dst_img = dec->distinct_dpb
        ? dec->out_imgs[out_slot]
        : (dec->separate_ref_imgs ? dec->dpb_imgs[setup_slot] : dec->dpb_imgs[0]);
    VkImageView dst_view = dec->distinct_dpb ? dec->out_views[out_slot] : dec->dpb_views[setup_slot];
    uint32_t dst_layer = hyd_vkvid_output_array_layer(dec->distinct_dpb, dec->separate_ref_imgs, (uint32_t)setup_slot);
    VkImageLayout dst_old_layout = dec->distinct_dpb
        ? dec->out_layouts[out_slot]
        : dec->dpb_layouts[setup_slot];

    VkCommandBuffer cb = dec->vid_cb[out_slot];
    dec->p.reset_cmd_buf(cb, 0u);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dec->p.begin_cmd_buf(cb, &bi) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }

    /* Transition output image and DPB images, emitting explicit decode-write -> decode-read/write
     * barriers for images already in their decode layout. */
    VkImageMemoryBarrier2 pre_barriers[HYD_VKVID_MAX_DPB_SLOTS + 1u];
    memset(pre_barriers, 0, sizeof(pre_barriers));
    uint32_t nb_pre = 0u;
    uint8_t dpb_to_layout[HYD_VKVID_MAX_DPB_SLOTS] = {0};

    if (dec->distinct_dpb) {
        int already_dst = (dst_old_layout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR);
        pre_barriers[nb_pre].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        pre_barriers[nb_pre].srcStageMask = already_dst
            ? VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR
            : VK_PIPELINE_STAGE_2_NONE;
        pre_barriers[nb_pre].srcAccessMask = already_dst
            ? VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR
            : VK_ACCESS_2_NONE;
        pre_barriers[nb_pre].dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
        pre_barriers[nb_pre].dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
        pre_barriers[nb_pre].oldLayout = dst_old_layout;
        pre_barriers[nb_pre].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
        pre_barriers[nb_pre].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre_barriers[nb_pre].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre_barriers[nb_pre].image = dst_img;
        pre_barriers[nb_pre].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        pre_barriers[nb_pre].subresourceRange.levelCount = 1u;
        pre_barriers[nb_pre].subresourceRange.baseArrayLayer = 0u;
        pre_barriers[nb_pre].subresourceRange.layerCount = 1u;
        nb_pre++;
    }

    int have_setup_slot = (dec->dpb_count > 0u && setup_slot >= 0 && (uint32_t)setup_slot < dec->dpb_count);
    for (uint32_t i = 0u; i < dec->dpb_count; i++) {
        int needed = (ref_valid[i] != 0u) || (have_setup_slot && (int32_t)i == setup_slot);
        if (!needed) continue;
        int already_dpb = (dec->dpb_layouts[i] == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
        pre_barriers[nb_pre].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        pre_barriers[nb_pre].srcStageMask = already_dpb
            ? VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR
            : VK_PIPELINE_STAGE_2_NONE;
        pre_barriers[nb_pre].srcAccessMask = already_dpb
            ? VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR
            : VK_ACCESS_2_NONE;
        pre_barriers[nb_pre].dstStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
        pre_barriers[nb_pre].dstAccessMask =
            VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
        pre_barriers[nb_pre].oldLayout = dec->dpb_layouts[i];
        pre_barriers[nb_pre].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
        pre_barriers[nb_pre].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre_barriers[nb_pre].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        pre_barriers[nb_pre].image = dec->separate_ref_imgs ? dec->dpb_imgs[i] : dec->dpb_imgs[0];
        pre_barriers[nb_pre].subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        pre_barriers[nb_pre].subresourceRange.levelCount = 1u;
        pre_barriers[nb_pre].subresourceRange.baseArrayLayer = dec->separate_ref_imgs ? 0u : i;
        pre_barriers[nb_pre].subresourceRange.layerCount = 1u;
        nb_pre++;
        dpb_to_layout[i] = 1u;
    }

    if (nb_pre > 0u) {
        VkDependencyInfo dep = {0};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = nb_pre;
        dep.pImageMemoryBarriers = pre_barriers;
        dec->p.cmd_barrier2(cb, &dep);
    }

    /* Build DPB reference slot arrays for BeginVideoCoding and DecodeVideo. */
    VkVideoPictureResourceInfoKHR dpb_res[HYD_VKVID_MAX_DPB_SLOTS];
    VkVideoReferenceSlotInfoKHR begin_slots[HYD_VKVID_MAX_DPB_SLOTS];
    VkVideoReferenceSlotInfoKHR dec_ref_slots[HYD_VKVID_MAX_DPB_SLOTS];
    VkVideoDecodeH264DpbSlotInfoKHR h264_dpb_info[HYD_VKVID_MAX_DPB_SLOTS];
    VkVideoDecodeH265DpbSlotInfoKHR h265_dpb_info[HYD_VKVID_MAX_DPB_SLOTS];
    StdVideoDecodeH264ReferenceInfo setup_h264_ri = {0};
    StdVideoDecodeH265ReferenceInfo setup_h265_ri = {0};
    memset(dpb_res, 0, sizeof(dpb_res));
    memset(begin_slots, 0, sizeof(begin_slots));
    memset(dec_ref_slots, 0, sizeof(dec_ref_slots));
    memset(h264_dpb_info, 0, sizeof(h264_dpb_info));
    memset(h265_dpb_info, 0, sizeof(h265_dpb_info));

    uint32_t nb_begin = 0u;
    uint32_t nb_refs = 0u;
    for (uint32_t i = 0u; i < dec->dpb_count; i++) {
        if (!ref_valid[i]) continue;
        hyd_vkvid_fill_picture_resource(&dpb_res[i], raw_coded_w, raw_coded_h, dec->dpb_views[i]);

        const void *slot_pnext = NULL;
        if (dec->codec_id == HYD_CODEC_H264) {
            const StdVideoDecodeH264ReferenceInfo *ri =
                &((const StdVideoDecodeH264ReferenceInfo *)codec_dpb_infos)[i];
            h264_dpb_info[i].sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR;
            h264_dpb_info[i].pStdReferenceInfo = ri;
            slot_pnext = &h264_dpb_info[i];
        } else {
            const StdVideoDecodeH265ReferenceInfo *ri =
                &((const StdVideoDecodeH265ReferenceInfo *)codec_dpb_infos)[i];
            h265_dpb_info[i].sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR;
            h265_dpb_info[i].pStdReferenceInfo = ri;
            slot_pnext = &h265_dpb_info[i];
        }

        begin_slots[nb_begin].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        begin_slots[nb_begin].pNext = slot_pnext;
        begin_slots[nb_begin].slotIndex = (int32_t)i;
        begin_slots[nb_begin].pPictureResource = &dpb_res[i];
        nb_begin++;

        dec_ref_slots[nb_refs].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        dec_ref_slots[nb_refs].pNext = slot_pnext;
        dec_ref_slots[nb_refs].slotIndex = (int32_t)i;
        dec_ref_slots[nb_refs].pPictureResource = &dpb_res[i];
        nb_refs++;
    }

    VkVideoReferenceSlotInfoKHR setup_ref = {0};
    const VkVideoReferenceSlotInfoKHR *p_setup_ref = NULL;
    if (have_setup_slot) {
        hyd_vkvid_fill_picture_resource(
            &dpb_res[setup_slot], raw_coded_w, raw_coded_h, dec->dpb_views[setup_slot]);

        const void *setup_pnext = NULL;
        if (dec->codec_id == HYD_CODEC_H264) {
            const StdVideoDecodeH264PictureInfo *pi = (const StdVideoDecodeH264PictureInfo *)codec_pic_info;
            setup_h264_ri.flags.top_field_flag = 0u;
            setup_h264_ri.flags.bottom_field_flag = 0u;
            setup_h264_ri.flags.used_for_long_term_reference = 0u;
            setup_h264_ri.flags.is_non_existing = 0u;
            setup_h264_ri.FrameNum = pi->frame_num;
            setup_h264_ri.PicOrderCnt[0] = pi->PicOrderCnt[0];
            setup_h264_ri.PicOrderCnt[1] = pi->PicOrderCnt[1];
            h264_dpb_info[setup_slot].sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_DPB_SLOT_INFO_KHR;
            h264_dpb_info[setup_slot].pStdReferenceInfo = &setup_h264_ri;
            setup_pnext = &h264_dpb_info[setup_slot];
        } else {
            const StdVideoDecodeH265PictureInfo *pi = (const StdVideoDecodeH265PictureInfo *)codec_pic_info;
            setup_h265_ri.flags.used_for_long_term_reference = 0u;
            setup_h265_ri.flags.unused_for_reference = is_reference ? 0u : 1u;
            setup_h265_ri.PicOrderCntVal = pi->PicOrderCntVal;
            h265_dpb_info[setup_slot].sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_DPB_SLOT_INFO_KHR;
            h265_dpb_info[setup_slot].pStdReferenceInfo = &setup_h265_ri;
            setup_pnext = &h265_dpb_info[setup_slot];
        }

        /* Inactive slot in BeginVideoCoding, activated by pSetupReferenceSlot. */
        begin_slots[nb_begin].sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        begin_slots[nb_begin].pNext = NULL;
        begin_slots[nb_begin].slotIndex = -1;
        begin_slots[nb_begin].pPictureResource = &dpb_res[setup_slot];
        nb_begin++;

        setup_ref.sType = VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR;
        setup_ref.pNext = setup_pnext;
        setup_ref.slotIndex = setup_slot;
        setup_ref.pPictureResource = &dpb_res[setup_slot];
        p_setup_ref = &setup_ref;
    }

    VkVideoBeginCodingInfoKHR bci = {0};
    bci.sType = VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR;
    bci.videoSession = dec->session;
    bci.videoSessionParameters = dec->params;
    bci.referenceSlotCount = nb_begin;
    bci.pReferenceSlots = nb_begin > 0u ? begin_slots : NULL;
    dec->p.cmd_begin_coding(cb, &bci);

    if (dec->need_reset) {
        VkVideoCodingControlInfoKHR cci = {0};
        cci.sType = VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR;
        cci.flags = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR;
        dec->p.cmd_control_coding(cb, &cci);
        dec->need_reset = 0;
    }

    VkVideoDecodeInfoKHR di = {0};
    di.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR;
    di.srcBuffer = dec->bs_buf[out_slot];
    di.srcBufferOffset = 0u;
    di.srcBufferRange = (VkDeviceSize)range;
    hyd_vkvid_fill_picture_resource(&di.dstPictureResource, raw_coded_w, raw_coded_h, dst_view);
    di.pSetupReferenceSlot = p_setup_ref;
    di.referenceSlotCount = nb_refs;
    di.pReferenceSlots = nb_refs > 0u ? dec_ref_slots : NULL;

    VkVideoDecodeH264PictureInfoKHR h264_pi = {0};
    VkVideoDecodeH265PictureInfoKHR h265_pi = {0};
    if (dec->codec_id == HYD_CODEC_H264) {
        h264_pi.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H264_PICTURE_INFO_KHR;
        h264_pi.pStdPictureInfo = (const StdVideoDecodeH264PictureInfo *)codec_pic_info;
        h264_pi.sliceCount = (uint32_t)slice_count;
        h264_pi.pSliceOffsets = slice_offsets;
        di.pNext = &h264_pi;
    } else {
        h265_pi.sType = VK_STRUCTURE_TYPE_VIDEO_DECODE_H265_PICTURE_INFO_KHR;
        h265_pi.pStdPictureInfo = (const StdVideoDecodeH265PictureInfo *)codec_pic_info;
        h265_pi.sliceSegmentCount = (uint32_t)slice_count;
        h265_pi.pSliceSegmentOffsets = slice_offsets;
        di.pNext = &h265_pi;
    }
    dec->p.cmd_decode(cb, &di);

    VkVideoEndCodingInfoKHR eci = {0};
    eci.sType = VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR;
    dec->p.cmd_end_coding(cb, &eci);

    /* Transition output image to TRANSFER_SRC_OPTIMAL for graphics queue copy/readback. */
    VkImageMemoryBarrier2 post = {0};
    post.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    post.srcStageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    post.srcAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
    post.dstStageMask = VK_PIPELINE_STAGE_2_NONE;
    post.dstAccessMask = VK_ACCESS_2_NONE;
    post.oldLayout = dec->distinct_dpb
        ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR
        : VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
    post.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    post.image = dst_img;
    post.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    post.subresourceRange.levelCount = 1u;
    post.subresourceRange.baseArrayLayer = dst_layer;
    post.subresourceRange.layerCount = 1u;
    VkDependencyInfo post_dep = {0};
    post_dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    post_dep.imageMemoryBarrierCount = 1u;
    post_dep.pImageMemoryBarriers = &post;
    dec->p.cmd_barrier2(cb, &post_dep);

    if (dec->p.end_cmd_buf(cb) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }

    /* Wait on graphics queue completion before reusing/transitioning the output slot or DPB slot. */
    uint64_t wait_present = dec->out_present_wait_val[out_slot];
    if (!dec->distinct_dpb) {
        if (have_setup_slot && dec->dpb_present_wait_val[setup_slot] > wait_present) {
            wait_present = dec->dpb_present_wait_val[setup_slot];
        }
        for (uint32_t i = 0u; i < dec->dpb_count; i++) {
            if (ref_valid[i] &&
                dec->dpb_layouts[i] == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL &&
                dec->dpb_present_wait_val[i] > wait_present) {
                wait_present = dec->dpb_present_wait_val[i];
            }
        }
    }
    VkSemaphore wait_sems[1] = { dec->present_sem };
    uint64_t wait_vals[1] = { wait_present };
    VkPipelineStageFlags wait_stages[1] = { VK_PIPELINE_STAGE_ALL_COMMANDS_BIT };
    uint32_t nb_wait = wait_present > 0u ? 1u : 0u;

    uint64_t next_dec_val = dec->decode_sem_val + 1u;
    VkSemaphore sig_sems[1] = { dec->decode_sem };
    uint64_t sig_vals[1] = { next_dec_val };

    VkTimelineSemaphoreSubmitInfo tl = {0};
    tl.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tl.waitSemaphoreValueCount = nb_wait;
    tl.pWaitSemaphoreValues = nb_wait ? wait_vals : NULL;
    tl.signalSemaphoreValueCount = 1u;
    tl.pSignalSemaphoreValues = sig_vals;

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tl;
    si.waitSemaphoreCount = nb_wait;
    si.pWaitSemaphores = nb_wait ? wait_sems : NULL;
    si.pWaitDstStageMask = nb_wait ? wait_stages : NULL;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &cb;
    si.signalSemaphoreCount = 1u;
    si.pSignalSemaphores = sig_sems;

    if (dec->host.lock_q) dec->host.lock_q(dec->host.video_family);
    VkResult sr = dec->p.queue_submit(dec->host.video_queue, 1u, &si, dec->vid_fence[out_slot]);
    if (dec->host.unlock_q) dec->host.unlock_q(dec->host.video_family);
    if (sr != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }

    for (uint32_t i = 0u; i < dec->dpb_count; i++) {
        if (dpb_to_layout[i]) {
            dec->dpb_layouts[i] = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
        }
    }
    if (dec->distinct_dpb) {
        dec->out_layouts[out_slot] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    } else {
        dec->dpb_layouts[setup_slot] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        dec->out_dpb_slot_map[out_slot] = setup_slot;
    }

    dec->vid_fence_submitted[out_slot] = 1;
    dec->decode_sem_val = next_dec_val;
    dec->latest_out_slot = out_slot;
    dec->latest_decode_val = next_dec_val;
    dec->next_out_slot = (out_slot + 1u) % HYD_VKVID_OUT_RING;
    return HYD_VKVID_OK;
}

static int hyd_vkvid_decode_h264(
    HydVkVidDecoder *dec,
    const HydVkNalSlice *nals,
    size_t nal_count,
    HydVkVidFrameInfo *out_info) {
    HydVkNalSlice slices[HYD_VKVID_MAX_SLICES];
    size_t slice_count = 0u;
    HydH264SliceHeader first_sh;
    int have_first_sh = 0;

    for (size_t i = 0u; i < nal_count; i++) {
        const HydVkNalSlice *n = &nals[i];
        if (n->len == 0u) continue;
        uint8_t nal_hdr = n->data[0];
        if ((nal_hdr & 0x80u) != 0u) {
            return HYD_VKVID_ERR; /* forbidden_zero_bit set */
        }
        uint8_t nal_type = (uint8_t)(nal_hdr & 0x1fu);

        if (nal_type == 7u) { /* SPS */
            int rc = hyd_vkvid_ensure_rbsp_scratch(dec, n->len);
            if (rc != HYD_VKVID_OK) return rc;
            size_t rbsp_len = 0u;
            rc = hyd_vkvid_nal_to_rbsp(n->data, n->len, dec->rbsp_scratch, dec->rbsp_scratch_cap, &rbsp_len);
            if (rc != HYD_VKVID_OK) return rc;
            HydH264SpsSlot sps;
            rc = hyd_h264_parse_sps(dec->rbsp_scratch, rbsp_len, &sps);
            if (rc != HYD_VKVID_OK) return rc;
            uint32_t id = sps.std.seq_parameter_set_id;
            dec->h264.sps[id] = sps;
            hyd_h264_sps_refresh_ptrs(&dec->h264.sps[id]);
            dec->params_revision++;
            dec->h264.sps[id].revision = dec->params_revision;
        } else if (nal_type == 8u) { /* PPS */
            int rc = hyd_vkvid_ensure_rbsp_scratch(dec, n->len);
            if (rc != HYD_VKVID_OK) return rc;
            size_t rbsp_len = 0u;
            rc = hyd_vkvid_nal_to_rbsp(n->data, n->len, dec->rbsp_scratch, dec->rbsp_scratch_cap, &rbsp_len);
            if (rc != HYD_VKVID_OK) return rc;
            HydH264PpsSlot pps;
            rc = hyd_h264_parse_pps(dec->rbsp_scratch, rbsp_len, &pps);
            if (rc != HYD_VKVID_OK) return rc;
            uint32_t id = pps.std.pic_parameter_set_id;
            dec->h264.pps[id] = pps;
            hyd_h264_pps_refresh_ptrs(&dec->h264.pps[id]);
            dec->params_revision++;
            dec->h264.pps[id].revision = dec->params_revision;
        } else if (nal_type == 1u || nal_type == 5u) { /* Non-IDR / IDR slice */
            int rc = hyd_vkvid_ensure_rbsp_scratch(dec, n->len);
            if (rc != HYD_VKVID_OK) return rc;
            /* Only need header prefix for slice header parsing. */
            size_t hdr_len = n->len < 1024u ? n->len : 1024u;
            size_t rbsp_len = 0u;
            rc = hyd_vkvid_nal_to_rbsp(n->data, hdr_len, dec->rbsp_scratch, dec->rbsp_scratch_cap, &rbsp_len);
            if (rc != HYD_VKVID_OK) return rc;
            HydH264SliceHeader sh;
            rc = hyd_h264_parse_slice_header(&dec->h264, nal_hdr, dec->rbsp_scratch, rbsp_len, &sh);
            if (rc != HYD_VKVID_OK) return rc;
            if (sh.redundant_pic_cnt > 0u) {
                continue;
            }
            if (!have_first_sh) {
                first_sh = sh;
                have_first_sh = 1;
            }
            if (slice_count >= HYD_VKVID_MAX_SLICES) {
                return HYD_VKVID_ERR;
            }
            slices[slice_count++] = *n;
        }
        /* Ignore AUD(9), SEI(6), filler(12), SPS_ext(13), etc. */
    }

    if (!have_first_sh || slice_count == 0u) {
        return HYD_VKVID_OK;
    }

    HydH264SpsSlot *sps = &dec->h264.sps[first_sh.sps_id];
    int rc = hyd_vkvid_ensure_session(
        dec, (uint32_t)sps->std.profile_idc, sps->coded_w, sps->coded_h, sps->std.max_num_ref_frames);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }
    rc = hyd_vkvid_sync_params(dec);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    int32_t top_poc = 0, bot_poc = 0, poc_msb = 0, fno = 0;
    hyd_h264_compute_poc(&dec->h264, sps, &first_sh, &top_poc, &bot_poc, &poc_msb, &fno);

    int32_t setup_slot = 0;
    StdVideoDecodeH264PictureInfo pic_info;
    StdVideoDecodeH264ReferenceInfo ref_infos[HYD_VKVID_MAX_DPB_SLOTS];
    uint8_t ref_valid[HYD_VKVID_MAX_DPB_SLOTS];
    rc = hyd_h264_begin_picture(&dec->h264, &first_sh, &setup_slot, &pic_info, ref_infos, ref_valid);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    rc = hyd_vkvid_submit_decode(
        dec, dec->next_out_slot, slices, slice_count,
        sps->coded_w, sps->coded_h, setup_slot,
        first_sh.nal_ref_idc != 0u ? 1 : 0,
        &pic_info, ref_infos, ref_valid);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    hyd_h264_finish_picture(&dec->h264, &first_sh, setup_slot, top_poc, bot_poc, poc_msb, fno);

    dec->frame_index++;
    dec->has_frame = 1;
    dec->latest_info.coded_w = sps->coded_w;
    dec->latest_info.coded_h = sps->coded_h;
    dec->latest_info.crop_x = sps->crop_x;
    dec->latest_info.crop_y = sps->crop_y;
    dec->latest_info.disp_w = sps->disp_w;
    dec->latest_info.disp_h = sps->disp_h;
    dec->latest_info.full_range = sps->full_range;
    dec->latest_info.bt709 = sps->bt709;
    dec->latest_info.frame_index = dec->frame_index;
    if (out_info != NULL) {
        *out_info = dec->latest_info;
    }
    return HYD_VKVID_FRAME;
}

static int hyd_vkvid_decode_h265(
    HydVkVidDecoder *dec,
    const HydVkNalSlice *nals,
    size_t nal_count,
    HydVkVidFrameInfo *out_info) {
    HydVkNalSlice slices[HYD_VKVID_MAX_SLICES];
    size_t slice_count = 0u;
    HydH265SliceHeader first_sh;
    int have_first_sh = 0;

    for (size_t i = 0u; i < nal_count; i++) {
        const HydVkNalSlice *n = &nals[i];
        if (n->len < 2u) continue;
        uint8_t b0 = n->data[0];
        uint8_t b1 = n->data[1];
        if ((b0 & 0x80u) != 0u) {
            return HYD_VKVID_ERR;
        }
        uint8_t nal_type = (uint8_t)((b0 >> 1) & 0x3fu);
        uint8_t layer_id = (uint8_t)(((b0 & 1u) << 5) | ((b1 >> 3) & 0x1fu));
        if (layer_id != 0u) {
            continue;
        }

        if (nal_type == 32u) { /* VPS */
            int rc = hyd_vkvid_ensure_rbsp_scratch(dec, n->len);
            if (rc != HYD_VKVID_OK) return rc;
            size_t rbsp_len = 0u;
            rc = hyd_vkvid_nal_to_rbsp(n->data, n->len, dec->rbsp_scratch, dec->rbsp_scratch_cap, &rbsp_len);
            if (rc != HYD_VKVID_OK) return rc;
            HydH265VpsSlot vps;
            rc = hyd_h265_parse_vps(dec->rbsp_scratch, rbsp_len, &vps);
            if (rc != HYD_VKVID_OK) return rc;
            uint32_t id = vps.std.vps_video_parameter_set_id;
            dec->h265.vps[id] = vps;
            hyd_h265_vps_refresh_ptrs(&dec->h265.vps[id]);
            dec->params_revision++;
            dec->h265.vps[id].revision = dec->params_revision;
        } else if (nal_type == 33u) { /* SPS */
            int rc = hyd_vkvid_ensure_rbsp_scratch(dec, n->len);
            if (rc != HYD_VKVID_OK) return rc;
            size_t rbsp_len = 0u;
            rc = hyd_vkvid_nal_to_rbsp(n->data, n->len, dec->rbsp_scratch, dec->rbsp_scratch_cap, &rbsp_len);
            if (rc != HYD_VKVID_OK) return rc;
            HydH265SpsSlot sps;
            rc = hyd_h265_parse_sps(dec->rbsp_scratch, rbsp_len, &sps);
            if (rc != HYD_VKVID_OK) return rc;
            uint32_t id = sps.std.sps_seq_parameter_set_id;
            dec->h265.sps[id] = sps;
            hyd_h265_sps_refresh_ptrs(&dec->h265.sps[id]);
            dec->params_revision++;
            dec->h265.sps[id].revision = dec->params_revision;
        } else if (nal_type == 34u) { /* PPS */
            int rc = hyd_vkvid_ensure_rbsp_scratch(dec, n->len);
            if (rc != HYD_VKVID_OK) return rc;
            size_t rbsp_len = 0u;
            rc = hyd_vkvid_nal_to_rbsp(n->data, n->len, dec->rbsp_scratch, dec->rbsp_scratch_cap, &rbsp_len);
            if (rc != HYD_VKVID_OK) return rc;
            HydH265PpsSlot pps;
            rc = hyd_h265_parse_pps(dec->rbsp_scratch, rbsp_len, &pps);
            if (rc != HYD_VKVID_OK) return rc;
            uint32_t id = pps.std.pps_pic_parameter_set_id;
            dec->h265.pps[id] = pps;
            hyd_h265_pps_refresh_ptrs(&dec->h265.pps[id]);
            dec->params_revision++;
            dec->h265.pps[id].revision = dec->params_revision;
        } else if (nal_type <= 9u || (nal_type >= 16u && nal_type <= 21u)) {
            int rc = hyd_vkvid_ensure_rbsp_scratch(dec, n->len);
            if (rc != HYD_VKVID_OK) return rc;
            size_t hdr_len = n->len < 1024u ? n->len : 1024u;
            size_t rbsp_len = 0u;
            rc = hyd_vkvid_nal_to_rbsp(n->data, hdr_len, dec->rbsp_scratch, dec->rbsp_scratch_cap, &rbsp_len);
            if (rc != HYD_VKVID_OK) return rc;
            HydH265SliceHeader sh;
            rc = hyd_h265_parse_slice_header(&dec->h265, b0, b1, dec->rbsp_scratch, rbsp_len, &sh);
            if (rc != HYD_VKVID_OK) return rc;
            if (!have_first_sh) {
                first_sh = sh;
                have_first_sh = 1;
            }
            if (slice_count >= HYD_VKVID_MAX_SLICES) {
                return HYD_VKVID_ERR;
            }
            slices[slice_count++] = *n;
        }
    }

    if (!have_first_sh || slice_count == 0u) {
        return HYD_VKVID_OK;
    }

    HydH265SpsSlot *sps = &dec->h265.sps[first_sh.sps_id];
    uint32_t max_sub = sps->std.sps_max_sub_layers_minus1;
    uint32_t min_refs = (uint32_t)sps->dpb_mgr.max_dec_pic_buffering_minus1[max_sub] + 1u;
    int rc = hyd_vkvid_ensure_session(
        dec, (uint32_t)sps->ptl.general_profile_idc, sps->coded_w, sps->coded_h, min_refs);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }
    rc = hyd_vkvid_sync_params(dec);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    int32_t setup_slot = 0, poc_msb = 0;
    StdVideoDecodeH265PictureInfo pic_info;
    StdVideoDecodeH265ReferenceInfo ref_infos[HYD_VKVID_MAX_DPB_SLOTS];
    uint8_t ref_valid[HYD_VKVID_MAX_DPB_SLOTS];
    rc = hyd_h265_begin_picture(&dec->h265, &first_sh, &setup_slot, &poc_msb, &pic_info, ref_infos, ref_valid);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    rc = hyd_vkvid_submit_decode(
        dec, dec->next_out_slot, slices, slice_count,
        sps->coded_w, sps->coded_h, setup_slot,
        first_sh.is_reference,
        &pic_info, ref_infos, ref_valid);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    hyd_h265_finish_picture(&dec->h265, &first_sh, setup_slot, pic_info.PicOrderCntVal, poc_msb);

    dec->frame_index++;
    dec->has_frame = 1;
    dec->latest_info.coded_w = sps->coded_w;
    dec->latest_info.coded_h = sps->coded_h;
    dec->latest_info.crop_x = sps->crop_x;
    dec->latest_info.crop_y = sps->crop_y;
    dec->latest_info.disp_w = sps->disp_w;
    dec->latest_info.disp_h = sps->disp_h;
    dec->latest_info.full_range = sps->full_range;
    dec->latest_info.bt709 = sps->bt709;
    dec->latest_info.frame_index = dec->frame_index;
    if (out_info != NULL) {
        *out_info = dec->latest_info;
    }
    return HYD_VKVID_FRAME;
}

int hyd_vkvid_decode_packet(
    HydVkVidDecoder *dec,
    const uint8_t *data,
    size_t len,
    int64_t pts_us,
    int32_t is_config,
    HydVkVidFrameInfo *out_info) {
    (void)pts_us;
    (void)is_config;
    if (dec == NULL || (data == NULL && len > 0u)) {
        return HYD_VKVID_ERR;
    }
    if (len == 0u) {
        return HYD_VKVID_OK;
    }
    HydVkNalSlice nals[HYD_VKVID_MAX_SLICES + 16u];
    size_t nal_count = 0u;
    int rc = hyd_vkvid_split_annexb(data, len, nals, HYD_VKVID_MAX_SLICES + 16u, &nal_count);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }
    if (nal_count == 0u) {
        return HYD_VKVID_OK;
    }
    if (dec->codec_id == HYD_CODEC_H264) {
        return hyd_vkvid_decode_h264(dec, nals, nal_count, out_info);
    }
    return hyd_vkvid_decode_h265(dec, nals, nal_count, out_info);
}

int hyd_vkvid_get_latest_image(HydVkVidDecoder *dec, HydVkVidOutputImage *out_img) {
    if (dec == NULL || out_img == NULL || !dec->has_frame || !dec->session_ready) {
        return HYD_VKVID_ERR;
    }
    memset(out_img, 0, sizeof(*out_img));
    uint32_t slot = dec->latest_out_slot;
    VkImage img = VK_NULL_HANDLE;
    uint32_t array_layer = 0u;
    if (dec->distinct_dpb) {
        img = dec->out_imgs[slot];
    } else {
        int dpb_idx = dec->out_dpb_slot_map[slot];
        if (dpb_idx < 0 || (uint32_t)dpb_idx >= dec->dpb_count) {
            return HYD_VKVID_ERR;
        }
        img = dec->separate_ref_imgs ? dec->dpb_imgs[dpb_idx] : dec->dpb_imgs[0];
        array_layer = hyd_vkvid_output_array_layer(dec->distinct_dpb, dec->separate_ref_imgs, (uint32_t)dpb_idx);
    }
    if (img == VK_NULL_HANDLE) {
        return HYD_VKVID_ERR;
    }
    out_img->image = img;
    out_img->out_slot = slot;
    out_img->array_layer = array_layer;
    out_img->coded_w = dec->latest_info.coded_w;
    out_img->coded_h = dec->latest_info.coded_h;
    out_img->crop_x = dec->latest_info.crop_x;
    out_img->crop_y = dec->latest_info.crop_y;
    out_img->disp_w = dec->latest_info.disp_w;
    out_img->disp_h = dec->latest_info.disp_h;
    out_img->full_range = dec->latest_info.full_range;
    out_img->bt709 = dec->latest_info.bt709;
    out_img->wait_sem = dec->decode_sem;
    out_img->wait_val = dec->latest_decode_val;
    out_img->signal_sem = dec->present_sem;
    out_img->signal_val = dec->present_sem_val + 1u;
    return HYD_VKVID_OK;
}

void hyd_vkvid_commit_present_signal(HydVkVidDecoder *dec, uint32_t out_slot, uint64_t signal_val) {
    if (dec == NULL || out_slot >= HYD_VKVID_OUT_RING) {
        return;
    }
    if (signal_val > dec->present_sem_val) {
        dec->present_sem_val = signal_val;
    }
    if (signal_val > dec->out_present_wait_val[out_slot]) {
        dec->out_present_wait_val[out_slot] = signal_val;
    }
    if (!dec->distinct_dpb) {
        int dpb_idx = dec->out_dpb_slot_map[out_slot];
        if (dpb_idx >= 0 && (uint32_t)dpb_idx < HYD_VKVID_MAX_DPB_SLOTS) {
            if (signal_val > dec->dpb_present_wait_val[dpb_idx]) {
                dec->dpb_present_wait_val[dpb_idx] = signal_val;
            }
        }
    }
}

static void hyd_vkvid_destroy_rb_buf(HydVkVidDecoder *dec) {
    if (dec->rb_map && dec->rb_mem != VK_NULL_HANDLE) {
        dec->p.unmap_memory(dec->host.dev, dec->rb_mem);
        dec->rb_map = NULL;
    }
    if (dec->rb_buf != VK_NULL_HANDLE) {
        dec->p.destroy_buffer(dec->host.dev, dec->rb_buf, NULL);
        dec->rb_buf = VK_NULL_HANDLE;
    }
    if (dec->rb_mem != VK_NULL_HANDLE) {
        dec->p.free_memory(dec->host.dev, dec->rb_mem, NULL);
        dec->rb_mem = VK_NULL_HANDLE;
    }
    dec->rb_cap = 0u;
}

static int hyd_vkvid_ensure_rb_buf(HydVkVidDecoder *dec, size_t need_bytes) {
    if (need_bytes <= dec->rb_cap && dec->rb_buf != VK_NULL_HANDLE) {
        return HYD_VKVID_OK;
    }
    if (dec->rb_fence_submitted && dec->rb_fence != VK_NULL_HANDLE) {
        if (dec->p.wait_for_fences(dec->host.dev, 1u, &dec->rb_fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        if (dec->p.reset_fences(dec->host.dev, 1u, &dec->rb_fence) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        dec->rb_fence_submitted = 0;
    }
    hyd_vkvid_destroy_rb_buf(dec);
    VkBufferCreateInfo bci = {0};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = (VkDeviceSize)need_bytes;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (dec->p.create_buffer(dec->host.dev, &bci, NULL, &dec->rb_buf) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }
    VkMemoryRequirements mr = {0};
    dec->p.get_buffer_mem_reqs(dec->host.dev, dec->rb_buf, &mr);
    uint32_t mt = hyd_vkvid_find_mem_type(
        &dec->host.mem_props, mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        hyd_vkvid_destroy_rb_buf(dec);
        return HYD_VKVID_ERR;
    }
    VkMemoryAllocateInfo mai = {0};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mt;
    if (dec->p.allocate_memory(dec->host.dev, &mai, NULL, &dec->rb_mem) != VK_SUCCESS ||
        dec->p.bind_buffer_memory(dec->host.dev, dec->rb_buf, dec->rb_mem, 0u) != VK_SUCCESS) {
        hyd_vkvid_destroy_rb_buf(dec);
        return HYD_VKVID_NOMEM;
    }
    void *mapped = NULL;
    if (dec->p.map_memory(dec->host.dev, dec->rb_mem, 0u, (VkDeviceSize)need_bytes, 0u, &mapped) != VK_SUCCESS) {
        hyd_vkvid_destroy_rb_buf(dec);
        return HYD_VKVID_ERR;
    }
    dec->rb_map = (uint8_t *)mapped;
    dec->rb_cap = need_bytes;
    return HYD_VKVID_OK;
}

int hyd_vkvid_readback_nv12(
    HydVkVidDecoder *dec,
    uint8_t *dst,
    size_t dst_cap,
    HydVkVidFrameInfo *out_info) {
    if (dec == NULL || !dec->has_frame || !dec->session_ready) {
        return HYD_VKVID_ERR;
    }
    uint32_t w = dec->latest_info.disp_w;
    uint32_t h = dec->latest_info.disp_h;
    if (w == 0u || h == 0u || w > HYD_VKVID_MAX_DIM || h > HYD_VKVID_MAX_DIM) {
        return HYD_VKVID_ERR;
    }
    uint32_t cw = (w + 1u) / 2u;
    uint32_t ch = (h + 1u) / 2u;
    size_t y_bytes = (size_t)w * (size_t)h;
    size_t uv_bytes = (size_t)cw * 2u * (size_t)ch;
    if (y_bytes > SIZE_MAX - uv_bytes) {
        return HYD_VKVID_ERR;
    }
    size_t total = y_bytes + uv_bytes;
    if (out_info != NULL) {
        *out_info = dec->latest_info;
    }
    if (dst == NULL || dst_cap < total) {
        return HYD_VKVID_NOMEM;
    }

    if (dec->rb_fence_submitted && dec->rb_fence != VK_NULL_HANDLE) {
        if (dec->p.wait_for_fences(dec->host.dev, 1u, &dec->rb_fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        if (dec->p.reset_fences(dec->host.dev, 1u, &dec->rb_fence) != VK_SUCCESS) {
            return HYD_VKVID_ERR;
        }
        dec->rb_fence_submitted = 0;
    }

    int rc = hyd_vkvid_ensure_rb_buf(dec, total);
    if (rc != HYD_VKVID_OK) {
        return rc;
    }

    uint32_t slot = dec->latest_out_slot;
    VkImage src_img = VK_NULL_HANDLE;
    uint32_t src_layer = 0u;
    if (dec->distinct_dpb) {
        src_img = dec->out_imgs[slot];
    } else {
        int dpb_idx = dec->out_dpb_slot_map[slot];
        if (dpb_idx < 0 || (uint32_t)dpb_idx >= dec->dpb_count) {
            return HYD_VKVID_ERR;
        }
        src_img = dec->separate_ref_imgs ? dec->dpb_imgs[dpb_idx] : dec->dpb_imgs[0];
        src_layer = dec->separate_ref_imgs ? 0u : (uint32_t)dpb_idx;
    }

    /* Copy cropped Y and UV planes using even origin offsets (safe for 4:2:0). */
    uint32_t ox = dec->latest_info.crop_x & ~1u;
    uint32_t oy = dec->latest_info.crop_y & ~1u;
    uint32_t copy_w = w;
    uint32_t copy_h = h;
    if (ox + copy_w > dec->latest_info.coded_w) copy_w = dec->latest_info.coded_w - ox;
    if (oy + copy_h > dec->latest_info.coded_h) copy_h = dec->latest_info.coded_h - oy;
    uint32_t copy_cw = copy_w / 2u;
    uint32_t copy_ch = copy_h / 2u;
    if (copy_cw == 0u || copy_ch == 0u) {
        return HYD_VKVID_ERR;
    }

    dec->p.reset_cmd_buf(dec->rb_cb, 0u);
    VkCommandBufferBeginInfo bi = {0};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (dec->p.begin_cmd_buf(dec->rb_cb, &bi) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }

    VkBufferImageCopy regions[2];
    memset(regions, 0, sizeof(regions));
    regions[0].bufferOffset = 0u;
    regions[0].bufferRowLength = w;
    regions[0].bufferImageHeight = h;
    regions[0].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    regions[0].imageSubresource.baseArrayLayer = src_layer;
    regions[0].imageSubresource.layerCount = 1u;
    regions[0].imageOffset.x = (int32_t)ox;
    regions[0].imageOffset.y = (int32_t)oy;
    regions[0].imageExtent.width = copy_w;
    regions[0].imageExtent.height = copy_h;
    regions[0].imageExtent.depth = 1u;

    regions[1].bufferOffset = (VkDeviceSize)y_bytes;
    regions[1].bufferRowLength = cw;
    regions[1].bufferImageHeight = ch;
    regions[1].imageSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    regions[1].imageSubresource.baseArrayLayer = src_layer;
    regions[1].imageSubresource.layerCount = 1u;
    regions[1].imageOffset.x = (int32_t)(ox / 2u);
    regions[1].imageOffset.y = (int32_t)(oy / 2u);
    regions[1].imageExtent.width = copy_cw;
    regions[1].imageExtent.height = copy_ch;
    regions[1].imageExtent.depth = 1u;

    dec->p.cmd_copy_img_to_buf(
        dec->rb_cb, src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dec->rb_buf, 2u, regions);

    /* Ensure GPU transfer writes are visible to host before fence wait completes. */
    VkMemoryBarrier2 host_mb = {0};
    host_mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    host_mb.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    host_mb.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    host_mb.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    host_mb.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT;
    VkDependencyInfo dep = {0};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.memoryBarrierCount = 1u;
    dep.pMemoryBarriers = &host_mb;
    dec->p.cmd_barrier2(dec->rb_cb, &dep);

    if (dec->p.end_cmd_buf(dec->rb_cb) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }

    if (dec->p.reset_fences(dec->host.dev, 1u, &dec->rb_fence) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }

    VkSemaphore wait_sems[1] = { dec->decode_sem };
    uint64_t wait_vals[1] = { dec->latest_decode_val };
    VkPipelineStageFlags wait_stages[1] = { VK_PIPELINE_STAGE_TRANSFER_BIT };

    VkTimelineSemaphoreSubmitInfo tl = {0};
    tl.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
    tl.waitSemaphoreValueCount = 1u;
    tl.pWaitSemaphoreValues = wait_vals;

    VkSubmitInfo si = {0};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.pNext = &tl;
    si.waitSemaphoreCount = 1u;
    si.pWaitSemaphores = wait_sems;
    si.pWaitDstStageMask = wait_stages;
    si.commandBufferCount = 1u;
    si.pCommandBuffers = &dec->rb_cb;

    if (dec->host.lock_q) dec->host.lock_q(dec->host.gfx_family);
    VkResult sr = dec->p.queue_submit(dec->host.gfx_queue, 1u, &si, dec->rb_fence);
    if (dec->host.unlock_q) dec->host.unlock_q(dec->host.gfx_family);
    if (sr != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }
    dec->rb_fence_submitted = 1;
    if (dec->p.wait_for_fences(dec->host.dev, 1u, &dec->rb_fence, VK_TRUE, 1000000000ull) != VK_SUCCESS) {
        return HYD_VKVID_ERR;
    }
    dec->rb_fence_submitted = 0;
    memcpy(dst, dec->rb_map, total);
    return HYD_VKVID_OK;
}

int hyd_vkvid_get_frame_info(const HydVkVidDecoder *dec, HydVkVidFrameInfo *out_info) {
    if (dec == NULL || out_info == NULL || !dec->has_frame) {
        return HYD_VKVID_ERR;
    }
    *out_info = dec->latest_info;
    return HYD_VKVID_OK;
}

int hyd_vkvid_reset(HydVkVidDecoder *dec) {
    if (dec == NULL) {
        return HYD_VKVID_ERR;
    }
    if (hyd_vkvid_wait_all_gpu(dec) != HYD_VKVID_OK) {
        dec->has_frame = 0;
        return HYD_VKVID_ERR;
    }
    hyd_h264_parser_reset_dpb(&dec->h264);
    hyd_h265_parser_reset_dpb(&dec->h265);
    dec->need_reset = 1;
    dec->has_frame = 0;
    return HYD_VKVID_OK;
}

int hyd_vkvid_close(HydVkVidDecoder *dec) {
    if (dec == NULL) {
        return HYD_VKVID_OK;
    }
    int gpu_idle = 1;
    if (dec->host.dev != VK_NULL_HANDLE) {
        if (hyd_vkvid_wait_all_gpu(dec) != HYD_VKVID_OK) {
            gpu_idle = 0;
            fprintf(stderr,
                    "[hyd_vkvid] warning: GPU completion unconfirmed on close; "
                    "skipping destruction of in-flight Vulkan resources\n");
        }
    }
    int destroyed_clean = 0;
    if (gpu_idle && hyd_vkvid_destroy_session_resources(dec) == HYD_VKVID_OK) {
        hyd_vkvid_destroy_rb_buf(dec);
        if (dec->host.dev != VK_NULL_HANDLE) {
            if (dec->rb_fence != VK_NULL_HANDLE) {
                dec->p.destroy_fence(dec->host.dev, dec->rb_fence, NULL);
                dec->rb_fence = VK_NULL_HANDLE;
            }
            if (dec->rb_pool != VK_NULL_HANDLE) {
                dec->p.destroy_cmd_pool(dec->host.dev, dec->rb_pool, NULL);
                dec->rb_pool = VK_NULL_HANDLE;
            }
            for (uint32_t i = 0u; i < HYD_VKVID_OUT_RING; i++) {
                if (dec->vid_fence[i] != VK_NULL_HANDLE) {
                    dec->p.destroy_fence(dec->host.dev, dec->vid_fence[i], NULL);
                    dec->vid_fence[i] = VK_NULL_HANDLE;
                }
            }
            if (dec->vid_pool != VK_NULL_HANDLE) {
                dec->p.destroy_cmd_pool(dec->host.dev, dec->vid_pool, NULL);
                dec->vid_pool = VK_NULL_HANDLE;
            }
            if (dec->decode_sem != VK_NULL_HANDLE) {
                dec->p.destroy_semaphore(dec->host.dev, dec->decode_sem, NULL);
                dec->decode_sem = VK_NULL_HANDLE;
            }
            if (dec->present_sem != VK_NULL_HANDLE) {
                dec->p.destroy_semaphore(dec->host.dev, dec->present_sem, NULL);
                dec->present_sem = VK_NULL_HANDLE;
            }
        }
        destroyed_clean = 1;
    }
    free(dec->rbsp_scratch);
    free(dec);
    return destroyed_clean ? HYD_VKVID_OK : HYD_VKVID_ERR;
}

#endif /* __linux__ */
