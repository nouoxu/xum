// Cross-Platform Portable Fast Native Image Codec Bridge (PNG / JPEG) for xum (macOS + Linux + Windows).
// Zero external headers; zero hard-linked external libraries; loads zlib and libturbojpeg lazily
// at runtime via xum_dl_open / xum_dl_sym, with libavcodec MJPEG decode fallback. Strictly ISO C11 compliant.

#include "xum_platform.h"
#include "xum_portable_abi.h"

XUM_INTERNAL void xum_port_win_enable_hi_res_timer(void);

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if XUM_OS_WINDOWS
#ifndef COBJMACROS
#define COBJMACROS
#endif
#include <objbase.h>
#include <wincodec.h>

static const GUID kXumCLSID_WICImagingFactory =
    {0xcacaf262, 0x9370, 0x4615, {0xa1, 0x3b, 0x9f, 0x55, 0x39, 0xda, 0x4c, 0x0a}};
static const GUID kXumIID_IWICImagingFactory =
    {0xec5ec8a9, 0xc395, 0x4314, {0x9c, 0x77, 0x54, 0xd7, 0xa9, 0x35, 0xff, 0x70}};
static const GUID kXumGUID_WICPixelFormat24bppRGB =
    {0x6fddc324, 0x4e03, 0x4bfe, {0xb1, 0x85, 0x3d, 0x77, 0x76, 0x8d, 0xc9, 0x0d}};
static const GUID kXumGUID_WICPixelFormat32bppRGBA =
    {0xf5c7ad2d, 0x6a8d, 0x43dd, {0xa7, 0xa8, 0xa2, 0x99, 0x35, 0x26, 0x1a, 0xe9}};
#endif

#define XUM_IMG_MAX_DIM 32768
#define XUM_IMG_FMT_PNG  1
#define XUM_IMG_FMT_JPEG 2

// Verified libturbojpeg enum/flag constants (turbojpeg.h)
#define XUM_TJPF_RGB       0
#define XUM_TJPF_RGBA      7
#define XUM_TJSAMP_422     1
#define XUM_TJSAMP_420     2
#define XUM_TJFLAG_FASTDCT 2048

#define XUM_LOAD_SYM(dst_fn, dl_h, sym_name) do { \
    void *xum_sym_p_ = xum_dl_sym((dl_h), (sym_name)); \
    memcpy(&(dst_fn), &xum_sym_p_, sizeof(dst_fn)); \
} while (0)

static const uint8_t kPngSig[8] = { 0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au };

static inline uint16_t rd_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static inline uint32_t rd_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

static inline void wr_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)((v >> 24) & 0xFFu);
    p[1] = (uint8_t)((v >> 16) & 0xFFu);
    p[2] = (uint8_t)((v >> 8) & 0xFFu);
    p[3] = (uint8_t)(v & 0xFFu);
}

static xum_dl_t open_lib_with_env(const char *env_name, const char *const *cands) {
    const char *override_path = getenv(env_name);
    if (override_path && override_path[0] != '\0') {
        xum_dl_t h = xum_dl_open(override_path);
        if (h) return h;
    }
    return xum_dl_open_candidates(cands);
}

// ===================== Dynamic zlib Loader =====================

typedef unsigned long (*fn_z_compressBound)(unsigned long sourceLen);
typedef int (*fn_z_compress2)(uint8_t *dest, unsigned long *destLen,
                             const uint8_t *source, unsigned long sourceLen, int level);
typedef int (*fn_z_uncompress)(uint8_t *dest, unsigned long *destLen,
                               const uint8_t *source, unsigned long sourceLen);
typedef unsigned long (*fn_z_crc32)(unsigned long crc, const uint8_t *buf, unsigned int len);

typedef struct {
    xum_dl_t dl;
    int loaded;
    fn_z_compressBound compressBound;
    fn_z_compress2 compress2;
    fn_z_uncompress uncompress;
    fn_z_crc32 crc32;
} XumZlibApi;

static XumZlibApi g_z;
static xum_once_t g_z_once = XUM_ONCE_INIT;

static void load_z_once(void) {
    static const char *const kZlibCands[] = {
    #if XUM_OS_WINDOWS
        "zlib1.dll",
        "libz-1.dll",
        "libz.dll",
        "zlib.dll",
        "zlibwapi.dll",
    #elif defined(__APPLE__)
        "/usr/lib/libz.1.dylib",
        "libz.1.dylib",
        "/opt/homebrew/opt/zlib/lib/libz.1.dylib",
    #else
        "libz.so.1",
        "libz.so",
        "/usr/lib/aarch64-linux-gnu/libz.so.1",
        "/usr/lib/x86_64-linux-gnu/libz.so.1",
    #endif
        NULL
    };

    xum_dl_t h = open_lib_with_env("XUM_ZLIB_LIB", kZlibCands);
    if (!h) return;

    XUM_LOAD_SYM(g_z.compressBound, h, "compressBound");
    XUM_LOAD_SYM(g_z.compress2, h, "compress2");
    XUM_LOAD_SYM(g_z.uncompress, h, "uncompress");
    XUM_LOAD_SYM(g_z.crc32, h, "crc32");

    if (g_z.compressBound && g_z.compress2 && g_z.uncompress && g_z.crc32) {
        g_z.dl = h;
        g_z.loaded = 1;
    } else {
        memset(&g_z, 0, sizeof(g_z));
        xum_dl_close(h);
    }
}

static inline void ensure_z_loaded(void) {
    xum_call_once(&g_z_once, load_z_once);
}

// ===================== Dynamic libturbojpeg Loader =====================

typedef void *(*fn_tjInitDecompress)(void);
typedef int (*fn_tjDecompressHeader3)(void *handle, const unsigned char *jpegBuf,
                                      unsigned long jpegSize, int *width, int *height,
                                      int *jpegSubsamp, int *jpegColorspace);
typedef int (*fn_tjDecompress2)(void *handle, const unsigned char *jpegBuf,
                                unsigned long jpegSize, unsigned char *dstBuf,
                                int width, int pitch, int height, int pixelFormat, int flags);
typedef void *(*fn_tjInitCompress)(void);
typedef int (*fn_tjCompress2)(void *handle, const unsigned char *srcBuf,
                              int width, int pitch, int height, int pixelFormat,
                              unsigned char **jpegBuf, unsigned long *jpegSize,
                              int jpegSubsamp, int jpegQual, int flags);
typedef int (*fn_tjDestroy)(void *handle);
typedef void (*fn_tjFree)(unsigned char *buffer);

typedef struct {
    xum_dl_t dl;
    int loaded;
    fn_tjInitDecompress tjInitDecompress;
    fn_tjDecompressHeader3 tjDecompressHeader3;
    fn_tjDecompress2 tjDecompress2;
    fn_tjInitCompress tjInitCompress;
    fn_tjCompress2 tjCompress2;
    fn_tjDestroy tjDestroy;
    fn_tjFree tjFree;
} XumTjApi;

static XumTjApi g_tj;
static int g_tj_enc_disabled = 0;
static xum_once_t g_tj_once = XUM_ONCE_INIT;

static void load_tj_once(void) {
    const char *dis_enc = getenv("XUM_DISABLE_TURBOJPEG_ENC");
    if (dis_enc && dis_enc[0] == '1') {
        g_tj_enc_disabled = 1;
    }
    const char *dis_all = getenv("XUM_DISABLE_TURBOJPEG");
    if (dis_all && dis_all[0] == '1') {
        g_tj_enc_disabled = 1;
        return;
    }
    static const char *const kTjCands[] = {
    #if XUM_OS_WINDOWS
        "turbojpeg.dll",
        "libturbojpeg-0.dll",
        "turbojpeg-0.dll",
        "libturbojpeg.dll",
    #elif defined(__APPLE__)
        "/opt/homebrew/lib/libturbojpeg.0.dylib",
        "/usr/local/lib/libturbojpeg.0.dylib",
        "libturbojpeg.0.dylib",
        "libturbojpeg.dylib",
    #else
        "libturbojpeg.so.0",
        "libturbojpeg.so",
        "/usr/lib/x86_64-linux-gnu/libturbojpeg.so.0",
        "/usr/lib/aarch64-linux-gnu/libturbojpeg.so.0",
    #endif
        NULL
    };

    xum_dl_t h = open_lib_with_env("XUM_TURBOJPEG_LIB", kTjCands);
    if (!h) return;

    XUM_LOAD_SYM(g_tj.tjInitDecompress, h, "tjInitDecompress");
    XUM_LOAD_SYM(g_tj.tjDecompressHeader3, h, "tjDecompressHeader3");
    XUM_LOAD_SYM(g_tj.tjDecompress2, h, "tjDecompress2");
    XUM_LOAD_SYM(g_tj.tjInitCompress, h, "tjInitCompress");
    XUM_LOAD_SYM(g_tj.tjCompress2, h, "tjCompress2");
    XUM_LOAD_SYM(g_tj.tjDestroy, h, "tjDestroy");
    XUM_LOAD_SYM(g_tj.tjFree, h, "tjFree");

    if (g_tj.tjInitDecompress && g_tj.tjDecompressHeader3 && g_tj.tjDecompress2 &&
        g_tj.tjInitCompress && g_tj.tjCompress2 && g_tj.tjDestroy && g_tj.tjFree) {
        g_tj.dl = h;
        g_tj.loaded = 1;
    } else {
        memset(&g_tj, 0, sizeof(g_tj));
        xum_dl_close(h);
    }
}

static inline void ensure_tj_loaded(void) {
    xum_call_once(&g_tj_once, load_tj_once);
}

// ===================== Capabilities & Header Probe =====================

XUM_EXPORT int64_t xum_port_img_caps(void) {
    ensure_z_loaded();
    ensure_tj_loaded();
    int64_t caps = 0;
    if (g_z.loaded) caps |= 1;
    /* Built-in pure-C11 Baseline JPEG encoder is always available; on Windows WIC also decodes JPEG/PNG. */
    caps |= 2;
    if (xum_av_mjpeg_available()) caps |= 4;
    return caps;
}

static int png_color_channels(uint8_t color_type) {
    switch (color_type) {
        case 0: return 1;
        case 2: return 3;
        case 3: return 3;
        case 4: return 2;
        case 6: return 4;
        default: return -1;
    }
}

static int64_t probe_png(const uint8_t *data, size_t sz,
                         int64_t *out_w, int64_t *out_h,
                         int64_t *out_channels, int64_t *out_fmt) {
    if (sz < 33) return -1;
    if (memcmp(data, kPngSig, 8) != 0) return -1;

    uint32_t ihdr_len = rd_be32(data + 8);
    if (ihdr_len < 13 || (size_t)ihdr_len > sz - 20) return -1;
    if (memcmp(data + 12, "IHDR", 4) != 0) return -1;

    uint32_t uw = rd_be32(data + 16);
    uint32_t uh = rd_be32(data + 20);
    if (uw == 0 || uh == 0 || uw > XUM_IMG_MAX_DIM || uh > XUM_IMG_MAX_DIM) return -2;

    uint8_t color_type = data[25];
    int ch = png_color_channels(color_type);
    if (ch < 0) return -3;

    if (color_type == 3) {
        size_t pos = 20u + (size_t)ihdr_len;
        while (pos <= sz && sz - pos >= 12u) {
            uint32_t clen = rd_be32(data + pos);
            if ((size_t)clen > sz - pos - 12u) break;
            const uint8_t *ctype = data + pos + 4;
            if (memcmp(ctype, "tRNS", 4) == 0) {
                ch = 4;
                break;
            }
            if (memcmp(ctype, "IDAT", 4) == 0 || memcmp(ctype, "IEND", 4) == 0) {
                break;
            }
            pos += 12u + (size_t)clen;
        }
    }

    if (out_w) *out_w = (int64_t)uw;
    if (out_h) *out_h = (int64_t)uh;
    if (out_channels) *out_channels = (int64_t)ch;
    if (out_fmt) *out_fmt = XUM_IMG_FMT_PNG;
    return 0;
}

static int is_jpeg_sof_marker(uint8_t m) {
    if (m < 0xC0u || m > 0xCFu) return 0;
    return (m != 0xC4u && m != 0xC8u && m != 0xCCu);
}

static int64_t probe_jpeg(const uint8_t *data, size_t sz,
                          int64_t *out_w, int64_t *out_h,
                          int64_t *out_channels, int64_t *out_fmt) {
    if (sz < 4 || data[0] != 0xFFu || data[1] != 0xD8u) return -1;

    size_t pos = 2;
    while (pos < sz) {
        if (data[pos] != 0xFFu) {
            pos++;
            continue;
        }
        while (pos < sz && data[pos] == 0xFFu) {
            pos++;
        }
        if (pos >= sz) break;

        uint8_t marker = data[pos++];
        if (marker == 0x00u || marker == 0x01u || (marker >= 0xD0u && marker <= 0xD7u) || marker == 0xD8u) {
            continue;
        }
        if (marker == 0xD9u || marker == 0xDAu) {
            break;
        }
        if (sz - pos < 2u) break;
        uint16_t seg_len = rd_be16(data + pos);
        if (seg_len < 2u || (size_t)seg_len > sz - pos) break;

        if (is_jpeg_sof_marker(marker)) {
            if (seg_len < 8u) return -2;
            uint16_t uh = rd_be16(data + pos + 3);
            uint16_t uw = rd_be16(data + pos + 5);
            uint8_t nf = data[pos + 7];
            if (uw == 0 || uh == 0 || uw > XUM_IMG_MAX_DIM || uh > XUM_IMG_MAX_DIM) return -2;
            if (nf == 0) return -2;
            if (out_w) *out_w = (int64_t)uw;
            if (out_h) *out_h = (int64_t)uh;
            if (out_channels) *out_channels = (int64_t)nf;
            if (out_fmt) *out_fmt = XUM_IMG_FMT_JPEG;
            return 0;
        }

        pos += (size_t)seg_len;
    }

    return -1;
}

XUM_EXPORT int64_t xum_port_img_probe(const uint8_t *data, int64_t size,
                                      int64_t *out_w, int64_t *out_h,
                                      int64_t *out_channels, int64_t *out_fmt) {
    if (!data || size < 4) return -1;
    size_t sz = (size_t)size;
    if (sz >= 8 && memcmp(data, kPngSig, 8) == 0) {
        return probe_png(data, sz, out_w, out_h, out_channels, out_fmt);
    }
    if (data[0] == 0xFFu && data[1] == 0xD8u) {
        return probe_jpeg(data, sz, out_w, out_h, out_channels, out_fmt);
    }
    return -1;
}

// ===================== PNG Decoder =====================

static inline int paeth_predictor(int a, int b, int c) {
    int p = a + b - c;
    int pa = p >= a ? p - a : a - p;
    int pb = p >= b ? p - b : b - p;
    int pc = p >= c ? p - c : c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static int png_unfilter_all(uint8_t *raw, int32_t w, int32_t h, int bpp) {
    size_t row_bytes = (size_t)w * (size_t)bpp;
    size_t scan_stride = row_bytes + 1u;

    for (int32_t y = 0; y < h; y++) {
        uint8_t *row = raw + (size_t)y * scan_stride;
        uint8_t ftype = row[0];
        uint8_t *cur = row + 1;
        const uint8_t *prev = (y > 0) ? (cur - scan_stride) : NULL;

        switch (ftype) {
            case 0:
                break;
            case 1:
                for (size_t i = (size_t)bpp; i < row_bytes; i++) {
                    cur[i] = (uint8_t)(cur[i] + cur[i - (size_t)bpp]);
                }
                break;
            case 2:
                if (prev) {
                    for (size_t i = 0; i < row_bytes; i++) {
                        cur[i] = (uint8_t)(cur[i] + prev[i]);
                    }
                }
                break;
            case 3:
                for (size_t i = 0; i < (size_t)bpp; i++) {
                    int up = prev ? (int)prev[i] : 0;
                    cur[i] = (uint8_t)(cur[i] + (up >> 1));
                }
                for (size_t i = (size_t)bpp; i < row_bytes; i++) {
                    int left = (int)cur[i - (size_t)bpp];
                    int up = prev ? (int)prev[i] : 0;
                    cur[i] = (uint8_t)(cur[i] + ((left + up) >> 1));
                }
                break;
            case 4:
                for (size_t i = 0; i < (size_t)bpp; i++) {
                    int up = prev ? (int)prev[i] : 0;
                    cur[i] = (uint8_t)(cur[i] + up);
                }
                for (size_t i = (size_t)bpp; i < row_bytes; i++) {
                    int a = (int)cur[i - (size_t)bpp];
                    int b = prev ? (int)prev[i] : 0;
                    int c = prev ? (int)prev[i - (size_t)bpp] : 0;
                    cur[i] = (uint8_t)(cur[i] + paeth_predictor(a, b, c));
                }
                break;
            default:
                return -5;
        }
    }
    return 0;
}

typedef struct {
    const uint8_t *raw;
    uint8_t *dst;
    int32_t w;
    size_t scan_stride;
    int color_type;
    int bit_depth;
    int dst_ch;
    const uint8_t *plte;
    int plte_len;
    const uint8_t *trns;
} PngUnpackCtx;

static void png_unpack_rows(int64_t start, int64_t end, void *arg) {
    const PngUnpackCtx *ctx = (const PngUnpackCtx *)arg;
    const int32_t w = ctx->w;
    const int ctype = ctx->color_type;
    const int step = (ctx->bit_depth == 16) ? 2 : 1;
    const int dst_ch = ctx->dst_ch;

    for (int64_t y = start; y < end; y++) {
        const uint8_t *src = ctx->raw + (size_t)y * ctx->scan_stride + 1u;
        uint8_t *dst = ctx->dst + (size_t)y * (size_t)w * (size_t)dst_ch;

        if (ctype == 2 && step == 1 && dst_ch == 3) {
            memcpy(dst, src, (size_t)w * 3u);
            continue;
        }
        if (ctype == 6 && step == 1 && dst_ch == 4) {
            memcpy(dst, src, (size_t)w * 4u);
            continue;
        }

        if (ctype == 0) {
            for (int32_t x = 0; x < w; x++) {
                uint8_t v = src[(size_t)x * (size_t)step];
                dst[0] = v;
                dst[1] = v;
                dst[2] = v;
                if (dst_ch == 4) dst[3] = 255u;
                dst += dst_ch;
            }
        } else if (ctype == 2) {
            const size_t px_bytes = (size_t)step * 3u;
            for (int32_t x = 0; x < w; x++) {
                const uint8_t *p = src + (size_t)x * px_bytes;
                dst[0] = p[0];
                dst[1] = p[step];
                dst[2] = p[2 * step];
                if (dst_ch == 4) dst[3] = 255u;
                dst += dst_ch;
            }
        } else if (ctype == 3) {
            for (int32_t x = 0; x < w; x++) {
                uint8_t idx = src[x];
                if ((int)idx < ctx->plte_len) {
                    const uint8_t *pal = ctx->plte + (size_t)idx * 3u;
                    dst[0] = pal[0];
                    dst[1] = pal[1];
                    dst[2] = pal[2];
                    if (dst_ch == 4) dst[3] = ctx->trns[idx];
                } else {
                    dst[0] = 0u;
                    dst[1] = 0u;
                    dst[2] = 0u;
                    if (dst_ch == 4) dst[3] = 255u;
                }
                dst += dst_ch;
            }
        } else if (ctype == 4) {
            const size_t px_bytes = (size_t)step * 2u;
            for (int32_t x = 0; x < w; x++) {
                const uint8_t *p = src + (size_t)x * px_bytes;
                uint8_t v = p[0];
                dst[0] = v;
                dst[1] = v;
                dst[2] = v;
                if (dst_ch == 4) dst[3] = p[step];
                dst += dst_ch;
            }
        } else if (ctype == 6) {
            const size_t px_bytes = (size_t)step * 4u;
            for (int32_t x = 0; x < w; x++) {
                const uint8_t *p = src + (size_t)x * px_bytes;
                dst[0] = p[0];
                dst[1] = p[step];
                dst[2] = p[2 * step];
                if (dst_ch == 4) dst[3] = p[3 * step];
                dst += dst_ch;
            }
        }
    }
}

#if XUM_OS_WINDOWS
static _Thread_local int tls_wic_com_init = 0;

static int wic_ensure_com_mta(void) {
    if (tls_wic_com_init) return 1;
    HRESULT hr_co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (hr_co == S_OK || hr_co == S_FALSE || hr_co == RPC_E_CHANGED_MODE) {
        tls_wic_com_init = 1;
        return 1;
    }
    return 0;
}

static int64_t wic_decode_img_win(const uint8_t *data, size_t size,
                                  uint8_t *dst, int64_t dst_cap, int dst_ch,
                                  int64_t *out_w, int64_t *out_h) {
    if (!data || size == 0 || !dst || dst_cap <= 0 || (dst_ch != 3 && dst_ch != 4)) return -1;
    if (!wic_ensure_com_mta()) return -10;

    int64_t rc = -10;
    HGLOBAL hmem = NULL;
    IStream *stream = NULL;
    IWICImagingFactory *factory = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;

    hmem = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!hmem) { rc = -6; goto done; }
    void *mem = GlobalLock(hmem);
    if (!mem) { rc = -6; goto done; }
    memcpy(mem, data, size);
    GlobalUnlock(hmem);

    if (FAILED(CreateStreamOnHGlobal(hmem, TRUE, &stream)) || !stream) {
        goto done;
    }
    hmem = NULL; /* owned by stream now */

    if (FAILED(CoCreateInstance(&kXumCLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                &kXumIID_IWICImagingFactory, (void **)&factory)) || !factory) {
        rc = -99;
        goto done;
    }
    if (FAILED(IWICImagingFactory_CreateDecoderFromStream(
            factory, stream, NULL, WICDecodeMetadataCacheOnDemand, &decoder)) || !decoder) {
        rc = -10;
        goto done;
    }
    if (FAILED(IWICBitmapDecoder_GetFrame(decoder, 0, &frame)) || !frame) {
        rc = -10;
        goto done;
    }

    UINT uw = 0, uh = 0;
    if (FAILED(IWICBitmapFrameDecode_GetSize(frame, &uw, &uh)) ||
        uw == 0 || uh == 0 || uw > XUM_IMG_MAX_DIM || uh > XUM_IMG_MAX_DIM) {
        rc = -10;
        goto done;
    }
    int64_t stride = (int64_t)uw * (int64_t)dst_ch;
    int64_t total = stride * (int64_t)uh;
    if (dst_cap < total) {
        rc = -5;
        goto done;
    }
    if (FAILED(IWICImagingFactory_CreateFormatConverter(factory, &conv)) || !conv) {
        rc = -10;
        goto done;
    }
    const GUID *tgt = (dst_ch == 4) ? &kXumGUID_WICPixelFormat32bppRGBA : &kXumGUID_WICPixelFormat24bppRGB;
    if (FAILED(IWICFormatConverter_Initialize(
            conv, (IWICBitmapSource *)frame, tgt, WICBitmapDitherTypeNone,
            NULL, 0.0, WICBitmapPaletteTypeCustom))) {
        rc = -11;
        goto done;
    }
    if (FAILED(IWICFormatConverter_CopyPixels(conv, NULL, (UINT)stride, (UINT)total, dst))) {
        rc = -11;
        goto done;
    }
    if (out_w) *out_w = (int64_t)uw;
    if (out_h) *out_h = (int64_t)uh;
    rc = 0;

done:
    if (conv) IWICFormatConverter_Release(conv);
    if (frame) IWICBitmapFrameDecode_Release(frame);
    if (decoder) IWICBitmapDecoder_Release(decoder);
    if (factory) IWICImagingFactory_Release(factory);
    if (stream) IStream_Release(stream);
    if (hmem) GlobalFree(hmem);
    return rc;
}
#endif

static int64_t png_decode_impl(const uint8_t *data, size_t sz,
                               uint8_t *dst, int64_t dst_cap, int dst_ch,
                               int64_t *out_w, int64_t *out_h) {
    ensure_z_loaded();
    if (!g_z.loaded) {
#if XUM_OS_WINDOWS
        return wic_decode_img_win(data, sz, dst, dst_cap, dst_ch, out_w, out_h);
#else
        return -99;
#endif
    }
    if (sz < 33 || memcmp(data, kPngSig, 8) != 0) return -1;

    int saw_ihdr = 0;
    int saw_iend = 0;
    int32_t w = 0, h = 0;
    uint8_t bit_depth = 0, color_type = 0, comp = 0, filt = 0, interlace = 0;

    uint8_t plte[768];
    int plte_len = 0;
    uint8_t trns[256];
    memset(plte, 0, sizeof(plte));
    memset(trns, 255, sizeof(trns));

    uint8_t *idat_buf = NULL;
    size_t idat_len = 0;
    size_t idat_cap = 0;

    size_t pos = 8;
    while (pos < sz) {
        if (sz - pos < 12u) {
            free(idat_buf);
            return -2;
        }
        uint32_t clen = rd_be32(data + pos);
        if ((size_t)clen > sz - pos - 12u) {
            free(idat_buf);
            return -2;
        }
        const uint8_t *ctype = data + pos + 4;
        const uint8_t *cdata = data + pos + 8;
        pos += 12u + (size_t)clen;

        if (memcmp(ctype, "IHDR", 4) == 0) {
            if (saw_ihdr || clen < 13u) {
                free(idat_buf);
                return -2;
            }
            uint32_t uw = rd_be32(cdata);
            uint32_t uh = rd_be32(cdata + 4);
            if (uw == 0 || uh == 0 || uw > XUM_IMG_MAX_DIM || uh > XUM_IMG_MAX_DIM) {
                free(idat_buf);
                return -2;
            }
            w = (int32_t)uw;
            h = (int32_t)uh;
            bit_depth = cdata[8];
            color_type = cdata[9];
            comp = cdata[10];
            filt = cdata[11];
            interlace = cdata[12];
            saw_ihdr = 1;
        } else if (!saw_ihdr) {
            free(idat_buf);
            return -2;
        } else if (memcmp(ctype, "PLTE", 4) == 0) {
            if (clen == 0 || (clen % 3u) != 0 || clen > 768u) {
                free(idat_buf);
                return -3;
            }
            memcpy(plte, cdata, (size_t)clen);
            plte_len = (int)(clen / 3u);
        } else if (memcmp(ctype, "tRNS", 4) == 0) {
            if (color_type == 3) {
                size_t n = (size_t)clen > 256u ? 256u : (size_t)clen;
                if (n > 0) memcpy(trns, cdata, n);
            }
        } else if (memcmp(ctype, "IDAT", 4) == 0) {
            if (clen > 0) {
                if ((size_t)clen > SIZE_MAX - idat_len) {
                    free(idat_buf);
                    return -4;
                }
                size_t needed = idat_len + (size_t)clen;
                if (needed > idat_cap) {
                    size_t new_cap = idat_cap ? idat_cap : 65536u;
                    while (new_cap < needed) {
                        if (new_cap > SIZE_MAX / 2u) {
                            new_cap = needed;
                            break;
                        }
                        new_cap *= 2u;
                    }
                    uint8_t *nb = (uint8_t *)realloc(idat_buf, new_cap);
                    if (!nb) {
                        free(idat_buf);
                        return -4;
                    }
                    idat_buf = nb;
                    idat_cap = new_cap;
                }
                memcpy(idat_buf + idat_len, cdata, (size_t)clen);
                idat_len += (size_t)clen;
            }
        } else if (memcmp(ctype, "IEND", 4) == 0) {
            saw_iend = 1;
            break;
        }
    }

    (void)saw_iend;
    if (!saw_ihdr || idat_len == 0) {
        free(idat_buf);
        return -4;
    }

    if (comp != 0 || filt != 0) {
        free(idat_buf);
        return -4;
    }

    if (interlace != 0 || (bit_depth != 8 && bit_depth != 16)) {
        free(idat_buf);
        return -98;
    }

    int src_ch = 0;
    switch (color_type) {
        case 0: src_ch = 1; break;
        case 2: src_ch = 3; break;
        case 3:
            if (bit_depth != 8) {
                free(idat_buf);
                return -98;
            }
            if (plte_len <= 0) {
                free(idat_buf);
                return -4;
            }
            src_ch = 1;
            break;
        case 4: src_ch = 2; break;
        case 6: src_ch = 4; break;
        default:
            free(idat_buf);
            return -98;
    }

    int64_t req_cap = (int64_t)w * (int64_t)h * (int64_t)dst_ch;
    if (dst_cap < req_cap) {
        free(idat_buf);
        return -5;
    }

    int bpp = (src_ch * (int)bit_depth) / 8;
    size_t row_bytes = (size_t)w * (size_t)bpp;
    size_t scan_stride = row_bytes + 1u;
    size_t raw_sz = scan_stride * (size_t)h;
    if (raw_sz / (size_t)h != scan_stride ||
        raw_sz > (size_t)ULONG_MAX ||
        idat_len > (size_t)ULONG_MAX) {
        free(idat_buf);
        return -6;
    }

    uint8_t *raw_buf = (uint8_t *)malloc(raw_sz);
    if (!raw_buf) {
        free(idat_buf);
        return -6;
    }

    unsigned long dest_len = (unsigned long)raw_sz;
    int zrc = g_z.uncompress(raw_buf, &dest_len, idat_buf, (unsigned long)idat_len);
    free(idat_buf);
    idat_buf = NULL;

    if (zrc != 0 || dest_len != (unsigned long)raw_sz) {
        free(raw_buf);
        return -7;
    }

    if (png_unfilter_all(raw_buf, w, h, bpp) != 0) {
        free(raw_buf);
        return -8;
    }

    PngUnpackCtx uctx;
    uctx.raw = raw_buf;
    uctx.dst = dst;
    uctx.w = w;
    uctx.scan_stride = scan_stride;
    uctx.color_type = (int)color_type;
    uctx.bit_depth = (int)bit_depth;
    uctx.dst_ch = dst_ch;
    uctx.plte = plte;
    uctx.plte_len = plte_len;
    uctx.trns = trns;

    if ((int64_t)w * (int64_t)h >= 65536) {
        xum_port_parallel_for((int64_t)h, 16, png_unpack_rows, &uctx);
    } else {
        png_unpack_rows(0, (int64_t)h, &uctx);
    }

    free(raw_buf);
    if (out_w) *out_w = (int64_t)w;
    if (out_h) *out_h = (int64_t)h;
    return 0;
}

// ===================== JPEG Decoder =====================

static int64_t jpeg_decode_impl(const uint8_t *data, int64_t size,
                                uint8_t *dst, int64_t dst_cap, int dst_ch,
                                int64_t *out_w, int64_t *out_h) {
    ensure_tj_loaded();
    if (g_tj.loaded) {
        if ((uint64_t)size > (uint64_t)ULONG_MAX) return -10;
        void *hd = g_tj.tjInitDecompress();
        if (!hd) return -10;

        int jw = 0, jh = 0, jsamp = 0, jcs = 0;
        if (g_tj.tjDecompressHeader3(hd, (const unsigned char *)data, (unsigned long)size,
                                     &jw, &jh, &jsamp, &jcs) != 0) {
            g_tj.tjDestroy(hd);
            return -10;
        }
        if (jw <= 0 || jh <= 0 || jw > XUM_IMG_MAX_DIM || jh > XUM_IMG_MAX_DIM) {
            g_tj.tjDestroy(hd);
            return -10;
        }
        int64_t req_cap = (int64_t)jw * (int64_t)jh * (int64_t)dst_ch;
        if (dst_cap < req_cap) {
            g_tj.tjDestroy(hd);
            return -5;
        }

        int pf = (dst_ch == 4) ? XUM_TJPF_RGBA : XUM_TJPF_RGB;
        int rc = g_tj.tjDecompress2(hd, (const unsigned char *)data, (unsigned long)size,
                                    (unsigned char *)dst, jw, jw * dst_ch, jh, pf, 0);
        g_tj.tjDestroy(hd);
        if (rc != 0) return -11;

        if (out_w) *out_w = (int64_t)jw;
        if (out_h) *out_h = (int64_t)jh;
        return 0;
    }

    if (xum_av_mjpeg_available()) {
        if (dst_ch == 3) {
            return xum_av_decode_mjpeg_to_rgb24(data, size, dst, dst_cap, out_w, out_h);
        }

        int64_t pw = 0, ph = 0, pch = 0, pfmt = 0;
        if (probe_jpeg(data, (size_t)size, &pw, &ph, &pch, &pfmt) != 0) return -10;
        if (dst_cap < pw * ph * 4) return -5;

        int64_t rgb_cap = pw * ph * 3;
        uint8_t *tmp_rgb = (uint8_t *)malloc((size_t)rgb_cap);
        if (!tmp_rgb) return -6;

        int64_t dw = 0, dh = 0;
        int64_t rc = xum_av_decode_mjpeg_to_rgb24(data, size, tmp_rgb, rgb_cap, &dw, &dh);
        if (rc == 0) {
            if (dw <= 0 || dh <= 0 || dst_cap < dw * dh * 4) {
                rc = -5;
            } else {
                xum_port_rgb24_to_rgba32(tmp_rgb, dst, dw * dh);
                if (out_w) *out_w = dw;
                if (out_h) *out_h = dh;
            }
        }
        free(tmp_rgb);
        return rc;
    }

#if XUM_OS_WINDOWS
    return wic_decode_img_win(data, (size_t)size, dst, dst_cap, dst_ch, out_w, out_h);
#else
    return -99;
#endif
}

XUM_EXPORT int64_t xum_port_img_decode_rgb24(const uint8_t *data, int64_t size,
                                             uint8_t *dst_rgb, int64_t dst_cap,
                                             int64_t *out_w, int64_t *out_h) {
    if (!data || size < 4 || !dst_rgb || dst_cap <= 0) return -1;
    size_t sz = (size_t)size;
    if (sz >= 8 && memcmp(data, kPngSig, 8) == 0) {
        return png_decode_impl(data, sz, dst_rgb, dst_cap, 3, out_w, out_h);
    }
    if (data[0] == 0xFFu && data[1] == 0xD8u) {
        return jpeg_decode_impl(data, size, dst_rgb, dst_cap, 3, out_w, out_h);
    }
    return -1;
}

XUM_EXPORT int64_t xum_port_img_decode_rgba32(const uint8_t *data, int64_t size,
                                              uint8_t *dst_rgba, int64_t dst_cap,
                                              int64_t *out_w, int64_t *out_h) {
    if (!data || size < 4 || !dst_rgba || dst_cap <= 0) return -1;
    size_t sz = (size_t)size;
    if (sz >= 8 && memcmp(data, kPngSig, 8) == 0) {
        return png_decode_impl(data, sz, dst_rgba, dst_cap, 4, out_w, out_h);
    }
    if (data[0] == 0xFFu && data[1] == 0xD8u) {
        return jpeg_decode_impl(data, size, dst_rgba, dst_cap, 4, out_w, out_h);
    }
    return -1;
}

// ===================== PNG Encoder =====================

XUM_EXPORT int64_t xum_port_img_encode_png_bound(int64_t w, int64_t h, int64_t channels) {
    if (w <= 0 || h <= 0 || w > XUM_IMG_MAX_DIM || h > XUM_IMG_MAX_DIM) return -1;
    if (channels != 3 && channels != 4) return -1;

    ensure_z_loaded();
    size_t raw_sz = (size_t)h * ((size_t)w * (size_t)channels + 1u);
    if (raw_sz > (size_t)ULONG_MAX) return -1;

    size_t zbound = 0;
    if (g_z.loaded) {
        zbound = (size_t)g_z.compressBound((unsigned long)raw_sz);
    } else {
        zbound = raw_sz + (raw_sz >> 10) + 1024u;
    }
    return 8 + 25 + 12 + (int64_t)zbound + 12;
}

typedef struct {
    const uint8_t *pixels;
    uint8_t *filtered;
    int64_t w;
    int64_t channels;
} PngSubFilterCtx;

static void png_sub_filter_rows(int64_t start, int64_t end, void *arg) {
    const PngSubFilterCtx *ctx = (const PngSubFilterCtx *)arg;
    const size_t bpp = (size_t)ctx->channels;
    const size_t row_bytes = (size_t)ctx->w * bpp;
    const size_t scan_stride = row_bytes + 1u;

    for (int64_t y = start; y < end; y++) {
        const uint8_t *src = ctx->pixels + (size_t)y * row_bytes;
        uint8_t *dst = ctx->filtered + (size_t)y * scan_stride;
        dst[0] = 1u; // PNG Sub filter
        for (size_t i = 0; i < bpp; i++) {
            dst[1u + i] = src[i];
        }
        for (size_t i = bpp; i < row_bytes; i++) {
            dst[1u + i] = (uint8_t)(src[i] - src[i - bpp]);
        }
    }
}

static uint32_t png_crc32_bytes(const uint8_t *buf, size_t len) {
    unsigned long crc = g_z.crc32(0UL, NULL, 0U);
    while (len > 0) {
        unsigned int chunk = (len > (size_t)UINT_MAX) ? UINT_MAX : (unsigned int)len;
        crc = g_z.crc32(crc, buf, chunk);
        buf += chunk;
        len -= chunk;
    }
    return (uint32_t)crc;
}

XUM_EXPORT int64_t xum_port_img_encode_png(const uint8_t *pixels, int64_t w, int64_t h,
                                           int64_t channels, uint8_t *dst_png, int64_t dst_cap) {
    ensure_z_loaded();
    if (!g_z.loaded) return -99;
    if (!pixels || !dst_png) return -1;
    if (w <= 0 || h <= 0 || w > XUM_IMG_MAX_DIM || h > XUM_IMG_MAX_DIM) return -1;
    if (channels != 3 && channels != 4) return -1;

    // Minimum PNG overhead: 8 sig + 25 IHDR + 12 IDAT header/crc + 12 IEND = 57 bytes
    if (dst_cap < 57) return -2;

    size_t row_bytes = (size_t)w * (size_t)channels;
    size_t scan_stride = row_bytes + 1u;
    size_t filtered_sz = scan_stride * (size_t)h;
    if (filtered_sz / (size_t)h != scan_stride || filtered_sz > (size_t)ULONG_MAX) return -1;

    uint8_t *filtered = (uint8_t *)malloc(filtered_sz);
    if (!filtered) return -3;

    PngSubFilterCtx fctx;
    fctx.pixels = pixels;
    fctx.filtered = filtered;
    fctx.w = w;
    fctx.channels = channels;

    if (w * h >= 262144) {
        xum_port_parallel_for(h, 16, png_sub_filter_rows, &fctx);
    } else {
        png_sub_filter_rows(0, h, &fctx);
    }

    size_t avail = (size_t)dst_cap - 57u;
    if (avail > (size_t)0xFFFFFFFFUL) avail = (size_t)0xFFFFFFFFUL;
    unsigned long zlen = (unsigned long)avail;
    /* Z_BEST_SPEED (1) for fast PNG IDAT compression */
    int zrc = g_z.compress2(dst_png + 41, &zlen, filtered, (unsigned long)filtered_sz, 1);
    free(filtered);

    if (zrc != 0) return -6;

    // 8-byte PNG signature
    memcpy(dst_png, kPngSig, 8);

    // 25-byte IHDR chunk at offset 8
    wr_be32(dst_png + 8, 13u);
    memcpy(dst_png + 12, "IHDR", 4);
    wr_be32(dst_png + 16, (uint32_t)w);
    wr_be32(dst_png + 20, (uint32_t)h);
    dst_png[24] = 8u;
    dst_png[25] = (channels == 4) ? 6u : 2u;
    dst_png[26] = 0u;
    dst_png[27] = 0u;
    dst_png[28] = 0u;
    wr_be32(dst_png + 29, png_crc32_bytes(dst_png + 12, 17u));

    // IDAT chunk at offset 33 (payload already compressed in place at offset 41)
    wr_be32(dst_png + 33, (uint32_t)zlen);
    memcpy(dst_png + 37, "IDAT", 4);
    wr_be32(dst_png + 41u + (size_t)zlen, png_crc32_bytes(dst_png + 37, 4u + (size_t)zlen));

    // 12-byte IEND chunk
    size_t iend_off = 45u + (size_t)zlen;
    wr_be32(dst_png + iend_off, 0u);
    memcpy(dst_png + iend_off + 4u, "IEND", 4);
    wr_be32(dst_png + iend_off + 8u, png_crc32_bytes(dst_png + iend_off + 4u, 4u));

    return (int64_t)(iend_off + 12u);
}

static int64_t write_file_all(const char *path, const uint8_t *buf, size_t len) {
    FILE *fp = xum_fopen(path, "wb");
    if (!fp) return -8;
    size_t written = fwrite(buf, 1u, len, fp);
    int close_rc = fclose(fp);
    if (written != len || close_rc != 0) return -8;
    return (int64_t)len;
}

XUM_EXPORT int64_t xum_port_img_save_png_file(const char *path, const uint8_t *pixels,
                                              int64_t w, int64_t h, int64_t channels) {
    ensure_z_loaded();
    if (!g_z.loaded) return -99;
    if (!path || !path[0] || !pixels) return -1;

    int64_t bound = xum_port_img_encode_png_bound(w, h, channels);
    if (bound <= 0) return -1;

    uint8_t *buf = (uint8_t *)malloc((size_t)bound);
    if (!buf) return -3;

    int64_t n = xum_port_img_encode_png(pixels, w, h, channels, buf, bound);
    int64_t ret = (n > 0) ? write_file_all(path, buf, (size_t)n) : (n < 0 ? n : -7);
    free(buf);
    return ret;
}

typedef struct {
    const int64_t *pix_i64;
    uint8_t *rgba;
    int64_t w;
} I64RgbaPackCtx;

static void i64rgba_pack_rows(int64_t start, int64_t end, void *arg) {
    const I64RgbaPackCtx *ctx = (const I64RgbaPackCtx *)arg;
    const size_t row_elems = (size_t)ctx->w * 4u;

    for (int64_t y = start; y < end; y++) {
        const int64_t *src = ctx->pix_i64 + (size_t)y * row_elems;
        uint8_t *dst = ctx->rgba + (size_t)y * row_elems;
        for (int64_t x = 0; x < ctx->w; x++) {
            dst[0] = (uint8_t)(src[0] & 255);
            dst[1] = (uint8_t)(src[1] & 255);
            dst[2] = (uint8_t)(src[2] & 255);
            dst[3] = (uint8_t)(src[3] & 255);
            src += 4;
            dst += 4;
        }
    }
}

XUM_EXPORT int64_t xum_port_img_save_png_i64rgba_file(const char *path, const int64_t *pix_i64,
                                                      int64_t w, int64_t h) {
    if (!path || !path[0] || !pix_i64) return -1;
    if (w <= 0 || h <= 0 || w > XUM_IMG_MAX_DIM || h > XUM_IMG_MAX_DIM) return -1;

    xum_call_once(&g_z_once, load_z_once);
    if (!g_z.loaded) return -99;

    size_t npx = (size_t)w * (size_t)h;
    if (npx > SIZE_MAX / 4u) return -1;
    uint8_t *rgba = (uint8_t *)malloc(npx * 4u);
    if (!rgba) return -3;

    I64RgbaPackCtx ctx;
    ctx.pix_i64 = pix_i64;
    ctx.rgba = rgba;
    ctx.w = w;

    if (npx >= 65536u) {
        xum_port_parallel_for(h, 16, i64rgba_pack_rows, &ctx);
    } else {
        i64rgba_pack_rows(0, h, &ctx);
    }

    int64_t written = xum_port_img_save_png_file(path, rgba, w, h, 4);
    free(rgba);
    return written;
}

// ===================== Built-in Pure-C11 Baseline JPEG Encoder =====================

static const uint8_t kJpegZigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

static const uint8_t kStdLumQ[64] = {
    16, 11, 10, 16,  24,  40,  51,  61,
    12, 12, 14, 19,  26,  58,  60,  55,
    14, 13, 16, 24,  40,  57,  69,  56,
    14, 17, 22, 29,  51,  87,  80,  62,
    18, 22, 37, 56,  68, 109, 103,  77,
    24, 35, 55, 64,  81, 104, 113,  92,
    49, 64, 78, 87, 103, 121, 120, 101,
    72, 92, 95, 98, 112, 100, 103,  99
};

static const uint8_t kStdChrQ[64] = {
    17, 18, 24, 47, 99, 99, 99, 99,
    18, 21, 26, 66, 99, 99, 99, 99,
    24, 26, 56, 99, 99, 99, 99, 99,
    47, 66, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99,
    99, 99, 99, 99, 99, 99, 99, 99
};

static const uint8_t kDcYBits[16] = { 0, 1, 5, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0, 0, 0 };
static const uint8_t kDcCBits[16] = { 0, 3, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0 };
static const uint8_t kDcVals[12]  = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11 };

static const uint8_t kAcYBits[16] = { 0, 2, 1, 3, 3, 2, 4, 3, 5, 5, 4, 4, 0, 0, 1, 125 };
static const uint8_t kAcYVals[162] = {
    0x01,0x02,0x03,0x00,0x04,0x11,0x05,0x12,0x21,0x31,0x41,0x06,0x13,0x51,0x61,0x07,
    0x22,0x71,0x14,0x32,0x81,0x91,0xa1,0x08,0x23,0x42,0xb1,0xc1,0x15,0x52,0xd1,0xf0,
    0x24,0x33,0x62,0x72,0x82,0x09,0x0a,0x16,0x17,0x18,0x19,0x1a,0x25,0x26,0x27,0x28,
    0x29,0x2a,0x34,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,0x49,
    0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,0x69,
    0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x83,0x84,0x85,0x86,0x87,0x88,0x89,
    0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,0xa6,0xa7,
    0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,0xc4,0xc5,
    0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,0xe1,0xe2,
    0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf1,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

static const uint8_t kAcCBits[16] = { 0, 2, 1, 2, 4, 4, 3, 4, 7, 5, 4, 4, 0, 1, 2, 119 };
static const uint8_t kAcCVals[162] = {
    0x00,0x01,0x02,0x03,0x11,0x04,0x05,0x21,0x31,0x06,0x12,0x41,0x51,0x07,0x61,0x71,
    0x13,0x22,0x32,0x81,0x08,0x14,0x42,0x91,0xa1,0xb1,0xc1,0x09,0x23,0x33,0x52,0xf0,
    0x15,0x62,0x72,0xd1,0x0a,0x16,0x24,0x34,0xe1,0x25,0xf1,0x17,0x18,0x19,0x1a,0x26,
    0x27,0x28,0x29,0x2a,0x35,0x36,0x37,0x38,0x39,0x3a,0x43,0x44,0x45,0x46,0x47,0x48,
    0x49,0x4a,0x53,0x54,0x55,0x56,0x57,0x58,0x59,0x5a,0x63,0x64,0x65,0x66,0x67,0x68,
    0x69,0x6a,0x73,0x74,0x75,0x76,0x77,0x78,0x79,0x7a,0x82,0x83,0x84,0x85,0x86,0x87,
    0x88,0x89,0x8a,0x92,0x93,0x94,0x95,0x96,0x97,0x98,0x99,0x9a,0xa2,0xa3,0xa4,0xa5,
    0xa6,0xa7,0xa8,0xa9,0xaa,0xb2,0xb3,0xb4,0xb5,0xb6,0xb7,0xb8,0xb9,0xba,0xc2,0xc3,
    0xc4,0xc5,0xc6,0xc7,0xc8,0xc9,0xca,0xd2,0xd3,0xd4,0xd5,0xd6,0xd7,0xd8,0xd9,0xda,
    0xe2,0xe3,0xe4,0xe5,0xe6,0xe7,0xe8,0xe9,0xea,0xf2,0xf3,0xf4,0xf5,0xf6,0xf7,0xf8,
    0xf9,0xfa
};

typedef struct {
    uint16_t dc_y_code[12];
    uint8_t  dc_y_len[12];
    uint16_t dc_c_code[12];
    uint8_t  dc_c_len[12];
    uint16_t ac_y_code[256];
    uint8_t  ac_y_len[256];
    uint16_t ac_c_code[256];
    uint8_t  ac_c_len[256];
    uint8_t  cat_tbl[2048];
} JpegHuffTables;

static JpegHuffTables g_jh;
static xum_once_t g_jh_once = XUM_ONCE_INIT;

static void build_huff_lut(const uint8_t bits[16], const uint8_t *vals, int nvals,
                           uint16_t *code_out, uint8_t *len_out) {
    uint32_t code = 0;
    int k = 0;
    for (int i = 1; i <= 16; i++) {
        int cnt = bits[i - 1];
        for (int j = 0; j < cnt; j++) {
            if (k >= nvals) return;
            uint8_t sym = vals[k++];
            code_out[sym] = (uint16_t)code;
            len_out[sym] = (uint8_t)i;
            code++;
        }
        code <<= 1;
    }
}

static void init_jh_once(void) {
    memset(&g_jh, 0, sizeof(g_jh));
    build_huff_lut(kDcYBits, kDcVals, 12, g_jh.dc_y_code, g_jh.dc_y_len);
    build_huff_lut(kDcCBits, kDcVals, 12, g_jh.dc_c_code, g_jh.dc_c_len);
    build_huff_lut(kAcYBits, kAcYVals, 162, g_jh.ac_y_code, g_jh.ac_y_len);
    build_huff_lut(kAcCBits, kAcCVals, 162, g_jh.ac_c_code, g_jh.ac_c_len);
    g_jh.cat_tbl[0] = 0;
    for (int v = 1; v < 2048; v++) {
        uint8_t c = 0;
        int t = v;
        while (t > 0) { c++; t >>= 1; }
        g_jh.cat_tbl[v] = c;
    }
}

static inline int32_t fdct_descale(int32_t x, int n) {
    return (x + (1 << (n - 1))) >> n;
}

/* Exact IJG Loeffler scaled integer 8x8 FDCT (output scaled by exact factor 8). */
static void jpeg_fdct_islow(int32_t data[64]) {
    enum {
        C_BITS = 13,
        P1_BITS = 2,
        F_0_298631336 = 2446,
        F_0_390180644 = 3196,
        F_0_541196100 = 4433,
        F_0_765366865 = 6270,
        F_0_899976223 = 7373,
        F_1_175875602 = 9633,
        F_1_501321110 = 12299,
        F_1_847759065 = 15137,
        F_1_961570560 = 16069,
        F_2_053119869 = 16819,
        F_2_562915447 = 20995,
        F_3_072711026 = 25172
    };

    int32_t *dataptr = data;
    for (int ctr = 7; ctr >= 0; ctr--) {
        int32_t tmp0 = dataptr[0] + dataptr[7];
        int32_t tmp7 = dataptr[0] - dataptr[7];
        int32_t tmp1 = dataptr[1] + dataptr[6];
        int32_t tmp6 = dataptr[1] - dataptr[6];
        int32_t tmp2 = dataptr[2] + dataptr[5];
        int32_t tmp5 = dataptr[2] - dataptr[5];
        int32_t tmp3 = dataptr[3] + dataptr[4];
        int32_t tmp4 = dataptr[3] - dataptr[4];

        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        dataptr[0] = (tmp10 + tmp11) << P1_BITS;
        dataptr[4] = (tmp10 - tmp11) << P1_BITS;

        int32_t z1 = (tmp12 + tmp13) * F_0_541196100;
        dataptr[2] = fdct_descale(z1 + tmp13 * F_0_765366865, C_BITS - P1_BITS);
        dataptr[6] = fdct_descale(z1 + tmp12 * (-F_1_847759065), C_BITS - P1_BITS);

        tmp10 = tmp4 + tmp7;
        tmp11 = tmp5 + tmp6;
        tmp12 = tmp4 + tmp6;
        tmp13 = tmp5 + tmp7;
        z1 = (tmp12 + tmp13) * F_1_175875602;

        tmp4 *= F_0_298631336;
        tmp5 *= F_2_053119869;
        tmp6 *= F_3_072711026;
        tmp7 *= F_1_501321110;
        tmp10 *= -F_0_899976223;
        tmp11 *= -F_2_562915447;
        tmp12 *= -F_1_961570560;
        tmp13 *= -F_0_390180644;

        tmp12 += z1;
        tmp13 += z1;

        dataptr[7] = fdct_descale(tmp4 + tmp10 + tmp12, C_BITS - P1_BITS);
        dataptr[5] = fdct_descale(tmp5 + tmp11 + tmp13, C_BITS - P1_BITS);
        dataptr[3] = fdct_descale(tmp6 + tmp11 + tmp12, C_BITS - P1_BITS);
        dataptr[1] = fdct_descale(tmp7 + tmp10 + tmp13, C_BITS - P1_BITS);

        dataptr += 8;
    }

    dataptr = data;
    for (int ctr = 7; ctr >= 0; ctr--) {
        int32_t tmp0 = dataptr[0]  + dataptr[56];
        int32_t tmp7 = dataptr[0]  - dataptr[56];
        int32_t tmp1 = dataptr[8]  + dataptr[48];
        int32_t tmp6 = dataptr[8]  - dataptr[48];
        int32_t tmp2 = dataptr[16] + dataptr[40];
        int32_t tmp5 = dataptr[16] - dataptr[40];
        int32_t tmp3 = dataptr[24] + dataptr[32];
        int32_t tmp4 = dataptr[24] - dataptr[32];

        int32_t tmp10 = tmp0 + tmp3;
        int32_t tmp13 = tmp0 - tmp3;
        int32_t tmp11 = tmp1 + tmp2;
        int32_t tmp12 = tmp1 - tmp2;

        dataptr[0]  = fdct_descale(tmp10 + tmp11, P1_BITS);
        dataptr[32] = fdct_descale(tmp10 - tmp11, P1_BITS);

        int32_t z1 = (tmp12 + tmp13) * F_0_541196100;
        dataptr[16] = fdct_descale(z1 + tmp13 * F_0_765366865, C_BITS + P1_BITS);
        dataptr[48] = fdct_descale(z1 + tmp12 * (-F_1_847759065), C_BITS + P1_BITS);

        tmp10 = tmp4 + tmp7;
        tmp11 = tmp5 + tmp6;
        tmp12 = tmp4 + tmp6;
        tmp13 = tmp5 + tmp7;
        z1 = (tmp12 + tmp13) * F_1_175875602;

        tmp4 *= F_0_298631336;
        tmp5 *= F_2_053119869;
        tmp6 *= F_3_072711026;
        tmp7 *= F_1_501321110;
        tmp10 *= -F_0_899976223;
        tmp11 *= -F_2_562915447;
        tmp12 *= -F_1_961570560;
        tmp13 *= -F_0_390180644;

        tmp12 += z1;
        tmp13 += z1;

        dataptr[56] = fdct_descale(tmp4 + tmp10 + tmp12, C_BITS + P1_BITS);
        dataptr[40] = fdct_descale(tmp5 + tmp11 + tmp13, C_BITS + P1_BITS);
        dataptr[24] = fdct_descale(tmp6 + tmp11 + tmp12, C_BITS + P1_BITS);
        dataptr[8]  = fdct_descale(tmp7 + tmp10 + tmp13, C_BITS + P1_BITS);

        dataptr++;
    }
}

typedef struct {
    void *tj;
    int16_t *mcu_coeffs;
    size_t mcu_coeffs_cap;
    int cached_q;
    uint8_t qy_nat[64];
    uint8_t qc_nat[64];
    uint8_t qy_zz[64];
    uint8_t qc_zz[64];
    uint32_t recip_y[64];
    uint32_t recip_c[64];
} XumTjEncCtx;

static void jpeg_ctx_set_quality(XumTjEncCtx *ctx, int quality) {
    if (quality < 1) quality = 1;
    if (quality > 100) quality = 100;
    if (ctx->cached_q == quality) return;
    int scale = (quality < 50) ? (5000 / quality) : (200 - quality * 2);
    for (int i = 0; i < 64; i++) {
        int vy = ((int)kStdLumQ[i] * scale + 50) / 100;
        if (vy < 1) vy = 1;
        if (vy > 255) vy = 255;
        ctx->qy_nat[i] = (uint8_t)vy;
        uint32_t dy = (uint32_t)vy << 3;
        ctx->recip_y[i] = (uint32_t)(((1ULL << 25) + (uint64_t)(dy - 1u)) / (uint64_t)dy);

        int vc = ((int)kStdChrQ[i] * scale + 50) / 100;
        if (vc < 1) vc = 1;
        if (vc > 255) vc = 255;
        ctx->qc_nat[i] = (uint8_t)vc;
        uint32_t dc = (uint32_t)vc << 3;
        ctx->recip_c[i] = (uint32_t)(((1ULL << 25) + (uint64_t)(dc - 1u)) / (uint64_t)dc);
    }
    for (int z = 0; z < 64; z++) {
        int idx = kJpegZigzag[z];
        ctx->qy_zz[z] = ctx->qy_nat[idx];
        ctx->qc_zz[z] = ctx->qc_nat[idx];
    }
    ctx->cached_q = quality;
}

static inline void fdct_quant_zigzag(int32_t block[64], const uint8_t q_nat[64],
                                     const uint32_t recip[64], int16_t out_zz[64]) {
    jpeg_fdct_islow(block);
    for (int z = 0; z < 64; z++) {
        int i = kJpegZigzag[z];
        int32_t v = block[i];
        int32_t sign = (v < 0) ? -1 : 1;
        uint32_t av = (uint32_t)(v < 0 ? -v : v);
        uint32_t half = (uint32_t)q_nat[i] << 2;
        int32_t qv = (int32_t)(((uint64_t)(av + half) * (uint64_t)recip[i]) >> 25);
        qv = (sign < 0) ? -qv : qv;
        if (qv > 1023) qv = 1023;
        if (qv < -1023) qv = -1023;
        out_zz[z] = (int16_t)qv;
    }
}

typedef struct {
    const uint8_t *pix;
    int64_t w;
    int64_t h;
    int bpp;
    int subsamp_422;
    int64_t mcu_cols;
    const uint8_t *qy_nat;
    const uint8_t *qc_nat;
    const uint32_t *recip_y;
    const uint32_t *recip_c;
    int16_t *mcu_coeffs;
} JpegEncJobCtx;

static void encode_mcu_rows(int64_t start_row, int64_t end_row, void *arg) {
    const JpegEncJobCtx *jc = (const JpegEncJobCtx *)arg;
    const uint8_t *pix = jc->pix;
    const int64_t w = jc->w;
    const int64_t h = jc->h;
    const int bpp = jc->bpp;
    const int64_t row_stride = w * (int64_t)bpp;
    const int mcu_h = jc->subsamp_422 ? 8 : 16;
    const int blocks_per_mcu = jc->subsamp_422 ? 4 : 6;
    const int64_t mcu_cols = jc->mcu_cols;

    int32_t y_blk[4][64];
    int32_t cb_blk[64];
    int32_t cr_blk[64];

    for (int64_t mr = start_row; mr < end_row; mr++) {
        int64_t y0 = mr * mcu_h;
        int interior_y = (y0 + mcu_h <= h);
        for (int64_t mc = 0; mc < mcu_cols; mc++) {
            int64_t x0 = mc * 16;
            int interior = interior_y && (x0 + 16 <= w);
            int16_t *dst_mcu = jc->mcu_coeffs + ((mr * mcu_cols + mc) * blocks_per_mcu * 64);

            if (jc->subsamp_422) {
                for (int dy = 0; dy < 8; dy++) {
                    int64_t sy = interior ? (y0 + dy) : ((y0 + dy < h) ? (y0 + dy) : (h - 1));
                    const uint8_t *row_p = pix + sy * row_stride;
                    for (int cx = 0; cx < 8; cx++) {
                        int64_t sx0 = interior ? (x0 + cx * 2) : ((x0 + cx * 2 < w) ? (x0 + cx * 2) : (w - 1));
                        int64_t sx1 = interior ? (x0 + cx * 2 + 1) : ((x0 + cx * 2 + 1 < w) ? (x0 + cx * 2 + 1) : (w - 1));
                        const uint8_t *p0 = row_p + sx0 * bpp;
                        const uint8_t *p1 = row_p + sx1 * bpp;
                        int r0 = p0[0], g0 = p0[1], b0 = p0[2];
                        int r1 = p1[0], g1 = p1[1], b1 = p1[2];

                        int yy0 = ((19595 * r0 + 38470 * g0 + 7471 * b0 + 32768) >> 16) - 128;
                        int yy1 = ((19595 * r1 + 38470 * g1 + 7471 * b1 + 32768) >> 16) - 128;
                        int bx = cx >> 2;
                        int lx = (cx & 3) << 1;
                        y_blk[bx][dy * 8 + lx]     = yy0;
                        y_blk[bx][dy * 8 + lx + 1] = yy1;

                        int rm = (r0 + r1 + 1) >> 1;
                        int gm = (g0 + g1 + 1) >> 1;
                        int bm = (b0 + b1 + 1) >> 1;
                        cb_blk[dy * 8 + cx] = ((-11056 * rm - 21712 * gm + 32768 * bm + 32768) >> 16);
                        cr_blk[dy * 8 + cx] = (( 32768 * rm - 27440 * gm -  5328 * bm + 32768) >> 16);
                    }
                }
                fdct_quant_zigzag(y_blk[0], jc->qy_nat, jc->recip_y, dst_mcu);
                fdct_quant_zigzag(y_blk[1], jc->qy_nat, jc->recip_y, dst_mcu + 64);
                fdct_quant_zigzag(cb_blk,   jc->qc_nat, jc->recip_c, dst_mcu + 128);
                fdct_quant_zigzag(cr_blk,   jc->qc_nat, jc->recip_c, dst_mcu + 192);
            } else {
                for (int cy = 0; cy < 8; cy++) {
                    int64_t sy0 = interior ? (y0 + cy * 2) : ((y0 + cy * 2 < h) ? (y0 + cy * 2) : (h - 1));
                    int64_t sy1 = interior ? (y0 + cy * 2 + 1) : ((y0 + cy * 2 + 1 < h) ? (y0 + cy * 2 + 1) : (h - 1));
                    const uint8_t *row0 = pix + sy0 * row_stride;
                    const uint8_t *row1 = pix + sy1 * row_stride;
                    int by = (cy >> 2) * 2;
                    int ly = (cy & 3) * 2;
                    for (int cx = 0; cx < 8; cx++) {
                        int64_t sx0 = interior ? (x0 + cx * 2) : ((x0 + cx * 2 < w) ? (x0 + cx * 2) : (w - 1));
                        int64_t sx1 = interior ? (x0 + cx * 2 + 1) : ((x0 + cx * 2 + 1 < w) ? (x0 + cx * 2 + 1) : (w - 1));
                        const uint8_t *p00 = row0 + sx0 * bpp;
                        const uint8_t *p01 = row0 + sx1 * bpp;
                        const uint8_t *p10 = row1 + sx0 * bpp;
                        const uint8_t *p11 = row1 + sx1 * bpp;
                        int r00 = p00[0], g00 = p00[1], b00 = p00[2];
                        int r01 = p01[0], g01 = p01[1], b01 = p01[2];
                        int r10 = p10[0], g10 = p10[1], b10 = p10[2];
                        int r11 = p11[0], g11 = p11[1], b11 = p11[2];

                        int bi = by + (cx >> 2);
                        int lx = (cx & 3) * 2;
                        y_blk[bi][ly * 8 + lx]           = ((19595 * r00 + 38470 * g00 + 7471 * b00 + 32768) >> 16) - 128;
                        y_blk[bi][ly * 8 + lx + 1]       = ((19595 * r01 + 38470 * g01 + 7471 * b01 + 32768) >> 16) - 128;
                        y_blk[bi][(ly + 1) * 8 + lx]     = ((19595 * r10 + 38470 * g10 + 7471 * b10 + 32768) >> 16) - 128;
                        y_blk[bi][(ly + 1) * 8 + lx + 1] = ((19595 * r11 + 38470 * g11 + 7471 * b11 + 32768) >> 16) - 128;

                        int rm = (r00 + r01 + r10 + r11 + 2) >> 2;
                        int gm = (g00 + g01 + g10 + g11 + 2) >> 2;
                        int bm = (b00 + b01 + b10 + b11 + 2) >> 2;
                        cb_blk[cy * 8 + cx] = ((-11056 * rm - 21712 * gm + 32768 * bm + 32768) >> 16);
                        cr_blk[cy * 8 + cx] = (( 32768 * rm - 27440 * gm -  5328 * bm + 32768) >> 16);
                    }
                }
                fdct_quant_zigzag(y_blk[0], jc->qy_nat, jc->recip_y, dst_mcu);
                fdct_quant_zigzag(y_blk[1], jc->qy_nat, jc->recip_y, dst_mcu + 64);
                fdct_quant_zigzag(y_blk[2], jc->qy_nat, jc->recip_y, dst_mcu + 128);
                fdct_quant_zigzag(y_blk[3], jc->qy_nat, jc->recip_y, dst_mcu + 192);
                fdct_quant_zigzag(cb_blk,   jc->qc_nat, jc->recip_c, dst_mcu + 256);
                fdct_quant_zigzag(cr_blk,   jc->qc_nat, jc->recip_c, dst_mcu + 320);
            }
        }
    }
}

typedef struct {
    uint8_t *dst;
    int64_t pos;
    int64_t cap;
    uint64_t bitbuf;
    int bitcnt;
    int overflow;
} JpegBitWriter;

static inline void bw_put_raw_byte(JpegBitWriter *bw, uint8_t b) {
    if (bw->pos >= bw->cap) { bw->overflow = 1; return; }
    bw->dst[bw->pos++] = b;
}

static inline void bw_put_bytes(JpegBitWriter *bw, const uint8_t *src, size_t n) {
    if (bw->pos + (int64_t)n > bw->cap) { bw->overflow = 1; return; }
    memcpy(bw->dst + bw->pos, src, n);
    bw->pos += (int64_t)n;
}

static inline void bw_flush_bits(JpegBitWriter *bw) {
    while (bw->bitcnt >= 8) {
        bw->bitcnt -= 8;
        uint8_t byte = (uint8_t)((bw->bitbuf >> bw->bitcnt) & 0xFFu);
        if (bw->pos + 2 > bw->cap) { bw->overflow = 1; return; }
        bw->dst[bw->pos++] = byte;
        if (byte == 0xFFu) bw->dst[bw->pos++] = 0x00u;
    }
    if (bw->bitcnt == 0) {
        bw->bitbuf = 0;
    } else {
        bw->bitbuf &= (1ULL << bw->bitcnt) - 1ULL;
    }
}

static inline void bw_put_bits(JpegBitWriter *bw, uint32_t code, int nbits) {
    bw->bitbuf = (bw->bitbuf << nbits) | (uint64_t)(code & ((1u << nbits) - 1u));
    bw->bitcnt += nbits;
    if (bw->bitcnt >= 32) bw_flush_bits(bw);
}

static inline void bw_encode_block(JpegBitWriter *bw, const int16_t zz[64], int16_t *last_dc,
                                   const uint16_t dc_code[12], const uint8_t dc_len[12],
                                   const uint16_t ac_code[256], const uint8_t ac_len[256]) {
    int diff = (int)zz[0] - (int)(*last_dc);
    *last_dc = zz[0];
    int ad = (diff < 0) ? -diff : diff;
    if (ad > 2047) ad = 2047;
    uint8_t dcat = g_jh.cat_tbl[ad];
    bw_put_bits(bw, dc_code[dcat], dc_len[dcat]);
    if (dcat > 0) {
        uint32_t bits = (diff < 0) ? (uint32_t)(diff + (1 << dcat) - 1) : (uint32_t)diff;
        bw_put_bits(bw, bits, dcat);
    }

    int last_nz = 0;
    for (int k = 63; k >= 1; k--) {
        if (zz[k] != 0) { last_nz = k; break; }
    }
    int r = 0;
    for (int k = 1; k <= last_nz; k++) {
        int val = (int)zz[k];
        if (val == 0) {
            r++;
            continue;
        }
        while (r >= 16) {
            bw_put_bits(bw, ac_code[0xF0], ac_len[0xF0]);
            r -= 16;
        }
        int av = (val < 0) ? -val : val;
        if (av > 1023) av = 1023;
        uint8_t cat = g_jh.cat_tbl[av];
        uint8_t sym = (uint8_t)((r << 4) | cat);
        bw_put_bits(bw, ac_code[sym], ac_len[sym]);
        uint32_t bits = (val < 0) ? (uint32_t)(val + (1 << cat) - 1) : (uint32_t)val;
        bw_put_bits(bw, bits, cat);
        r = 0;
    }
    if (last_nz < 63) {
        bw_put_bits(bw, ac_code[0x00], ac_len[0x00]);
    }
}

static void bw_write_dht(JpegBitWriter *bw, uint8_t tc_th,
                         const uint8_t bits[16], const uint8_t *vals, size_t nvals) {
    uint16_t seg = (uint16_t)(2u + 1u + 16u + nvals);
    uint8_t hdr[5] = { 0xFF, 0xC4, (uint8_t)(seg >> 8), (uint8_t)(seg & 0xFF), tc_th };
    bw_put_bytes(bw, hdr, 5);
    bw_put_bytes(bw, bits, 16);
    bw_put_bytes(bw, vals, nvals);
}

static int64_t builtin_jpeg_encode_mem(XumTjEncCtx *ctx, const uint8_t *pix, int pixel_fmt,
                                       int subsamp, int64_t w, int64_t h, int quality,
                                       uint8_t *dst, int64_t dst_cap) {
    if (!ctx || !pix || !dst || dst_cap < 1024) return -12;
    if (w <= 0 || h <= 0 || w > XUM_IMG_MAX_DIM || h > XUM_IMG_MAX_DIM) return -1;
    xum_call_once(&g_jh_once, init_jh_once);
    jpeg_ctx_set_quality(ctx, quality);

    int subsamp_422 = (subsamp == XUM_TJSAMP_422) ? 1 : 0;
    int mcu_h = subsamp_422 ? 8 : 16;
    int blocks_per_mcu = subsamp_422 ? 4 : 6;
    int64_t mcu_cols = (w + 15) / 16;
    int64_t mcu_rows = (h + mcu_h - 1) / mcu_h;
    size_t total_mcus = (size_t)mcu_cols * (size_t)mcu_rows;
    size_t need_coeffs = total_mcus * (size_t)blocks_per_mcu * 64u;
    if (need_coeffs > ctx->mcu_coeffs_cap) {
        int16_t *nb = (int16_t *)realloc(ctx->mcu_coeffs, need_coeffs * sizeof(int16_t));
        if (!nb) return -3;
        ctx->mcu_coeffs = nb;
        ctx->mcu_coeffs_cap = need_coeffs;
    }

    JpegEncJobCtx jc;
    jc.pix = pix;
    jc.w = w;
    jc.h = h;
    jc.bpp = (pixel_fmt == XUM_TJPF_RGBA) ? 4 : 3;
    jc.subsamp_422 = subsamp_422;
    jc.mcu_cols = mcu_cols;
    jc.qy_nat = ctx->qy_nat;
    jc.qc_nat = ctx->qc_nat;
    jc.recip_y = ctx->recip_y;
    jc.recip_c = ctx->recip_c;
    jc.mcu_coeffs = ctx->mcu_coeffs;

    if (mcu_rows >= 8) {
        xum_port_parallel_for(mcu_rows, 2, encode_mcu_rows, &jc);
    } else {
        encode_mcu_rows(0, mcu_rows, &jc);
    }

    JpegBitWriter bw;
    memset(&bw, 0, sizeof(bw));
    bw.dst = dst;
    bw.cap = dst_cap;

    static const uint8_t kSoiApp0[20] = {
        0xFF, 0xD8,
        0xFF, 0xE0, 0x00, 0x10,
        'J', 'F', 'I', 'F', 0x00,
        0x01, 0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00
    };
    bw_put_bytes(&bw, kSoiApp0, sizeof(kSoiApp0));

    uint8_t dqt_hdr[5] = { 0xFF, 0xDB, 0x00, 0x43, 0x00 };
    bw_put_bytes(&bw, dqt_hdr, 5);
    bw_put_bytes(&bw, ctx->qy_zz, 64);
    dqt_hdr[4] = 0x01;
    bw_put_bytes(&bw, dqt_hdr, 5);
    bw_put_bytes(&bw, ctx->qc_zz, 64);

    uint8_t sof0[19] = {
        0xFF, 0xC0, 0x00, 0x11, 0x08,
        (uint8_t)((h >> 8) & 0xFF), (uint8_t)(h & 0xFF),
        (uint8_t)((w >> 8) & 0xFF), (uint8_t)(w & 0xFF),
        0x03,
        0x01, subsamp_422 ? 0x21u : 0x22u, 0x00,
        0x02, 0x11, 0x01,
        0x03, 0x11, 0x01
    };
    bw_put_bytes(&bw, sof0, sizeof(sof0));

    bw_write_dht(&bw, 0x00, kDcYBits, kDcVals, 12);
    bw_write_dht(&bw, 0x10, kAcYBits, kAcYVals, 162);
    bw_write_dht(&bw, 0x01, kDcCBits, kDcVals, 12);
    bw_write_dht(&bw, 0x11, kAcCBits, kAcCVals, 162);

    static const uint8_t kSos[14] = {
        0xFF, 0xDA, 0x00, 0x0C, 0x03,
        0x01, 0x00, 0x02, 0x11, 0x03, 0x11,
        0x00, 0x3F, 0x00
    };
    bw_put_bytes(&bw, kSos, sizeof(kSos));
    if (bw.overflow) return -12;

    int16_t dc_y = 0, dc_cb = 0, dc_cr = 0;
    const int16_t *cur = ctx->mcu_coeffs;
    for (size_t i = 0; i < total_mcus; i++) {
        if (subsamp_422) {
            bw_encode_block(&bw, cur,       &dc_y,  g_jh.dc_y_code, g_jh.dc_y_len, g_jh.ac_y_code, g_jh.ac_y_len);
            bw_encode_block(&bw, cur + 64,  &dc_y,  g_jh.dc_y_code, g_jh.dc_y_len, g_jh.ac_y_code, g_jh.ac_y_len);
            bw_encode_block(&bw, cur + 128, &dc_cb, g_jh.dc_c_code, g_jh.dc_c_len, g_jh.ac_c_code, g_jh.ac_c_len);
            bw_encode_block(&bw, cur + 192, &dc_cr, g_jh.dc_c_code, g_jh.dc_c_len, g_jh.ac_c_code, g_jh.ac_c_len);
            cur += 256;
        } else {
            bw_encode_block(&bw, cur,       &dc_y,  g_jh.dc_y_code, g_jh.dc_y_len, g_jh.ac_y_code, g_jh.ac_y_len);
            bw_encode_block(&bw, cur + 64,  &dc_y,  g_jh.dc_y_code, g_jh.dc_y_len, g_jh.ac_y_code, g_jh.ac_y_len);
            bw_encode_block(&bw, cur + 128, &dc_y,  g_jh.dc_y_code, g_jh.dc_y_len, g_jh.ac_y_code, g_jh.ac_y_len);
            bw_encode_block(&bw, cur + 192, &dc_y,  g_jh.dc_y_code, g_jh.dc_y_len, g_jh.ac_y_code, g_jh.ac_y_len);
            bw_encode_block(&bw, cur + 256, &dc_cb, g_jh.dc_c_code, g_jh.dc_c_len, g_jh.ac_c_code, g_jh.ac_c_len);
            bw_encode_block(&bw, cur + 320, &dc_cr, g_jh.dc_c_code, g_jh.dc_c_len, g_jh.ac_c_code, g_jh.ac_c_len);
            cur += 384;
        }
        if (bw.overflow) return -12;
    }

    bw_flush_bits(&bw);
    if (bw.bitcnt > 0) {
        int pad = 8 - bw.bitcnt;
        uint8_t byte = (uint8_t)(((bw.bitbuf << pad) | ((1u << pad) - 1u)) & 0xFFu);
        bw_put_raw_byte(&bw, byte);
        if (byte == 0xFFu) bw_put_raw_byte(&bw, 0x00u);
    }
    bw_put_raw_byte(&bw, 0xFF);
    bw_put_raw_byte(&bw, 0xD9);
    return bw.overflow ? -12 : bw.pos;
}

// ===================== JPEG Encoder =====================

XUM_EXPORT int64_t xum_port_img_save_jpeg_file(const char *path, const uint8_t *rgb,
                                               int64_t w, int64_t h, int64_t quality) {
    ensure_tj_loaded();
    if (!path || !path[0] || !rgb) return -1;
    if (w <= 0 || h <= 0 || w > XUM_IMG_MAX_DIM || h > XUM_IMG_MAX_DIM) return -1;

    int q = (quality <= 0) ? 90 : (quality > 100 ? 100 : (int)quality);

    if (g_tj.loaded && !g_tj_enc_disabled) {
        void *hc = g_tj.tjInitCompress();
        if (hc) {
            unsigned char *jbuf = NULL;
            unsigned long jsz = 0;
            int rc = g_tj.tjCompress2(hc, (const unsigned char *)rgb, (int)w, 0, (int)h,
                                      XUM_TJPF_RGB, &jbuf, &jsz, XUM_TJSAMP_420, q, XUM_TJFLAG_FASTDCT);
            int64_t ret = -11;
            if (rc == 0 && jbuf && jsz > 0) {
                ret = write_file_all(path, (const uint8_t *)jbuf, (size_t)jsz);
            }
            if (jbuf) g_tj.tjFree(jbuf);
            g_tj.tjDestroy(hc);
            return ret;
        }
    }

    int64_t cap = w * h * 3 + 65536;
    if (cap < 131072) cap = 131072;
    uint8_t *buf = (uint8_t *)malloc((size_t)cap);
    if (!buf) return -3;
    XumTjEncCtx tmp;
    memset(&tmp, 0, sizeof(tmp));
    int64_t n = builtin_jpeg_encode_mem(&tmp, rgb, XUM_TJPF_RGB, XUM_TJSAMP_420, w, h, q, buf, cap);
    free(tmp.mcu_coeffs);
    int64_t ret = (n > 0) ? write_file_all(path, buf, (size_t)n) : (n < 0 ? n : -11);
    free(buf);
    return ret;
}

XUM_EXPORT void *xum_port_jpeg_enc_create(void) {
    xum_port_win_enable_hi_res_timer();
    ensure_tj_loaded();
    XumTjEncCtx *ctx = (XumTjEncCtx *)calloc(1, sizeof(XumTjEncCtx));
    if (!ctx) return NULL;
    if (g_tj.loaded && !g_tj_enc_disabled) {
        ctx->tj = g_tj.tjInitCompress();
    }
    return ctx;
}

static int64_t tj_encode_mem_common(void *handle, const uint8_t *pix, int pixel_fmt, int subsamp,
                                    int64_t w, int64_t h, int64_t quality,
                                    uint8_t *dst, int64_t dst_cap) {
    if (!handle || !pix || !dst || dst_cap <= 0) return -1;
    if (w <= 0 || h <= 0 || w > XUM_IMG_MAX_DIM || h > XUM_IMG_MAX_DIM) return -1;
    ensure_tj_loaded();
    XumTjEncCtx *ctx = (XumTjEncCtx *)handle;
    int q = (quality <= 0) ? 75 : (quality > 100 ? 100 : (int)quality);

    if (ctx->tj && g_tj.loaded && !g_tj_enc_disabled) {
        unsigned char *jbuf = NULL;
        unsigned long jsz = 0;
        int rc = g_tj.tjCompress2(ctx->tj, (const unsigned char *)pix, (int)w, 0, (int)h,
                                  pixel_fmt, &jbuf, &jsz, subsamp, q, XUM_TJFLAG_FASTDCT);

        int64_t ret = -11;
        if (rc == 0 && jbuf && jsz > 0) {
            if ((int64_t)jsz <= dst_cap) {
                memcpy(dst, jbuf, (size_t)jsz);
                ret = (int64_t)jsz;
            } else {
                ret = -12;
            }
        }
        if (jbuf) g_tj.tjFree(jbuf);
        return ret;
    }

    return builtin_jpeg_encode_mem(ctx, pix, pixel_fmt, subsamp, w, h, q, dst, dst_cap);
}

XUM_EXPORT int64_t xum_port_jpeg_enc_rgba(void *handle, const uint8_t *rgba,
                                            int64_t w, int64_t h, int64_t quality,
                                            uint8_t *dst, int64_t dst_cap) {
    return tj_encode_mem_common(handle, rgba, XUM_TJPF_RGBA, XUM_TJSAMP_420, w, h, quality, dst, dst_cap);
}

XUM_EXPORT int64_t xum_port_jpeg_enc_rgba_422(void *handle, const uint8_t *rgba,
                                                int64_t w, int64_t h, int64_t quality,
                                                uint8_t *dst, int64_t dst_cap) {
    return tj_encode_mem_common(handle, rgba, XUM_TJPF_RGBA, XUM_TJSAMP_422, w, h, quality, dst, dst_cap);
}

XUM_EXPORT int64_t xum_port_jpeg_enc_rgb24(void *handle, const uint8_t *rgb,
                                             int64_t w, int64_t h, int64_t quality,
                                             uint8_t *dst, int64_t dst_cap) {
    return tj_encode_mem_common(handle, rgb, XUM_TJPF_RGB, XUM_TJSAMP_420, w, h, quality, dst, dst_cap);
}

XUM_EXPORT void xum_port_jpeg_enc_destroy(void *handle) {
    if (!handle) return;
    XumTjEncCtx *ctx = (XumTjEncCtx *)handle;
    if (ctx->tj && g_tj.loaded) {
        g_tj.tjDestroy(ctx->tj);
    }
    ctx->tj = NULL;
    free(ctx->mcu_coeffs);
    ctx->mcu_coeffs = NULL;
    ctx->mcu_coeffs_cap = 0;
    free(ctx);
}
