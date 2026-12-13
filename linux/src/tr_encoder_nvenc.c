#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tr_encoder.h"
#include "tr_nvenc_abi.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* DRM FourCC helpers */
#define TR_FOURCC(a, b, c, d) \
    ((uint32_t)(a) | ((uint32_t)(b) << 8) | ((uint32_t)(c) << 16) | ((uint32_t)(d) << 24))
#define TR_DRM_FORMAT_ABGR8888 TR_FOURCC('A', 'B', '2', '4')
#define TR_DRM_FORMAT_XBGR8888 TR_FOURCC('X', 'B', '2', '4')

typedef struct {
    void *cuda_so;
    void *nvenc_so;

    PFN_cuInit             cuInit;
    PFN_cuDeviceGetCount   cuDeviceGetCount;
    PFN_cuDeviceGet        cuDeviceGet;
    PFN_cuCtxCreate_v2     cuCtxCreate;
    PFN_cuCtxDestroy_v2    cuCtxDestroy;
    PFN_cuCtxPushCurrent_v2 cuCtxPushCurrent;
    PFN_cuCtxPopCurrent_v2 cuCtxPopCurrent;
    PFN_cuMemAllocPitch_v2 cuMemAllocPitch;
    PFN_cuMemFree_v2       cuMemFree;
    PFN_cuMemcpy2DAsync_v2 cuMemcpy2DAsync;
    PFN_cuMemcpy2D_v2      cuMemcpy2D;

    PFN_NvEncodeAPIGetMaxSupportedVersion getMaxSupportedVersion;
    PFN_NvEncodeAPICreateInstance         createInstance;
    NV_ENCODE_API_FUNCTION_LIST           fn;
} nvenc_libs_t;

typedef struct tr_nvenc_ctx {
    pthread_mutex_t lock;
    nvenc_libs_t    libs;
    CUcontext       cu_ctx;
    void           *nv_enc;

    tr_codec_t      codec;
    uint32_t        width;
    uint32_t        height;
    uint32_t        fps;
    uint32_t        bitrate_bps;
    char            backend_tag[24];

    NV_ENC_CONFIG            enc_cfg;
    NV_ENC_INITIALIZE_PARAMS init_params;

    CUdeviceptr           cu_buf;
    size_t                cu_pitch;
    NV_ENC_BUFFER_FORMAT  buf_fmt;
    NV_ENC_REGISTERED_PTR reg_res;
    NV_ENC_OUTPUT_PTR     bitstream_buf;

    uint32_t     frame_idx;
    bool         first_frame;
    tr_packet_cb on_pkt;
    void        *userdata;
} tr_nvenc_ctx_t;

static double mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static bool guid_eq(const NV_ENC_GUID *a, const NV_ENC_GUID *b) {
    return memcmp(a, b, sizeof(NV_ENC_GUID)) == 0;
}

static void unload_libs(nvenc_libs_t *l) {
    if (l->nvenc_so) {
        dlclose(l->nvenc_so);
        l->nvenc_so = NULL;
    }
    if (l->cuda_so) {
        dlclose(l->cuda_so);
        l->cuda_so = NULL;
    }
}

static bool load_libs(nvenc_libs_t *l) {
    memset(l, 0, sizeof(*l));

    l->cuda_so = dlopen("libcuda.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!l->cuda_so) {
        return false;
    }

    l->nvenc_so = dlopen("libnvidia-encode.so.1", RTLD_LAZY | RTLD_LOCAL);
    if (!l->nvenc_so) {
        unload_libs(l);
        return false;
    }

    /* Resolve CUDA Driver API symbols */
    l->cuInit           = (PFN_cuInit)dlsym(l->cuda_so, "cuInit");
    l->cuDeviceGetCount = (PFN_cuDeviceGetCount)dlsym(l->cuda_so, "cuDeviceGetCount");
    l->cuDeviceGet      = (PFN_cuDeviceGet)dlsym(l->cuda_so, "cuDeviceGet");
    l->cuCtxCreate      = (PFN_cuCtxCreate_v2)dlsym(l->cuda_so, "cuCtxCreate_v2");
    l->cuCtxDestroy     = (PFN_cuCtxDestroy_v2)dlsym(l->cuda_so, "cuCtxDestroy_v2");
    l->cuCtxPushCurrent = (PFN_cuCtxPushCurrent_v2)dlsym(l->cuda_so, "cuCtxPushCurrent_v2");
    l->cuCtxPopCurrent  = (PFN_cuCtxPopCurrent_v2)dlsym(l->cuda_so, "cuCtxPopCurrent_v2");
    l->cuMemAllocPitch  = (PFN_cuMemAllocPitch_v2)dlsym(l->cuda_so, "cuMemAllocPitch_v2");
    l->cuMemFree        = (PFN_cuMemFree_v2)dlsym(l->cuda_so, "cuMemFree_v2");
    l->cuMemcpy2DAsync  = (PFN_cuMemcpy2DAsync_v2)dlsym(l->cuda_so, "cuMemcpy2DAsync_v2");
    l->cuMemcpy2D       = (PFN_cuMemcpy2D_v2)dlsym(l->cuda_so, "cuMemcpy2D_v2");

    if (!l->cuInit || !l->cuDeviceGetCount || !l->cuDeviceGet ||
        !l->cuCtxCreate || !l->cuCtxDestroy || !l->cuCtxPushCurrent ||
        !l->cuCtxPopCurrent || !l->cuMemAllocPitch || !l->cuMemFree ||
        (!l->cuMemcpy2DAsync && !l->cuMemcpy2D)) {
        unload_libs(l);
        return false;
    }

    /* Resolve NVENC entrypoints */
    l->getMaxSupportedVersion = (PFN_NvEncodeAPIGetMaxSupportedVersion)
        dlsym(l->nvenc_so, "NvEncodeAPIGetMaxSupportedVersion");
    l->createInstance = (PFN_NvEncodeAPICreateInstance)
        dlsym(l->nvenc_so, "NvEncodeAPICreateInstance");

    if (!l->getMaxSupportedVersion || !l->createInstance) {
        unload_libs(l);
        return false;
    }

    uint32_t max_ver = 0;
    if (l->getMaxSupportedVersion(&max_ver) != NV_ENC_SUCCESS) {
        unload_libs(l);
        return false;
    }
    uint32_t max_major = max_ver >> 4;
    if (max_major < NVENCAPI_MAJOR_VERSION) {
        fprintf(stderr, "[nvenc] driver NVENC API %u.%u < required %u.%u\n",
                max_major, max_ver & 0xFU, NVENCAPI_MAJOR_VERSION, NVENCAPI_MINOR_VERSION);
        unload_libs(l);
        return false;
    }

    memset(&l->fn, 0, sizeof(l->fn));
    l->fn.version = NV_ENCODE_API_FUNCTION_LIST_VER;
    if (l->createInstance(&l->fn) != NV_ENC_SUCCESS) {
        unload_libs(l);
        return false;
    }

    if (!l->fn.nvEncOpenEncodeSessionEx || !l->fn.nvEncGetEncodeGUIDCount ||
        !l->fn.nvEncGetEncodeGUIDs || !l->fn.nvEncGetEncodePresetConfigEx ||
        !l->fn.nvEncInitializeEncoder || !l->fn.nvEncCreateBitstreamBuffer ||
        !l->fn.nvEncDestroyBitstreamBuffer || !l->fn.nvEncRegisterResource ||
        !l->fn.nvEncUnregisterResource || !l->fn.nvEncMapInputResource ||
        !l->fn.nvEncUnmapInputResource || !l->fn.nvEncEncodePicture ||
        !l->fn.nvEncLockBitstream || !l->fn.nvEncUnlockBitstream ||
        !l->fn.nvEncReconfigureEncoder || !l->fn.nvEncDestroyEncoder) {
        unload_libs(l);
        return false;
    }

    return true;
}

static bool codec_guid_supported(const nvenc_libs_t *l, void *nv_enc, const NV_ENC_GUID *target) {
    uint32_t count = 0;
    if (l->fn.nvEncGetEncodeGUIDCount(nv_enc, &count) != NV_ENC_SUCCESS || count == 0) {
        return false;
    }
    if (count > 32) {
        count = 32;
    }
    NV_ENC_GUID guids[32];
    uint32_t actual = 0;
    if (l->fn.nvEncGetEncodeGUIDs(nv_enc, guids, count, &actual) != NV_ENC_SUCCESS) {
        return false;
    }
    for (uint32_t i = 0; i < actual; i++) {
        if (guid_eq(&guids[i], target)) {
            return true;
        }
    }
    return false;
}

static int register_cuda_input(tr_nvenc_ctx_t *enc, NV_ENC_BUFFER_FORMAT fmt) {
    if (enc->reg_res) {
        enc->libs.fn.nvEncUnregisterResource(enc->nv_enc, enc->reg_res);
        enc->reg_res = NULL;
    }

    NV_ENC_REGISTER_RESOURCE reg;
    memset(&reg, 0, sizeof(reg));
    reg.version            = NV_ENC_REGISTER_RESOURCE_VER;
    reg.resourceType       = NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR;
    reg.width              = enc->width;
    reg.height             = enc->height;
    reg.pitch              = (uint32_t)enc->cu_pitch;
    reg.resourceToRegister = (void *)(uintptr_t)enc->cu_buf;
    reg.bufferFormat       = fmt;
    reg.bufferUsage        = NV_ENC_INPUT_IMAGE;

    NVENCSTATUS st = enc->libs.fn.nvEncRegisterResource(enc->nv_enc, &reg);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[nvenc] nvEncRegisterResource failed: %d\n", (int)st);
        return -1;
    }
    enc->reg_res = reg.registeredResource;
    enc->buf_fmt = fmt;
    return 0;
}

static uint32_t compute_vbv_bits(uint32_t bitrate_bps) {
    uint32_t vbv = bitrate_bps / 4U;
    if (vbv < 65536U) {
        vbv = 65536U;
    }
    return vbv;
}

void tr_nvenc_destroy(void *ctx_ptr) {
    tr_nvenc_ctx_t *enc = (tr_nvenc_ctx_t *)ctx_ptr;
    if (!enc) {
        return;
    }

    pthread_mutex_lock(&enc->lock);
    if (enc->cu_ctx) {
        enc->libs.cuCtxPushCurrent(enc->cu_ctx);
    }

    if (enc->nv_enc) {
        if (enc->reg_res) {
            enc->libs.fn.nvEncUnregisterResource(enc->nv_enc, enc->reg_res);
            enc->reg_res = NULL;
        }
        if (enc->bitstream_buf) {
            enc->libs.fn.nvEncDestroyBitstreamBuffer(enc->nv_enc, enc->bitstream_buf);
            enc->bitstream_buf = NULL;
        }
        enc->libs.fn.nvEncDestroyEncoder(enc->nv_enc);
        enc->nv_enc = NULL;
    }

    if (enc->cu_buf) {
        enc->libs.cuMemFree(enc->cu_buf);
        enc->cu_buf = 0;
    }

    if (enc->cu_ctx) {
        CUcontext popped = NULL;
        enc->libs.cuCtxPopCurrent(&popped);
        enc->libs.cuCtxDestroy(enc->cu_ctx);
        enc->cu_ctx = NULL;
    }

    unload_libs(&enc->libs);
    pthread_mutex_unlock(&enc->lock);
    pthread_mutex_destroy(&enc->lock);
    free(enc);
}

void *tr_nvenc_create(const tr_encoder_cfg_t *cfg, tr_packet_cb on_pkt, void *userdata) {
    if (!cfg || !on_pkt || cfg->width == 0 || cfg->height == 0) {
        return NULL;
    }

    tr_nvenc_ctx_t *enc = (tr_nvenc_ctx_t *)calloc(1, sizeof(*enc));
    if (!enc) {
        return NULL;
    }
    pthread_mutex_init(&enc->lock, NULL);

    enc->codec       = cfg->codec;
    enc->width       = cfg->width;
    enc->height      = cfg->height;
    enc->fps         = cfg->fps > 0 ? cfg->fps : 60U;
    enc->bitrate_bps = cfg->bitrate_bps > 0 ? cfg->bitrate_bps : 8000000U;
    enc->on_pkt      = on_pkt;
    enc->userdata    = userdata;
    enc->first_frame = true;
    snprintf(enc->backend_tag, sizeof(enc->backend_tag), "%s",
             cfg->codec == TR_CODEC_HEVC ? "nvenc_hevc" : "nvenc_h264");

    if (!load_libs(&enc->libs)) {
        tr_nvenc_destroy(enc);
        return NULL;
    }

    if (enc->libs.cuInit(0) != CUDA_SUCCESS) {
        fprintf(stderr, "[nvenc] cuInit failed\n");
        tr_nvenc_destroy(enc);
        return NULL;
    }

    int dev_count = 0;
    if (enc->libs.cuDeviceGetCount(&dev_count) != CUDA_SUCCESS || dev_count <= 0) {
        fprintf(stderr, "[nvenc] no CUDA devices found\n");
        tr_nvenc_destroy(enc);
        return NULL;
    }

    CUdevice dev = 0;
    if (enc->libs.cuDeviceGet(&dev, 0) != CUDA_SUCCESS) {
        fprintf(stderr, "[nvenc] cuDeviceGet(0) failed\n");
        tr_nvenc_destroy(enc);
        return NULL;
    }

    if (enc->libs.cuCtxCreate(&enc->cu_ctx, 0, dev) != CUDA_SUCCESS) {
        fprintf(stderr, "[nvenc] cuCtxCreate failed\n");
        tr_nvenc_destroy(enc);
        return NULL;
    }

    /* Open NVENC session */
    NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sess;
    memset(&sess, 0, sizeof(sess));
    sess.version    = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
    sess.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
    sess.device     = enc->cu_ctx;
    sess.apiVersion = NVENCAPI_VERSION;

    NVENCSTATUS st = enc->libs.fn.nvEncOpenEncodeSessionEx(&sess, &enc->nv_enc);
    if (st != NV_ENC_SUCCESS || !enc->nv_enc) {
        fprintf(stderr, "[nvenc] nvEncOpenEncodeSessionEx failed: %d\n", (int)st);
        tr_nvenc_destroy(enc);
        return NULL;
    }

    NV_ENC_GUID codec_guid = (cfg->codec == TR_CODEC_HEVC)
        ? NV_ENC_CODEC_HEVC_GUID
        : NV_ENC_CODEC_H264_GUID;

    if (!codec_guid_supported(&enc->libs, enc->nv_enc, &codec_guid)) {
        fprintf(stderr, "[nvenc] requested codec (%s) not supported by GPU\n", enc->backend_tag);
        tr_nvenc_destroy(enc);
        return NULL;
    }

    /* Fetch ultra-low-latency preset config (P1, fallback P2) */
    NV_ENC_GUID preset_guid = NV_ENC_PRESET_P1_GUID;
    NV_ENC_PRESET_CONFIG preset_cfg;
    memset(&preset_cfg, 0, sizeof(preset_cfg));
    preset_cfg.version           = NV_ENC_PRESET_CONFIG_VER;
    preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;

    st = enc->libs.fn.nvEncGetEncodePresetConfigEx(
        enc->nv_enc, codec_guid, preset_guid,
        NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset_cfg);
    if (st != NV_ENC_SUCCESS) {
        preset_guid = NV_ENC_PRESET_P2_GUID;
        memset(&preset_cfg, 0, sizeof(preset_cfg));
        preset_cfg.version           = NV_ENC_PRESET_CONFIG_VER;
        preset_cfg.presetCfg.version = NV_ENC_CONFIG_VER;
        st = enc->libs.fn.nvEncGetEncodePresetConfigEx(
            enc->nv_enc, codec_guid, preset_guid,
            NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY, &preset_cfg);
        if (st != NV_ENC_SUCCESS) {
            fprintf(stderr, "[nvenc] nvEncGetEncodePresetConfigEx failed: %d\n", (int)st);
            tr_nvenc_destroy(enc);
            return NULL;
        }
    }

    enc->enc_cfg                  = preset_cfg.presetCfg;
    enc->enc_cfg.version          = NV_ENC_CONFIG_VER;
    enc->enc_cfg.gopLength        = NVENC_INFINITE_GOPLENGTH;
    enc->enc_cfg.frameIntervalP   = 1; /* 0 B-frames (IPP) */
    enc->enc_cfg.frameFieldMode   = NV_ENC_PARAMS_FRAME_FIELD_MODE_FRAME;

    /* Rate control: CBR ultra-low-latency */
    uint32_t vbv = compute_vbv_bits(enc->bitrate_bps);
    enc->enc_cfg.rcParams.version               = NV_ENC_RC_PARAMS_VER;
    enc->enc_cfg.rcParams.rateControlMode       = NV_ENC_PARAMS_RC_CBR;
    enc->enc_cfg.rcParams.averageBitRate        = enc->bitrate_bps;
    enc->enc_cfg.rcParams.maxBitRate            = enc->bitrate_bps;
    enc->enc_cfg.rcParams.vbvBufferSize         = vbv;
    enc->enc_cfg.rcParams.vbvInitialDelay       = vbv;
    enc->enc_cfg.rcParams.zeroReorderDelay      = 1;
    enc->enc_cfg.rcParams.enableLookahead       = 0;
    enc->enc_cfg.rcParams.multiPass             = NV_ENC_MULTI_PASS_DISABLED;
    enc->enc_cfg.rcParams.lowDelayKeyFrameScale = 1;

    if (cfg->codec == TR_CODEC_HEVC) {
        enc->enc_cfg.profileGUID = NV_ENC_HEVC_PROFILE_MAIN_GUID;
        NV_ENC_CONFIG_HEVC *hevc = &enc->enc_cfg.encodeCodecConfig.hevcConfig;
        hevc->level               = NV_ENC_LEVEL_AUTOSELECT;
        hevc->idrPeriod           = NVENC_INFINITE_GOPLENGTH;
        hevc->repeatSPSPPS        = 1;
        hevc->disableSPSPPS       = 0;
        hevc->chromaFormatIDC     = 1; /* YUV 4:2:0 */
        hevc->pixelBitDepthMinus8 = 0; /* 8-bit */
        hevc->sliceMode           = 0;
        hevc->sliceModeData       = 0;
        hevc->hevcVUIParameters.videoSignalTypePresentFlag   = 1;
        hevc->hevcVUIParameters.videoFormat                  = 5;
        hevc->hevcVUIParameters.videoFullRangeFlag           = 0;
        hevc->hevcVUIParameters.colourDescriptionPresentFlag = 1;
        hevc->hevcVUIParameters.colourPrimaries              = 1; /* BT.709 */
        hevc->hevcVUIParameters.transferCharacteristics      = 1; /* BT.709 */
        hevc->hevcVUIParameters.colourMatrix                 = 1; /* BT.709 */
    } else {
        if (cfg->h264_profile_idc == 66) {
            enc->enc_cfg.profileGUID = NV_ENC_H264_PROFILE_BASELINE_GUID;
        } else if (cfg->h264_profile_idc == 77) {
            enc->enc_cfg.profileGUID = NV_ENC_H264_PROFILE_MAIN_GUID;
        } else if (cfg->h264_profile_idc == 100 && (cfg->h264_profile_iop & 0x80U)) {
            enc->enc_cfg.profileGUID = NV_ENC_H264_PROFILE_CONSTRAINED_HIGH_GUID;
        } else {
            enc->enc_cfg.profileGUID = NV_ENC_H264_PROFILE_HIGH_GUID;
        }

        NV_ENC_CONFIG_H264 *h264 = &enc->enc_cfg.encodeCodecConfig.h264Config;
        h264->level             = NV_ENC_LEVEL_AUTOSELECT;
        h264->idrPeriod         = NVENC_INFINITE_GOPLENGTH;
        h264->repeatSPSPPS      = 1;
        h264->disableSPSPPS     = 0;
        h264->chromaFormatIDC   = 1; /* YUV 4:2:0 */
        h264->sliceMode         = 0;
        h264->sliceModeData     = 0;
        h264->entropyCodingMode = (cfg->h264_profile_idc == 66)
            ? NV_ENC_H264_ENTROPY_CODING_MODE_CAVLC
            : NV_ENC_H264_ENTROPY_CODING_MODE_CABAC;
        h264->h264VUIParameters.videoSignalTypePresentFlag   = 1;
        h264->h264VUIParameters.videoFormat                  = 5;
        h264->h264VUIParameters.videoFullRangeFlag           = 0;
        h264->h264VUIParameters.colourDescriptionPresentFlag = 1;
        h264->h264VUIParameters.colourPrimaries              = 1; /* BT.709 */
        h264->h264VUIParameters.transferCharacteristics      = 1; /* BT.709 */
        h264->h264VUIParameters.colourMatrix                 = 1; /* BT.709 */
    }

    memset(&enc->init_params, 0, sizeof(enc->init_params));
    enc->init_params.version           = NV_ENC_INITIALIZE_PARAMS_VER;
    enc->init_params.encodeGUID        = codec_guid;
    enc->init_params.presetGUID        = preset_guid;
    enc->init_params.encodeWidth       = enc->width;
    enc->init_params.encodeHeight      = enc->height;
    enc->init_params.darWidth          = enc->width;
    enc->init_params.darHeight         = enc->height;
    enc->init_params.frameRateNum      = enc->fps;
    enc->init_params.frameRateDen      = 1;
    enc->init_params.enableEncodeAsync = 0;
    enc->init_params.enablePTD         = 1;
    enc->init_params.encodeConfig      = &enc->enc_cfg;
    enc->init_params.maxEncodeWidth    = enc->width;
    enc->init_params.maxEncodeHeight   = enc->height;
    enc->init_params.tuningInfo        = NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY;

    st = enc->libs.fn.nvEncInitializeEncoder(enc->nv_enc, &enc->init_params);
    if (st != NV_ENC_SUCCESS) {
        const char *err = enc->libs.fn.nvEncGetLastErrorString
            ? enc->libs.fn.nvEncGetLastErrorString(enc->nv_enc)
            : "unknown";
        fprintf(stderr, "[nvenc] nvEncInitializeEncoder failed: %d (%s)\n", (int)st, err ? err : "");
        tr_nvenc_destroy(enc);
        return NULL;
    }

    /* Allocate pitched CUDA device buffer for native ARGB/ABGR hardware CSC */
    if (enc->libs.cuMemAllocPitch(&enc->cu_buf, &enc->cu_pitch,
                                  (size_t)enc->width * 4U, (size_t)enc->height, 16U) != CUDA_SUCCESS) {
        fprintf(stderr, "[nvenc] cuMemAllocPitch failed\n");
        tr_nvenc_destroy(enc);
        return NULL;
    }

    if (register_cuda_input(enc, NV_ENC_BUFFER_FORMAT_ARGB) != 0) {
        tr_nvenc_destroy(enc);
        return NULL;
    }

    NV_ENC_CREATE_BITSTREAM_BUFFER bs;
    memset(&bs, 0, sizeof(bs));
    bs.version = NV_ENC_CREATE_BITSTREAM_BUFFER_VER;
    st = enc->libs.fn.nvEncCreateBitstreamBuffer(enc->nv_enc, &bs);
    if (st != NV_ENC_SUCCESS || !bs.bitstreamBuffer) {
        fprintf(stderr, "[nvenc] nvEncCreateBitstreamBuffer failed: %d\n", (int)st);
        tr_nvenc_destroy(enc);
        return NULL;
    }
    enc->bitstream_buf = bs.bitstreamBuffer;

    /* Pop CUDA context from creating thread */
    CUcontext popped = NULL;
    enc->libs.cuCtxPopCurrent(&popped);
    return enc;
}

int tr_nvenc_encode(void *ctx_ptr, const tr_frame_t *frame, bool force_idr) {
    tr_nvenc_ctx_t *enc = (tr_nvenc_ctx_t *)ctx_ptr;
    if (!enc || !frame || frame->is_dmabuf || !frame->shm_data) {
        return -1;
    }
    if (frame->width != enc->width || frame->height != enc->height) {
        return -1;
    }

    pthread_mutex_lock(&enc->lock);
    if (enc->libs.cuCtxPushCurrent(enc->cu_ctx) != CUDA_SUCCESS) {
        pthread_mutex_unlock(&enc->lock);
        return -1;
    }

    int rc = -1;
    NV_ENC_INPUT_PTR mapped_input = NULL;
    bool bs_locked = false;

    NV_ENC_BUFFER_FORMAT want_fmt = (frame->drm_format == TR_DRM_FORMAT_ABGR8888 ||
                                     frame->drm_format == TR_DRM_FORMAT_XBGR8888)
        ? NV_ENC_BUFFER_FORMAT_ABGR
        : NV_ENC_BUFFER_FORMAT_ARGB;

    if (want_fmt != enc->buf_fmt) {
        if (register_cuda_input(enc, want_fmt) != 0) {
            goto done;
        }
    }

    double t0 = mono_ms();

    /* Upload host SHM pixels to CUDA device buffer (default stream orders before NVENC) */
    CUDA_MEMCPY2D cp;
    memset(&cp, 0, sizeof(cp));
    cp.srcMemoryType = CU_MEMORYTYPE_HOST;
    cp.srcHost       = frame->shm_data;
    cp.srcPitch      = frame->stride ? (size_t)frame->stride : (size_t)enc->width * 4U;
    cp.dstMemoryType = CU_MEMORYTYPE_DEVICE;
    cp.dstDevice     = enc->cu_buf;
    cp.dstPitch      = enc->cu_pitch;
    cp.WidthInBytes  = (size_t)enc->width * 4U;
    cp.Height        = (size_t)enc->height;

    CUresult cu_rc = enc->libs.cuMemcpy2DAsync
        ? enc->libs.cuMemcpy2DAsync(&cp, NULL)
        : enc->libs.cuMemcpy2D(&cp);
    if (cu_rc != CUDA_SUCCESS) {
        fprintf(stderr, "[nvenc] cuMemcpy2D failed: %d\n", (int)cu_rc);
        goto done;
    }

    /* Map CUDA device resource for NVENC */
    NV_ENC_MAP_INPUT_RESOURCE map;
    memset(&map, 0, sizeof(map));
    map.version            = NV_ENC_MAP_INPUT_RESOURCE_VER;
    map.registeredResource = enc->reg_res;

    NVENCSTATUS st = enc->libs.fn.nvEncMapInputResource(enc->nv_enc, &map);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[nvenc] nvEncMapInputResource failed: %d\n", (int)st);
        goto done;
    }
    mapped_input = map.mappedResource;

    /* Encode picture */
    NV_ENC_PIC_PARAMS pic;
    memset(&pic, 0, sizeof(pic));
    pic.version         = NV_ENC_PIC_PARAMS_VER;
    pic.inputWidth      = enc->width;
    pic.inputHeight     = enc->height;
    pic.inputPitch      = (uint32_t)enc->cu_pitch;
    pic.inputBuffer     = mapped_input;
    pic.outputBitstream = enc->bitstream_buf;
    pic.bufferFmt       = map.mappedBufferFmt;
    pic.pictureStruct   = NV_ENC_PIC_STRUCT_FRAME;
    pic.inputTimeStamp  = (uint64_t)frame->pts_us;
    pic.frameIdx        = enc->frame_idx++;

    if (force_idr || enc->first_frame) {
        pic.encodePicFlags = NV_ENC_PIC_FLAG_FORCEIDR | NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;
    }

    st = enc->libs.fn.nvEncEncodePicture(enc->nv_enc, &pic);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[nvenc] nvEncEncodePicture failed: %d\n", (int)st);
        goto done;
    }
    enc->first_frame = false;

    /* Lock and emit Annex-B bitstream */
    NV_ENC_LOCK_BITSTREAM lock;
    memset(&lock, 0, sizeof(lock));
    lock.version         = NV_ENC_LOCK_BITSTREAM_VER;
    lock.outputBitstream = enc->bitstream_buf;

    st = enc->libs.fn.nvEncLockBitstream(enc->nv_enc, &lock);
    if (st != NV_ENC_SUCCESS) {
        fprintf(stderr, "[nvenc] nvEncLockBitstream failed: %d\n", (int)st);
        goto done;
    }
    bs_locked = true;

    double encode_ms = mono_ms() - t0;

    if (lock.bitstreamBufferPtr && lock.bitstreamSizeInBytes > 0) {
        tr_encoded_pkt_t pkt;
        pkt.data        = (const uint8_t *)lock.bitstreamBufferPtr;
        pkt.size        = (size_t)lock.bitstreamSizeInBytes;
        pkt.pts_us      = frame->pts_us;
        pkt.is_keyframe = (lock.pictureType == NV_ENC_PIC_TYPE_IDR ||
                           lock.pictureType == NV_ENC_PIC_TYPE_I);
        pkt.encode_ms   = encode_ms;
        enc->on_pkt(&pkt, enc->userdata);
    }

    rc = 0;

done:
    if (bs_locked) {
        enc->libs.fn.nvEncUnlockBitstream(enc->nv_enc, enc->bitstream_buf);
    }
    if (mapped_input) {
        enc->libs.fn.nvEncUnmapInputResource(enc->nv_enc, mapped_input);
    }
    CUcontext popped = NULL;
    enc->libs.cuCtxPopCurrent(&popped);
    pthread_mutex_unlock(&enc->lock);
    return rc;
}

int tr_nvenc_set_bitrate(void *ctx_ptr, uint32_t bitrate_bps) {
    tr_nvenc_ctx_t *enc = (tr_nvenc_ctx_t *)ctx_ptr;
    if (!enc || bitrate_bps == 0) {
        return -1;
    }

    pthread_mutex_lock(&enc->lock);
    if (bitrate_bps == enc->bitrate_bps) {
        pthread_mutex_unlock(&enc->lock);
        return 0;
    }

    if (enc->libs.cuCtxPushCurrent(enc->cu_ctx) != CUDA_SUCCESS) {
        pthread_mutex_unlock(&enc->lock);
        return -1;
    }

    uint32_t vbv = compute_vbv_bits(bitrate_bps);
    enc->enc_cfg.rcParams.averageBitRate  = bitrate_bps;
    enc->enc_cfg.rcParams.maxBitRate      = bitrate_bps;
    enc->enc_cfg.rcParams.vbvBufferSize   = vbv;
    enc->enc_cfg.rcParams.vbvInitialDelay = vbv;

    NV_ENC_RECONFIGURE_PARAMS reconf;
    memset(&reconf, 0, sizeof(reconf));
    reconf.version                       = NV_ENC_RECONFIGURE_PARAMS_VER;
    reconf.reInitEncodeParams            = enc->init_params;
    reconf.reInitEncodeParams.encodeConfig = &enc->enc_cfg;
    reconf.resetEncoder                  = 0;
    reconf.forceIDR                      = 0;

    NVENCSTATUS st = enc->libs.fn.nvEncReconfigureEncoder(enc->nv_enc, &reconf);
    if (st == NV_ENC_SUCCESS) {
        enc->bitrate_bps = bitrate_bps;
    } else {
        fprintf(stderr, "[nvenc] nvEncReconfigureEncoder(%u bps) failed: %d\n",
                bitrate_bps, (int)st);
    }

    CUcontext popped = NULL;
    enc->libs.cuCtxPopCurrent(&popped);
    pthread_mutex_unlock(&enc->lock);
    return st == NV_ENC_SUCCESS ? 0 : -1;
}

const char *tr_nvenc_backend_name(const void *ctx_ptr) {
    const tr_nvenc_ctx_t *enc = (const tr_nvenc_ctx_t *)ctx_ptr;
    return enc ? enc->backend_tag : "nvenc";
}

bool tr_nvenc_supports_hevc(void) {
    static pthread_mutex_t probe_lock = PTHREAD_MUTEX_INITIALIZER;
    static int cached = -1;

    pthread_mutex_lock(&probe_lock);
    if (cached >= 0) {
        bool res = (cached == 1);
        pthread_mutex_unlock(&probe_lock);
        return res;
    }

    bool supported = false;
    nvenc_libs_t libs;
    if (load_libs(&libs)) {
        int dev_count = 0;
        CUdevice dev = 0;
        CUcontext cu_ctx = NULL;
        void *nv_enc = NULL;

        if (libs.cuInit(0) == CUDA_SUCCESS &&
            libs.cuDeviceGetCount(&dev_count) == CUDA_SUCCESS && dev_count > 0 &&
            libs.cuDeviceGet(&dev, 0) == CUDA_SUCCESS &&
            libs.cuCtxCreate(&cu_ctx, 0, dev) == CUDA_SUCCESS) {
            NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sess;
            memset(&sess, 0, sizeof(sess));
            sess.version    = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
            sess.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
            sess.device     = cu_ctx;
            sess.apiVersion = NVENCAPI_VERSION;

            if (libs.fn.nvEncOpenEncodeSessionEx(&sess, &nv_enc) == NV_ENC_SUCCESS && nv_enc) {
                supported = codec_guid_supported(&libs, nv_enc, &NV_ENC_CODEC_HEVC_GUID);
                libs.fn.nvEncDestroyEncoder(nv_enc);
            }
            CUcontext popped = NULL;
            libs.cuCtxPopCurrent(&popped);
            libs.cuCtxDestroy(cu_ctx);
        }
        unload_libs(&libs);
    }

    cached = supported ? 1 : 0;
    pthread_mutex_unlock(&probe_lock);
    return supported;
}

bool tr_nvenc_probe(bool *has_h264, bool *has_hevc) {
    if (has_h264) *has_h264 = false;
    if (has_hevc) *has_hevc = false;

    bool h264 = false, hevc = false;
    nvenc_libs_t libs;
    if (load_libs(&libs)) {
        int dev_count = 0;
        CUdevice dev = 0;
        CUcontext cu_ctx = NULL;
        void *nv_enc = NULL;

        if (libs.cuInit(0) == CUDA_SUCCESS &&
            libs.cuDeviceGetCount(&dev_count) == CUDA_SUCCESS && dev_count > 0 &&
            libs.cuDeviceGet(&dev, 0) == CUDA_SUCCESS &&
            libs.cuCtxCreate(&cu_ctx, 0, dev) == CUDA_SUCCESS) {
            NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS sess;
            memset(&sess, 0, sizeof(sess));
            sess.version    = NV_ENC_OPEN_ENCODE_SESSION_EX_PARAMS_VER;
            sess.deviceType = NV_ENC_DEVICE_TYPE_CUDA;
            sess.device     = cu_ctx;
            sess.apiVersion = NVENCAPI_VERSION;

            if (libs.fn.nvEncOpenEncodeSessionEx(&sess, &nv_enc) == NV_ENC_SUCCESS && nv_enc) {
                h264 = codec_guid_supported(&libs, nv_enc, &NV_ENC_CODEC_H264_GUID);
                hevc = codec_guid_supported(&libs, nv_enc, &NV_ENC_CODEC_HEVC_GUID);
                libs.fn.nvEncDestroyEncoder(nv_enc);
            }
            CUcontext popped = NULL;
            libs.cuCtxPopCurrent(&popped);
            libs.cuCtxDestroy(cu_ctx);
        }
        unload_libs(&libs);
    }

    if (has_h264) *has_h264 = h264;
    if (has_hevc) *has_hevc = hevc;
    return h264 || hevc;
}
