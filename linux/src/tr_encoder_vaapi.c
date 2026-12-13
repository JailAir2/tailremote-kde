#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"
#include "tr_vaapi_abi.h"

#include <ctype.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* DRM FourCC helpers (zero libdrm-dev dependency) */
#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ARGB8888 TR_FOURCC('A', 'R', '2', '4')
#define TR_DRM_FORMAT_XRGB8888 TR_FOURCC('X', 'R', '2', '4')
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')
#define TR_DRM_FORMAT_NV12     TR_FOURCC('N', 'V', '1', '2')

#define TR_VAAPI_GOP_LENGTH        36000U
#define TR_VAAPI_DMABUF_CACHE_SIZE 4

typedef struct {
    int         fd;
    uint64_t    id;
    uint32_t    width;
    uint32_t    height;
    uint32_t    stride;
    uint32_t    drm_format;
    uint64_t    drm_modifier;
    VASurfaceID surface;
    uint64_t    last_used;
} va_dmabuf_cache_entry_t;

/* Misc parameter wrappers matching VAEncMiscParameterBuffer layout */
typedef struct {
    VAEncMiscParameterType        type;
    VAEncMiscParameterRateControl param;
} va_misc_rc_t;

typedef struct {
    VAEncMiscParameterType type;
    VAEncMiscParameterHRD  param;
} va_misc_hrd_t;

typedef struct {
    VAEncMiscParameterType      type;
    VAEncMiscParameterFrameRate param;
} va_misc_fps_t;

typedef struct {
    void *va_so;
    void *va_drm_so;

    PFN_vaGetDisplayDRM          vaGetDisplayDRM;
    PFN_vaInitialize             vaInitialize;
    PFN_vaTerminate              vaTerminate;
    PFN_vaErrorStr               vaErrorStr;
    PFN_vaQueryVendorString      vaQueryVendorString;
    PFN_vaSetErrorCallback       vaSetErrorCallback;
    PFN_vaSetInfoCallback        vaSetInfoCallback;

    PFN_vaMaxNumProfiles         vaMaxNumProfiles;
    PFN_vaQueryConfigProfiles    vaQueryConfigProfiles;
    PFN_vaMaxNumEntrypoints      vaMaxNumEntrypoints;
    PFN_vaQueryConfigEntrypoints vaQueryConfigEntrypoints;
    PFN_vaGetConfigAttributes    vaGetConfigAttributes;
    PFN_vaCreateConfig           vaCreateConfig;
    PFN_vaDestroyConfig          vaDestroyConfig;

    PFN_vaCreateSurfaces         vaCreateSurfaces;
    PFN_vaDestroySurfaces        vaDestroySurfaces;
    PFN_vaSyncSurface            vaSyncSurface;

    PFN_vaCreateContext          vaCreateContext;
    PFN_vaDestroyContext         vaDestroyContext;

    PFN_vaCreateBuffer           vaCreateBuffer;
    PFN_vaMapBuffer              vaMapBuffer;
    PFN_vaUnmapBuffer            vaUnmapBuffer;
    PFN_vaDestroyBuffer          vaDestroyBuffer;

    PFN_vaBeginPicture           vaBeginPicture;
    PFN_vaRenderPicture          vaRenderPicture;
    PFN_vaEndPicture             vaEndPicture;

    PFN_vaMaxNumImageFormats     vaMaxNumImageFormats;
    PFN_vaQueryImageFormats      vaQueryImageFormats;
    PFN_vaDeriveImage            vaDeriveImage;
    PFN_vaCreateImage            vaCreateImage;
    PFN_vaDestroyImage           vaDestroyImage;
    PFN_vaPutImage               vaPutImage;
} vaapi_libs_t;

typedef struct tr_vaapi_ctx {
    pthread_mutex_t lock;
    vaapi_libs_t    libs;

    int          drm_fd;
    VADisplay    dpy;
    VAConfigID   enc_cfg_id;
    VAContextID  enc_ctx_id;

    VAConfigID   vpp_cfg_id;
    VAContextID  vpp_ctx_id;
    bool         vpp_ready;

    VAProfile    va_profile;
    VAEntrypoint va_entrypoint;
    uint32_t     rc_mode;
    uint32_t     packed_hdr_caps;

    VASurfaceID  input_surface;
    VASurfaceID  recon_surfaces[2];
    VABufferID   coded_buf;

    va_dmabuf_cache_entry_t dmabuf_cache[TR_VAAPI_DMABUF_CACHE_SIZE];
    uint64_t                dmabuf_cache_seq;

    VAImage      upload_image;
    bool         has_upload_image;
    bool         derive_image_disabled;

    tr_codec_t   codec;
    uint32_t     width;
    uint32_t     height;
    uint32_t     enc_w;
    uint32_t     enc_h;
    uint32_t     max_pic_w;
    uint32_t     max_pic_h;
    uint32_t     aligned_w;
    uint32_t     aligned_h;
    uint32_t     fps;
    uint32_t     bitrate_bps;
    bool         bitrate_dirty;
    uint8_t      h264_profile_idc;
    uint8_t      level_idc;
    char         backend_tag[24];

    uint32_t     frame_num;
    int32_t      poc;
    uint16_t     idr_pic_id;
    int          cur_recon_idx;
    int          ref_recon_idx;
    uint32_t     prev_frame_num;
    int32_t      prev_poc;
    bool         first_frame;
    bool         has_ref;

    uint8_t     *pkt_buf;
    size_t       pkt_cap;

    tr_packet_cb on_pkt;
    void        *userdata;
} tr_vaapi_ctx_t;

/* -------------------------------------------------------------------------- */
/* Helpers & timing                                                           */
/* -------------------------------------------------------------------------- */

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void va_silent_info_cb(void *user_context, const char *message) {
    (void)user_context;
    (void)message;
}

static void va_error_log_cb(void *user_context, const char *message) {
    (void)user_context;
    if (message && message[0] != '\0') {
        fprintf(stderr, "[vaapi] %s", message);
    }
}

static uint32_t compute_vbv_bits(uint32_t bitrate_bps) {
    uint32_t vbv = bitrate_bps / 4U;
    if (vbv < 65536U) {
        vbv = 65536U;
    }
    return vbv;
}

static uint8_t compute_h264_level_idc(uint32_t w, uint32_t h, uint32_t fps) {
    uint64_t mbs = (uint64_t)((w + 15U) / 16U) * (uint64_t)((h + 15U) / 16U);
    uint64_t mbps = mbs * (uint64_t)(fps > 0 ? fps : 60U);
    if (mbs > 22080ULL || mbps > 983040ULL) {
        return 52; /* Level 5.2 */
    }
    if (mbs > 8704ULL || mbps > 522240ULL) {
        return 51; /* Level 5.1 */
    }
    if (mbps > 245760ULL) {
        return 42; /* Level 4.2 */
    }
    return 41; /* Level 4.1 */
}

static uint8_t compute_hevc_level_idc(uint32_t w, uint32_t h, uint32_t fps) {
    uint64_t luma = (uint64_t)w * (uint64_t)h;
    uint64_t rate = luma * (uint64_t)(fps > 0 ? fps : 60U);
    if (luma > 2228224ULL || rate > 267386880ULL) {
        return 153; /* Level 5.1 (5.1 * 30) */
    }
    if (rate > 133693440ULL) {
        return 150; /* Level 5.0 */
    }
    return 123; /* Level 4.1 */
}

static bool str_contains_ci(const char *haystack, const char *needle) {
    if (!haystack || !needle || !needle[0]) {
        return false;
    }
    size_t nlen = strlen(needle);
    for (const char *p = haystack; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) {
            return true;
        }
    }
    return false;
}

static bool drm_render_node_is_nvidia(int render_idx) {
    char sysfs_path[128];
    snprintf(sysfs_path, sizeof(sysfs_path),
             "/sys/class/drm/renderD%d/device/vendor", render_idx);
    FILE *f = fopen(sysfs_path, "r");
    if (!f) {
        return false;
    }
    char buf[32];
    bool is_nv = false;
    if (fgets(buf, sizeof(buf), f)) {
        unsigned long vendor = strtoul(buf, NULL, 0);
        if (vendor == 0x10deUL) {
            is_nv = true;
        }
    }
    fclose(f);
    return is_nv;
}

/* -------------------------------------------------------------------------- */
/* Runtime library loading (dlopen libva.so.2 + libva-drm.so.2)               */
/* -------------------------------------------------------------------------- */

static void unload_libs(vaapi_libs_t *l) {
    if (l->va_drm_so) {
        dlclose(l->va_drm_so);
        l->va_drm_so = NULL;
    }
    if (l->va_so) {
        dlclose(l->va_so);
        l->va_so = NULL;
    }
}

static bool load_libs(vaapi_libs_t *l) {
    memset(l, 0, sizeof(*l));

    l->va_so = dlopen("libva.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!l->va_so) {
        return false;
    }
    l->va_drm_so = dlopen("libva-drm.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!l->va_drm_so) {
        unload_libs(l);
        return false;
    }

    l->vaGetDisplayDRM = (PFN_vaGetDisplayDRM)dlsym(l->va_drm_so, "vaGetDisplayDRM");

    l->vaInitialize             = (PFN_vaInitialize)dlsym(l->va_so, "vaInitialize");
    l->vaTerminate              = (PFN_vaTerminate)dlsym(l->va_so, "vaTerminate");
    l->vaErrorStr               = (PFN_vaErrorStr)dlsym(l->va_so, "vaErrorStr");
    l->vaQueryVendorString      = (PFN_vaQueryVendorString)dlsym(l->va_so, "vaQueryVendorString");
    l->vaSetErrorCallback       = (PFN_vaSetErrorCallback)dlsym(l->va_so, "vaSetErrorCallback");
    l->vaSetInfoCallback        = (PFN_vaSetInfoCallback)dlsym(l->va_so, "vaSetInfoCallback");
    l->vaMaxNumProfiles         = (PFN_vaMaxNumProfiles)dlsym(l->va_so, "vaMaxNumProfiles");
    l->vaQueryConfigProfiles    = (PFN_vaQueryConfigProfiles)dlsym(l->va_so, "vaQueryConfigProfiles");
    l->vaMaxNumEntrypoints      = (PFN_vaMaxNumEntrypoints)dlsym(l->va_so, "vaMaxNumEntrypoints");
    l->vaQueryConfigEntrypoints = (PFN_vaQueryConfigEntrypoints)dlsym(l->va_so, "vaQueryConfigEntrypoints");
    l->vaGetConfigAttributes    = (PFN_vaGetConfigAttributes)dlsym(l->va_so, "vaGetConfigAttributes");
    l->vaCreateConfig           = (PFN_vaCreateConfig)dlsym(l->va_so, "vaCreateConfig");
    l->vaDestroyConfig          = (PFN_vaDestroyConfig)dlsym(l->va_so, "vaDestroyConfig");
    l->vaCreateSurfaces         = (PFN_vaCreateSurfaces)dlsym(l->va_so, "vaCreateSurfaces");
    l->vaDestroySurfaces        = (PFN_vaDestroySurfaces)dlsym(l->va_so, "vaDestroySurfaces");
    l->vaSyncSurface            = (PFN_vaSyncSurface)dlsym(l->va_so, "vaSyncSurface");
    l->vaCreateContext          = (PFN_vaCreateContext)dlsym(l->va_so, "vaCreateContext");
    l->vaDestroyContext         = (PFN_vaDestroyContext)dlsym(l->va_so, "vaDestroyContext");
    l->vaCreateBuffer           = (PFN_vaCreateBuffer)dlsym(l->va_so, "vaCreateBuffer");
    l->vaMapBuffer              = (PFN_vaMapBuffer)dlsym(l->va_so, "vaMapBuffer");
    l->vaUnmapBuffer            = (PFN_vaUnmapBuffer)dlsym(l->va_so, "vaUnmapBuffer");
    l->vaDestroyBuffer          = (PFN_vaDestroyBuffer)dlsym(l->va_so, "vaDestroyBuffer");
    l->vaBeginPicture           = (PFN_vaBeginPicture)dlsym(l->va_so, "vaBeginPicture");
    l->vaRenderPicture          = (PFN_vaRenderPicture)dlsym(l->va_so, "vaRenderPicture");
    l->vaEndPicture             = (PFN_vaEndPicture)dlsym(l->va_so, "vaEndPicture");
    l->vaMaxNumImageFormats     = (PFN_vaMaxNumImageFormats)dlsym(l->va_so, "vaMaxNumImageFormats");
    l->vaQueryImageFormats      = (PFN_vaQueryImageFormats)dlsym(l->va_so, "vaQueryImageFormats");
    l->vaDeriveImage            = (PFN_vaDeriveImage)dlsym(l->va_so, "vaDeriveImage");
    l->vaCreateImage            = (PFN_vaCreateImage)dlsym(l->va_so, "vaCreateImage");
    l->vaDestroyImage           = (PFN_vaDestroyImage)dlsym(l->va_so, "vaDestroyImage");
    l->vaPutImage               = (PFN_vaPutImage)dlsym(l->va_so, "vaPutImage");

    if (!l->vaGetDisplayDRM || !l->vaInitialize || !l->vaTerminate ||
        !l->vaMaxNumProfiles || !l->vaQueryConfigProfiles ||
        !l->vaMaxNumEntrypoints || !l->vaQueryConfigEntrypoints ||
        !l->vaGetConfigAttributes || !l->vaCreateConfig || !l->vaDestroyConfig ||
        !l->vaCreateSurfaces || !l->vaDestroySurfaces || !l->vaSyncSurface ||
        !l->vaCreateContext || !l->vaDestroyContext ||
        !l->vaCreateBuffer || !l->vaMapBuffer || !l->vaUnmapBuffer || !l->vaDestroyBuffer ||
        !l->vaBeginPicture || !l->vaRenderPicture || !l->vaEndPicture ||
        !l->vaMaxNumImageFormats || !l->vaQueryImageFormats ||
        !l->vaCreateImage || !l->vaDestroyImage || !l->vaPutImage) {
        unload_libs(l);
        return false;
    }

    return true;
}

/* -------------------------------------------------------------------------- */
/* Profile / Entrypoint probing & render node discovery                       */
/* -------------------------------------------------------------------------- */

static bool display_has_profile(const vaapi_libs_t *l, VADisplay dpy, VAProfile target) {
    int max_p = l->vaMaxNumProfiles(dpy);
    if (max_p <= 0 || max_p > 128) {
        return false;
    }
    VAProfile profiles[128];
    int count = 0;
    if (l->vaQueryConfigProfiles(dpy, profiles, &count) != VA_STATUS_SUCCESS) {
        return false;
    }
    for (int i = 0; i < count; i++) {
        if (profiles[i] == target) {
            return true;
        }
    }
    return false;
}

static bool probe_profile_entrypoint(const vaapi_libs_t *l, VADisplay dpy,
                                     VAProfile profile, VAEntrypoint *out_ep,
                                     uint32_t *out_rc, uint32_t *out_packed) {
    if (!display_has_profile(l, dpy, profile)) {
        return false;
    }

    int max_ep = l->vaMaxNumEntrypoints(dpy);
    if (max_ep <= 0 || max_ep > 64) {
        return false;
    }
    VAEntrypoint eps[64];
    int ep_count = 0;
    if (l->vaQueryConfigEntrypoints(dpy, profile, eps, &ep_count) != VA_STATUS_SUCCESS) {
        return false;
    }

    /* Prefer low-power VAEntrypointEncSliceLP (Intel iHD QSV), fallback VAEntrypointEncSlice */
    const VAEntrypoint order[2] = { VAEntrypointEncSliceLP, VAEntrypointEncSlice };
    bool has_fallback = false;
    VAEntrypoint fb_ep = 0;
    uint32_t fb_rc = VA_RC_CQP;
    uint32_t fb_packed = 0;

    for (int k = 0; k < 2; k++) {
        bool found = false;
        for (int i = 0; i < ep_count; i++) {
            if (eps[i] == order[k]) {
                found = true;
                break;
            }
        }
        if (!found) {
            continue;
        }

        VAConfigAttrib attribs[3];
        attribs[0].type  = VAConfigAttribRTFormat;
        attribs[0].value = 0;
        attribs[1].type  = VAConfigAttribRateControl;
        attribs[1].value = 0;
        attribs[2].type  = VAConfigAttribEncPackedHeaders;
        attribs[2].value = 0;

        if (l->vaGetConfigAttributes(dpy, profile, order[k], attribs, 3) != VA_STATUS_SUCCESS) {
            continue;
        }
        if (attribs[0].value == VA_ATTRIB_NOT_SUPPORTED ||
            !(attribs[0].value & VA_RT_FORMAT_YUV420)) {
            continue;
        }

        uint32_t rc = VA_RC_CQP;
        if (attribs[1].value != VA_ATTRIB_NOT_SUPPORTED) {
            if (attribs[1].value & VA_RC_VBR) {
                rc = VA_RC_VBR;
            } else if (attribs[1].value & VA_RC_CBR) {
                rc = VA_RC_CBR;
            } else if (attribs[1].value & VA_RC_CQP) {
                rc = VA_RC_CQP;
            }
        }

        uint32_t packed = 0;
        if (attribs[2].value != VA_ATTRIB_NOT_SUPPORTED) {
            packed = attribs[2].value;
        }

        if (rc == VA_RC_CQP) {
            if (!has_fallback) {
                has_fallback = true;
                fb_ep = order[k];
                fb_rc = rc;
                fb_packed = packed;
            }
            continue;
        }

        if (out_ep) {
            *out_ep = order[k];
        }
        if (out_rc) {
            *out_rc = rc;
        }
        if (out_packed) {
            *out_packed = packed;
        }
        return true;
    }
    if (has_fallback) {
        if (out_ep) {
            *out_ep = fb_ep;
        }
        if (out_rc) {
            *out_rc = fb_rc;
        }
        if (out_packed) {
            *out_packed = fb_packed;
        }
        return true;
    }
    return false;
}

static bool open_vaapi_display(const vaapi_libs_t *l, tr_codec_t codec, uint8_t h264_profile_idc,
                               int *out_fd, VADisplay *out_dpy,
                               VAProfile *out_profile, VAEntrypoint *out_ep,
                               uint32_t *out_rc, uint32_t *out_packed) {
    VAProfile candidates[3];
    int num_candidates = 0;

    if (codec == TR_CODEC_HEVC) {
        candidates[0] = VAProfileHEVCMain;
        num_candidates = 1;
    } else if (h264_profile_idc == 66) {
        candidates[0] = VAProfileH264ConstrainedBaseline;
        candidates[1] = VAProfileH264Main;
        candidates[2] = VAProfileH264High;
        num_candidates = 3;
    } else if (h264_profile_idc == 77) {
        candidates[0] = VAProfileH264Main;
        candidates[1] = VAProfileH264High;
        candidates[2] = VAProfileH264ConstrainedBaseline;
        num_candidates = 3;
    } else {
        candidates[0] = VAProfileH264High;
        candidates[1] = VAProfileH264Main;
        candidates[2] = VAProfileH264ConstrainedBaseline;
        num_candidates = 3;
    }

    for (int idx = 128; idx <= 135; idx++) {
        if (drm_render_node_is_nvidia(idx)) {
            continue;
        }

        char dev_path[64];
        snprintf(dev_path, sizeof(dev_path), "/dev/dri/renderD%d", idx);
        int fd = open(dev_path, O_RDWR | O_CLOEXEC);
        if (fd < 0) {
            continue;
        }

        VADisplay dpy = l->vaGetDisplayDRM(fd);
        if (!dpy) {
            close(fd);
            continue;
        }

        if (l->vaSetInfoCallback) {
            l->vaSetInfoCallback(dpy, va_silent_info_cb, NULL);
        }
        if (l->vaSetErrorCallback) {
            l->vaSetErrorCallback(dpy, va_error_log_cb, NULL);
        }

        int major = 0, minor = 0;
        if (l->vaInitialize(dpy, &major, &minor) != VA_STATUS_SUCCESS) {
            close(fd);
            continue;
        }

        const char *vendor = l->vaQueryVendorString ? l->vaQueryVendorString(dpy) : NULL;
        if (vendor && (str_contains_ci(vendor, "nvidia") || str_contains_ci(vendor, "vdpau"))) {
            l->vaTerminate(dpy);
            close(fd);
            continue;
        }

        for (int c = 0; c < num_candidates; c++) {
            VAEntrypoint ep = VAEntrypointEncSlice;
            uint32_t rc = VA_RC_CBR;
            uint32_t packed = 0;
            if (probe_profile_entrypoint(l, dpy, candidates[c], &ep, &rc, &packed)) {
                *out_fd      = fd;
                *out_dpy     = dpy;
                *out_profile = candidates[c];
                *out_ep      = ep;
                *out_rc      = rc;
                *out_packed  = packed;
                return true;
            }
        }

        l->vaTerminate(dpy);
        close(fd);
    }

    return false;
}

/* -------------------------------------------------------------------------- */
/* Minimal Annex-B / RBSP bitstream writer for packed SPS/PPS/VPS             */
/* -------------------------------------------------------------------------- */

typedef struct {
    uint8_t buf[256];
    size_t  bit_pos;
} tr_bs_t;

static void bs_init(tr_bs_t *bs) {
    memset(bs->buf, 0, sizeof(bs->buf));
    bs->bit_pos = 0;
}

static void bs_put_bits(tr_bs_t *bs, uint32_t val, int nbits) {
    for (int i = nbits - 1; i >= 0; i--) {
        size_t byte_idx = bs->bit_pos >> 3;
        if (byte_idx >= sizeof(bs->buf)) {
            return;
        }
        if ((val >> i) & 1U) {
            bs->buf[byte_idx] |= (uint8_t)(1U << (7U - (bs->bit_pos & 7U)));
        }
        bs->bit_pos++;
    }
}

static void bs_put_ue(tr_bs_t *bs, uint32_t val) {
    uint32_t v = val + 1U;
    int bits = 0;
    for (uint32_t t = v; t > 1U; t >>= 1) {
        bits++;
    }
    bs_put_bits(bs, 0, bits);
    bs_put_bits(bs, v, bits + 1);
}

static void bs_put_se(tr_bs_t *bs, int32_t val) {
    uint32_t mapped = (val <= 0) ? (uint32_t)(-2 * val) : (uint32_t)(2 * val - 1);
    bs_put_ue(bs, mapped);
}

static void bs_rbsp_trailing(tr_bs_t *bs) {
    bs_put_bits(bs, 1, 1);
    while (bs->bit_pos & 7U) {
        bs_put_bits(bs, 0, 1);
    }
}

/* Convert RBSP bytes to Annex-B NAL with 00 00 03 emulation prevention */
static size_t bs_to_annexb(const tr_bs_t *bs, const uint8_t *nal_hdr, size_t nal_hdr_len,
                           uint8_t *out, size_t out_cap) {
    size_t rbsp_len = (bs->bit_pos + 7U) >> 3;
    if (out_cap < 4U + nal_hdr_len + rbsp_len * 2U) {
        return 0;
    }
    size_t pos = 0;
    out[pos++] = 0x00;
    out[pos++] = 0x00;
    out[pos++] = 0x00;
    out[pos++] = 0x01;
    for (size_t i = 0; i < nal_hdr_len; i++) {
        out[pos++] = nal_hdr[i];
    }

    int zeros = 0;
    for (size_t i = 0; i < rbsp_len; i++) {
        uint8_t b = bs->buf[i];
        if (zeros == 2 && b <= 0x03U) {
            out[pos++] = 0x03;
            zeros = 0;
        }
        out[pos++] = b;
        zeros = (b == 0x00U) ? (zeros + 1) : 0;
    }
    return pos;
}

static size_t pack_h264_sps(const tr_vaapi_ctx_t *enc, uint8_t *out, size_t out_cap) {
    tr_bs_t bs;
    bs_init(&bs);

    uint8_t profile_idc = 100;
    if (enc->va_profile == VAProfileH264ConstrainedBaseline) {
        profile_idc = 66;
    } else if (enc->va_profile == VAProfileH264Main) {
        profile_idc = 77;
    }

    bs_put_bits(&bs, profile_idc, 8);
    bs_put_bits(&bs, profile_idc == 66 ? 1U : 0U, 1); /* constraint_set0_flag */
    bs_put_bits(&bs, profile_idc == 66 ? 1U : 0U, 1); /* constraint_set1_flag */
    bs_put_bits(&bs, 0, 1);                           /* constraint_set2_flag */
    bs_put_bits(&bs, 0, 1);                           /* constraint_set3_flag */
    bs_put_bits(&bs, 0, 1);                           /* constraint_set4_flag */
    bs_put_bits(&bs, 0, 1);                           /* constraint_set5_flag */
    bs_put_bits(&bs, 0, 2);                           /* reserved_zero_2bits */
    bs_put_bits(&bs, enc->level_idc, 8);
    bs_put_ue(&bs, 0); /* seq_parameter_set_id */

    if (profile_idc == 100) {
        bs_put_ue(&bs, 1); /* chroma_format_idc = 4:2:0 */
        bs_put_ue(&bs, 0); /* bit_depth_luma_minus8 */
        bs_put_ue(&bs, 0); /* bit_depth_chroma_minus8 */
        bs_put_bits(&bs, 0, 1); /* qpprime_y_zero_transform_bypass_flag */
        bs_put_bits(&bs, 0, 1); /* seq_scaling_matrix_present_flag */
    }

    bs_put_ue(&bs, 4); /* log2_max_frame_num_minus4 -> max 256 */
    bs_put_ue(&bs, 0); /* pic_order_cnt_type = 0 */
    bs_put_ue(&bs, 4); /* log2_max_pic_order_cnt_lsb_minus4 -> max 256 */
    bs_put_ue(&bs, 1); /* max_num_ref_frames */
    bs_put_bits(&bs, 0, 1); /* gaps_in_frame_num_value_allowed_flag */
    bs_put_ue(&bs, (enc->aligned_w / 16U) - 1U);
    bs_put_ue(&bs, (enc->aligned_h / 16U) - 1U);
    bs_put_bits(&bs, 1, 1); /* frame_mbs_only_flag */
    bs_put_bits(&bs, 1, 1); /* direct_8x8_inference_flag */

    bool crop = (enc->aligned_w != enc->enc_w) || (enc->aligned_h != enc->enc_h);
    bs_put_bits(&bs, crop ? 1U : 0U, 1);
    if (crop) {
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, (enc->aligned_w - enc->enc_w) / 2U);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, (enc->aligned_h - enc->enc_h) / 2U);
    }

    /* VUI parameters: BT.709 limited range + low-delay bitstream restriction */
    bs_put_bits(&bs, 1, 1); /* vui_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* aspect_ratio_info_present_flag */
    bs_put_bits(&bs, 0, 1); /* overscan_info_present_flag */
    bs_put_bits(&bs, 1, 1); /* video_signal_type_present_flag */
    bs_put_bits(&bs, 5, 3); /* video_format = unspecified */
    bs_put_bits(&bs, 0, 1); /* video_full_range_flag = 0 (limited) */
    bs_put_bits(&bs, 1, 1); /* colour_description_present_flag */
    bs_put_bits(&bs, 1, 8); /* colour_primaries = BT.709 */
    bs_put_bits(&bs, 1, 8); /* transfer_characteristics = BT.709 */
    bs_put_bits(&bs, 1, 8); /* matrix_coefficients = BT.709 */
    bs_put_bits(&bs, 0, 1); /* chroma_loc_info_present_flag */
    bs_put_bits(&bs, 1, 1); /* timing_info_present_flag */
    bs_put_bits(&bs, 1, 32); /* num_units_in_tick */
    bs_put_bits(&bs, enc->fps * 2U, 32); /* time_scale */
    bs_put_bits(&bs, 1, 1); /* fixed_frame_rate_flag */
    bs_put_bits(&bs, 0, 1); /* nal_hrd_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* vcl_hrd_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* pic_struct_present_flag */
    bs_put_bits(&bs, 1, 1); /* bitstream_restriction_flag */
    bs_put_bits(&bs, 1, 1); /* motion_vectors_over_pic_boundaries_flag */
    bs_put_ue(&bs, 0);      /* max_bytes_per_pic_denom */
    bs_put_ue(&bs, 0);      /* max_bits_per_mb_denom */
    bs_put_ue(&bs, 15);     /* log2_max_mv_length_horizontal */
    bs_put_ue(&bs, 15);     /* log2_max_mv_length_vertical */
    bs_put_ue(&bs, 0);      /* max_num_reorder_frames = 0 */
    bs_put_ue(&bs, 1);      /* max_dec_frame_buffering = 1 */

    bs_rbsp_trailing(&bs);
    const uint8_t hdr[1] = { 0x67 };
    return bs_to_annexb(&bs, hdr, 1, out, out_cap);
}

static size_t pack_h264_pps(const tr_vaapi_ctx_t *enc, uint8_t *out, size_t out_cap) {
    tr_bs_t bs;
    bs_init(&bs);

    bool cabac = (enc->va_profile != VAProfileH264ConstrainedBaseline);
    bool high  = (enc->va_profile == VAProfileH264High);

    bs_put_ue(&bs, 0); /* pic_parameter_set_id */
    bs_put_ue(&bs, 0); /* seq_parameter_set_id */
    bs_put_bits(&bs, cabac ? 1U : 0U, 1); /* entropy_coding_mode_flag */
    bs_put_bits(&bs, 0, 1); /* bottom_field_pic_order_in_frame_present_flag */
    bs_put_ue(&bs, 0); /* num_slice_groups_minus1 */
    bs_put_ue(&bs, 0); /* num_ref_idx_l0_default_active_minus1 */
    bs_put_ue(&bs, 0); /* num_ref_idx_l1_default_active_minus1 */
    bs_put_bits(&bs, 0, 1); /* weighted_pred_flag */
    bs_put_bits(&bs, 0, 2); /* weighted_bipred_idc */
    bs_put_se(&bs, 0); /* pic_init_qp_minus26 */
    bs_put_se(&bs, 0); /* pic_init_qs_minus26 */
    bs_put_se(&bs, 0); /* chroma_qp_index_offset */
    bs_put_bits(&bs, 1, 1); /* deblocking_filter_control_present_flag */
    bs_put_bits(&bs, 0, 1); /* constrained_intra_pred_flag */
    bs_put_bits(&bs, 0, 1); /* redundant_pic_cnt_present_flag */

    if (high) {
        bs_put_bits(&bs, 1, 1); /* transform_8x8_mode_flag */
        bs_put_bits(&bs, 0, 1); /* pic_scaling_matrix_present_flag */
        bs_put_se(&bs, 0);      /* second_chroma_qp_index_offset */
    }

    bs_rbsp_trailing(&bs);
    const uint8_t hdr[1] = { 0x68 };
    return bs_to_annexb(&bs, hdr, 1, out, out_cap);
}

static void bs_put_hevc_ptl(tr_bs_t *bs, uint8_t level_idc) {
    bs_put_bits(bs, 0, 2); /* general_profile_space */
    bs_put_bits(bs, 0, 1); /* general_tier_flag = Main */
    bs_put_bits(bs, 1, 5); /* general_profile_idc = Main */
    bs_put_bits(bs, 1U << 30, 32); /* general_profile_compatibility_flag[1] */
    bs_put_bits(bs, 1, 1); /* general_progressive_source_flag */
    bs_put_bits(bs, 0, 1); /* general_interlaced_source_flag */
    bs_put_bits(bs, 1, 1); /* general_non_packed_constraint_flag */
    bs_put_bits(bs, 1, 1); /* general_frame_only_constraint_flag */
    bs_put_bits(bs, 0, 12); /* general_reserved_zero_44bits (hi 12) */
    bs_put_bits(bs, 0, 32); /* general_reserved_zero_44bits (lo 32) */
    bs_put_bits(bs, level_idc, 8);
}

static size_t pack_hevc_vps(const tr_vaapi_ctx_t *enc, uint8_t *out, size_t out_cap) {
    tr_bs_t bs;
    bs_init(&bs);

    bs_put_bits(&bs, 0, 4);      /* vps_video_parameter_set_id */
    bs_put_bits(&bs, 1, 1);      /* vps_base_layer_internal_flag */
    bs_put_bits(&bs, 1, 1);      /* vps_base_layer_available_flag */
    bs_put_bits(&bs, 0, 6);      /* vps_max_layers_minus1 */
    bs_put_bits(&bs, 0, 3);      /* vps_max_sub_layers_minus1 */
    bs_put_bits(&bs, 1, 1);      /* vps_temporal_id_nesting_flag */
    bs_put_bits(&bs, 0xFFFFU, 16); /* vps_reserved_0xffff_16bits */
    bs_put_hevc_ptl(&bs, enc->level_idc);
    bs_put_bits(&bs, 0, 1);      /* vps_sub_layer_ordering_info_present_flag */
    bs_put_ue(&bs, 1);           /* vps_max_dec_pic_buffering_minus1[0] */
    bs_put_ue(&bs, 0);           /* vps_max_num_reorder_pics[0] */
    bs_put_ue(&bs, 0);           /* vps_max_latency_increase_plus1[0] */
    bs_put_bits(&bs, 0, 6);      /* vps_max_layer_id */
    bs_put_ue(&bs, 0);           /* vps_num_layer_sets_minus1 */
    bs_put_bits(&bs, 0, 1);      /* vps_timing_info_present_flag */
    bs_put_bits(&bs, 0, 1);      /* vps_extension_flag */

    bs_rbsp_trailing(&bs);
    const uint8_t hdr[2] = { (uint8_t)(32U << 1), 0x01 };
    return bs_to_annexb(&bs, hdr, 2, out, out_cap);
}

static size_t pack_hevc_sps(const tr_vaapi_ctx_t *enc, uint8_t *out, size_t out_cap) {
    tr_bs_t bs;
    bs_init(&bs);

    bs_put_bits(&bs, 0, 4); /* sps_video_parameter_set_id */
    bs_put_bits(&bs, 0, 3); /* sps_max_sub_layers_minus1 */
    bs_put_bits(&bs, 1, 1); /* sps_temporal_id_nesting_flag */
    bs_put_hevc_ptl(&bs, enc->level_idc);
    bs_put_ue(&bs, 0); /* sps_seq_parameter_set_id */
    bs_put_ue(&bs, 1); /* chroma_format_idc = 4:2:0 */
    uint32_t coded_w = enc->aligned_w;
    uint32_t coded_h = enc->aligned_h;
    bs_put_ue(&bs, coded_w);
    bs_put_ue(&bs, coded_h);

    bool crop = (coded_w != enc->enc_w) || (coded_h != enc->enc_h);
    bs_put_bits(&bs, crop ? 1U : 0U, 1); /* conformance_window_flag */
    if (crop) {
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, (coded_w - enc->enc_w) / 2U);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, (coded_h - enc->enc_h) / 2U);
    }

    bs_put_ue(&bs, 0); /* bit_depth_luma_minus8 */
    bs_put_ue(&bs, 0); /* bit_depth_chroma_minus8 */
    bs_put_ue(&bs, 4); /* log2_max_pic_order_cnt_lsb_minus4 */
    bs_put_bits(&bs, 0, 1); /* sps_sub_layer_ordering_info_present_flag */
    bs_put_ue(&bs, 1); /* sps_max_dec_pic_buffering_minus1[0] */
    bs_put_ue(&bs, 0); /* sps_max_num_reorder_pics[0] */
    bs_put_ue(&bs, 0); /* sps_max_latency_increase_plus1[0] */
    bs_put_ue(&bs, 0); /* log2_min_luma_coding_block_size_minus3 = 8x8 */
    bs_put_ue(&bs, 3); /* log2_diff_max_min_luma_coding_block_size = 64x64 CTU */
    bs_put_ue(&bs, 0); /* log2_min_luma_transform_block_size_minus2 = 4x4 */
    bs_put_ue(&bs, 3); /* log2_diff_max_min_transform_block_size = 32x32 */
    bs_put_ue(&bs, 2); /* max_transform_hierarchy_depth_inter */
    bs_put_ue(&bs, 2); /* max_transform_hierarchy_depth_intra */
    bs_put_bits(&bs, 0, 1); /* scaling_list_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* amp_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* sample_adaptive_offset_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* pcm_enabled_flag */

    /* Single short-term RPS: 1 negative reference at delta_poc = -1 */
    bs_put_ue(&bs, 1);      /* num_short_term_ref_pic_sets */
    bs_put_ue(&bs, 1);      /* num_negative_pics */
    bs_put_ue(&bs, 0);      /* num_positive_pics */
    bs_put_ue(&bs, 0);      /* delta_poc_s0_minus1[0] */
    bs_put_bits(&bs, 1, 1); /* used_by_curr_pic_s0_flag[0] */

    bs_put_bits(&bs, 0, 1); /* long_term_ref_pics_present_flag */
    bs_put_bits(&bs, 0, 1); /* sps_temporal_mvp_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* strong_intra_smoothing_enabled_flag */

    /* VUI parameters: BT.709 limited range + timing info */
    bs_put_bits(&bs, 1, 1); /* vui_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* aspect_ratio_info_present_flag */
    bs_put_bits(&bs, 0, 1); /* overscan_info_present_flag */
    bs_put_bits(&bs, 1, 1); /* video_signal_type_present_flag */
    bs_put_bits(&bs, 5, 3); /* video_format = unspecified */
    bs_put_bits(&bs, 0, 1); /* video_full_range_flag = 0 (limited) */
    bs_put_bits(&bs, 1, 1); /* colour_description_present_flag */
    bs_put_bits(&bs, 1, 8); /* colour_primaries = BT.709 */
    bs_put_bits(&bs, 1, 8); /* transfer_characteristics = BT.709 */
    bs_put_bits(&bs, 1, 8); /* matrix_coefficients = BT.709 */
    bs_put_bits(&bs, 0, 1); /* chroma_loc_info_present_flag */
    bs_put_bits(&bs, 0, 1); /* neutral_chroma_indication_flag */
    bs_put_bits(&bs, 0, 1); /* field_seq_flag */
    bs_put_bits(&bs, 0, 1); /* frame_field_info_present_flag */
    bs_put_bits(&bs, 0, 1); /* default_display_window_flag */
    bs_put_bits(&bs, 1, 1); /* vui_timing_info_present_flag */
    bs_put_bits(&bs, 1, 32); /* vui_num_units_in_tick */
    bs_put_bits(&bs, enc->fps, 32); /* vui_time_scale */
    bs_put_bits(&bs, 0, 1); /* vui_poc_proportional_to_timing_flag */
    bs_put_bits(&bs, 0, 1); /* vui_hrd_parameters_present_flag */
    bs_put_bits(&bs, 0, 1); /* bitstream_restriction_flag */

    bs_put_bits(&bs, 0, 1); /* sps_extension_present_flag */

    bs_rbsp_trailing(&bs);
    const uint8_t hdr[2] = { (uint8_t)(33U << 1), 0x01 };
    return bs_to_annexb(&bs, hdr, 2, out, out_cap);
}

static size_t pack_hevc_pps(uint8_t *out, size_t out_cap) {
    tr_bs_t bs;
    bs_init(&bs);

    bs_put_ue(&bs, 0); /* pps_pic_parameter_set_id */
    bs_put_ue(&bs, 0); /* pps_seq_parameter_set_id */
    bs_put_bits(&bs, 0, 1); /* dependent_slice_segments_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* output_flag_present_flag */
    bs_put_bits(&bs, 0, 3); /* num_extra_slice_header_bits */
    bs_put_bits(&bs, 0, 1); /* sign_data_hiding_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* cabac_init_present_flag */
    bs_put_ue(&bs, 0); /* num_ref_idx_l0_default_active_minus1 */
    bs_put_ue(&bs, 0); /* num_ref_idx_l1_default_active_minus1 */
    bs_put_se(&bs, 0); /* init_qp_minus26 */
    bs_put_bits(&bs, 0, 1); /* constrained_intra_pred_flag */
    bs_put_bits(&bs, 0, 1); /* transform_skip_enabled_flag */
    bs_put_bits(&bs, 1, 1); /* cu_qp_delta_enabled_flag */
    bs_put_ue(&bs, 3); /* diff_cu_qp_delta_depth */
    bs_put_se(&bs, 0); /* pps_cb_qp_offset */
    bs_put_se(&bs, 0); /* pps_cr_qp_offset */
    bs_put_bits(&bs, 0, 1); /* pps_slice_chroma_qp_offsets_present_flag */
    bs_put_bits(&bs, 0, 1); /* weighted_pred_flag */
    bs_put_bits(&bs, 0, 1); /* weighted_bipred_flag */
    bs_put_bits(&bs, 0, 1); /* transquant_bypass_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* tiles_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* entropy_coding_sync_enabled_flag */
    bs_put_bits(&bs, 1, 1); /* pps_loop_filter_across_slices_enabled_flag */
    bs_put_bits(&bs, 0, 1); /* deblocking_filter_control_present_flag */
    bs_put_bits(&bs, 0, 1); /* pps_scaling_list_data_present_flag */
    bs_put_bits(&bs, 0, 1); /* lists_modification_present_flag */
    bs_put_ue(&bs, 0); /* log2_parallel_merge_level_minus2 */
    bs_put_bits(&bs, 0, 1); /* slice_segment_header_extension_present_flag */
    bs_put_bits(&bs, 0, 1); /* pps_extension_present_flag */

    bs_rbsp_trailing(&bs);
    const uint8_t hdr[2] = { (uint8_t)(34U << 1), 0x01 };
    return bs_to_annexb(&bs, hdr, 2, out, out_cap);
}

/* -------------------------------------------------------------------------- */
/* BT.709 RGB -> NV12 conversion (wl_shm path)                                */
/* -------------------------------------------------------------------------- */

static inline uint8_t clamp_u8(int v, int lo, int hi) {
    if (v < lo) return (uint8_t)lo;
    if (v > hi) return (uint8_t)hi;
    return (uint8_t)v;
}

static void rgb32_to_nv12_bt709(const uint8_t *src, uint32_t src_stride,
                                uint32_t width, uint32_t height,
                                uint32_t drm_format,
                                uint8_t *dst_y, uint32_t y_pitch,
                                uint8_t *dst_uv, uint32_t uv_pitch) {
    const bool is_rgbx = (drm_format == TR_DRM_FORMAT_ABGR8888 ||
                          drm_format == TR_DRM_FORMAT_XBGR8888);
    const int r_off = is_rgbx ? 0 : 2;
    const int g_off = 1;
    const int b_off = is_rgbx ? 2 : 0;

    for (uint32_t y = 0; y < height; y += 2U) {
        const uint8_t *row0 = src + (size_t)y * src_stride;
        const uint8_t *row1 = (y + 1U < height) ? (row0 + src_stride) : row0;
        uint8_t *y0 = dst_y + (size_t)y * y_pitch;
        uint8_t *y1 = (y + 1U < height) ? (y0 + y_pitch) : NULL;
        uint8_t *uv = dst_uv + (size_t)(y >> 1) * uv_pitch;

        for (uint32_t x = 0; x < width; x += 2U) {
            const uint8_t *p00 = row0 + (size_t)x * 4U;
            const uint8_t *p01 = (x + 1U < width) ? (p00 + 4U) : p00;
            const uint8_t *p10 = row1 + (size_t)x * 4U;
            const uint8_t *p11 = (x + 1U < width) ? (p10 + 4U) : p10;

            int r00 = p00[r_off], g00 = p00[g_off], b00 = p00[b_off];
            int r01 = p01[r_off], g01 = p01[g_off], b01 = p01[b_off];
            int r10 = p10[r_off], g10 = p10[g_off], b10 = p10[b_off];
            int r11 = p11[r_off], g11 = p11[g_off], b11 = p11[b_off];

            y0[x] = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            if (x + 1U < width) {
                y0[x + 1U] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            }
            if (y1) {
                y1[x] = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
                if (x + 1U < width) {
                    y1[x + 1U] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);
                }
            }

            int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
            int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
            int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

            uv[x]      = clamp_u8(((-26 * r_avg - 86 * g_avg + 112 * b_avg + 128) >> 8) + 128, 16, 240);
            uv[x + 1U] = clamp_u8(((112 * r_avg - 102 * g_avg - 10 * b_avg + 128) >> 8) + 128, 16, 240);
        }
    }
}

static void rgb32_to_nv12_bt709_scaled(const uint8_t *src, uint32_t src_stride,
                                       uint32_t src_w, uint32_t src_h,
                                       uint32_t dst_w, uint32_t dst_h,
                                       uint32_t drm_format,
                                       uint8_t *dst_y, uint32_t y_pitch,
                                       uint8_t *dst_uv, uint32_t uv_pitch) {
    const bool is_rgbx = (drm_format == TR_DRM_FORMAT_ABGR8888 ||
                          drm_format == TR_DRM_FORMAT_XBGR8888);
    const int r_off = is_rgbx ? 0 : 2;
    const int g_off = 1;
    const int b_off = is_rgbx ? 2 : 0;

    for (uint32_t dy = 0; dy < dst_h; dy += 2U) {
        uint32_t sy0 = (uint32_t)(((uint64_t)dy * src_h) / dst_h);
        uint32_t sy1 = (uint32_t)(((uint64_t)(dy + 1U) * src_h) / dst_h);
        if (sy0 >= src_h) sy0 = src_h - 1U;
        if (sy1 >= src_h) sy1 = src_h - 1U;

        const uint8_t *row0 = src + (size_t)sy0 * src_stride;
        const uint8_t *row1 = src + (size_t)sy1 * src_stride;
        uint8_t *y0 = dst_y + (size_t)dy * y_pitch;
        uint8_t *y1 = (dy + 1U < dst_h) ? (y0 + y_pitch) : NULL;
        uint8_t *uv = dst_uv + (size_t)(dy >> 1) * uv_pitch;

        for (uint32_t dx = 0; dx < dst_w; dx += 2U) {
            uint32_t sx0 = (uint32_t)(((uint64_t)dx * src_w) / dst_w);
            uint32_t sx1 = (uint32_t)(((uint64_t)(dx + 1U) * src_w) / dst_w);
            if (sx0 >= src_w) sx0 = src_w - 1U;
            if (sx1 >= src_w) sx1 = src_w - 1U;

            const uint8_t *p00 = row0 + (size_t)sx0 * 4U;
            const uint8_t *p01 = row0 + (size_t)sx1 * 4U;
            const uint8_t *p10 = row1 + (size_t)sx0 * 4U;
            const uint8_t *p11 = row1 + (size_t)sx1 * 4U;

            int r00 = p00[r_off], g00 = p00[g_off], b00 = p00[b_off];
            int r01 = p01[r_off], g01 = p01[g_off], b01 = p01[b_off];
            int r10 = p10[r_off], g10 = p10[g_off], b10 = p10[b_off];
            int r11 = p11[r_off], g11 = p11[g_off], b11 = p11[b_off];

            y0[dx] = clamp_u8(((47 * r00 + 157 * g00 + 16 * b00 + 128) >> 8) + 16, 16, 235);
            if (dx + 1U < dst_w) {
                y0[dx + 1U] = clamp_u8(((47 * r01 + 157 * g01 + 16 * b01 + 128) >> 8) + 16, 16, 235);
            }
            if (y1) {
                y1[dx] = clamp_u8(((47 * r10 + 157 * g10 + 16 * b10 + 128) >> 8) + 16, 16, 235);
                if (dx + 1U < dst_w) {
                    y1[dx + 1U] = clamp_u8(((47 * r11 + 157 * g11 + 16 * b11 + 128) >> 8) + 16, 16, 235);
                }
            }

            int r_avg = (r00 + r01 + r10 + r11 + 2) >> 2;
            int g_avg = (g00 + g01 + g10 + g11 + 2) >> 2;
            int b_avg = (b00 + b01 + b10 + b11 + 2) >> 2;

            uv[dx]      = clamp_u8(((-26 * r_avg - 86 * g_avg + 112 * b_avg + 128) >> 8) + 128, 16, 240);
            uv[dx + 1U] = clamp_u8(((112 * r_avg - 102 * g_avg - 10 * b_avg + 128) >> 8) + 128, 16, 240);
        }
    }
}

static void convert_frame_to_nv12(const tr_vaapi_ctx_t *enc, const tr_frame_t *frame,
                                  uint32_t src_stride,
                                  uint8_t *dst_y, uint32_t y_pitch,
                                  uint8_t *dst_uv, uint32_t uv_pitch) {
    if (frame->width == enc->enc_w && frame->height == enc->enc_h) {
        rgb32_to_nv12_bt709(frame->shm_data, src_stride,
                            frame->width, frame->height, frame->drm_format,
                            dst_y, y_pitch, dst_uv, uv_pitch);
    } else {
        rgb32_to_nv12_bt709_scaled(frame->shm_data, src_stride,
                                   frame->width, frame->height,
                                   enc->enc_w, enc->enc_h, frame->drm_format,
                                   dst_y, y_pitch, dst_uv, uv_pitch);
    }
}

static int ensure_upload_image(tr_vaapi_ctx_t *enc) {
    if (enc->has_upload_image) {
        return 0;
    }

    int max_fmt = enc->libs.vaMaxNumImageFormats(enc->dpy);
    if (max_fmt <= 0 || max_fmt > 64) {
        return -1;
    }
    VAImageFormat fmts[64];
    int count = 0;
    if (enc->libs.vaQueryImageFormats(enc->dpy, fmts, &count) != VA_STATUS_SUCCESS) {
        return -1;
    }

    VAImageFormat *nv12 = NULL;
    for (int i = 0; i < count; i++) {
        if (fmts[i].fourcc == VA_FOURCC_NV12) {
            nv12 = &fmts[i];
            break;
        }
    }
    if (!nv12) {
        fprintf(stderr, "[vaapi] NV12 image format not advertised by driver\n");
        return -1;
    }

    if (enc->libs.vaCreateImage(enc->dpy, nv12, (int)enc->aligned_w, (int)enc->aligned_h,
                                &enc->upload_image) != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateImage(NV12) failed\n");
        return -1;
    }
    enc->has_upload_image = true;
    return 0;
}

static int upload_shm_to_nv12(tr_vaapi_ctx_t *enc, const tr_frame_t *frame) {
    uint32_t src_stride = frame->stride ? frame->stride : frame->width * 4U;

    /* Fast path: try vaDeriveImage once if linear NV12 is directly mappable */
    if (!enc->derive_image_disabled && enc->libs.vaDeriveImage) {
        VAImage img;
        memset(&img, 0, sizeof(img));
        if (enc->libs.vaDeriveImage(enc->dpy, enc->input_surface, &img) == VA_STATUS_SUCCESS) {
            if (img.format.fourcc == VA_FOURCC_NV12 && img.num_planes >= 2) {
                void *mapped = NULL;
                if (enc->libs.vaMapBuffer(enc->dpy, img.buf, &mapped) == VA_STATUS_SUCCESS && mapped) {
                    uint8_t *base = (uint8_t *)mapped;
                    convert_frame_to_nv12(enc, frame, src_stride,
                                          base + img.offsets[0], img.pitches[0],
                                          base + img.offsets[1], img.pitches[1]);
                    enc->libs.vaUnmapBuffer(enc->dpy, img.buf);
                    enc->libs.vaDestroyImage(enc->dpy, img.image_id);
                    return 0;
                }
            }
            enc->libs.vaDestroyImage(enc->dpy, img.image_id);
        }
        enc->derive_image_disabled = true;
    }

    /* Universal fallback: vaCreateImage + vaPutImage */
    if (ensure_upload_image(enc) != 0) {
        return -1;
    }

    void *mapped = NULL;
    if (enc->libs.vaMapBuffer(enc->dpy, enc->upload_image.buf, &mapped) != VA_STATUS_SUCCESS || !mapped) {
        fprintf(stderr, "[vaapi] vaMapBuffer(upload_image) failed\n");
        return -1;
    }

    uint8_t *base = (uint8_t *)mapped;
    convert_frame_to_nv12(enc, frame, src_stride,
                          base + enc->upload_image.offsets[0], enc->upload_image.pitches[0],
                          base + enc->upload_image.offsets[1], enc->upload_image.pitches[1]);
    enc->libs.vaUnmapBuffer(enc->dpy, enc->upload_image.buf);

    VAStatus st = enc->libs.vaPutImage(enc->dpy, enc->input_surface, enc->upload_image.image_id,
                                       0, 0, enc->enc_w, enc->enc_h,
                                       0, 0, enc->enc_w, enc->enc_h);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaPutImage failed: %d\n", st);
        return -1;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* Zero-copy DMA-BUF import + VA-VPP RGB -> NV12                              */
/* -------------------------------------------------------------------------- */

static uint32_t drm_format_to_va_fourcc(uint32_t drm_format) {
    switch (drm_format) {
        case TR_DRM_FORMAT_ARGB8888: return VA_FOURCC_BGRA;
        case TR_DRM_FORMAT_XRGB8888: return VA_FOURCC_BGRX;
        case TR_DRM_FORMAT_ABGR8888: return VA_FOURCC_RGBA;
        case TR_DRM_FORMAT_XBGR8888: return VA_FOURCC_RGBX;
        case TR_DRM_FORMAT_NV12:     return VA_FOURCC_NV12;
        default:                     return VA_FOURCC_BGRX;
    }
}

static bool init_vpp(tr_vaapi_ctx_t *enc) {
    if (enc->vpp_ready) {
        return true;
    }

    if (enc->libs.vaCreateConfig(enc->dpy, VAProfileNone, VAEntrypointVideoProc,
                                 NULL, 0, &enc->vpp_cfg_id) != VA_STATUS_SUCCESS) {
        return false;
    }

    if (enc->libs.vaCreateContext(enc->dpy, enc->vpp_cfg_id,
                                  (int)enc->aligned_w, (int)enc->aligned_h,
                                  VA_PROGRESSIVE, &enc->input_surface, 1,
                                  &enc->vpp_ctx_id) != VA_STATUS_SUCCESS) {
        enc->libs.vaDestroyConfig(enc->dpy, enc->vpp_cfg_id);
        enc->vpp_cfg_id = VA_INVALID_ID;
        return false;
    }

    enc->vpp_ready = true;
    return true;
}

static void dmabuf_cache_clear(tr_vaapi_ctx_t *enc) {
    for (int i = 0; i < TR_VAAPI_DMABUF_CACHE_SIZE; i++) {
        if (enc->dmabuf_cache[i].surface != VA_INVALID_SURFACE) {
            enc->libs.vaDestroySurfaces(enc->dpy, &enc->dmabuf_cache[i].surface, 1);
            enc->dmabuf_cache[i].surface = VA_INVALID_SURFACE;
        }
        enc->dmabuf_cache[i].fd = -1;
        enc->dmabuf_cache[i].id = 0;
        enc->dmabuf_cache[i].last_used = 0;
    }
}

static int dmabuf_cache_acquire(tr_vaapi_ctx_t *enc, const tr_frame_t *frame,
                                uint32_t stride, uint32_t va_fourcc,
                                unsigned int rt_fmt, VASurfaceID *out_surf) {
    for (int i = 0; i < TR_VAAPI_DMABUF_CACHE_SIZE; i++) {
        va_dmabuf_cache_entry_t *e = &enc->dmabuf_cache[i];
        if (e->surface != VA_INVALID_SURFACE &&
            e->fd == frame->dmabuf_fd &&
            e->id == frame->dmabuf_id &&
            frame->dmabuf_id != 0 &&
            e->width == frame->width &&
            e->height == frame->height &&
            e->stride == stride &&
            e->drm_format == frame->drm_format &&
            e->drm_modifier == frame->drm_modifier) {
            e->last_used = ++enc->dmabuf_cache_seq;
            *out_surf = e->surface;
            return i;
        }
    }

    off_t fd_size = lseek(frame->dmabuf_fd, 0, SEEK_END);
    uint32_t obj_size = (fd_size > 0) ? (uint32_t)fd_size : (stride * frame->height);

    VADRMPRIMESurfaceDescriptor desc;
    memset(&desc, 0, sizeof(desc));
    desc.fourcc                         = va_fourcc;
    desc.width                          = frame->width;
    desc.height                         = frame->height;
    desc.num_objects                    = 1;
    desc.objects[0].fd                  = frame->dmabuf_fd;
    desc.objects[0].size                = obj_size;
    desc.objects[0].drm_format_modifier = frame->drm_modifier;
    desc.num_layers                     = 1;
    desc.layers[0].drm_format           = frame->drm_format;
    desc.layers[0].num_planes           = 1;
    desc.layers[0].object_index[0]      = 0;
    desc.layers[0].offset[0]            = 0;
    desc.layers[0].pitch[0]             = stride;

    VASurfaceAttrib attribs[2];
    memset(attribs, 0, sizeof(attribs));
    attribs[0].type          = VASurfaceAttribMemoryType;
    attribs[0].flags         = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].value.type    = VAGenericValueTypeInteger;
    attribs[0].value.value.i = (int32_t)VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;

    attribs[1].type          = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].flags         = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].value.type    = VAGenericValueTypePointer;
    attribs[1].value.value.p = &desc;

    VASurfaceID src_surf = VA_INVALID_SURFACE;
    VAStatus st = enc->libs.vaCreateSurfaces(enc->dpy, rt_fmt, frame->width, frame->height,
                                             &src_surf, 1, attribs, 2);
    if (st != VA_STATUS_SUCCESS || src_surf == VA_INVALID_SURFACE) {
        fprintf(stderr, "[vaapi] vaCreateSurfaces(DRM_PRIME_2) failed: %d\n", st);
        return -1;
    }

    int slot = 0;
    for (int i = 0; i < TR_VAAPI_DMABUF_CACHE_SIZE; i++) {
        if (enc->dmabuf_cache[i].surface == VA_INVALID_SURFACE) {
            slot = i;
            break;
        }
        if (enc->dmabuf_cache[i].last_used < enc->dmabuf_cache[slot].last_used) {
            slot = i;
        }
    }

    va_dmabuf_cache_entry_t *dst = &enc->dmabuf_cache[slot];
    if (dst->surface != VA_INVALID_SURFACE) {
        enc->libs.vaDestroySurfaces(enc->dpy, &dst->surface, 1);
    }
    dst->fd           = frame->dmabuf_fd;
    dst->id           = frame->dmabuf_id;
    dst->width        = frame->width;
    dst->height       = frame->height;
    dst->stride       = stride;
    dst->drm_format   = frame->drm_format;
    dst->drm_modifier = frame->drm_modifier;
    dst->surface      = src_surf;
    dst->last_used    = ++enc->dmabuf_cache_seq;
    *out_surf = src_surf;
    return slot;
}

static int import_dmabuf_via_vpp(tr_vaapi_ctx_t *enc, const tr_frame_t *frame) {
    if (!init_vpp(enc)) {
        fprintf(stderr, "[vaapi] VA-VPP not available for DMA-BUF conversion\n");
        return -1;
    }

    uint32_t stride = frame->stride ? frame->stride : frame->width * 4U;
    uint32_t va_fourcc = drm_format_to_va_fourcc(frame->drm_format);
    unsigned int rt_fmt = (va_fourcc == VA_FOURCC_NV12) ? VA_RT_FORMAT_YUV420 : VA_RT_FORMAT_RGB32;

    VASurfaceID src_surf = VA_INVALID_SURFACE;
    int cache_slot = dmabuf_cache_acquire(enc, frame, stride, va_fourcc, rt_fmt, &src_surf);
    if (cache_slot < 0 || src_surf == VA_INVALID_SURFACE) {
        return -1;
    }

    VARectangle src_region;
    src_region.x      = 0;
    src_region.y      = 0;
    src_region.width  = (uint16_t)frame->width;
    src_region.height = (uint16_t)frame->height;

    VARectangle dst_region;
    dst_region.x      = 0;
    dst_region.y      = 0;
    dst_region.width  = (uint16_t)enc->enc_w;
    dst_region.height = (uint16_t)enc->enc_h;

    VAProcPipelineParameterBuffer pp;
    memset(&pp, 0, sizeof(pp));
    pp.surface                = src_surf;
    pp.surface_region         = &src_region;
    pp.surface_color_standard = (va_fourcc == VA_FOURCC_NV12)
        ? VAProcColorStandardBT709
        : VAProcColorStandardSRGB;
    pp.output_region          = &dst_region;
    pp.output_color_standard  = VAProcColorStandardBT709;
    pp.filter_flags           = VA_FILTER_SCALING_DEFAULT;
    pp.mirror_state           = frame->y_invert ? VA_MIRROR_VERTICAL : VA_MIRROR_NONE;
    pp.processing_mode        = VAProcPerformanceMode;

    pp.output_color_properties.color_range              = VA_SOURCE_RANGE_REDUCED;
    pp.output_color_properties.colour_primaries         = 1; /* BT.709 */
    pp.output_color_properties.transfer_characteristics = 1; /* BT.709 */
    pp.output_color_properties.matrix_coefficients      = 1; /* BT.709 */

    VABufferID pp_buf = VA_INVALID_ID;
    int rc = -1;

    VAStatus st = enc->libs.vaCreateBuffer(enc->dpy, enc->vpp_ctx_id, VAProcPipelineParameterBufferType,
                                           (unsigned int)sizeof(pp), 1, &pp, &pp_buf);
    if (st != VA_STATUS_SUCCESS) {
        goto cleanup;
    }

    if (enc->libs.vaBeginPicture(enc->dpy, enc->vpp_ctx_id, enc->input_surface) != VA_STATUS_SUCCESS) {
        goto cleanup;
    }
    if (enc->libs.vaRenderPicture(enc->dpy, enc->vpp_ctx_id, &pp_buf, 1) != VA_STATUS_SUCCESS) {
        enc->libs.vaEndPicture(enc->dpy, enc->vpp_ctx_id);
        goto cleanup;
    }
    if (enc->libs.vaEndPicture(enc->dpy, enc->vpp_ctx_id) != VA_STATUS_SUCCESS) {
        goto cleanup;
    }

    rc = 0;

cleanup:
    if (pp_buf != VA_INVALID_ID) {
        enc->libs.vaDestroyBuffer(enc->dpy, pp_buf);
    }
    if (rc != 0 && cache_slot >= 0 && cache_slot < TR_VAAPI_DMABUF_CACHE_SIZE) {
        va_dmabuf_cache_entry_t *e = &enc->dmabuf_cache[cache_slot];
        if (e->surface != VA_INVALID_SURFACE) {
            enc->libs.vaDestroySurfaces(enc->dpy, &e->surface, 1);
            e->surface = VA_INVALID_SURFACE;
        }
        e->fd = -1;
        e->id = 0;
    }
    return rc;
}

/* -------------------------------------------------------------------------- */
/* Per-frame VA buffer helpers                                                */
/* -------------------------------------------------------------------------- */

static int add_buffer(tr_vaapi_ctx_t *enc, VABufferType type,
                      const void *data, unsigned int size,
                      VABufferID *list, int *count, int max_count) {
    if (*count >= max_count) {
        return -1;
    }
    VABufferID id = VA_INVALID_ID;
    VAStatus st = enc->libs.vaCreateBuffer(enc->dpy, enc->enc_ctx_id, type,
                                           size, 1, (void *)data, &id);
    if (st != VA_STATUS_SUCCESS || id == VA_INVALID_ID) {
        fprintf(stderr, "[vaapi] vaCreateBuffer(type=%d, size=%u) failed: %d\n",
                (int)type, size, st);
        return -1;
    }
    list[(*count)++] = id;
    return 0;
}

static int add_packed_header_bits(tr_vaapi_ctx_t *enc, VAEncPackedHeaderType hdr_type,
                                  const uint8_t *data, size_t len, uint32_t bit_length,
                                  VABufferID *list, int *count, int max_count) {
    if (len == 0 || bit_length == 0) {
        return -1;
    }
    VAEncPackedHeaderParameterBuffer param;
    memset(&param, 0, sizeof(param));
    param.type                = (uint32_t)hdr_type;
    param.bit_length          = bit_length;
    param.has_emulation_bytes = 1;

    if (add_buffer(enc, VAEncPackedHeaderParameterBufferType,
                   &param, (unsigned int)sizeof(param), list, count, max_count) != 0) {
        return -1;
    }
    return add_buffer(enc, VAEncPackedHeaderDataBufferType,
                      data, (unsigned int)len, list, count, max_count);
}

static int add_packed_header(tr_vaapi_ctx_t *enc, VAEncPackedHeaderType hdr_type,
                             const uint8_t *data, size_t len,
                             VABufferID *list, int *count, int max_count) {
    return add_packed_header_bits(enc, hdr_type, data, len, (uint32_t)(len * 8U),
                                  list, count, max_count);
}

static int add_rate_control_buffers(tr_vaapi_ctx_t *enc, bool include_fps,
                                    VABufferID *list, int *count, int max_count) {
    if (enc->rc_mode == VA_RC_CBR || enc->rc_mode == VA_RC_VBR) {
        va_misc_rc_t rc;
        memset(&rc, 0, sizeof(rc));
        rc.type                                 = VAEncMiscParameterTypeRateControl;
        rc.param.bits_per_second                = enc->bitrate_bps;
        rc.param.target_percentage              = (enc->rc_mode == VA_RC_CBR) ? 100U : 90U;
        rc.param.window_size                    = 500U; /* 500ms low-latency window */
        rc.param.initial_qp                     = 26U;
        rc.param.min_qp                         = 16U;
        rc.param.max_qp                         = 48U;
        rc.param.rc_flags.bits.disable_frame_skip   = 1;
        rc.param.rc_flags.bits.disable_bit_stuffing = 1;

        if (add_buffer(enc, VAEncMiscParameterBufferType,
                       &rc, (unsigned int)sizeof(rc), list, count, max_count) != 0) {
            return -1;
        }

        uint32_t vbv = compute_vbv_bits(enc->bitrate_bps);
        va_misc_hrd_t hrd;
        memset(&hrd, 0, sizeof(hrd));
        hrd.type                          = VAEncMiscParameterTypeHRD;
        hrd.param.buffer_size             = vbv;
        hrd.param.initial_buffer_fullness = vbv;

        if (add_buffer(enc, VAEncMiscParameterBufferType,
                       &hrd, (unsigned int)sizeof(hrd), list, count, max_count) != 0) {
            return -1;
        }
    }

    if (include_fps) {
        va_misc_fps_t fps_param;
        memset(&fps_param, 0, sizeof(fps_param));
        fps_param.type            = VAEncMiscParameterTypeFrameRate;
        fps_param.param.framerate = enc->fps & 0xFFFFU;
        if (add_buffer(enc, VAEncMiscParameterBufferType,
                       &fps_param, (unsigned int)sizeof(fps_param), list, count, max_count) != 0) {
            return -1;
        }
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* H.264 & HEVC frame parameter builders                                      */
/* -------------------------------------------------------------------------- */

static size_t pack_slice_annexb(const tr_bs_t *bs, const uint8_t *nal_hdr, size_t hdr_len,
                                uint8_t *out, size_t out_cap, uint32_t *out_bits) {
    size_t nbytes = (bs->bit_pos + 7U) / 8U;
    if (4U + hdr_len + nbytes > out_cap) {
        return 0;
    }
    out[0] = 0x00;
    out[1] = 0x00;
    out[2] = 0x00;
    out[3] = 0x01;
    memcpy(out + 4U, nal_hdr, hdr_len);

    size_t pos = 4U + hdr_len;
    uint32_t epb_count = 0;
    int zeros = 0;
    for (size_t i = 0; i < nbytes; i++) {
        uint8_t b = bs->buf[i];
        if (zeros == 2 && b <= 0x03U) {
            if (pos + 1U >= out_cap) {
                return 0;
            }
            out[pos++] = 0x03U;
            epb_count++;
            zeros = 0;
        }
        if (pos >= out_cap) {
            return 0;
        }
        out[pos++] = b;
        zeros = (b == 0x00U) ? (zeros + 1) : 0;
    }
    if (out_bits) {
        *out_bits = (uint32_t)((4U + hdr_len) * 8U + bs->bit_pos + epb_count * 8U);
    }
    return pos;
}

static size_t pack_h264_slice_hdr(const tr_vaapi_ctx_t *enc, bool is_idr,
                                  uint8_t *out, size_t out_cap, uint32_t *out_bits) {
    tr_bs_t bs;
    bs_init(&bs);

    bs_put_ue(&bs, 0);
    bs_put_ue(&bs, is_idr ? 7U : 5U);
    bs_put_ue(&bs, 0);
    bs_put_bits(&bs, enc->frame_num, 8);
    if (is_idr) {
        bs_put_ue(&bs, enc->idr_pic_id);
    }
    bs_put_bits(&bs, (uint32_t)(enc->poc & 0xFF), 8);
    if (!is_idr) {
        bs_put_bits(&bs, 0, 1);
        bs_put_bits(&bs, 0, 1);
    }
    if (is_idr) {
        bs_put_bits(&bs, 0, 1);
        bs_put_bits(&bs, 0, 1);
    } else {
        bs_put_bits(&bs, 0, 1);
    }
    if (!is_idr && enc->va_profile != VAProfileH264ConstrainedBaseline) {
        bs_put_ue(&bs, 0);
    }
    bs_put_se(&bs, 0);
    bs_put_ue(&bs, 0);
    bs_put_se(&bs, 0);
    bs_put_se(&bs, 0);

    const uint8_t hdr[1] = { is_idr ? 0x65U : 0x41U };
    return pack_slice_annexb(&bs, hdr, 1, out, out_cap, out_bits);
}

static size_t pack_hevc_slice_hdr(const tr_vaapi_ctx_t *enc, bool is_idr,
                                  uint8_t *out, size_t out_cap, uint32_t *out_bits) {
    tr_bs_t bs;
    bs_init(&bs);

    bs_put_bits(&bs, 1, 1);
    if (is_idr) {
        bs_put_bits(&bs, 0, 1);
    }
    const bool use_gpb = (enc->va_entrypoint == VAEntrypointEncSliceLP);
    bs_put_ue(&bs, 0);
    bs_put_ue(&bs, is_idr ? 2U : (use_gpb ? 0U : 1U));
    if (!is_idr) {
        bs_put_bits(&bs, (uint32_t)(enc->poc & 0xFF), 8);
        bs_put_bits(&bs, 1, 1);
        bs_put_bits(&bs, 0, 1);
        if (use_gpb) {
            bs_put_bits(&bs, 0, 1);
        }
        bs_put_ue(&bs, 0);
    }
    bs_put_se(&bs, 0);
    bs_put_bits(&bs, 1, 1);
    bs_rbsp_trailing(&bs);

    const uint8_t hdr[2] = { (uint8_t)((is_idr ? 19U : 1U) << 1), 0x01U };
    return pack_slice_annexb(&bs, hdr, 2, out, out_cap, out_bits);
}

static int build_h264_buffers(tr_vaapi_ctx_t *enc, bool is_idr,
                              VABufferID *bufs, int *nbufs, int max_bufs) {
    if (is_idr) {
        VAEncSequenceParameterBufferH264 seq;
        memset(&seq, 0, sizeof(seq));
        seq.seq_parameter_set_id   = 0;
        seq.level_idc              = enc->level_idc;
        seq.intra_period           = TR_VAAPI_GOP_LENGTH;
        seq.intra_idr_period       = TR_VAAPI_GOP_LENGTH;
        seq.ip_period              = 1; /* 0 B-frames */
        seq.bits_per_second        = enc->bitrate_bps;
        seq.max_num_ref_frames     = 1;
        seq.picture_width_in_mbs   = (uint16_t)(enc->aligned_w / 16U);
        seq.picture_height_in_mbs  = (uint16_t)(enc->aligned_h / 16U);

        seq.seq_fields.bits.chroma_format_idc                 = 1;
        seq.seq_fields.bits.frame_mbs_only_flag               = 1;
        seq.seq_fields.bits.direct_8x8_inference_flag         = 1;
        seq.seq_fields.bits.log2_max_frame_num_minus4         = 4;
        seq.seq_fields.bits.pic_order_cnt_type                = 0;
        seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 4;

        if (enc->aligned_w != enc->enc_w || enc->aligned_h != enc->enc_h) {
            seq.frame_cropping_flag      = 1;
            seq.frame_crop_right_offset  = (enc->aligned_w - enc->enc_w) / 2U;
            seq.frame_crop_bottom_offset = (enc->aligned_h - enc->enc_h) / 2U;
        }

        seq.vui_parameters_present_flag               = 1;
        seq.vui_fields.bits.timing_info_present_flag  = 1;
        seq.vui_fields.bits.fixed_frame_rate_flag     = 1;
        seq.vui_fields.bits.bitstream_restriction_flag = 1;
        seq.vui_fields.bits.motion_vectors_over_pic_boundaries_flag = 1;
        seq.vui_fields.bits.log2_max_mv_length_horizontal = 15;
        seq.vui_fields.bits.log2_max_mv_length_vertical   = 15;
        seq.num_units_in_tick                         = 1;
        seq.time_scale                                = enc->fps * 2U;

        if (add_buffer(enc, VAEncSequenceParameterBufferType,
                       &seq, (unsigned int)sizeof(seq), bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
        if (add_rate_control_buffers(enc, true, bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
    } else if (enc->bitrate_dirty) {
        if (add_rate_control_buffers(enc, false, bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
    }

    /* Picture parameters */
    VAEncPictureParameterBufferH264 pic;
    memset(&pic, 0, sizeof(pic));
    pic.CurrPic.picture_id          = enc->recon_surfaces[enc->cur_recon_idx];
    pic.CurrPic.frame_idx           = enc->frame_num;
    pic.CurrPic.flags               = 0;
    pic.CurrPic.TopFieldOrderCnt    = enc->poc;
    pic.CurrPic.BottomFieldOrderCnt = enc->poc;

    for (int i = 0; i < 16; i++) {
        pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
        pic.ReferenceFrames[i].flags      = VA_PICTURE_H264_INVALID;
    }
    if (!is_idr && enc->has_ref) {
        pic.ReferenceFrames[0].picture_id          = enc->recon_surfaces[enc->ref_recon_idx];
        pic.ReferenceFrames[0].frame_idx           = enc->prev_frame_num;
        pic.ReferenceFrames[0].flags               = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        pic.ReferenceFrames[0].TopFieldOrderCnt    = enc->prev_poc;
        pic.ReferenceFrames[0].BottomFieldOrderCnt = enc->prev_poc;
    }

    pic.coded_buf                      = enc->coded_buf;
    pic.pic_parameter_set_id           = 0;
    pic.seq_parameter_set_id           = 0;
    pic.frame_num                      = (uint16_t)enc->frame_num;
    pic.pic_init_qp                    = 26;
    pic.num_ref_idx_l0_active_minus1   = 0;
    pic.num_ref_idx_l1_active_minus1   = 0;

    pic.pic_fields.bits.idr_pic_flag                           = is_idr ? 1U : 0U;
    pic.pic_fields.bits.reference_pic_flag                     = 1U;
    pic.pic_fields.bits.entropy_coding_mode_flag               =
        (enc->va_profile != VAProfileH264ConstrainedBaseline) ? 1U : 0U;
    pic.pic_fields.bits.transform_8x8_mode_flag                =
        (enc->va_profile == VAProfileH264High) ? 1U : 0U;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1U;

    if (add_buffer(enc, VAEncPictureParameterBufferType,
                   &pic, (unsigned int)sizeof(pic), bufs, nbufs, max_bufs) != 0) {
        return -1;
    }

    if (is_idr) {
        if (enc->packed_hdr_caps & VA_ENC_PACKED_HEADER_SEQUENCE) {
            uint8_t sps_nal[256];
            size_t sps_len = pack_h264_sps(enc, sps_nal, sizeof(sps_nal));
            if (add_packed_header(enc, VAEncPackedHeaderSequence,
                                  sps_nal, sps_len, bufs, nbufs, max_bufs) != 0) {
                return -1;
            }
        }
        if (enc->packed_hdr_caps & VA_ENC_PACKED_HEADER_PICTURE) {
            uint8_t pps_nal[128];
            size_t pps_len = pack_h264_pps(enc, pps_nal, sizeof(pps_nal));
            if (add_packed_header(enc, VAEncPackedHeaderPicture,
                                  pps_nal, pps_len, bufs, nbufs, max_bufs) != 0) {
                return -1;
            }
        }
    }

    /* Single slice covering entire frame */
    VAEncSliceParameterBufferH264 slice;
    memset(&slice, 0, sizeof(slice));
    slice.macroblock_address = 0;
    slice.num_macroblocks    = (enc->aligned_w / 16U) * (enc->aligned_h / 16U);
    slice.macroblock_info    = VA_INVALID_ID;
    slice.slice_type         = is_idr ? 2U : 0U; /* 2=I, 0=P */
    slice.pic_parameter_set_id = 0;
    slice.idr_pic_id         = enc->idr_pic_id;
    slice.pic_order_cnt_lsb  = (uint16_t)(enc->poc & 0xFF);

    for (int i = 0; i < 32; i++) {
        slice.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList0[i].flags      = VA_PICTURE_H264_INVALID;
        slice.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
        slice.RefPicList1[i].flags      = VA_PICTURE_H264_INVALID;
    }
    if (!is_idr && enc->has_ref) {
        slice.RefPicList0[0] = pic.ReferenceFrames[0];
    }

    if (enc->packed_hdr_caps & VA_ENC_PACKED_HEADER_SLICE) {
        uint8_t slice_hdr[64];
        uint32_t slice_bits = 0;
        size_t slice_len = pack_h264_slice_hdr(enc, is_idr, slice_hdr, sizeof(slice_hdr), &slice_bits);
        if (add_packed_header_bits(enc, VAEncPackedHeaderSlice,
                                   slice_hdr, slice_len, slice_bits, bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
    }

    return add_buffer(enc, VAEncSliceParameterBufferType,
                      &slice, (unsigned int)sizeof(slice), bufs, nbufs, max_bufs);
}

static int build_hevc_buffers(tr_vaapi_ctx_t *enc, bool is_idr,
                              VABufferID *bufs, int *nbufs, int max_bufs) {
    if (is_idr) {
        VAEncSequenceParameterBufferHEVC seq;
        memset(&seq, 0, sizeof(seq));
        seq.general_profile_idc       = 1; /* Main */
        seq.general_level_idc         = enc->level_idc;
        seq.general_tier_flag         = 0;
        seq.intra_period              = TR_VAAPI_GOP_LENGTH;
        seq.intra_idr_period          = TR_VAAPI_GOP_LENGTH;
        seq.ip_period                 = 1; /* 0 B-frames */
        seq.bits_per_second           = enc->bitrate_bps;
        seq.pic_width_in_luma_samples  = (uint16_t)enc->aligned_w;
        seq.pic_height_in_luma_samples = (uint16_t)enc->aligned_h;

        seq.seq_fields.bits.chroma_format_idc = 1;
        seq.seq_fields.bits.low_delay_seq     = 1;

        seq.log2_min_luma_coding_block_size_minus3   = 0; /* 8x8 min CB */
        seq.log2_diff_max_min_luma_coding_block_size = 3; /* 64x64 CTU */
        seq.log2_min_transform_block_size_minus2     = 0; /* 4x4 min TB */
        seq.log2_diff_max_min_transform_block_size   = 3; /* 32x32 max TB */
        seq.max_transform_hierarchy_depth_inter      = 2;
        seq.max_transform_hierarchy_depth_intra      = 2;

        seq.vui_parameters_present_flag             = 1;
        seq.vui_fields.bits.vui_timing_info_present_flag = 1;
        seq.vui_num_units_in_tick                   = 1;
        seq.vui_time_scale                          = enc->fps;

        if (add_buffer(enc, VAEncSequenceParameterBufferType,
                       &seq, (unsigned int)sizeof(seq), bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
        if (add_rate_control_buffers(enc, true, bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
    } else if (enc->bitrate_dirty) {
        if (add_rate_control_buffers(enc, false, bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
    }

    /* Picture parameters */
    VAEncPictureParameterBufferHEVC pic;
    memset(&pic, 0, sizeof(pic));
    pic.decoded_curr_pic.picture_id    = enc->recon_surfaces[enc->cur_recon_idx];
    pic.decoded_curr_pic.pic_order_cnt = enc->poc;
    pic.decoded_curr_pic.flags         = 0;

    for (int i = 0; i < 15; i++) {
        pic.reference_frames[i].picture_id = VA_INVALID_SURFACE;
        pic.reference_frames[i].flags      = VA_PICTURE_HEVC_INVALID;
    }
    if (!is_idr && enc->has_ref) {
        pic.reference_frames[0].picture_id    = enc->recon_surfaces[enc->ref_recon_idx];
        pic.reference_frames[0].pic_order_cnt = enc->prev_poc;
        pic.reference_frames[0].flags         = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    }

    pic.coded_buf                              = enc->coded_buf;
    pic.collocated_ref_pic_index               = 0xFF;
    pic.pic_init_qp                            = 26;
    pic.diff_cu_qp_delta_depth                 = 3;
    pic.num_ref_idx_l0_default_active_minus1   = 0;
    pic.num_ref_idx_l1_default_active_minus1   = 0;
    pic.slice_pic_parameter_set_id             = 0;
    pic.nal_unit_type                          = is_idr ? 19U : 1U; /* IDR_W_RADL / TRAIL_R */

    pic.pic_fields.bits.idr_pic_flag                           = is_idr ? 1U : 0U;
    pic.pic_fields.bits.coding_type                            = is_idr ? 1U : 2U; /* 1=I, 2=P */
    pic.pic_fields.bits.reference_pic_flag                     = 1U;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag               = 1U;
    pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1U;

    if (add_buffer(enc, VAEncPictureParameterBufferType,
                   &pic, (unsigned int)sizeof(pic), bufs, nbufs, max_bufs) != 0) {
        return -1;
    }

    if (is_idr) {
        if (enc->packed_hdr_caps & VA_ENC_PACKED_HEADER_SEQUENCE) {
            uint8_t seq_nals[384];
            size_t vps_len = pack_hevc_vps(enc, seq_nals, sizeof(seq_nals));
            size_t sps_len = (vps_len > 0)
                ? pack_hevc_sps(enc, seq_nals + vps_len, sizeof(seq_nals) - vps_len)
                : 0;
            if (vps_len == 0 || sps_len == 0 ||
                add_packed_header(enc, VAEncPackedHeaderSequence,
                                  seq_nals, vps_len + sps_len, bufs, nbufs, max_bufs) != 0) {
                return -1;
            }
        }
        if (enc->packed_hdr_caps & VA_ENC_PACKED_HEADER_PICTURE) {
            uint8_t pps_nal[128];
            size_t pps_len = pack_hevc_pps(pps_nal, sizeof(pps_nal));
            if (add_packed_header(enc, VAEncPackedHeaderPicture,
                                  pps_nal, pps_len, bufs, nbufs, max_bufs) != 0) {
                return -1;
            }
        }
    }

    /* Single slice covering entire frame (64x64 CTUs) */
    const bool use_gpb = (enc->va_entrypoint == VAEntrypointEncSliceLP);
    VAEncSliceParameterBufferHEVC slice;
    memset(&slice, 0, sizeof(slice));
    slice.slice_segment_address      = 0;
    slice.num_ctu_in_slice           = ((enc->aligned_w + 63U) / 64U) *
                                       ((enc->aligned_h + 63U) / 64U);
    slice.slice_type                 = is_idr ? 2U : (use_gpb ? 0U : 1U);
    slice.slice_pic_parameter_set_id = 0;
    slice.max_num_merge_cand         = 5;
    slice.slice_fields.bits.last_slice_of_pic_flag = 1U;
    slice.slice_fields.bits.slice_loop_filter_across_slices_enabled_flag = 1U;

    for (int i = 0; i < 15; i++) {
        slice.ref_pic_list0[i].picture_id = VA_INVALID_SURFACE;
        slice.ref_pic_list0[i].flags      = VA_PICTURE_HEVC_INVALID;
        slice.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
        slice.ref_pic_list1[i].flags      = VA_PICTURE_HEVC_INVALID;
    }
    if (!is_idr && enc->has_ref) {
        slice.ref_pic_list0[0] = pic.reference_frames[0];
        if (use_gpb) {
            slice.ref_pic_list1[0] = pic.reference_frames[0];
        }
    }

    if (enc->packed_hdr_caps & VA_ENC_PACKED_HEADER_SLICE) {
        uint8_t slice_hdr[64];
        uint32_t slice_bits = 0;
        size_t slice_len = pack_hevc_slice_hdr(enc, is_idr, slice_hdr, sizeof(slice_hdr), &slice_bits);
        if (add_packed_header_bits(enc, VAEncPackedHeaderSlice,
                                   slice_hdr, slice_len, slice_bits, bufs, nbufs, max_bufs) != 0) {
            return -1;
        }
    }

    return add_buffer(enc, VAEncSliceParameterBufferType,
                      &slice, (unsigned int)sizeof(slice), bufs, nbufs, max_bufs);
}

/* -------------------------------------------------------------------------- */
/* Public backend entrypoints (wired into tr_encoder.c)                       */
/* -------------------------------------------------------------------------- */

static void compute_encode_dims(uint32_t src_w, uint32_t src_h,
                                uint32_t max_w, uint32_t max_h,
                                bool is_hevc,
                                uint32_t *out_w, uint32_t *out_h) {
    if (is_hevc) {
        if (max_w == 0U || max_w > 3840U) max_w = 3840U;
        if (max_h == 0U || max_h > 2160U) max_h = 2160U;
    }

    uint32_t ew = (src_w > 1U) ? (src_w & ~1U) : 2U;
    uint32_t eh = (src_h > 1U) ? (src_h & ~1U) : 2U;

    uint32_t lim_w = (max_w >= 64U) ? (max_w & ~15U) : 0U;
    uint32_t lim_h = (max_h >= 64U) ? (max_h & ~15U) : 0U;

    uint32_t aw = (ew + 15U) & ~15U;
    uint32_t ah = (eh + 15U) & ~15U;

    if ((lim_w > 0U && aw > lim_w) || (lim_h > 0U && ah > lim_h)) {
        double sx = (lim_w > 0U && aw > lim_w) ? ((double)lim_w / (double)src_w) : 1.0;
        double sy = (lim_h > 0U && ah > lim_h) ? ((double)lim_h / (double)src_h) : 1.0;
        double s = (sx < sy) ? sx : sy;
        ew = (uint32_t)((double)src_w * s) & ~1U;
        eh = (uint32_t)((double)src_h * s) & ~1U;
        if (ew < 16U) ew = 16U;
        if (eh < 16U) eh = 16U;
        if (lim_w > 0U && ((ew + 15U) & ~15U) > lim_w) ew = lim_w;
        if (lim_h > 0U && ((eh + 15U) & ~15U) > lim_h) eh = lim_h;
    }

    *out_w = ew;
    *out_h = eh;
}

static void vaapi_free_encode_resources(tr_vaapi_ctx_t *enc) {
    if (!enc->dpy) {
        return;
    }
    if (enc->has_upload_image) {
        enc->libs.vaDestroyImage(enc->dpy, enc->upload_image.image_id);
        enc->has_upload_image = false;
    }
    if (enc->vpp_ctx_id != VA_INVALID_ID) {
        enc->libs.vaDestroyContext(enc->dpy, enc->vpp_ctx_id);
        enc->vpp_ctx_id = VA_INVALID_ID;
    }
    if (enc->vpp_cfg_id != VA_INVALID_ID) {
        enc->libs.vaDestroyConfig(enc->dpy, enc->vpp_cfg_id);
        enc->vpp_cfg_id = VA_INVALID_ID;
    }
    enc->vpp_ready = false;

    if (enc->coded_buf != VA_INVALID_ID) {
        enc->libs.vaDestroyBuffer(enc->dpy, enc->coded_buf);
        enc->coded_buf = VA_INVALID_ID;
    }
    if (enc->enc_ctx_id != VA_INVALID_ID) {
        enc->libs.vaDestroyContext(enc->dpy, enc->enc_ctx_id);
        enc->enc_ctx_id = VA_INVALID_ID;
    }

    VASurfaceID surfs[3];
    int nsurfs = 0;
    if (enc->input_surface != VA_INVALID_SURFACE) {
        surfs[nsurfs++] = enc->input_surface;
        enc->input_surface = VA_INVALID_SURFACE;
    }
    for (int i = 0; i < 2; i++) {
        if (enc->recon_surfaces[i] != VA_INVALID_SURFACE) {
            surfs[nsurfs++] = enc->recon_surfaces[i];
            enc->recon_surfaces[i] = VA_INVALID_SURFACE;
        }
    }
    if (nsurfs > 0) {
        enc->libs.vaDestroySurfaces(enc->dpy, surfs, nsurfs);
    }
}

static bool vaapi_alloc_encode_resources(tr_vaapi_ctx_t *enc) {
    enc->aligned_w = (enc->enc_w + 15U) & ~15U;
    enc->aligned_h = (enc->enc_h + 15U) & ~15U;
    enc->level_idc = (enc->codec == TR_CODEC_HEVC)
        ? compute_hevc_level_idc(enc->enc_w, enc->enc_h, enc->fps)
        : compute_h264_level_idc(enc->enc_w, enc->enc_h, enc->fps);

    VASurfaceAttrib surf_attrib;
    memset(&surf_attrib, 0, sizeof(surf_attrib));
    surf_attrib.type          = VASurfaceAttribPixelFormat;
    surf_attrib.flags         = VA_SURFACE_ATTRIB_SETTABLE;
    surf_attrib.value.type    = VAGenericValueTypeInteger;
    surf_attrib.value.value.i = (int32_t)VA_FOURCC_NV12;

    VASurfaceID surfs[3] = { VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE };
    VAStatus st = enc->libs.vaCreateSurfaces(enc->dpy, VA_RT_FORMAT_YUV420,
                                             enc->aligned_w, enc->aligned_h,
                                             surfs, 3, &surf_attrib, 1);
    if (st != VA_STATUS_SUCCESS) {
        st = enc->libs.vaCreateSurfaces(enc->dpy, VA_RT_FORMAT_YUV420,
                                        enc->aligned_w, enc->aligned_h,
                                        surfs, 3, NULL, 0);
        if (st != VA_STATUS_SUCCESS) {
            fprintf(stderr, "[vaapi] vaCreateSurfaces(NV12) failed: %d\n", st);
            return false;
        }
    }
    enc->input_surface     = surfs[0];
    enc->recon_surfaces[0] = surfs[1];
    enc->recon_surfaces[1] = surfs[2];

    st = enc->libs.vaCreateContext(enc->dpy, enc->enc_cfg_id,
                                   (int)enc->aligned_w, (int)enc->aligned_h,
                                   VA_PROGRESSIVE, surfs, 3, &enc->enc_ctx_id);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateContext failed: %d\n", st);
        vaapi_free_encode_resources(enc);
        return false;
    }

    unsigned int coded_size = enc->aligned_w * enc->aligned_h * 3U / 2U;
    if (coded_size < 1024U * 1024U) {
        coded_size = 1024U * 1024U;
    }
    st = enc->libs.vaCreateBuffer(enc->dpy, enc->enc_ctx_id, VAEncCodedBufferType,
                                  coded_size, 1, NULL, &enc->coded_buf);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateBuffer(VAEncCodedBufferType) failed: %d\n", st);
        vaapi_free_encode_resources(enc);
        return false;
    }

    enc->frame_num     = 0;
    enc->poc           = 0;
    enc->idr_pic_id    = 0;
    enc->cur_recon_idx = 0;
    enc->ref_recon_idx = 0;
    enc->first_frame   = true;
    enc->has_ref       = false;
    return true;
}

static bool vaapi_try_downscale_locked(tr_vaapi_ctx_t *enc) {
    uint32_t target_w = 0U, target_h = 0U;
    if (enc->aligned_w > 3840U || enc->aligned_h > 2160U) {
        target_w = 3840U;
        target_h = 2160U;
    } else if (enc->aligned_w > 1920U || enc->aligned_h > 1080U) {
        target_w = 1920U;
        target_h = 1080U;
    } else {
        return false;
    }
    uint32_t fb_w = (enc->max_pic_w > 0U && enc->max_pic_w < target_w) ? enc->max_pic_w : target_w;
    uint32_t fb_h = (enc->max_pic_h > 0U && enc->max_pic_h < target_h) ? enc->max_pic_h : target_h;
    uint32_t new_w = 0, new_h = 0;
    compute_encode_dims(enc->width, enc->height, fb_w, fb_h,
                        enc->codec == TR_CODEC_HEVC, &new_w, &new_h);
    if (new_w == enc->enc_w && new_h == enc->enc_h) {
        return false;
    }

    dmabuf_cache_clear(enc);
    vaapi_free_encode_resources(enc);
    enc->enc_w = new_w;
    enc->enc_h = new_h;
    if (!vaapi_alloc_encode_resources(enc)) {
        return false;
    }
    fprintf(stderr, "[vaapi] %s %ux%u scaled to %ux%u\n",
            enc->backend_tag, enc->width, enc->height, enc->enc_w, enc->enc_h);
    return true;
}

void tr_vaapi_destroy(void *ctx_ptr) {
    tr_vaapi_ctx_t *enc = (tr_vaapi_ctx_t *)ctx_ptr;
    if (!enc) {
        return;
    }

    pthread_mutex_lock(&enc->lock);

    if (enc->dpy) {
        dmabuf_cache_clear(enc);
        vaapi_free_encode_resources(enc);
        if (enc->enc_cfg_id != VA_INVALID_ID) {
            enc->libs.vaDestroyConfig(enc->dpy, enc->enc_cfg_id);
            enc->enc_cfg_id = VA_INVALID_ID;
        }
        enc->libs.vaTerminate(enc->dpy);
        enc->dpy = NULL;
    }

    if (enc->drm_fd >= 0) {
        close(enc->drm_fd);
        enc->drm_fd = -1;
    }

    free(enc->pkt_buf);
    enc->pkt_buf = NULL;
    enc->pkt_cap = 0;

    unload_libs(&enc->libs);
    pthread_mutex_unlock(&enc->lock);
    pthread_mutex_destroy(&enc->lock);
    free(enc);
}

void *tr_vaapi_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->width == 0 || cfg->height == 0) {
        return NULL;
    }

    tr_vaapi_ctx_t *enc = (tr_vaapi_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        return NULL;
    }
    pthread_mutex_init(&enc->lock, NULL);

    enc->drm_fd            = -1;
    enc->enc_cfg_id        = VA_INVALID_ID;
    enc->enc_ctx_id        = VA_INVALID_ID;
    enc->vpp_cfg_id        = VA_INVALID_ID;
    enc->vpp_ctx_id        = VA_INVALID_ID;
    enc->input_surface     = VA_INVALID_SURFACE;
    enc->recon_surfaces[0] = VA_INVALID_SURFACE;
    enc->recon_surfaces[1] = VA_INVALID_SURFACE;
    enc->coded_buf         = VA_INVALID_ID;
    for (int i = 0; i < TR_VAAPI_DMABUF_CACHE_SIZE; i++) {
        enc->dmabuf_cache[i].fd      = -1;
        enc->dmabuf_cache[i].surface = VA_INVALID_SURFACE;
    }

    enc->codec            = cfg->codec;
    enc->width            = cfg->width;
    enc->height           = cfg->height;
    enc->fps              = cfg->fps > 0 ? cfg->fps : 60U;
    enc->bitrate_bps      = cfg->bitrate_bps > 0 ? cfg->bitrate_bps : 8000000U;
    enc->h264_profile_idc = cfg->h264_profile_idc ? cfg->h264_profile_idc : 100U;
    enc->on_pkt           = on_pkt;
    enc->userdata         = userdata;
    enc->first_frame      = true;
    snprintf(enc->backend_tag, sizeof(enc->backend_tag), "%s",
             cfg->codec == TR_CODEC_HEVC ? "vaapi_hevc" : "vaapi_h264");

    if (!load_libs(&enc->libs)) {
        tr_vaapi_destroy(enc);
        return NULL;
    }

    if (!open_vaapi_display(&enc->libs, enc->codec, enc->h264_profile_idc,
                            &enc->drm_fd, &enc->dpy,
                            &enc->va_profile, &enc->va_entrypoint,
                            &enc->rc_mode, &enc->packed_hdr_caps)) {
        tr_vaapi_destroy(enc);
        return NULL;
    }

    uint32_t max_pic_w = 0;
    uint32_t max_pic_h = 0;
    VAConfigAttrib dim_attribs[2];
    dim_attribs[0].type  = VAConfigAttribMaxPictureWidth;
    dim_attribs[0].value = 0;
    dim_attribs[1].type  = VAConfigAttribMaxPictureHeight;
    dim_attribs[1].value = 0;
    if (enc->libs.vaGetConfigAttributes(enc->dpy, enc->va_profile, enc->va_entrypoint,
                                        dim_attribs, 2) == VA_STATUS_SUCCESS) {
        if (dim_attribs[0].value != VA_ATTRIB_NOT_SUPPORTED && dim_attribs[0].value >= 256U) {
            max_pic_w = dim_attribs[0].value;
        }
        if (dim_attribs[1].value != VA_ATTRIB_NOT_SUPPORTED && dim_attribs[1].value >= 256U) {
            max_pic_h = dim_attribs[1].value;
        }
    }

    enc->max_pic_w = max_pic_w;
    enc->max_pic_h = max_pic_h;
    compute_encode_dims(cfg->width, cfg->height, max_pic_w, max_pic_h,
                        enc->codec == TR_CODEC_HEVC, &enc->enc_w, &enc->enc_h);

    /* Create encode VAConfig */
    VAConfigAttrib cfg_attribs[3];
    int nattribs = 0;
    cfg_attribs[nattribs].type  = VAConfigAttribRTFormat;
    cfg_attribs[nattribs].value = VA_RT_FORMAT_YUV420;
    nattribs++;

    cfg_attribs[nattribs].type  = VAConfigAttribRateControl;
    cfg_attribs[nattribs].value = enc->rc_mode;
    nattribs++;

    uint32_t want_packed = enc->packed_hdr_caps &
                           (VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE |
                            VA_ENC_PACKED_HEADER_SLICE);
    if (want_packed != 0) {
        cfg_attribs[nattribs].type  = VAConfigAttribEncPackedHeaders;
        cfg_attribs[nattribs].value = want_packed;
        nattribs++;
    }
    enc->packed_hdr_caps = want_packed;

    VAStatus st = enc->libs.vaCreateConfig(enc->dpy, enc->va_profile, enc->va_entrypoint,
                                           cfg_attribs, nattribs, &enc->enc_cfg_id);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaCreateConfig failed: %d\n", st);
        tr_vaapi_destroy(enc);
        return NULL;
    }

    if (!vaapi_alloc_encode_resources(enc)) {
        tr_vaapi_destroy(enc);
        return NULL;
    }

    if (enc->enc_w != enc->width || enc->enc_h != enc->height) {
        fprintf(stderr, "[vaapi] %s %ux%u scaled to %ux%u\n",
                enc->backend_tag, enc->width, enc->height, enc->enc_w, enc->enc_h);
    }

    return enc;
}

int tr_vaapi_encode(void *ctx_ptr, const tr_frame_t *frame, bool force_idr) {
    tr_vaapi_ctx_t *enc = (tr_vaapi_ctx_t *)ctx_ptr;
    if (!enc || !frame) {
        return -1;
    }
    if (frame->width != enc->width || frame->height != enc->height) {
        return -1;
    }
    if (frame->is_dmabuf) {
        if (frame->dmabuf_fd < 0) {
            return -1;
        }
    } else if (!frame->shm_data) {
        return -1;
    }

    pthread_mutex_lock(&enc->lock);

    double t0 = mono_ms();
    int rc = -1;
    VABufferID bufs[16];
    int nbufs = 0;
    bool mapped = false;
    bool retried_downscale = false;

retry_encode:
    nbufs = 0;
    mapped = false;

    /* Stage 1: ingest frame into enc->input_surface (NV12) */
    if (frame->is_dmabuf) {
        if (import_dmabuf_via_vpp(enc, frame) != 0) {
            goto done;
        }
    } else {
        if (upload_shm_to_nv12(enc, frame) != 0) {
            goto done;
        }
    }

    /* Stage 2: build sequence/picture/slice/RC/packed-header VA buffers */
    bool is_idr = force_idr || enc->first_frame || !enc->has_ref;
    if (is_idr) {
        enc->frame_num = 0;
        enc->poc       = 0;
        if (!enc->first_frame) {
            enc->idr_pic_id++;
        }
    }

    if (enc->codec == TR_CODEC_HEVC) {
        if (build_hevc_buffers(enc, is_idr, bufs, &nbufs, 16) != 0) {
            goto done;
        }
    } else {
        if (build_h264_buffers(enc, is_idr, bufs, &nbufs, 16) != 0) {
            goto done;
        }
    }

    /* Stage 3: submit encode job */
    VAStatus st = enc->libs.vaBeginPicture(enc->dpy, enc->enc_ctx_id, enc->input_surface);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaBeginPicture failed: %d\n", st);
        goto done;
    }
    st = enc->libs.vaRenderPicture(enc->dpy, enc->enc_ctx_id, bufs, nbufs);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaRenderPicture failed: %d\n", st);
        enc->libs.vaEndPicture(enc->dpy, enc->enc_ctx_id);
        goto done;
    }
    st = enc->libs.vaEndPicture(enc->dpy, enc->enc_ctx_id);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaEndPicture failed: %d\n", st);
        goto done;
    }

    st = enc->libs.vaSyncSurface(enc->dpy, enc->input_surface);
    if (st != VA_STATUS_SUCCESS) {
        fprintf(stderr, "[vaapi] vaSyncSurface failed: %d\n", st);
        goto done;
    }

    /* Stage 4: map coded bitstream and emit packet */
    VACodedBufferSegment *seg = NULL;
    st = enc->libs.vaMapBuffer(enc->dpy, enc->coded_buf, (void **)&seg);
    if (st != VA_STATUS_SUCCESS || !seg) {
        if (st == VA_STATUS_ERROR_ENCODING_ERROR && !retried_downscale) {
            for (int i = 0; i < nbufs; i++) {
                enc->libs.vaDestroyBuffer(enc->dpy, bufs[i]);
            }
            nbufs = 0;
            if (vaapi_try_downscale_locked(enc)) {
                retried_downscale = true;
                force_idr = true;
                goto retry_encode;
            }
        }
        fprintf(stderr, "[vaapi] vaMapBuffer(coded_buf) failed: %d\n", st);
        goto done;
    }
    mapped = true;

    double encode_ms = mono_ms() - t0;

    if (seg->next == NULL) {
        if (seg->buf && seg->size > 0) {
            tr_encoded_pkt_t pkt;
            pkt.data        = (const uint8_t *)seg->buf;
            pkt.size        = (size_t)seg->size;
            pkt.pts_us      = frame->pts_us;
            pkt.is_keyframe = is_idr;
            pkt.encode_ms   = encode_ms;
            enc->on_pkt(&pkt, enc->userdata);
        }
    } else {
        size_t total = 0;
        for (VACodedBufferSegment *s = seg; s; s = (VACodedBufferSegment *)s->next) {
            total += (size_t)s->size;
        }
        if (total > 0) {
            if (total > enc->pkt_cap) {
                uint8_t *nb = (uint8_t *)realloc(enc->pkt_buf, total);
                if (!nb) {
                    goto done;
                }
                enc->pkt_buf = nb;
                enc->pkt_cap = total;
            }
            size_t off = 0;
            for (VACodedBufferSegment *s = seg; s; s = (VACodedBufferSegment *)s->next) {
                if (s->buf && s->size > 0) {
                    memcpy(enc->pkt_buf + off, s->buf, (size_t)s->size);
                    off += (size_t)s->size;
                }
            }
            tr_encoded_pkt_t pkt;
            pkt.data        = enc->pkt_buf;
            pkt.size        = total;
            pkt.pts_us      = frame->pts_us;
            pkt.is_keyframe = is_idr;
            pkt.encode_ms   = encode_ms;
            enc->on_pkt(&pkt, enc->userdata);
        }
    }

    /* Update reference tracking for next P-frame */
    enc->first_frame    = false;
    enc->bitrate_dirty  = false;
    enc->has_ref        = true;
    enc->ref_recon_idx  = enc->cur_recon_idx;
    enc->cur_recon_idx ^= 1;
    enc->prev_frame_num = enc->frame_num;
    enc->prev_poc       = enc->poc;
    enc->frame_num      = (enc->frame_num + 1U) & 0xFFU;
    enc->poc           += (enc->codec == TR_CODEC_HEVC) ? 1 : 2;

    rc = 0;

done:
    if (mapped) {
        enc->libs.vaUnmapBuffer(enc->dpy, enc->coded_buf);
    }
    for (int i = 0; i < nbufs; i++) {
        enc->libs.vaDestroyBuffer(enc->dpy, bufs[i]);
    }
    pthread_mutex_unlock(&enc->lock);
    return rc;
}

int tr_vaapi_set_bitrate(void *ctx_ptr, uint32_t bitrate_bps) {
    tr_vaapi_ctx_t *enc = (tr_vaapi_ctx_t *)ctx_ptr;
    if (!enc || bitrate_bps == 0) {
        return -1;
    }

    pthread_mutex_lock(&enc->lock);
    if (bitrate_bps != enc->bitrate_bps) {
        enc->bitrate_bps   = bitrate_bps;
        enc->bitrate_dirty = true;
    }
    pthread_mutex_unlock(&enc->lock);
    return 0;
}

const char *tr_vaapi_backend_name(const void *ctx_ptr) {
    const tr_vaapi_ctx_t *enc = (const tr_vaapi_ctx_t *)ctx_ptr;
    return enc ? enc->backend_tag : "vaapi";
}

bool tr_vaapi_supports_hevc(void) {
    static pthread_mutex_t probe_lock = PTHREAD_MUTEX_INITIALIZER;
    static int cached = -1;

    pthread_mutex_lock(&probe_lock);
    if (cached >= 0) {
        bool res = (cached == 1);
        pthread_mutex_unlock(&probe_lock);
        return res;
    }

    bool supported = false;
    vaapi_libs_t libs;
    if (load_libs(&libs)) {
        int fd = -1;
        VADisplay dpy = NULL;
        VAProfile profile = VAProfileNone;
        VAEntrypoint ep = VAEntrypointEncSlice;
        uint32_t rc = 0, packed = 0;
        if (open_vaapi_display(&libs, TR_CODEC_HEVC, 0, &fd, &dpy, &profile, &ep, &rc, &packed)) {
            supported = true;
            libs.vaTerminate(dpy);
            close(fd);
        }
        unload_libs(&libs);
    }

    cached = supported ? 1 : 0;
    pthread_mutex_unlock(&probe_lock);
    return supported;
}

bool tr_vaapi_probe(bool *has_h264, bool *has_hevc, char *vendor_out, size_t vendor_cap) {
    if (has_h264) *has_h264 = false;
    if (has_hevc) *has_hevc = false;
    if (vendor_out && vendor_cap > 0) vendor_out[0] = '\0';

    bool h264 = false, hevc = false;
    vaapi_libs_t libs;
    if (load_libs(&libs)) {
        int fd = -1;
        VADisplay dpy = NULL;
        VAProfile profile = VAProfileNone;
        VAEntrypoint ep = VAEntrypointEncSlice;
        uint32_t rc = 0, packed = 0;

        if (open_vaapi_display(&libs, TR_CODEC_H264, 0, &fd, &dpy, &profile, &ep, &rc, &packed)) {
            h264 = true;
            if (vendor_out && vendor_cap > 0 && libs.vaQueryVendorString) {
                const char *v = libs.vaQueryVendorString(dpy);
                if (v) snprintf(vendor_out, vendor_cap, "%s", v);
            }
            libs.vaTerminate(dpy);
            close(fd);
        }

        fd = -1;
        dpy = NULL;
        if (open_vaapi_display(&libs, TR_CODEC_HEVC, 0, &fd, &dpy, &profile, &ep, &rc, &packed)) {
            hevc = true;
            if (vendor_out && vendor_cap > 0 && !vendor_out[0] && libs.vaQueryVendorString) {
                const char *v = libs.vaQueryVendorString(dpy);
                if (v) snprintf(vendor_out, vendor_cap, "%s", v);
            }
            libs.vaTerminate(dpy);
            close(fd);
        }

        unload_libs(&libs);
    }

    if (has_h264) *has_h264 = h264;
    if (has_hevc) *has_hevc = hevc;
    return h264 || hevc;
}
