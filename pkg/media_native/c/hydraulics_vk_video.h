#ifndef HYDRAULICS_VK_VIDEO_H
#define HYDRAULICS_VK_VIDEO_H

#include <stddef.h>
#include <stdint.h>
#include "hydraulics_abi.h"

#if defined(__linux__)
#  ifndef VK_NO_PROTOTYPES
#    define VK_NO_PROTOTYPES
#  endif
#  include <vulkan/vulkan.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Return codes for direct Vulkan Video parser and decoder operations. */
#define HYD_VKVID_FRAME       1
#define HYD_VKVID_OK          0
#define HYD_VKVID_ERR        (-1)
#define HYD_VKVID_UNSUPPORTED (-2)
#define HYD_VKVID_NOMEM      (-3)

#define HYD_VKVID_MAX_DPB_SLOTS 17u
#define HYD_VKVID_MAX_H264_SPS  32u
#define HYD_VKVID_MAX_H264_PPS  256u
#define HYD_VKVID_MAX_H265_VPS  16u
#define HYD_VKVID_MAX_H265_SPS  16u
#define HYD_VKVID_MAX_H265_PPS  64u

/* -------------------------------------------------------------------------- */
/* Annex-B NAL scanner + emulation-prevention removal + bounds-checked reader */
/* -------------------------------------------------------------------------- */

typedef struct HydVkNalSlice {
    const uint8_t *data; /* Points past start code (at NAL header byte). */
    size_t len;          /* Length excluding start code and trailing zero pad. */
    size_t start_offset; /* Offset of start code in original Annex-B packet. */
} HydVkNalSlice;

typedef struct HydVkBitReader {
    const uint8_t *data;
    size_t size_bytes;
    size_t total_bits;
    size_t bit_pos;
    int overflow;
} HydVkBitReader;

void hyd_vkbr_init(HydVkBitReader *br, const uint8_t *data, size_t size_bytes);
uint32_t hyd_vkbr_read_bit(HydVkBitReader *br);
uint32_t hyd_vkbr_read_bits(HydVkBitReader *br, uint32_t n);
void hyd_vkbr_skip_bits(HydVkBitReader *br, size_t n);
uint32_t hyd_vkbr_read_ue(HydVkBitReader *br);
int32_t hyd_vkbr_read_se(HydVkBitReader *br);
int hyd_vkbr_more_rbsp_data(const HydVkBitReader *br);

/* Splits an Annex-B byte buffer into NAL slices (handles 3- and 4-byte start codes).
 * Returns HYD_VKVID_OK or HYD_VKVID_ERR if more than max_nals are encountered. */
int hyd_vkvid_split_annexb(
    const uint8_t *data,
    size_t len,
    HydVkNalSlice *out_nals,
    size_t max_nals,
    size_t *out_count);

/* Converts raw NAL payload (including NAL header) to RBSP by stripping 00 00 03.
 * dst must hold at least len bytes. Writes resulting byte count to *out_len. */
int hyd_vkvid_nal_to_rbsp(
    const uint8_t *src,
    size_t len,
    uint8_t *dst,
    size_t dst_cap,
    size_t *out_len);

#if defined(__linux__)

/* -------------------------------------------------------------------------- */
/* H.264 Bitstream Parser & DPB State Machine                                 */
/* -------------------------------------------------------------------------- */

typedef struct HydH264SpsSlot {
    int valid;
    uint32_t revision;
    uint8_t raw_profile_idc;
    uint8_t raw_level_idc;
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t disp_w;
    uint32_t disp_h;
    int full_range;
    int bt709;
    int has_scaling_lists;
    int has_vui;
    int has_hrd;
    int32_t offset_for_ref_frame[256];
    StdVideoH264ScalingLists scaling_lists;
    StdVideoH264HrdParameters hrd;
    StdVideoH264SequenceParameterSetVui vui;
    StdVideoH264SequenceParameterSet std;
} HydH264SpsSlot;

typedef struct HydH264PpsSlot {
    int valid;
    uint32_t revision;
    int has_scaling_lists;
    StdVideoH264ScalingLists scaling_lists;
    StdVideoH264PictureParameterSet std;
} HydH264PpsSlot;

typedef struct HydH264DpbSlot {
    int in_use;
    int is_long_term;
    int is_non_existing;
    uint32_t long_term_frame_idx;
    uint32_t frame_num;
    int32_t poc_top;
    int32_t poc_bot;
    uint64_t order_seq;
} HydH264DpbSlot;

typedef struct HydH264MmcoOp {
    uint32_t op;
    uint32_t diff_pic_num_minus1;
    uint32_t long_term_pic_num;
    uint32_t long_term_frame_idx;
    uint32_t max_long_term_frame_idx_plus1;
} HydH264MmcoOp;

typedef struct HydH264SliceHeader {
    uint8_t nal_ref_idc;
    uint8_t nal_unit_type;
    int idr_pic_flag;
    uint32_t first_mb_in_slice;
    uint32_t slice_type; /* StdVideoH264SliceType: 0=P, 1=B, 2=I */
    uint8_t sps_id;
    uint8_t pps_id;
    uint16_t frame_num;
    uint16_t idr_pic_id;
    uint32_t pic_order_cnt_lsb;
    int32_t delta_pic_order_cnt_bottom;
    int32_t delta_pic_order_cnt[2];
    uint32_t redundant_pic_cnt;
    int no_output_of_prior_pics_flag;
    int long_term_reference_flag;
    int adaptive_ref_pic_marking_mode_flag;
    HydH264MmcoOp mmco[64];
    uint32_t mmco_count;
} HydH264SliceHeader;

typedef struct HydH264Parser {
    HydH264SpsSlot sps[HYD_VKVID_MAX_H264_SPS];
    HydH264PpsSlot pps[HYD_VKVID_MAX_H264_PPS];
    HydH264DpbSlot dpb[HYD_VKVID_MAX_DPB_SLOTS];
    uint32_t max_dpb_slots;

    int have_prev_ref;
    int prev_ref_mmco5;
    uint32_t prev_frame_num;
    int32_t prev_frame_num_offset;
    int32_t prev_poc_msb;
    int32_t prev_poc_lsb;
    int32_t prev_top_poc;
    int32_t max_long_term_frame_idx;
    uint64_t next_order_seq;
} HydH264Parser;

void hyd_h264_parser_init(HydH264Parser *p, uint32_t max_dpb_slots);
void hyd_h264_parser_reset_dpb(HydH264Parser *p);
void hyd_h264_sps_refresh_ptrs(HydH264SpsSlot *slot);
void hyd_h264_pps_refresh_ptrs(HydH264PpsSlot *slot);

int hyd_h264_parse_sps(const uint8_t *rbsp, size_t rbsp_len, HydH264SpsSlot *out);
int hyd_h264_parse_pps(const uint8_t *rbsp, size_t rbsp_len, HydH264PpsSlot *out);
int hyd_h264_parse_slice_header(
    const HydH264Parser *p,
    uint8_t nal_hdr,
    const uint8_t *rbsp,
    size_t rbsp_len,
    HydH264SliceHeader *out);

int hyd_h264_compute_poc(
    const HydH264Parser *p,
    const HydH264SpsSlot *sps,
    const HydH264SliceHeader *sh,
    int32_t *out_top_poc,
    int32_t *out_bot_poc,
    int32_t *out_poc_msb,
    int32_t *out_frame_num_offset);

/* Selects setup slot, populates pic_info & active reference slot arrays (before decode). */
int hyd_h264_begin_picture(
    HydH264Parser *p,
    const HydH264SliceHeader *sh,
    int32_t *out_setup_slot,
    StdVideoDecodeH264PictureInfo *out_pic,
    StdVideoDecodeH264ReferenceInfo out_refs[HYD_VKVID_MAX_DPB_SLOTS],
    uint8_t out_ref_valid[HYD_VKVID_MAX_DPB_SLOTS]);

/* Updates DPB state after decoding a frame (sliding window / MMCO / IDR reset). */
void hyd_h264_finish_picture(
    HydH264Parser *p,
    const HydH264SliceHeader *sh,
    int32_t setup_slot,
    int32_t top_poc,
    int32_t bot_poc,
    int32_t poc_msb,
    int32_t frame_num_offset);

/* -------------------------------------------------------------------------- */
/* H.265 / HEVC Bitstream Parser & DPB State Machine                          */
/* -------------------------------------------------------------------------- */

typedef struct HydH265DerivedStRps {
    uint8_t num_neg;
    uint8_t num_pos;
    int32_t delta_poc_s0[STD_VIDEO_H265_MAX_DPB_SIZE];
    int32_t delta_poc_s1[STD_VIDEO_H265_MAX_DPB_SIZE];
    uint8_t used_s0[STD_VIDEO_H265_MAX_DPB_SIZE];
    uint8_t used_s1[STD_VIDEO_H265_MAX_DPB_SIZE];
} HydH265DerivedStRps;

typedef struct HydH265VpsSlot {
    int valid;
    uint32_t revision;
    StdVideoH265DecPicBufMgr dpb_mgr;
    StdVideoH265ProfileTierLevel ptl;
    StdVideoH265VideoParameterSet std;
} HydH265VpsSlot;

typedef struct HydH265SpsSlot {
    int valid;
    uint32_t revision;
    uint8_t raw_profile_idc;
    uint8_t raw_level_idc;
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t disp_w;
    uint32_t disp_h;
    int full_range;
    int bt709;
    int has_scaling_lists;
    int has_vui;
    StdVideoH265ProfileTierLevel ptl;
    StdVideoH265DecPicBufMgr dpb_mgr;
    StdVideoH265ScalingLists scaling_lists;
    StdVideoH265ShortTermRefPicSet st_rps[STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS];
    HydH265DerivedStRps st_rps_derived[STD_VIDEO_H265_MAX_SHORT_TERM_REF_PIC_SETS];
    StdVideoH265LongTermRefPicsSps lt_rps;
    StdVideoH265SequenceParameterSetVui vui;
    StdVideoH265SequenceParameterSet std;
} HydH265SpsSlot;

typedef struct HydH265PpsSlot {
    int valid;
    uint32_t revision;
    int has_scaling_lists;
    StdVideoH265ScalingLists scaling_lists;
    StdVideoH265PictureParameterSet std;
} HydH265PpsSlot;

typedef struct HydH265DpbSlot {
    int in_use;
    int is_long_term;
    int32_t poc;
    uint64_t order_seq;
} HydH265DpbSlot;

typedef struct HydH265SliceHeader {
    uint8_t nal_unit_type;
    uint8_t temporal_id;
    int irap_pic_flag;
    int idr_pic_flag;
    int bla_pic_flag;
    int is_reference;
    int first_slice_segment_in_pic_flag;
    int no_output_of_prior_pics_flag;
    int dependent_slice_segment_flag;
    uint8_t pps_id;
    uint8_t sps_id;
    uint8_t vps_id;
    uint32_t slice_type; /* StdVideoH265SliceType: 0=B, 1=P, 2=I */
    int pic_output_flag;
    uint32_t slice_pic_order_cnt_lsb;
    int short_term_ref_pic_set_sps_flag;
    uint8_t short_term_ref_pic_set_idx;
    uint16_t num_bits_for_st_rps_in_slice;
    uint8_t num_delta_pocs_of_ref_rps_idx;
    HydH265DerivedStRps inline_st_rps;
    uint32_t num_lt_pics;
    int32_t lt_poc_lsb[STD_VIDEO_H265_MAX_LONG_TERM_PICS];
    int lt_used[STD_VIDEO_H265_MAX_LONG_TERM_PICS];
    int lt_delta_msb_present[STD_VIDEO_H265_MAX_LONG_TERM_PICS];
    uint32_t lt_delta_msb_cycle[STD_VIDEO_H265_MAX_LONG_TERM_PICS];
} HydH265SliceHeader;

typedef struct HydH265Parser {
    HydH265VpsSlot vps[HYD_VKVID_MAX_H265_VPS];
    HydH265SpsSlot sps[HYD_VKVID_MAX_H265_SPS];
    HydH265PpsSlot pps[HYD_VKVID_MAX_H265_PPS];
    HydH265DpbSlot dpb[HYD_VKVID_MAX_DPB_SLOTS];
    uint32_t max_dpb_slots;

    int have_prev_tid0;
    int32_t prev_tid0_poc_lsb;
    int32_t prev_tid0_poc_msb;
    uint64_t next_order_seq;
} HydH265Parser;

void hyd_h265_parser_init(HydH265Parser *p, uint32_t max_dpb_slots);
void hyd_h265_parser_reset_dpb(HydH265Parser *p);
void hyd_h265_vps_refresh_ptrs(HydH265VpsSlot *slot);
void hyd_h265_sps_refresh_ptrs(HydH265SpsSlot *slot);
void hyd_h265_pps_refresh_ptrs(HydH265PpsSlot *slot);

int hyd_h265_parse_vps(const uint8_t *rbsp, size_t rbsp_len, HydH265VpsSlot *out);
int hyd_h265_parse_sps(const uint8_t *rbsp, size_t rbsp_len, HydH265SpsSlot *out);
int hyd_h265_parse_pps(const uint8_t *rbsp, size_t rbsp_len, HydH265PpsSlot *out);
int hyd_h265_parse_slice_header(
    const HydH265Parser *p,
    uint8_t nal_b0,
    uint8_t nal_b1,
    const uint8_t *rbsp,
    size_t rbsp_len,
    HydH265SliceHeader *out);

int hyd_h265_compute_poc(
    const HydH265Parser *p,
    const HydH265SpsSlot *sps,
    const HydH265SliceHeader *sh,
    int32_t *out_poc_val,
    int32_t *out_poc_msb);

int hyd_h265_begin_picture(
    HydH265Parser *p,
    const HydH265SliceHeader *sh,
    int32_t *out_setup_slot,
    int32_t *out_poc_msb,
    StdVideoDecodeH265PictureInfo *out_pic,
    StdVideoDecodeH265ReferenceInfo out_refs[HYD_VKVID_MAX_DPB_SLOTS],
    uint8_t out_ref_valid[HYD_VKVID_MAX_DPB_SLOTS]);

void hyd_h265_finish_picture(
    HydH265Parser *p,
    const HydH265SliceHeader *sh,
    int32_t setup_slot,
    int32_t poc_val,
    int32_t poc_msb);

/* -------------------------------------------------------------------------- */
/* Direct Vulkan Video Decoder (Zero FFmpeg Dependency)                       */
/* -------------------------------------------------------------------------- */

typedef void (*HydVkVidQueueLockFn)(uint32_t queue_family);

typedef struct HydVkVidHost {
    VkInstance inst;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkPhysicalDeviceMemoryProperties mem_props;
    PFN_vkGetInstanceProcAddr get_instance_proc_addr;
    PFN_vkGetDeviceProcAddr get_device_proc_addr;
    uint32_t video_family;
    uint32_t gfx_family;
    VkQueue video_queue;
    VkQueue gfx_queue;
    HydVkVidQueueLockFn lock_q;
    HydVkVidQueueLockFn unlock_q;
    VkVideoCodecOperationFlagsKHR video_caps;
    int has_vmaint1;
} HydVkVidHost;

typedef struct HydVkVidFrameInfo {
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t disp_w;
    uint32_t disp_h;
    int full_range;
    int bt709;
    uint64_t frame_index;
} HydVkVidFrameInfo;

typedef struct HydVkVidOutputImage {
    VkImage image;
    uint32_t out_slot;
    uint32_t array_layer;      /* 0 for separate/distinct images, DPB layer in layered coincide mode. */
    uint32_t coded_w;
    uint32_t coded_h;
    uint32_t crop_x;
    uint32_t crop_y;
    uint32_t disp_w;
    uint32_t disp_h;
    int full_range;
    int bt709;
    VkSemaphore wait_sem;      /* Video queue timeline sem (TRANSFER_SRC ready). */
    uint64_t wait_val;
    VkSemaphore signal_sem;    /* Graphics queue timeline sem (copy complete). */
    uint64_t signal_val;
} HydVkVidOutputImage;

/* Computes the image array layer to copy/barrier for an output image
 * (0 for distinct output or separate DPB images; dpb_slot for layered coincide). */
uint32_t hyd_vkvid_output_array_layer(int distinct_dpb, int separate_ref_imgs, uint32_t dpb_slot);

/* Populates a VkVideoPictureResourceInfoKHR for a single-layer view.
 * baseArrayLayer is always 0 because per-slot image views already select the layer. */
void hyd_vkvid_fill_picture_resource(
    VkVideoPictureResourceInfoKHR *res,
    uint32_t coded_w,
    uint32_t coded_h,
    VkImageView view);

typedef struct HydVkVidDecoder HydVkVidDecoder;

/* Opens a direct Vulkan Video H.264 or H.265 decoder using the caller-owned
 * shared Vulkan device. Returns NULL if unsupported or creation fails. */
HydVkVidDecoder *hyd_vkvid_open(uint32_t codec_id, const HydVkVidHost *host);

/* Decodes an Annex-B packet (may contain VPS/SPS/PPS/SEI/AUD + slice(s)).
 * Returns HYD_VKVID_FRAME (1), HYD_VKVID_OK (0), HYD_VKVID_UNSUPPORTED (-2),
 * HYD_VKVID_NOMEM (-3), or HYD_VKVID_ERR (-1). */
int hyd_vkvid_decode_packet(
    HydVkVidDecoder *dec,
    const uint8_t *data,
    size_t len,
    int64_t pts_us,
    int32_t is_config,
    HydVkVidFrameInfo *out_info);

/* Returns metadata & sync handles for the latest decoded NV12 VkImage.
 * Caller must call hyd_vkvid_commit_present_signal() only if vkQueueSubmit
 * successfully signaled signal_sem to signal_val. */
int hyd_vkvid_get_latest_image(
    HydVkVidDecoder *dec,
    HydVkVidOutputImage *out_img);

void hyd_vkvid_commit_present_signal(
    HydVkVidDecoder *dec,
    uint32_t out_slot,
    uint64_t signal_val);

/* Reads back the latest decoded cropped NV12 frame into tightly packed dst:
 * Y plane at dst[0 .. disp_w*disp_h), UV plane immediately following.
 * Runs copy on gfx_queue (safe when video_family lacks TRANSFER_BIT). */
int hyd_vkvid_readback_nv12(
    HydVkVidDecoder *dec,
    uint8_t *dst,
    size_t dst_cap,
    HydVkVidFrameInfo *out_info);

int hyd_vkvid_get_frame_info(
    const HydVkVidDecoder *dec,
    HydVkVidFrameInfo *out_info);

/* Waits for all pending decode/present semaphores and decode/readback fences.
 * Returns HYD_VKVID_OK (0) only when every pending GPU operation is confirmed
 * complete (via waits or vkDeviceWaitIdle); returns HYD_VKVID_ERR (< 0) and
 * preserves pending fence flags if waits and vkDeviceWaitIdle both fail. */
int hyd_vkvid_wait_all_gpu(HydVkVidDecoder *dec);

/* Returns 1 if the readback fence is currently submitted and unconfirmed, else 0. */
int hyd_vkvid_is_rb_fence_submitted(const HydVkVidDecoder *dec);

int hyd_vkvid_reset(HydVkVidDecoder *dec);
/* Closes the decoder and returns HYD_VKVID_OK (0) when GPU completion was
 * confirmed and all Vulkan resources were destroyed, or HYD_VKVID_ERR (< 0)
 * when GPU waits failed and in-flight Vulkan objects had to be retained. */
int hyd_vkvid_close(HydVkVidDecoder *dec);

#endif /* __linux__ */

#ifdef __cplusplus
}
#endif

#endif
