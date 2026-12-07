#if defined(GR3_HD_MOVIES)
// HD Movies: host-side video decoding, original PS2 audio and clock.
#include "hdmovies.h"
#include "subtitles.h"
#include <chrono>
#include "../common.h"
#include <cmath>
#include <cstddef>
#include <d3dcompiler.h>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <deque>
#include <memory>
#include <utility>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <atomic>
#include <cstdio>
#include <cerrno>
#include <vector>
#include <string>
#include <windows.h>
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/error.h>
#include <libavutil/pixfmt.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libswscale/swscale.h>
}

namespace hdmovies {
namespace {
// Keep FFmpeg optional: no regular or delay-loaded PE imports.
// The FFmpeg headers provide the exact function pointer types and ABI.
struct FfmpegApi {
    decltype(&::av_buffer_unref) av_buffer_unref = nullptr;
    decltype(&::av_frame_alloc) av_frame_alloc = nullptr;
    decltype(&::av_frame_copy_props) av_frame_copy_props = nullptr;
    decltype(&::av_frame_free) av_frame_free = nullptr;
    decltype(&::av_frame_move_ref) av_frame_move_ref = nullptr;
    decltype(&::av_frame_unref) av_frame_unref = nullptr;
    decltype(&::av_hwdevice_ctx_alloc) av_hwdevice_ctx_alloc = nullptr;
    decltype(&::av_hwdevice_ctx_create) av_hwdevice_ctx_create = nullptr;
    decltype(&::av_hwdevice_ctx_init) av_hwdevice_ctx_init = nullptr;
    decltype(&::av_hwframe_transfer_data) av_hwframe_transfer_data = nullptr;
    decltype(&::av_strerror) av_strerror = nullptr;
    decltype(&::av_packet_alloc) av_packet_alloc = nullptr;
    decltype(&::av_packet_free) av_packet_free = nullptr;
    decltype(&::av_packet_unref) av_packet_unref = nullptr;
    decltype(&::avcodec_alloc_context3) avcodec_alloc_context3 = nullptr;
    decltype(&::avcodec_flush_buffers) avcodec_flush_buffers = nullptr;
    decltype(&::avcodec_free_context) avcodec_free_context = nullptr;
    decltype(&::avcodec_get_hw_config) avcodec_get_hw_config = nullptr;
    decltype(&::avcodec_open2) avcodec_open2 = nullptr;
    decltype(&::avcodec_parameters_to_context) avcodec_parameters_to_context = nullptr;
    decltype(&::avcodec_receive_frame) avcodec_receive_frame = nullptr;
    decltype(&::avcodec_send_packet) avcodec_send_packet = nullptr;
    decltype(&::av_find_best_stream) av_find_best_stream = nullptr;
    decltype(&::av_guess_frame_rate) av_guess_frame_rate = nullptr;
    decltype(&::av_read_frame) av_read_frame = nullptr;
    decltype(&::av_seek_frame) av_seek_frame = nullptr;
    decltype(&::avformat_close_input) avformat_close_input = nullptr;
    decltype(&::avformat_find_stream_info) avformat_find_stream_info = nullptr;
    decltype(&::avformat_open_input) avformat_open_input = nullptr;
    decltype(&::sws_freeContext) sws_freeContext = nullptr;
    decltype(&::sws_getCachedContext) sws_getCachedContext = nullptr;
    decltype(&::sws_getCoefficients) sws_getCoefficients = nullptr;
    decltype(&::sws_getContext) sws_getContext = nullptr;
    decltype(&::sws_scale) sws_scale = nullptr;
    decltype(&::sws_setColorspaceDetails) sws_setColorspaceDetails = nullptr;
};
FfmpegApi ffmpeg;

template<class T>
bool bind_ffmpeg_symbol(HMODULE module, const char* name, T& target) {
    target = reinterpret_cast<T>(GetProcAddress(module, name));
    if (target) return true;
    log_write(LOG_MAIN, "HDMovies: missing FFmpeg symbol %s; using original movies", name);
    return false;
}

bool load_ffmpeg_libraries() {
    // The render thread initializes the API before it starts a decoder worker.
    // Keep successful module references for the lifetime of the process.
    static const bool loaded = [] {
        std::vector<wchar_t> path(32768);
        const DWORD length = GetModuleFileNameW(nullptr, path.data(),
                                                static_cast<DWORD>(path.size()));
        if (!length || length >= path.size()) {
            log_write(LOG_MAIN, "HDMovies: cannot locate executable; using original movies");
            return false;
        }
        std::wstring directory(path.data(), length);
        const auto separator = directory.find_last_of(L"\\/");
        if (separator == std::wstring::npos) return false;
        directory.resize(separator + 1);
        directory += L"ffmpeg\\";
        constexpr const wchar_t* names[] = {
            L"avutil-60.dll",
            L"swresample-6.dll",
            L"avcodec-62.dll",
            L"avformat-62.dll",
            L"swscale-9.dll",
        };
        HMODULE modules[sizeof(names) / sizeof(names[0])]{};
        auto fail = [&] {
            ffmpeg = {};
            for (size_t i = sizeof(modules) / sizeof(modules[0]); i > 0; --i)
                if (modules[i - 1]) FreeLibrary(modules[i - 1]);
            return false;
        };
        for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
            const std::wstring filename = directory + names[i];
            modules[i] = LoadLibraryExW(filename.c_str(), nullptr,
                LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!modules[i]) {
                const DWORD error = GetLastError();
                log_write(LOG_MAIN, "HDMovies: FFmpeg module %u failed to load (error %lu); using original movies",
                          static_cast<unsigned>(i), static_cast<unsigned long>(error));
                return fail();
            }
        }
        // avutil-60.dll
        if (!bind_ffmpeg_symbol(modules[0], "av_buffer_unref", ffmpeg.av_buffer_unref)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_frame_alloc", ffmpeg.av_frame_alloc)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_frame_copy_props", ffmpeg.av_frame_copy_props)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_frame_free", ffmpeg.av_frame_free)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_frame_move_ref", ffmpeg.av_frame_move_ref)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_frame_unref", ffmpeg.av_frame_unref)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_hwdevice_ctx_alloc", ffmpeg.av_hwdevice_ctx_alloc)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_hwdevice_ctx_create", ffmpeg.av_hwdevice_ctx_create)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_hwdevice_ctx_init", ffmpeg.av_hwdevice_ctx_init)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_hwframe_transfer_data", ffmpeg.av_hwframe_transfer_data)) return fail();
        if (!bind_ffmpeg_symbol(modules[0], "av_strerror", ffmpeg.av_strerror)) return fail();
        // avcodec-62.dll
        if (!bind_ffmpeg_symbol(modules[2], "av_packet_alloc", ffmpeg.av_packet_alloc)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "av_packet_free", ffmpeg.av_packet_free)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "av_packet_unref", ffmpeg.av_packet_unref)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_alloc_context3", ffmpeg.avcodec_alloc_context3)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_flush_buffers", ffmpeg.avcodec_flush_buffers)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_free_context", ffmpeg.avcodec_free_context)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_get_hw_config", ffmpeg.avcodec_get_hw_config)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_open2", ffmpeg.avcodec_open2)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_parameters_to_context", ffmpeg.avcodec_parameters_to_context)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_receive_frame", ffmpeg.avcodec_receive_frame)) return fail();
        if (!bind_ffmpeg_symbol(modules[2], "avcodec_send_packet", ffmpeg.avcodec_send_packet)) return fail();
        // avformat-62.dll
        if (!bind_ffmpeg_symbol(modules[3], "av_find_best_stream", ffmpeg.av_find_best_stream)) return fail();
        if (!bind_ffmpeg_symbol(modules[3], "av_guess_frame_rate", ffmpeg.av_guess_frame_rate)) return fail();
        if (!bind_ffmpeg_symbol(modules[3], "av_read_frame", ffmpeg.av_read_frame)) return fail();
        if (!bind_ffmpeg_symbol(modules[3], "av_seek_frame", ffmpeg.av_seek_frame)) return fail();
        if (!bind_ffmpeg_symbol(modules[3], "avformat_close_input", ffmpeg.avformat_close_input)) return fail();
        if (!bind_ffmpeg_symbol(modules[3], "avformat_find_stream_info", ffmpeg.avformat_find_stream_info)) return fail();
        if (!bind_ffmpeg_symbol(modules[3], "avformat_open_input", ffmpeg.avformat_open_input)) return fail();
        // swscale-9.dll
        if (!bind_ffmpeg_symbol(modules[4], "sws_freeContext", ffmpeg.sws_freeContext)) return fail();
        if (!bind_ffmpeg_symbol(modules[4], "sws_getCachedContext", ffmpeg.sws_getCachedContext)) return fail();
        if (!bind_ffmpeg_symbol(modules[4], "sws_getCoefficients", ffmpeg.sws_getCoefficients)) return fail();
        if (!bind_ffmpeg_symbol(modules[4], "sws_getContext", ffmpeg.sws_getContext)) return fail();
        if (!bind_ffmpeg_symbol(modules[4], "sws_scale", ffmpeg.sws_scale)) return fail();
        if (!bind_ffmpeg_symbol(modules[4], "sws_setColorspaceDetails", ffmpeg.sws_setColorspaceDetails)) return fail();
        log_write(LOG_MAIN, "HDMovies: FFmpeg loaded from ffmpeg/ beside the executable");
        return true;
    }();
    return loaded;
}

// HD_MOVIES_FULL_SHUTDOWN: the menu publishes state; only the render
// thread stops the worker and releases graphics resources. Preserve an OFF
// request even if ON is selected again before the next present.
constexpr unsigned enabled_bit = 1u, shutdown_bit = 2u;
std::atomic<unsigned> control{enabled_bit};
// the D3D11 immediate context stays on the render thread.
enum class Backend { D3D11, Vulkan, CPU };
Backend backend = Backend::CPU;
bool skip_d3d11 = false, skip_vulkan = false;
ID3D11VideoDevice* vp_device = nullptr;
ID3D11VideoContext* vp_context = nullptr;
ID3D11VideoProcessorEnumerator* vp_enum = nullptr;
ID3D11VideoProcessor* vp = nullptr;
ID3D11VideoProcessorOutputView* vp_output = nullptr;
UINT vp_input_w = 0, vp_input_h = 0;
DXGI_FORMAT vp_input_format = DXGI_FORMAT_UNKNOWN;
AVFormatContext* fmt = nullptr;
AVCodecContext* codec = nullptr;
AVPacket* packet = nullptr;
AVFrame* pending = nullptr;
AVFrame* chosen = nullptr;
SwsContext* sws = nullptr;
ID3D11Texture2D* tex = nullptr;
ID3D11ShaderResourceView* srv = nullptr;
std::vector<uint8_t> rgba;
int stream = -1, movie_id = -1, w = 0, h = 0;
bool draining = false, eof = false, ready = false, have_pending = false;
bool have_origin = false;
double origin = 0, pending_time = 0, next_time = 0, shown_time = -1;
double last_clock = -1, frame_step = 1001.0 / 30000.0;

void report(const char* operation, int err) {
    char msg[AV_ERROR_MAX_STRING_SIZE]{};
    ffmpeg.av_strerror(err, msg, sizeof(msg));
    log_write(LOG_MAIN, "HDMovies: %s: %s", operation, msg);
}
template<class T> void release_com(T*& p) { if (p) p->Release(); p = nullptr; }
const char* backend_name(Backend b) {
    switch (b) {
        case Backend::D3D11: return "D3D11VA (GPU-only)";
        case Backend::Vulkan: return "Vulkan Video (GPU decode + RAM readback)";
        default: return "CPU";
    }
}
void release_processor() {
    release_com(vp_output); release_com(vp); release_com(vp_enum);
    release_com(vp_context); release_com(vp_device);
    vp_input_w = vp_input_h = 0; vp_input_format = DXGI_FORMAT_UNKNOWN;
}
void close_movie() {
    release_processor();
    ffmpeg.av_packet_free(&packet);
    ffmpeg.av_frame_free(&pending);
    ffmpeg.av_frame_free(&chosen);
    ffmpeg.avcodec_free_context(&codec);
    ffmpeg.avformat_close_input(&fmt);
    ffmpeg.sws_freeContext(sws); sws = nullptr;
    if (srv) srv->Release(); srv = nullptr;
    if (tex) tex->Release(); tex = nullptr;
    rgba.clear();
    stream = -1; w = h = 0;
    draining = eof = ready = have_pending = have_origin = false;
    origin = pending_time = next_time = 0;
    shown_time = last_clock = -1;
    frame_step = 1001.0 / 30000.0;
}
AVPixelFormat select_hw_format(AVCodecContext* c, const AVPixelFormat* formats) {
    const AVPixelFormat wanted = backend == Backend::D3D11 ? AV_PIX_FMT_D3D11 : AV_PIX_FMT_VULKAN;
    for (const AVPixelFormat* f = formats; *f != AV_PIX_FMT_NONE; ++f)
        if (*f == wanted) return *f;
    // Do not silently use software in a hardware-labelled session.
    return AV_PIX_FMT_NONE;
}
bool setup_hw(ID3D11Device* device, const AVCodec* dec, Backend mode) {
    const AVHWDeviceType type = mode == Backend::D3D11 ? AV_HWDEVICE_TYPE_D3D11VA : AV_HWDEVICE_TYPE_VULKAN;
    const AVPixelFormat wanted = mode == Backend::D3D11 ? AV_PIX_FMT_D3D11 : AV_PIX_FMT_VULKAN;
    bool supported = false;
    for (int i = 0; ; ++i) {
        const AVCodecHWConfig* cfg = ffmpeg.avcodec_get_hw_config(dec, i);
        if (!cfg) break;
        if (cfg->device_type == type && cfg->pix_fmt == wanted &&
            (cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX)) { supported = true; break; }
    }
    if (!supported) return false;
    AVBufferRef* hw = nullptr;
    int r = 0;
    if (mode == Backend::D3D11) {
        // Share the exact device used by the game's renderer, not another adapter.
        hw = ffmpeg.av_hwdevice_ctx_alloc(type);
        if (!hw) return false;
        auto* base = reinterpret_cast<AVHWDeviceContext*>(hw->data);
        auto* d3d = static_cast<AVD3D11VADeviceContext*>(base->hwctx);
        d3d->device = device; device->AddRef();
        r = ffmpeg.av_hwdevice_ctx_init(hw);
        if (r >= 0 && (!d3d->video_device || !d3d->video_context ||
            d3d->video_device->GetVideoDecoderProfileCount() == 0)) r = AVERROR(ENOSYS);
    } else {
        r = ffmpeg.av_hwdevice_ctx_create(&hw, type, nullptr, nullptr, 0);
    }
    if (r < 0 || !hw) {
        if (r < 0) report("hardware device init", r);
        ffmpeg.av_buffer_unref(&hw); return false;
    }
    codec->hw_device_ctx = hw; // ownership transferred to codec
    codec->get_format = select_hw_format;
    codec->thread_count = 1;
    return true;
}
// only the replacement file is remapped.
// Keep the logical movie ID unchanged for the audio clock, subtitles,
// preload session, seeking, and SD fallback.
int replacement_movie_number(int n) {
    return n == 50 ? 1 : n;
}
std::string replacement_movie_path(int n) {
    char name[64];
    std::snprintf(name, sizeof(name), "/movies/GRM%02d.mp4", replacement_movie_number(n));
    return exe_dir() + name;
}

bool open_movie(int n, ID3D11Device* device, Backend mode) {
    backend = mode;
    const std::string path = replacement_movie_path(n);
    FILE* check = std::fopen(path.c_str(), "rb");
    if (!check) return false; // no replacement: original video remains visible
    std::fclose(check);
    int r = ffmpeg.avformat_open_input(&fmt, path.c_str(), nullptr, nullptr);
    if (r < 0) { report("open input", r); return false; }
    r = ffmpeg.avformat_find_stream_info(fmt, nullptr);
    if (r < 0) { report("stream info", r); return false; }
    const AVCodec* dec = nullptr;
    stream = ffmpeg.av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &dec, 0);
    if (stream < 0 || !dec) { report("video stream", stream); return false; }
    codec = ffmpeg.avcodec_alloc_context3(dec);
    if (!codec) return false;
    r = ffmpeg.avcodec_parameters_to_context(codec, fmt->streams[stream]->codecpar);
    if (r < 0) { report("codec parameters", r); return false; }
    codec->thread_count = 2;
    if (mode != Backend::CPU && !setup_hw(device, dec, mode)) return false;
    r = ffmpeg.avcodec_open2(codec, dec, nullptr);
    if (r < 0) { report("decoder open", r); return false; }
    packet = ffmpeg.av_packet_alloc(); pending = ffmpeg.av_frame_alloc(); chosen = ffmpeg.av_frame_alloc();
    if (!packet || !pending || !chosen) return false;
    AVRational rate = ffmpeg.av_guess_frame_rate(fmt, fmt->streams[stream], nullptr);
    if (rate.num > 0 && rate.den > 0) frame_step = av_q2d(av_inv_q(rate));
    if (replacement_movie_number(n) != n) {
        log_write(LOG_MAIN, "HDMovies: alias GRM%02d -> GRM%02d.mp4", n, replacement_movie_number(n));
    }
    log_write(LOG_MAIN, "HDMovies: opened GRM%02d.mp4 (%dx%d, %s, %.3f fps)",
              replacement_movie_number(n), codec->width, codec->height, dec->name, 1.0 / frame_step);
    log_write(LOG_MAIN, "HDMovies: requested backend: %s", backend_name(backend));
    return true;
}
// Seek to the preceding keyframe while preserving the original PTS origin.
bool seek_movie(double target) {
    AVStream* st = fmt->streams[stream];
    if (target <= 0.50 || st->start_time == AV_NOPTS_VALUE) return true;
    const double tb = av_q2d(st->time_base);
    if (!(tb > 0)) return true;
    const int64_t ts = st->start_time + static_cast<int64_t>(std::floor((target - 0.15) / tb));
    if (ffmpeg.av_seek_frame(fmt, stream, ts, AVSEEK_FLAG_BACKWARD) < 0) return false;
    ffmpeg.avcodec_flush_buffers(codec);
    have_origin = true;
    origin = st->start_time * tb;
    next_time = 0;
    return true;
}
void reject_backend() {
    log_write(LOG_MAIN, "HDMovies: fallback from %s", backend_name(backend));
    if (backend == Backend::D3D11) skip_d3d11 = true;
    if (backend == Backend::Vulkan) skip_vulkan = true;
}
bool open_best(int n, ID3D11Device* device) {
    const std::string path = replacement_movie_path(n);
    FILE* check = std::fopen(path.c_str(), "rb");
    if (!check) return false;
    std::fclose(check);
    // Optional troubleshooting override; unset means automatic.
    const char* force = std::getenv("GRANDIA3_HD_DECODER");
    const bool cpu_only = force && std::strcmp(force, "cpu") == 0;
    const bool prefer_vulkan = force && std::strcmp(force, "vulkan") == 0;
    for (Backend b : {Backend::D3D11, Backend::Vulkan, Backend::CPU}) {
        if (b == Backend::D3D11 && (skip_d3d11 || cpu_only || prefer_vulkan)) continue;
        if (b == Backend::Vulkan && (skip_vulkan || cpu_only)) continue;
        if (open_movie(n, device, b)) return true;
        if (b != Backend::CPU) reject_backend();
        close_movie();
    }
    return false;
}
void recover_backend(int n, ID3D11Device* device) {
    const bool retry = backend != Backend::CPU;
    if (retry) reject_backend();
    close_movie();
    // Reopen from the beginning. Keep the original audio clock authoritative;
    // the existing bounded catch-up loop will drop obsolete pictures.
    if (retry && !open_best(n, device)) close_movie();
}
// Returns 1 for a picture, 0 for EOF, -1 for decoding error.
int decode_next() {
    for (;;) {
        int r = ffmpeg.avcodec_receive_frame(codec, pending);
        if (r == 0) {
            if ((backend == Backend::D3D11 && pending->format != AV_PIX_FMT_D3D11) ||
                (backend == Backend::Vulkan && pending->format != AV_PIX_FMT_VULKAN)) {
                log_write(LOG_MAIN, "HDMovies: unexpected hardware frame format");
                return -1;
            }
            int64_t pts = pending->best_effort_timestamp;
            if (pts != AV_NOPTS_VALUE) {
                double t = pts * av_q2d(fmt->streams[stream]->time_base);
                if (!have_origin) { origin = t - next_time; have_origin = true; }
                pending_time = t - origin;
            } else pending_time = next_time;
            next_time = pending_time + frame_step;
            return 1;
        }
        if (r == AVERROR_EOF) return 0;
        if (r != AVERROR(EAGAIN)) { report("receive frame", r); return -1; }
        if (draining) return 0;
        for (;;) {
            r = ffmpeg.av_read_frame(fmt, packet);
            if (r == AVERROR_EOF) {
                draining = true;
                r = ffmpeg.avcodec_send_packet(codec, nullptr);
                if (r < 0 && r != AVERROR_EOF) { report("flush decoder", r); return -1; }
                break;
            }
            if (r < 0) { report("read packet", r); return -1; }
            if (packet->stream_index != stream) { ffmpeg.av_packet_unref(packet); continue; }
            r = ffmpeg.avcodec_send_packet(codec, packet);
            ffmpeg.av_packet_unref(packet);
            if (r < 0) { report("send packet", r); return -1; }
            break;
        }
    }
}
bool upload_cpu(ID3D11Device* dev, ID3D11DeviceContext* ctx, AVFrame* f) {
    if (f->width <= 0 || f->height <= 0 || f->width > 4096 || f->height > 4096) return false;
    if (!tex || w != f->width || h != f->height) {
        if (srv) srv->Release(); srv = nullptr;
        if (tex) tex->Release(); tex = nullptr;
        w = f->width; h = f->height;
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &tex))) return false;
        if (FAILED(dev->CreateShaderResourceView(tex, nullptr, &srv))) return false;
        // Extra padding for SIMD stores by swscale.
        rgba.resize(static_cast<size_t>(w) * h * 4 + 64);
    }
    sws = ffmpeg.sws_getCachedContext(sws, f->width, f->height,
          static_cast<AVPixelFormat>(f->format), w, h, AV_PIX_FMT_RGBA,
          SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) return false;
    int cs = SWS_CS_ITU601;
    if (f->colorspace == AVCOL_SPC_BT709) cs = SWS_CS_ITU709;
    else if (f->colorspace == AVCOL_SPC_BT2020_NCL) cs = SWS_CS_BT2020;
    else if (f->colorspace == AVCOL_SPC_UNSPECIFIED && h >= 720) cs = SWS_CS_ITU709;
    const int* matrix = ffmpeg.sws_getCoefficients(cs);
    ffmpeg.sws_setColorspaceDetails(sws, matrix, f->color_range == AVCOL_RANGE_JPEG,
                             matrix, 1, 0, 1 << 16, 1 << 16);
    uint8_t* dst[] = {rgba.data(), nullptr, nullptr, nullptr};
    int strides[] = {w * 4, 0, 0, 0};
    if (ffmpeg.sws_scale(sws, f->data, f->linesize, 0, h, dst, strides) != h) return false;
    ctx->UpdateSubresource(tex, 0, nullptr, rgba.data(), w * 4, 0);
    return true;
}
bool upload_d3d11(ID3D11Device* dev, ID3D11DeviceContext* ctx, AVFrame* f) {
    if (!f->data[0] || f->width <= 0 || f->height <= 0 || f->width > 4096 || f->height > 4096) return false;
    if (f->colorspace == AVCOL_SPC_BT2020_NCL || f->colorspace == AVCOL_SPC_BT2020_CL) return false;
    auto* input = reinterpret_cast<ID3D11Texture2D*>(f->data[0]);
    const auto slice = static_cast<UINT>(reinterpret_cast<intptr_t>(f->data[1]));
    D3D11_TEXTURE2D_DESC in{}; input->GetDesc(&in);
    if (slice >= in.ArraySize || static_cast<UINT>(f->width) > in.Width || static_cast<UINT>(f->height) > in.Height) return false;
    if (!vp || !srv || w != f->width || h != f->height || vp_input_w != in.Width ||
        vp_input_h != in.Height || vp_input_format != in.Format) {
        release_processor(); release_com(srv); release_com(tex);
        w = f->width; h = f->height;
        if (FAILED(dev->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&vp_device))) ||
            FAILED(ctx->QueryInterface(__uuidof(ID3D11VideoContext), reinterpret_cast<void**>(&vp_context)))) return false;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{};
        content.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        content.InputWidth = in.Width; content.InputHeight = in.Height;
        content.OutputWidth = w; content.OutputHeight = h;
        const AVRational rate = ffmpeg.av_guess_frame_rate(fmt, fmt->streams[stream], nullptr);
        const UINT num = rate.num > 0 ? static_cast<UINT>(rate.num) : 30000;
        const UINT den = rate.den > 0 ? static_cast<UINT>(rate.den) : 1001;
        content.InputFrameRate.Numerator = content.OutputFrameRate.Numerator = num;
        content.InputFrameRate.Denominator = content.OutputFrameRate.Denominator = den;
        content.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(vp_device->CreateVideoProcessorEnumerator(&content, &vp_enum))) return false;
        UINT flags = 0;
        if (FAILED(vp_enum->CheckVideoProcessorFormat(in.Format, &flags)) || !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) return false;
        if (FAILED(vp_device->CreateVideoProcessor(vp_enum, 0, &vp))) return false;
        for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM}) {
            flags = 0;
            if (FAILED(vp_enum->CheckVideoProcessorFormat(format, &flags)) || !(flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) continue;
            D3D11_TEXTURE2D_DESC d{};
            d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1;
            d.Format = format; d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT;
            d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
            D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC out{};
            out.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
            out.Texture2D.MipSlice = 0;
            if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &tex)) &&
                SUCCEEDED(dev->CreateShaderResourceView(tex, nullptr, &srv)) &&
                SUCCEEDED(vp_device->CreateVideoProcessorOutputView(tex, vp_enum, &out, &vp_output))) break;
            release_com(vp_output); release_com(srv); release_com(tex);
        }
        if (!vp_output || !srv) return false;
        vp_input_w = in.Width; vp_input_h = in.Height; vp_input_format = in.Format;
        RECT rect{0, 0, w, h}; // exclude decoder alignment padding
        vp_context->VideoProcessorSetStreamFrameFormat(vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
        vp_context->VideoProcessorSetStreamAutoProcessingMode(vp, 0, FALSE);
        vp_context->VideoProcessorSetStreamSourceRect(vp, 0, TRUE, &rect);
        vp_context->VideoProcessorSetStreamDestRect(vp, 0, TRUE, &rect);
        vp_context->VideoProcessorSetOutputTargetRect(vp, TRUE, &rect);
        vp_context->VideoProcessorSetOutputAlphaFillMode(vp, D3D11_VIDEO_PROCESSOR_ALPHA_FILL_MODE_OPAQUE, 0);
    }
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE input_cs{}, output_cs{};
    input_cs.YCbCr_Matrix = f->colorspace == AVCOL_SPC_BT709 ||
        (f->colorspace == AVCOL_SPC_UNSPECIFIED && h >= 720);
    input_cs.Nominal_Range = f->color_range == AVCOL_RANGE_JPEG ? 1 : 2;
    output_cs.RGB_Range = 0; output_cs.Nominal_Range = 1;
    vp_context->VideoProcessorSetStreamColorSpace(vp, 0, &input_cs);
    vp_context->VideoProcessorSetOutputColorSpace(vp, &output_cs);
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC desc{};
    desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    desc.Texture2D.MipSlice = 0; desc.Texture2D.ArraySlice = slice;
    ID3D11VideoProcessorInputView* view = nullptr;
    if (FAILED(vp_device->CreateVideoProcessorInputView(input, vp_enum, &desc, &view))) return false;
    D3D11_VIDEO_PROCESSOR_STREAM s{}; s.Enable = TRUE; s.pInputSurface = view;
    ID3D11ShaderResourceView* null_srv = nullptr;
    ctx->PSSetShaderResources(0, 1, &null_srv);
    const HRESULT hr = vp_context->VideoProcessorBlt(vp, vp_output, 0, 1, &s);
    view->Release();
    if (FAILED(hr)) log_write(LOG_MAIN, "HDMovies: VideoProcessorBlt failed: 0x%08lx", static_cast<unsigned long>(hr));
    return SUCCEEDED(hr);
}
bool upload(ID3D11Device* dev, ID3D11DeviceContext* ctx, AVFrame* f) {
    if (backend == Backend::D3D11) return upload_d3d11(dev, ctx, f);
    if (backend == Backend::Vulkan) {
        // Cross-API shared textures are not guaranteed under Wine/DXVK.
        // This path uses a deliberate readback; it is NOT zero-copy.
        AVFrame* host = ffmpeg.av_frame_alloc();
        if (!host) return false;
        int r = ffmpeg.av_hwframe_transfer_data(host, f, 0);
        if (r >= 0) r = ffmpeg.av_frame_copy_props(host, f);
        if (r < 0) report("Vulkan readback", r);
        const bool ok = r >= 0 && upload_cpu(dev, ctx, host);
        ffmpeg.av_frame_free(&host);
        return ok;
    }
    return upload_cpu(dev, ctx, f);
}
} // namespace
static int legacy_width() { return w; }
static int legacy_height() { return h; }
static ID3D11ShaderResourceView* legacy_frame(ID3D11Device* device, ID3D11DeviceContext* context) {
    int n = 0; double t = 0;
    if (!subs::movie_clock(n, t) || !std::isfinite(t) || t < 0) {
        if (movie_id != -1) close_movie();
        movie_id = -1;
        return nullptr;
    }
    if (n != movie_id || (codec && last_clock >= 0 && t < last_clock - 0.25)) {
        close_movie(); movie_id = n;
        if (!open_best(n, device)) { close_movie(); return nullptr; }
        if (!seek_movie(t)) {
            close_movie();
            if (!open_best(n, device)) { close_movie(); return nullptr; }
        }
    }
    if (!codec) return nullptr;
    last_clock = t;
    bool changed = false;
    double chosen_time = shown_time;
    // Decode sequentially, retaining one future picture and dropping late pictures.
    // Bound the work of one present call if the original movie clock jumps.
    for (int i = 0; i < 120; ++i) {
        if (!have_pending && !eof) {
            int r = decode_next();
            if (r < 0) { recover_backend(n, device); return nullptr; }
            if (r == 0) eof = true;
            else have_pending = true;
        }
        if (!have_pending || pending_time > t + 0.001) break;
        ffmpeg.av_frame_unref(chosen);
        ffmpeg.av_frame_move_ref(chosen, pending);
        chosen_time = pending_time;
        have_pending = false; changed = true;
    }
    if (changed) {
        if (!upload(device, context, chosen)) {
            log_write(LOG_MAIN, "HDMovies: texture conversion failed (%s)", backend_name(backend));
            recover_backend(n, device); return nullptr;
        }
        ffmpeg.av_frame_unref(chosen);
        shown_time = chosen_time;
        if (!ready) log_write(LOG_MAIN, "HDMovies: presenting GRM%02d at %.3f s using %s", n, t, backend_name(backend));
        ready = true;
    }
    if (eof && (!ready || t > shown_time + frame_step + 0.15)) {
        log_write(LOG_MAIN, "HDMovies: end of GRM%02d", n);
        close_movie(); return nullptr;
    }
    if (!ready || t - shown_time > 0.5) return nullptr;
    return srv;
}
} // namespace hdmovies


// Only the render thread touches the game's D3D11 device/context. On the
// asynchronous path the old FFmpeg state is owned exclusively by the worker.
namespace hdmovies {
namespace async_video {
constexpr size_t capacity = 6;
constexpr double max_stale = 0.20;
struct Picture {
    int w = 0, h = 0;
    double pts = 0;
    Backend mode = Backend::CPU;
    std::vector<uint8_t> pixels;
    std::vector<uint8_t> reference; // exact v0.6 CPU conversion during calibration
    bool yuv=false, full=false;
    int cs=SWS_CS_ITU601;
    float cx=0, cy=0.5f;
};

// Readback remains necessary for Vulkan/D3D11 interop. Keep the readback
// in 4:2:0 and let the existing D3D11 device perform the color conversion.
std::atomic<bool> gpu_color_disabled{false};
std::atomic<bool> gpu_color_validated{false};
bool gpu_color_enabled() {
    static const bool allowed = [] {
        const char* v = std::getenv("GRANDIA3_HD_GPU_COLOR");
        return !v || std::strcmp(v, "0") != 0;
    }();
    return allowed && !gpu_color_disabled.load(std::memory_order_relaxed);
}
bool pack_yuv(Picture& p, const AVFrame* f) {
    const bool nv12 = f->format == AV_PIX_FMT_NV12;
    const bool jpeg = f->format == AV_PIX_FMT_YUVJ420P;
    if (!nv12 && !jpeg && f->format != AV_PIX_FMT_YUV420P) return false;
    if (f->colorspace != AVCOL_SPC_UNSPECIFIED &&
        f->colorspace != AVCOL_SPC_BT709 && f->colorspace != AVCOL_SPC_BT470BG &&
        f->colorspace != AVCOL_SPC_SMPTE170M && f->colorspace != AVCOL_SPC_BT2020_NCL)
        return false;
    const int cw = (p.w + 1) / 2, ch = (p.h + 1) / 2;
    if (!f->data[0] || !f->data[1] || (!nv12 && !f->data[2])) return false;
    const auto stride_ok = [](int stride, int bytes) { return stride >= bytes || stride <= -bytes; };
    if (!stride_ok(f->linesize[0], p.w) || !stride_ok(f->linesize[1], nv12 ? 2*cw : cw) ||
        (!nv12 && !stride_ok(f->linesize[2], cw))) return false;
    const size_t ysize = static_cast<size_t>(p.w)*p.h;
    p.pixels.resize(ysize + static_cast<size_t>(cw)*ch*2 + 64);
    for (int y=0; y<p.h; ++y)
        std::memcpy(p.pixels.data() + static_cast<size_t>(y)*p.w,
            f->data[0] + static_cast<std::ptrdiff_t>(y)*f->linesize[0], p.w);
    for (int y=0; y<ch; ++y) {
        auto* dst_u=p.pixels.data()+ysize+static_cast<size_t>(y)*cw;
        auto* dst_v=dst_u+static_cast<size_t>(cw)*ch;
        const auto* u=f->data[1]+static_cast<std::ptrdiff_t>(y)*f->linesize[1];
        if (nv12) {
            for (int x=0;x<cw;++x) { dst_u[x]=u[2*x]; dst_v[x]=u[2*x+1]; }
        } else {
            const auto* v=f->data[2]+static_cast<std::ptrdiff_t>(y)*f->linesize[2];
            std::memcpy(dst_u,u,cw); std::memcpy(dst_v,v,cw);
        }
    }
    p.cs = SWS_CS_ITU601;
    if (f->colorspace == AVCOL_SPC_BT709 ||
        (f->colorspace == AVCOL_SPC_UNSPECIFIED && p.h >= 720)) p.cs = SWS_CS_ITU709;
    else if (f->colorspace == AVCOL_SPC_BT2020_NCL) p.cs = SWS_CS_BT2020;
    p.full = jpeg || f->color_range == AVCOL_RANGE_JPEG;
    // Chroma sample position in luma pixel units. H.264 defaults to left.
    switch (f->chroma_location) {
        case AVCHROMA_LOC_CENTER: p.cx=0.5f; p.cy=0.5f; break;
        case AVCHROMA_LOC_TOPLEFT: p.cx=0; p.cy=0; break;
        case AVCHROMA_LOC_TOP: p.cx=0.5f; p.cy=0; break;
        case AVCHROMA_LOC_BOTTOMLEFT: p.cx=0; p.cy=1; break;
        case AVCHROMA_LOC_BOTTOM: p.cx=0.5f; p.cy=1; break;
        default: p.cx=0; p.cy=0.5f; break;
    }
    p.yuv = true;
    return true;
}


// This function runs only on the decoder worker. No Direct3D calls here.
bool convert(Picture& p) {
    AVFrame* host = nullptr;
    AVFrame* f = pending;
    if (backend == Backend::Vulkan) {
        host = ffmpeg.av_frame_alloc();
        if (!host) return false;
        int r = ffmpeg.av_hwframe_transfer_data(host, pending, 0);
        if (r >= 0) r = ffmpeg.av_frame_copy_props(host, pending);
        if (r < 0) { report("async Vulkan readback", r); ffmpeg.av_frame_free(&host); return false; }
        f = host;
    }
    bool ok = false;
    if (f->width > 0 && f->height > 0 && f->width <= 4096 && f->height <= 4096) {
        p.w = f->width; p.h = f->height; p.pts = pending_time; p.mode = backend;
        std::vector<uint8_t> packed;
        const bool packed_ok = gpu_color_enabled() && pack_yuv(p,f);
        if (packed_ok) {
            if (gpu_color_validated.load(std::memory_order_acquire)) { ffmpeg.av_frame_free(&host); return true; }
            packed.swap(p.pixels);
        }
        p.pixels.resize(static_cast<size_t>(p.w) * p.h * 4 + 64);
        sws = ffmpeg.sws_getCachedContext(sws, p.w, p.h, static_cast<AVPixelFormat>(f->format),
              p.w, p.h, AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (sws) {
            int cs = SWS_CS_ITU601;
            if (f->colorspace == AVCOL_SPC_BT709 ||
                (f->colorspace == AVCOL_SPC_UNSPECIFIED && p.h >= 720)) cs = SWS_CS_ITU709;
            else if (f->colorspace == AVCOL_SPC_BT2020_NCL) cs = SWS_CS_BT2020;
            const int* matrix = ffmpeg.sws_getCoefficients(cs);
            ffmpeg.sws_setColorspaceDetails(sws, matrix, f->color_range == AVCOL_RANGE_JPEG,
                                     matrix, 1, 0, 1 << 16, 1 << 16);
            uint8_t* dst[] = {p.pixels.data(), nullptr, nullptr, nullptr};
            int strides[] = {p.w * 4, 0, 0, 0};
            ok = ffmpeg.sws_scale(sws, f->data, f->linesize, 0, p.h, dst, strides) == p.h;
        }
        if (packed_ok && ok) {
            p.reference.swap(p.pixels);
            p.pixels.swap(packed);
        }
    }
    ffmpeg.av_frame_free(&host);
    return ok;
}

// Seek to a preceding keyframe, keeping timestamps relative to the movie
// start, not to the first picture after the seek. If there is no reliable
// start timestamp, decode from the beginning instead.
bool start_at(int n, Backend mode, double target) {
    if (!open_movie(n, nullptr, mode)) return false;
    if (seek_movie(target)) return true;
    close_movie();
    return open_movie(n, nullptr, mode);
}

class Buffer {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread worker;
    std::deque<std::shared_ptr<Picture>> queue;
    bool stopping = false, terminal = false, worker_failed = false;
    int requested = -1;
    uint64_t generation = 0;
    double clock = 0;

    bool cancelled(uint64_t g) const { return stopping || g != generation; }
    void finish(uint64_t g) {
        std::lock_guard<std::mutex> lock(mutex);
        if (!cancelled(g)) terminal = true;
    }
    void run_session(int n, uint64_t g) {
        const char* force = std::getenv("GRANDIA3_HD_DECODER");
        const bool cpu_only = force && std::strcmp(force, "cpu") == 0;
        // Missing movies are normal; don't blacklist hardware for them.
        const std::string path = replacement_movie_path(n);
        FILE* file = std::fopen(path.c_str(), "rb");
        if (!file) { finish(g); return; }
        std::fclose(file);
        for (Backend mode : {Backend::Vulkan, Backend::CPU}) {
            if (mode == Backend::Vulkan && (skip_vulkan || cpu_only)) continue;
            double target;
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (cancelled(g)) return;
                target = clock;
            }
            bool failed = !start_at(n, mode, target);
            if (!failed) {
                log_write(LOG_MAIN, "HDMovies: async worker started GRM%02d using %s (buffer=%u)",
                          n, backend_name(mode), static_cast<unsigned>(capacity));
            }
            bool reached_eof = false;
            while (!failed) {
                {
                    std::unique_lock<std::mutex> lock(mutex);
                    cv.wait(lock, [&]{ return cancelled(g) || queue.size() < capacity; });
                    if (cancelled(g)) break;
                }
                const int r = decode_next();
                if (r < 0) { failed = true; break; }
                if (r == 0) { reached_eof = true; break; }
                // Skip obsolete decoded pictures before GPU readback / conversion.
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (cancelled(g)) break;
                    if (pending_time < clock - 0.15) { ffmpeg.av_frame_unref(pending); continue; }
                }
                auto p = std::make_shared<Picture>();
                if (!convert(*p)) { failed = true; break; }
                ffmpeg.av_frame_unref(pending);
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    if (cancelled(g)) break;
                    if (p->pts >= clock - 0.15) queue.push_back(std::move(p));
                }
            }
            close_movie(); // all legacy D3D pointers are null on this path
            {
                std::lock_guard<std::mutex> lock(mutex);
                if (cancelled(g)) return;
                if (reached_eof) { terminal = true; return; }
                if (failed && mode == Backend::Vulkan) queue.clear();
            }
            if (failed && mode == Backend::Vulkan) {
                skip_vulkan = true;
                log_write(LOG_MAIN, "HDMovies: async fallback from Vulkan to CPU");
            } else if (failed) {
                log_write(LOG_MAIN, "HDMovies: async CPU decoder failed; using original movie");
            }
        }
        finish(g);
    }
    void loop() {
        uint64_t handled = 0;
        for (;;) {
            int n; uint64_t g;
            {
                std::unique_lock<std::mutex> lock(mutex);
                cv.wait(lock, [&]{ return stopping || generation != handled; });
                if (stopping) break;
                g = generation; handled = g; n = requested;
            }
            if (n < 0) continue;
            try { run_session(n, g); }
            catch (...) {
                close_movie();
                log_write(LOG_MAIN, "HDMovies: async worker exception; using original movie");
                finish(g);
            }
        }
        close_movie();
    }
public:
    ~Buffer() {
        { std::lock_guard<std::mutex> lock(mutex); stopping = true; }
        cv.notify_all();
        if (worker.joinable()) worker.join();
    }
    // Only the render thread calls request/take. Never wait for decoding here.
    void request(int n, double t, bool reset) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            if (worker_failed) return;
            if (n >= 0 && !worker.joinable()) {
                try { worker = std::thread([this]{ loop(); }); }
                catch (...) { worker_failed = true; terminal = true; return; }
            }
            clock = t;
            if (requested != n || reset) {
                requested = n; ++generation; queue.clear(); terminal = false;
            }
        }
        cv.notify_all();
    }
    std::shared_ptr<Picture> take(double t, size_t& depth, bool& ended) {
        std::shared_ptr<Picture> latest;
        {
            std::lock_guard<std::mutex> lock(mutex);
            // Display the newest picture not ahead of the audio. Never play
            // FIFO at a fixed delay: the buffer must not add latency.
            while (!queue.empty() && queue.front()->pts <= t + 0.001) {
                latest = std::move(queue.front()); queue.pop_front();
            }
            depth = queue.size(); ended = terminal && queue.empty();
        }
        cv.notify_one();
        return latest;
    }
};
std::unique_ptr<Buffer>& buffer_storage() {
    static std::unique_ptr<Buffer> instance;
    return instance;
}
Buffer& buffer() {
    auto& instance = buffer_storage();
    if (!instance) instance = std::make_unique<Buffer>();
    return *instance;
}
void stop_buffer() {
    // Buffer's destructor signals cancellation, wakes the worker and joins.
    // Its queue is destroyed only after the worker has stopped.
    buffer_storage().reset();
}


struct Slot {
    ID3D11Texture2D* texture = nullptr;
    ID3D11ShaderResourceView* view = nullptr;
    ID3D11RenderTargetView* target = nullptr;
};
void release_slot(Slot& s) { release_com(s.target); release_com(s.view); release_com(s.texture); }
bool create_color_slot(ID3D11Device* dev, Slot& s, int w, int h, bool gpu) {
    if (s.texture && s.view && (!gpu || s.target)) return true;
    release_slot(s);
    D3D11_TEXTURE2D_DESC d{};
    d.Width=w; d.Height=h; d.MipLevels=1; d.ArraySize=1;
    d.Format=DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count=1;
    d.Usage=D3D11_USAGE_DEFAULT; d.BindFlags=D3D11_BIND_SHADER_RESOURCE;
    if (gpu) d.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (FAILED(dev->CreateTexture2D(&d,nullptr,&s.texture)) ||
        FAILED(dev->CreateShaderResourceView(s.texture,nullptr,&s.view)) ||
        (gpu && FAILED(dev->CreateRenderTargetView(s.texture,nullptr,&s.target)))) {
        release_slot(s); return false;
    }
    return true;
}
struct ColorConstants {
    float yoff, yscale, cscale, coff;
    float rv, gu, gv, bu;
    float cx, cy, pad0, pad1;
};
static_assert(sizeof(ColorConstants)==48, "HLSL constant buffer layout");
const char* color_shader_source = R"HLSL(
Texture2D<float> Y : register(t0);
Texture2D<float> U : register(t1);
Texture2D<float> V : register(t2);
cbuffer Params : register(b0) {
    float4 levels;
    float4 coeff;
    float4 chroma_pos;
};
float4 vertex_main(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
}
float4 pixel_main(float4 position : SV_Position) : SV_Target0 {
    int2 pixel = int2(position.xy);
    uint cw, ch; U.GetDimensions(cw,ch);
    float2 pos = (float2(pixel)-chroma_pos.xy)*0.5;
    int2 base = int2(floor(pos));
    float2 f = frac(pos);
    int2 hi = int2(cw-1,ch-1);
    int2 a = clamp(base,int2(0,0),hi);
    int2 b = clamp(base+int2(1,1),int2(0,0),hi);
    float u = lerp(lerp(U.Load(int3(a,0)),U.Load(int3(b.x,a.y,0)),f.x),
                   lerp(U.Load(int3(a.x,b.y,0)),U.Load(int3(b,0)),f.x),f.y);
    float v = lerp(lerp(V.Load(int3(a,0)),V.Load(int3(b.x,a.y,0)),f.x),
                   lerp(V.Load(int3(a.x,b.y,0)),V.Load(int3(b,0)),f.x),f.y);
    float y = (Y.Load(int3(pixel,0))-levels.x)*levels.y;
    u = (u-levels.w)*levels.z;
    v = (v-levels.w)*levels.z;
    return float4(saturate(float3(y+coeff.x*v,y+coeff.y*u+coeff.z*v,y+coeff.w*u)),1.0);
}
)HLSL";
struct ColorGPU {
    ID3D11Device* owner=nullptr; // kept alive by the context and resources
    ID3D11VertexShader* vs=nullptr;
    ID3D11PixelShader* ps=nullptr;
    ID3D11Buffer* constants=nullptr;
    ID3D11RasterizerState* raster=nullptr;
    ID3D11DeviceContext* deferred=nullptr;
    ID3D11Texture2D* planes_tex[3]{};
    ID3D11ShaderResourceView* planes_view[3]{};
    int w=0,h=0;
    void clear_planes() {
        for (auto& v:planes_view) release_com(v);
        for (auto& t:planes_tex) release_com(t);
        w=h=0;
    }
    void clear() {
        clear_planes(); release_com(deferred); release_com(raster);
        release_com(constants); release_com(vs); release_com(ps); owner=nullptr;
    }
    ~ColorGPU() { clear(); }
    bool init(ID3D11Device* dev) {
        if (owner==dev && vs && ps && constants && raster && deferred) return true;
        clear();
        if (dev->GetFeatureLevel()<D3D_FEATURE_LEVEL_11_0) return false;
        if (FAILED(dev->CreateDeferredContext(0,&deferred))) {
            log_write(LOG_MAIN,"HDMovies: isolated color context unavailable"); clear(); return false;
        }
        HMODULE dll=LoadLibraryW(L"d3dcompiler_47.dll");
        if (!dll) { clear(); return false; }
        auto compile=reinterpret_cast<decltype(&D3DCompile)>(GetProcAddress(dll,"D3DCompile"));
        auto build=[&](const char* entry,const char* profile,bool vertex) {
            ID3DBlob* code=nullptr; ID3DBlob* error=nullptr;
            HRESULT hr=E_FAIL;
            if (compile) hr=compile(color_shader_source,std::strlen(color_shader_source),
                "hdmovies_planar",nullptr,nullptr,entry,profile,D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&code,&error);
            if (FAILED(hr) && error) log_write(LOG_MAIN,"HDMovies: color shader %s: %.400s",entry,static_cast<const char*>(error->GetBufferPointer()));
            if (SUCCEEDED(hr) && code) {
                if (vertex) hr=dev->CreateVertexShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&vs);
                else hr=dev->CreatePixelShader(code->GetBufferPointer(),code->GetBufferSize(),nullptr,&ps);
            } else hr=E_FAIL;
            release_com(code); release_com(error); return SUCCEEDED(hr);
        };
        const bool ok=build("vertex_main","vs_5_0",true) && build("pixel_main","ps_5_0",false);
        FreeLibrary(dll);
        if (!ok) { clear(); return false; }
        D3D11_BUFFER_DESC b{}; b.ByteWidth=sizeof(ColorConstants); b.Usage=D3D11_USAGE_DEFAULT;
        b.BindFlags=D3D11_BIND_CONSTANT_BUFFER;
        D3D11_RASTERIZER_DESC r{}; r.FillMode=D3D11_FILL_SOLID; r.CullMode=D3D11_CULL_NONE; r.DepthClipEnable=TRUE;
        if (FAILED(dev->CreateBuffer(&b,nullptr,&constants)) || FAILED(dev->CreateRasterizerState(&r,&raster))) { clear(); return false; }
        owner=dev; return true;
    }
    bool planes(ID3D11Device* dev,int width,int height) {
        if (w==width && h==height && planes_view[0] && planes_view[1] && planes_view[2]) return true;
        clear_planes();
        D3D11_TEXTURE2D_DESC d{};
        d.MipLevels=1; d.ArraySize=1; d.SampleDesc.Count=1; d.Usage=D3D11_USAGE_DEFAULT;
        d.BindFlags=D3D11_BIND_SHADER_RESOURCE; d.Format=DXGI_FORMAT_R8_UNORM;
        for (int i=0;i<3;++i) {
            d.Width=i ? (width+1)/2 : width; d.Height=i ? (height+1)/2 : height;
            if (FAILED(dev->CreateTexture2D(&d,nullptr,&planes_tex[i])) ||
                FAILED(dev->CreateShaderResourceView(planes_tex[i],nullptr,&planes_view[i]))) { clear_planes(); return false; }
        }
        w=width; h=height; return true;
    }
    bool run(ID3D11Device* dev,ID3D11DeviceContext* ctx,Slot& s,const Picture& p) {
        if (!s.target || !init(dev) || !planes(dev,p.w,p.h)) return false;
        const int cw=(p.w+1)/2, ch=(p.h+1)/2;
        const size_t ysize=static_cast<size_t>(p.w)*p.h, csize=static_cast<size_t>(cw)*ch;
        if (p.pixels.size()<ysize+2*csize) return false;
        ctx->UpdateSubresource(planes_tex[0],0,nullptr,p.pixels.data(),p.w,0);
        ctx->UpdateSubresource(planes_tex[1],0,nullptr,p.pixels.data()+ysize,cw,0);
        ctx->UpdateSubresource(planes_tex[2],0,nullptr,p.pixels.data()+ysize+csize,cw,0);
        float kr=0.299f,kb=0.114f;
        if (p.cs==SWS_CS_ITU709) { kr=0.2126f; kb=0.0722f; }
        else if (p.cs==SWS_CS_BT2020) { kr=0.2627f; kb=0.0593f; }
        const float kg=1-kr-kb;
        ColorConstants c{p.full?0.f:16.f/255.f,p.full?1.f:255.f/219.f,
            p.full?1.f:255.f/224.f,128.f/255.f,
            2*(1-kr),-2*kb*(1-kb)/kg,-2*kr*(1-kr)/kg,2*(1-kb),p.cx,p.cy,0,0};
        ctx->UpdateSubresource(constants,0,nullptr,&c,0,0);
        // Record an isolated draw. RestoreContextState=TRUE keeps the game's
        // current viewport, shaders, targets and bindings intact.
        deferred->ClearState();
        D3D11_VIEWPORT viewport{}; viewport.Width=static_cast<float>(p.w); viewport.Height=static_cast<float>(p.h); viewport.MaxDepth=1.f;
        deferred->RSSetState(raster); deferred->RSSetViewports(1,&viewport);
        deferred->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        deferred->VSSetShader(vs,nullptr,0); deferred->PSSetShader(ps,nullptr,0);
        deferred->PSSetShaderResources(0,3,planes_view); deferred->PSSetConstantBuffers(0,1,&constants);
        deferred->OMSetRenderTargets(1,&s.target,nullptr);
        deferred->Draw(3,0);
        ID3D11CommandList* list=nullptr;
        const HRESULT hr=deferred->FinishCommandList(FALSE,&list);
        if (FAILED(hr) || !list) { release_com(list); return false; }
        ctx->ExecuteCommandList(list,TRUE); release_com(list);
        return SUCCEEDED(dev->GetDeviceRemovedReason());
    }
};
ColorGPU color_gpu;
// One-time fallback for YUV already queued when the shader cannot initialize.
// Subsequent pictures are converted on the worker by the original v0.6 path.
bool fallback_rgba(const Picture& p, std::vector<uint8_t>& out) {
    SwsContext* local=ffmpeg.sws_getContext(p.w,p.h,AV_PIX_FMT_YUV420P,p.w,p.h,AV_PIX_FMT_RGBA,SWS_BILINEAR,nullptr,nullptr,nullptr);
    if (!local) return false;
    out.resize(static_cast<size_t>(p.w)*p.h*4+64);
    const int* matrix=ffmpeg.sws_getCoefficients(p.cs);
    ffmpeg.sws_setColorspaceDetails(local,matrix,p.full,matrix,1,0,1<<16,1<<16);
    const size_t ys=static_cast<size_t>(p.w)*p.h, cs=static_cast<size_t>((p.w+1)/2)*((p.h+1)/2);
    const uint8_t* src[]={p.pixels.data(),p.pixels.data()+ys,p.pixels.data()+ys+cs,nullptr};
    int strides[]={p.w,(p.w+1)/2,(p.w+1)/2,0};
    uint8_t* dst[]={out.data(),nullptr,nullptr,nullptr}; int pitch[]={p.w*4,0,0,0};
    const bool ok=ffmpeg.sws_scale(local,src,strides,0,p.h,dst,pitch)==p.h;
    ffmpeg.sws_freeContext(local); return ok;
}

// A small rotation reduces writes to textures still being sampled by the GPU.
// This is not zero-copy: UpdateSubresource may still incur a driver-side wait.
Slot slots[3];
int slot_index = -1, display_w = 0, display_h = 0;
using PreloadClock = std::chrono::steady_clock;
int hint_movie = -1;
int warming_movie = -1;
PreloadClock::time_point hint_deadline{};
bool preload_enabled() {
    static const bool on = [] {
        const char* value = std::getenv("GRANDIA3_HD_PRELOAD");
        return !value || std::strcmp(value, "0") != 0;
    }();
    return on;
}

int active = -1;
double previous_clock = -1;
unsigned underruns = 0;
bool was_missing = false, presented = false;
std::shared_ptr<Picture> selected, uploaded;
void reset_display() {
    for (auto& s : slots) release_slot(s);
    color_gpu.clear_planes();
    slot_index = -1; display_w = display_h = 0;
    selected.reset(); uploaded.reset();
    underruns = 0; was_missing = false; presented = false;
}

// Verify the actual GPU texture against the v0.6 software conversion.
// This readback is used during calibration only, never on every frame.
bool informative_reference(const Picture& p) {
    if (p.reference.empty()) return false;
    int lo=255, hi=0, colored=0;
    for (int y=8; y<p.h; y+=16) for (int x=8; x<p.w; x+=16) {
        const auto* v=p.reference.data()+(static_cast<size_t>(y)*p.w+x)*4;
        int a=v[0], b=v[1], c=v[2];
        if (a<lo) lo=a; if (b<lo) lo=b; if (c<lo) lo=c;
        if (a>hi) hi=a; if (b>hi) hi=b; if (c>hi) hi=c;
        if (std::abs(a-b)>16 || std::abs(a-c)>16 || std::abs(b-c)>16) ++colored;
    }
    return hi-lo>=48 && colored>=16;
}
bool validate_color(ID3D11Device* dev, ID3D11DeviceContext* ctx, Slot& s, const Picture& p) {
    if (p.reference.empty()) return false;
    D3D11_TEXTURE2D_DESC d{}; s.texture->GetDesc(&d);
    d.Usage=D3D11_USAGE_STAGING; d.BindFlags=0; d.CPUAccessFlags=D3D11_CPU_ACCESS_READ; d.MiscFlags=0;
    ID3D11Texture2D* staging=nullptr;
    if (FAILED(dev->CreateTexture2D(&d,nullptr,&staging))) return false;
    ctx->CopyResource(staging,s.texture);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (FAILED(ctx->Map(staging,0,D3D11_MAP_READ,0,&map))) { release_com(staging); return false; }
    uint64_t sum=0, total=0, bad=0;
    for (int y=8; y<p.h; y+=16) for (int x=8; x<p.w; x+=16) {
        const auto* a=static_cast<const uint8_t*>(map.pData)+static_cast<size_t>(y)*map.RowPitch+x*4;
        const auto* b=p.reference.data()+(static_cast<size_t>(y)*p.w+x)*4;
        for (int c=0;c<3;++c) {
            const int error=std::abs(int(a[c])-int(b[c]));
            sum+=error; ++total; if (error>32) ++bad;
        }
        if (a[3]<250) { ++bad; ++total; }
    }
    ctx->Unmap(staging,0); release_com(staging);
    // Tolerate different chroma interpolation, not a systematic color shift.
    const bool ok=total && sum<=total*10 && bad*100<=total*5;
    if (!ok) log_write(LOG_MAIN,"HDMovies: color comparison failed (mean=%.2f bad=%.2f%%)",
        total?double(sum)/double(total):255.0,total?100.0*double(bad)/double(total):100.0);
    return ok;
}
unsigned color_checks=0;

bool synthetic_color_test(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    // Eight 32-pixel-wide, constant-chroma bars. The sampled pixels are far
    // from chroma boundaries, so different interpolation cannot explain a fail.
    const uint8_t bars[8][3]={{16,128,128},{235,128,128},{81,90,240},{145,54,34},
        {41,240,110},{170,166,16},{210,16,146},{128,128,128}};
    for (int profile=0;profile<2;++profile) {
        Picture p; p.w=256; p.h=32; p.yuv=true; p.full=profile!=0;
        p.cs=profile?SWS_CS_ITU601:SWS_CS_ITU709; p.cx=0; p.cy=0.5f;
        const size_t ys=static_cast<size_t>(p.w)*p.h, cs=ys/4;
        p.pixels.resize(ys+2*cs+64);
        for (int y=0;y<p.h;++y) for (int x=0;x<p.w;++x)
            p.pixels[static_cast<size_t>(y)*p.w+x]=bars[x/32][0];
        for (int y=0;y<p.h/2;++y) for (int x=0;x<p.w/2;++x) {
            const size_t off=static_cast<size_t>(y)*(p.w/2)+x;
            p.pixels[ys+off]=bars[x/16][1]; p.pixels[ys+cs+off]=bars[x/16][2];
        }
        Slot test;
        const bool ok=fallback_rgba(p,p.reference) && create_color_slot(dev,test,p.w,p.h,true) &&
            color_gpu.run(dev,ctx,test,p) && validate_color(dev,ctx,test,p);
        release_slot(test);
        if (!ok) return false;
    }
    log_write(LOG_MAIN,"HDMovies: planar GPU color synthetic test passed (BT.709 limited / BT.601 full)");
    return true;
}
bool color_selftest_done=false;

bool upload_picture(ID3D11Device* dev, ID3D11DeviceContext* ctx, const Picture& p) {
    if (display_w != p.w || display_h != p.h) {
        for (auto& s : slots) release_slot(s);
        slot_index = -1; display_w = p.w; display_h = p.h;
    }
    const int i = (slot_index + 1) % 3;
    Slot& s = slots[i];
    if (p.yuv && gpu_color_enabled()) {
        const bool validated=gpu_color_validated.load(std::memory_order_acquire);
        if (!color_selftest_done) {
            color_selftest_done=synthetic_color_test(dev,ctx);
            if (!color_selftest_done) {
                gpu_color_disabled.store(true,std::memory_order_release);
                log_write(LOG_MAIN,"HDMovies: planar GPU color synthetic test failed; CPU colors retained (Vulkan decode unchanged)");
            }
        }
        if (color_selftest_done && (validated || informative_reference(p))) {
            if (create_color_slot(dev,s,p.w,p.h,true) && color_gpu.run(dev,ctx,s,p) &&
                (validated || validate_color(dev,ctx,s,p))) {
                if (!validated && ++color_checks>=2) {
                    gpu_color_validated.store(true,std::memory_order_release);
                    log_write(LOG_MAIN,"HDMovies: GPU color validated (planar Y/U/V, D3D11 pixel shader, synthetic + 2 video frames)");
                }
                if (validated || gpu_color_validated.load(std::memory_order_acquire)) { slot_index=i; return true; }
            } else {
                gpu_color_disabled.store(true,std::memory_order_release);
                log_write(LOG_MAIN,"HDMovies: planar GPU color validation failed; CPU colors retained (Vulkan decode unchanged)");
            }
        }
    }
    if (!create_color_slot(dev,s,p.w,p.h,false)) return false;
    std::vector<uint8_t> converted;
    const uint8_t* data=p.pixels.data();
    if (p.yuv) {
        if (!p.reference.empty()) data=p.reference.data();
        else {
            if (!fallback_rgba(p,converted)) return false;
            data=converted.data();
        }
    }
    ctx->UpdateSubresource(s.texture,0,nullptr,data,p.w*4,0);
    slot_index=i; return true;
}
double sync_offset() {
    // Optional manual calibration; default remains the unmodified audio clock.
    static const double offset = [] {
        const char* value = std::getenv("GRANDIA3_HD_SYNC_MS");
        if (!value) return 0.0;
        char* end = nullptr; double ms = std::strtod(value, &end);
        if (end == value || *end || !std::isfinite(ms)) return 0.0;
        if (ms > 100) ms = 100; if (ms < -100) ms = -100;
        return ms / 1000.0;
    }();
    return offset;
}
ID3D11ShaderResourceView* render(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    const auto now = PreloadClock::now();
    const int hint = subs::take_hd_preload_hint();
    if (hint > 0 && hint < 100 && preload_enabled()) {
        hint_movie = hint;
        hint_deadline = now + std::chrono::seconds(5);
    }
    if (!preload_enabled() || now >= hint_deadline) hint_movie = -1;
    int n = 0; double t = 0;
    if (!subs::movie_clock(n, t) || !std::isfinite(t) || t < 0) {
        if (active >= 0) {
            buffer().request(-1, 0, false);
            reset_display();
        }
        active = -1; previous_clock = -1;
        // Preload the identified movie while its original sound is not yet
        // playing. Never consume a frame or present HD without the audio clock.
        if (hint_movie > 0) {
            if (warming_movie != hint_movie) {
                warming_movie = hint_movie;
                buffer().request(warming_movie, 0.0, true);
                log_write(LOG_MAIN, "HDMovies: preloading GRM%02d (buffer=%u)",
                          warming_movie, static_cast<unsigned>(capacity));
            }
        } else if (warming_movie >= 0) {
            buffer().request(-1, 0, false);
            warming_movie = -1;
        }
        return nullptr;
    }
    // Do not let a stale/preempted preload interfere with playback. If the
    // real audio starts late (e.g. loading a state), keep the normal seek path.
    const bool reuse_preload = warming_movie == n && active < 0 && t <= 0.75;
    if (warming_movie >= 0 && !reuse_preload) {
        buffer().request(-1, 0, false);
    }
    warming_movie = -1;
    if (hint_movie == n) hint_movie = -1;
    const double raw_target = t + sync_offset();
    const double target = raw_target > 0 ? raw_target : 0;
    const bool reset = n != active || (previous_clock >= 0 &&
        (t < previous_clock - 0.25 || t > previous_clock + 0.75));
    if (reset) { reset_display(); active = n; }
    previous_clock = t;
    Buffer& b = buffer();
    // A preloaded session already belongs to this movie. Do not clear its
    // queue or reopen its decoder just because active changes from -1 to n.
    b.request(n, target, reset && !reuse_preload);
    size_t depth = 0; bool ended = false;
    auto p = b.take(target, depth, ended);
    if (reuse_preload) {
        log_write(LOG_MAIN, "HDMovies: preload GRM%02d reused at %.3f s (ready=%s, queued=%u)",
                  n, t, p ? "yes" : "no", static_cast<unsigned>(depth));
    }
    if (p && (!selected || p->pts >= selected->pts)) selected = std::move(p);
    const bool missing = !selected || target - selected->pts > max_stale || selected->pts > target + 0.001;
    if (missing) {
        if (!was_missing && !ended) ++underruns;
        was_missing = true;
        return nullptr; // original PS2 image, never stall the game
    }
    was_missing = false;
    if (selected != uploaded) {
        if (!upload_picture(dev, ctx, *selected)) return nullptr;
        uploaded = selected;
    }
    if (!presented) {
        log_write(LOG_MAIN, "HDMovies: presenting GRM%02d at %.3f s using %s [async, buffer=%u]",
                  n, t, backend_name(selected->mode), static_cast<unsigned>(capacity));
        presented = true;
    }
    return slot_index >= 0 ? slots[slot_index].view : nullptr;
}

// D3D11VA remains the original GPU-only render-thread implementation:
// moving its shared immediate context to a worker would be unsafe. Vulkan
// and CPU always use the async implementation when automatically selected.
enum class Route { Unknown, LegacyD3D11, Async };
Route route = Route::Unknown;
void shutdown_reader() {
    // Never close shared FFmpeg state while the async worker owns it.
    if (route == Route::Async) stop_buffer();
    if (route != Route::Unknown) {
        close_movie();
        std::vector<uint8_t>().swap(rgba); // release retained CPU capacity
        reset_display();
        color_gpu.clear(); // also shaders, constants and deferred context
    }
    movie_id = -1;
    active = warming_movie = hint_movie = -1;
    previous_clock = -1;
    hint_deadline = {};
    color_checks = 0;
    color_selftest_done = false;
    gpu_color_validated.store(false, std::memory_order_release);
    // Preserve driver/decoder failure blacklists for this process.
    route = Route::Unknown;
    (void)subs::take_hd_preload_hint();
    log_write(LOG_MAIN, "HDMovies: disabled; decoder stopped, buffers and GPU resources released");
}
bool has_d3d_video(ID3D11Device* device) {
    ID3D11VideoDevice* vd = nullptr;
    if (FAILED(device->QueryInterface(__uuidof(ID3D11VideoDevice), reinterpret_cast<void**>(&vd))) || !vd)
        return false;
    const bool supported = vd->GetVideoDecoderProfileCount() != 0;
    vd->Release(); return supported;
}
} // namespace async_video

bool is_enabled() {
    return control.load(std::memory_order_acquire) == enabled_bit;
}
void set_enabled(bool value) {
    if (value) {
        control.fetch_or(enabled_bit, std::memory_order_acq_rel);
    } else {
        control.store(shutdown_bit, std::memory_order_release);
    }
}
int width() { return async_video::route == async_video::Route::LegacyD3D11 ? legacy_width() : async_video::display_w; }
int height() { return async_video::route == async_video::Route::LegacyD3D11 ? legacy_height() : async_video::display_h; }
ID3D11ShaderResourceView* frame(ID3D11Device* device, ID3D11DeviceContext* context) {
    using namespace async_video;
    // Fast OFF path: one atomic load, no clock, preload, GPU probe or mutex.
    const unsigned state = control.load(std::memory_order_acquire);
    if (state & shutdown_bit) {
        control.fetch_and(~shutdown_bit, std::memory_order_acq_rel);
        shutdown_reader();
        // Always show the original image on this transition frame.
        return nullptr;
    }
    if (!(state & enabled_bit) || !device || !context) return nullptr;
    if (!load_ffmpeg_libraries()) return nullptr;
    if (route == Route::Unknown) {
        const char* force = std::getenv("GRANDIA3_HD_DECODER");
        const bool explicit_d3d = force && std::strcmp(force, "d3d11") == 0;
        const bool explicit_async = force && (std::strcmp(force, "cpu") == 0 || std::strcmp(force, "vulkan") == 0);
        route = !explicit_async && (explicit_d3d || has_d3d_video(device)) ? Route::LegacyD3D11 : Route::Async;
        log_write(LOG_MAIN, "HDMovies: route: %s", route == Route::Async ? "async Vulkan/CPU" : "D3D11VA GPU-only");
    }
    if (route == Route::LegacyD3D11) {
        auto* result = legacy_frame(device, context);
        if (codec && backend != Backend::D3D11) {
            close_movie(); movie_id = -1;
            route = Route::Async;
            log_write(LOG_MAIN, "HDMovies: switching to async Vulkan/CPU");
            return render(device, context);
        }
        return result;
    }
    return render(device, context);
}
} // namespace hdmovies
#endif // GR3_HD_MOVIES
