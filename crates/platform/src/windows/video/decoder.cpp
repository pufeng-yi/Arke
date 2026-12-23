// Local file decoder, owned and pumped by Arke's isolated video host.
#define NOMINMAX
#include "ff_audio.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <deque>
#include <limits>
#include <vector>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/display.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
}

namespace {
using Clock = std::chrono::steady_clock;
constexpr int sample_rate = 48000;
constexpr int64_t max_pixels = 4096LL * 2304;
constexpr int max_dim = 8192;

void check(int status) {
    if (status < 0) throw status;
}
void require(bool valid) {
    if (!valid) throw AVERROR_INVALIDDATA;
}

struct LocalFile {
    HANDLE file = INVALID_HANDLE_VALUE;
    AVIOContext* io = nullptr;
    AVFormatContext* fmt = nullptr;
    ~LocalFile() {
        avformat_close_input(&fmt);
        if (io) av_freep(&io->buffer);
        avio_context_free(&io);
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    static int read(void* opaque, uint8_t* bytes, int len) {
        DWORD n = 0;
        if (len <= 0 || !ReadFile(opaque, bytes, len, &n, nullptr)) return AVERROR(EIO);
        return n ? static_cast<int>(n) : AVERROR_EOF;
    }
    static int64_t seek(void* opaque, int64_t offset, int whence) {
        LARGE_INTEGER pos{}, distance{};
        distance.QuadPart = offset;
        whence &= ~AVSEEK_FORCE;
        if (whence == AVSEEK_SIZE)
            return GetFileSizeEx(opaque, &pos) ? pos.QuadPart : AVERROR(EIO);
        if (whence < SEEK_SET || whence > SEEK_END) return AVERROR(EINVAL);
        return SetFilePointerEx(opaque, distance, &pos, whence) ? pos.QuadPart : AVERROR(EIO);
    }
    static int deny(AVFormatContext*, AVIOContext**, const char*, int, AVDictionary**) {
        return AVERROR(EACCES);
    }
    void open(const wchar_t* path) {
        file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        require(file != INVALID_HANDLE_VALUE && GetFileType(file) == FILE_TYPE_DISK);
        constexpr int bufsize = 65536;
        auto* data = static_cast<uint8_t*>(av_malloc(bufsize));
        if (!data) throw AVERROR(ENOMEM);
        io = avio_alloc_context(data, bufsize, 0, file, read, nullptr, seek);
        if (!io) {
            av_free(data);
            throw AVERROR(ENOMEM);
        }
        fmt = avformat_alloc_context();
        if (!fmt) throw AVERROR(ENOMEM);
        fmt->pb = io;
        fmt->flags |= AVFMT_FLAG_CUSTOM_IO | AVFMT_FLAG_GENPTS;
        fmt->io_open = deny;
        fmt->max_streams = 64;
        fmt->probesize = 4 << 20;
        fmt->max_analyze_duration = 3 * AV_TIME_BASE;
        // Never resolve a playlist, sidecar, URL, or a filename supplied by a container.
        fmt->protocol_whitelist = av_strdup("");
        fmt->format_whitelist = av_strdup("mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi,mpeg,mpegts,"
            "mpegvideo,mpegtsraw,flv,live_flv,asf,asf_o,rm,ogg,dv,mxf,h264,hevc,ivf,yuv4mpegpipe");
        if (!fmt->protocol_whitelist || !fmt->format_whitelist) throw AVERROR(ENOMEM);
        check(avformat_open_input(&fmt, "", nullptr, nullptr));
        check(avformat_find_stream_info(fmt, nullptr));
    }
};

struct Track {
    AVCodecContext* ctx = nullptr;
    AVStream* stream = nullptr;
    double unit = 0;
    double next = 0;
    ~Track() { avcodec_free_context(&ctx); }
    void open(AVFormatContext* fmt, AVMediaType type, int related = -1) {
        const AVCodec* codec = nullptr;
        int id = av_find_best_stream(fmt, type, -1, related, &codec, 0);
        check(id);
        stream = fmt->streams[id];
        require(codec && !(stream->disposition & AV_DISPOSITION_ATTACHED_PIC));
        unit = av_q2d(stream->time_base);
        require(std::isfinite(unit) && unit > 0);
        ctx = avcodec_alloc_context3(codec);
        if (!ctx) throw AVERROR(ENOMEM);
        check(avcodec_parameters_to_context(ctx, stream->codecpar));
        ctx->thread_count = 2;
        ctx->max_pixels = max_pixels;
        ctx->pkt_timebase = stream->time_base;
        check(avcodec_open2(ctx, codec, nullptr));
    }
    double time(const AVFrame* f, double start, double step) {
        double t = f->best_effort_timestamp == AV_NOPTS_VALUE ? next :
            static_cast<double>(f->best_effort_timestamp) * unit - start;
        if (!std::isfinite(t) || t < -10.0 || t > 1e7) t = next;
        next = t + step;
        return t;
    }
};

struct FrameFree {
    void operator()(AVFrame* f) const { av_frame_free(&f); }
};
using FramePtr = std::unique_ptr<AVFrame,FrameFree>;
struct Picture {
    FramePtr image;
    double pts;
};
struct Sound {
    std::vector<float> data;
    double pts;
    int offset = 0;
};

struct Player {
    LocalFile input;
    Track video, audio;
    FfAudio sink;
    AVPacket* packet = av_packet_alloc();
    FramePtr scratch{av_frame_alloc()};
    SwsContext* sws = nullptr;
    SwrContext* swr = nullptr;
    std::deque<Picture> pictures;
    std::deque<Sound> sounds;
    std::vector<uint8_t> converted;
    int width = 0, height = 0, rotation = 0, state = 0;
    size_t limit = 0;
    bool audible = false, eof = false, shown = false, program_stream = false;
    double origin = 0, duration = 0, step = 0, target = 0, base = 0, last = 0;
    Clock::time_point anchor{};
    ~Player() {
        av_packet_free(&packet);
        sws_freeContext(sws);
        swr_free(&swr);
    }
    void open(const wchar_t* path) {
        require(packet && scratch);
        input.open(path);
        auto* fmt = input.fmt;
        video.open(fmt, AVMEDIA_TYPE_VIDEO);
        width = video.ctx->width;
        height = video.ctx->height;
        require(width > 0 && height > 0 && width <= max_dim && height <= max_dim &&
                int64_t(width)*height <= max_pixels);
        // VCD program streams can mux the corresponding audio more than half
        // a second after the picture. Allow extra small frames, within the same budget.
        program_stream = std::strcmp(fmt->iformat->name,"mpeg") == 0;
        limit = std::clamp<size_t>((48u<<20)/(size_t(width)*height*3), 2, program_stream ? 48 : 12);
        auto* st = video.stream;
        auto* par = st->codecpar;
        auto* matrix = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data,
                                                AV_PKT_DATA_DISPLAYMATRIX);
        if (matrix && matrix->size >= 9*sizeof(int32_t)) {
            auto angle = av_display_rotation_get(reinterpret_cast<const int32_t*>(matrix->data));
            if (std::isfinite(angle)) rotation = (int(std::lround(-angle/90)) + 4) % 4;
        }
        auto sar = av_guess_sample_aspect_ratio(fmt, st, nullptr);
        double ratio = av_q2d(sar);
        if (ratio >= 0.25 && ratio <= 4.0) width = std::max(1, int(std::lround(width*ratio)));
        if (rotation%2) std::swap(width, height);
        double fps = av_q2d(av_guess_frame_rate(fmt, st, nullptr));
        step = (fps >= 1 && fps <= 240) ? 1/fps : 1./25;
        if (fmt->start_time != AV_NOPTS_VALUE) origin = double(fmt->start_time)/AV_TIME_BASE;
        else if (st->start_time != AV_NOPTS_VALUE) origin = st->start_time * video.unit;
        if (fmt->duration > 0) duration = double(fmt->duration)/AV_TIME_BASE;
        else if (st->duration > 0) duration = st->duration * video.unit;
        require(std::isfinite(origin) && std::abs(origin) < 1e10);
        if (!(duration > 0 && duration < 1e7)) duration = 0;
        try {
            audio.open(fmt, AVMEDIA_TYPE_AUDIO, st->index);
            auto* ac = audio.ctx;
            require(ac->sample_rate > 0 && ac->ch_layout.nb_channels > 0 && ac->ch_layout.nb_channels <= 32);
            AVChannelLayout stereo = AV_CHANNEL_LAYOUT_STEREO;
            check(swr_alloc_set_opts2(&swr, &stereo, AV_SAMPLE_FMT_FLT, sample_rate, &ac->ch_layout,
                                      ac->sample_fmt, ac->sample_rate, 0, nullptr));
            check(swr_init(swr));
            audible = sink.init();
        } catch (int) {
            audible = false; // A missing device or audio codec must not hide a valid picture.
        }
        for (unsigned i=0; i<fmt->nb_streams; ++i) {
            auto* s = fmt->streams[i];
            if (s != st && (!audible || s != audio.stream)) s->discard = AVDISCARD_ALL;
        }
    }
    double position() const {
        double t = base;
        if (state == 1) t += std::chrono::duration<double>(Clock::now() - anchor).count();
        return duration > 0 ? std::min(duration,t) : t;
    }
    void seek(double t) {
        if (!std::isfinite(t) || t > 1e7) return;
        t = std::max(0.,t);
        if (duration > 0) t = std::min(t, std::max(0.,duration-step));
        const double preroll = program_stream ? std::min(t,1.) : 0.;
        int64_t where = std::llround((origin+t-preroll)*AV_TIME_BASE);
        auto* fmt = input.fmt;
        int status = avformat_seek_file(fmt, -1, INT64_MIN, where, where, AVSEEK_FLAG_BACKWARD);
        if (status < 0) status = av_seek_frame(fmt, -1, where, AVSEEK_FLAG_BACKWARD);
        // Audio preroll may place the first video keyframe just after time zero.
        if (status < 0 && t < .5)
            status = avformat_seek_file(fmt, video.stream->index, INT64_MIN,
                std::llround(origin/video.unit), INT64_MAX, 0);
        if (status < 0) return; // Raw elementary streams need not support seeking.
        avcodec_flush_buffers(video.ctx);
        av_packet_unref(packet);
        pictures.clear();
        sounds.clear();
        if (audible) {
            sink.reset();
            avcodec_flush_buffers(audio.ctx);
            swr_close(swr);
            audible = swr_init(swr) >= 0;
            if (audible && state == 1) sink.start();
        }
        eof = shown = false;
        if (state == 2) state = 0;
        target = base = last = video.next = audio.next = t;
        anchor = Clock::now();
    }
    void control(int op, double value) {
        if (op == 1 && state != 1) {
            if (state == 2) seek(0.);
            state = 1;
            anchor = Clock::now();
            if (audible) sink.start();
        } else if (op == 2 && state == 1) {
            base = position();
            state = 0;
            if (audible) sink.pause();
        } else if (op == 3) {
            seek(value);
        } else if (op == 4) {
            sink.volume(static_cast<float>(value));
        }
    }
    void receive_audio(AVFrame* f) {
        if (f->nb_samples <= 0 || f->sample_rate <= 0) return;
        const double pts = audio.time(f,origin,double(f->nb_samples)/f->sample_rate);
        if (audio.next < target || sounds.size() >= 64) return;
        if (f->sample_rate != audio.ctx->sample_rate || f->format != audio.ctx->sample_fmt ||
            av_channel_layout_compare(&f->ch_layout, &audio.ctx->ch_layout) != 0) return;
        const int max_count = swr_get_out_samples(swr,f->nb_samples);
        if (max_count <= 0 || max_count > 65536) return;
        Sound block{std::vector<float>(size_t(max_count)*2), pts};
        auto* out = reinterpret_cast<uint8_t*>(block.data.data());
        int count = swr_convert(swr, &out, max_count, f->extended_data, f->nb_samples);
        if (count <= 0) return;
        block.data.resize(size_t(count)*2);
        sounds.push_back(std::move(block));
    }
    void feed(double now) {
        if (!audible) return;
        while (!sounds.empty()) {
            auto& b = sounds.front();
            const int frames = static_cast<int>(b.data.size()/2);
            auto queued = sink.queued_frames();
            if (queued > sample_rate / 4) break;
            // Correct drift and late packets without waiting or growing the playback queue.
            double delta = b.pts + double(b.offset)/sample_rate - now - double(queued)/sample_rate;
            if (delta > .025) {
                if (delta > .35) break;
                static constexpr float silence[4096*2] = {};
                if (!sink.push(silence, std::min(4096,int(delta*sample_rate)))) break;
                continue;
            }
            if (delta < -.05)
                b.offset += int(std::min(double(frames-b.offset), -delta * sample_rate));
            int n = std::min(16384,frames-b.offset);
            if (n && !sink.push(b.data.data()+2*b.offset, n)) break;
            b.offset += n;
            if (b.offset == frames) sounds.pop_front();
        }
    }
    void decode(Track& tr, AVPacket* pkt) {
        int status = avcodec_send_packet(tr.ctx,pkt);
        if (status == AVERROR_INVALIDDATA || status == AVERROR_EOF) return;
        // Some Theora streams contain empty or malformed interframes. The decoder
        // reports them as -1 instead of AVERROR_INVALIDDATA. Resume at the next packet.
        if (status == -1 && tr.ctx->codec_id == AV_CODEC_ID_THEORA) return;
        check(status);
        AVFrame* f = scratch.get();
        while ((status = avcodec_receive_frame(tr.ctx,f)) >= 0) {
            if (&tr == &video) {
                auto t = video.time(f,origin,step);
                if (t + step*.6 >= target) {
                    require(f->width > 0 && f->height > 0 && f->width <= max_dim &&
                            f->height <= max_dim && int64_t(f->width)*f->height <= max_pixels);
                    if (pictures.size() < limit+3) {
                        FramePtr copy{av_frame_clone(f)};
                        if (!copy) throw AVERROR(ENOMEM);
                        pictures.push_back({std::move(copy), t});
                    }
                }
            } else {
                receive_audio(f);
            }
            av_frame_unref(f);
        }
        if (status == -1 && tr.ctx->codec_id == AV_CODEC_ID_THEORA) return;
        if (status != AVERROR(EAGAIN) && status != AVERROR_EOF && status != AVERROR_INVALIDDATA)
            check(status);
    }
    void pump(double now) {
        // A bounded amount of work per host tick keeps pause/seek/close responsive.
        const auto deadline = Clock::now() + std::chrono::milliseconds(12);
        for (int i=0; i<96 && !eof && pictures.size()<limit; ++i) {
            if (i && Clock::now() > deadline) break;
            if (!pictures.empty() && (!shown || state != 1 ||
                (pictures.back().pts > now+.06 &&
                 (!audible || sink.queued_frames() >= sample_rate/8 || sounds.size() > 12)))) break;
            const int result = av_read_frame(input.fmt,packet);
            if (result == AVERROR(EAGAIN)) break;
            if (result == AVERROR_EOF) {
                eof = true;
                decode(video,nullptr);
                if (audible) decode(audio,nullptr);
                break;
            }
            check(result);
            if (packet->stream_index == video.stream->index) decode(video,packet);
            else if (audible && packet->stream_index == audio.stream->index) decode(audio,packet);
            av_packet_unref(packet);
        }
    }
    void draw(AVFrame* f, uint8_t* out, int w, int h) {
        const int x = (rotation%2) ? h : w, y = (rotation%2) ? w : h;
        sws = sws_getCachedContext(sws,f->width,f->height,AVPixelFormat(f->format),
            x,y,AV_PIX_FMT_BGRA,SWS_BILINEAR,nullptr,nullptr,nullptr);
        require(sws != nullptr);
        const int stride = (x*4+63)&~63;
        converted.resize(size_t(stride)*y + AV_INPUT_BUFFER_PADDING_SIZE);
        uint8_t* data[4] = {converted.data()};
        int strides[4] = {stride};
        require(sws_scale(sws,f->data,f->linesize,0,f->height,data,strides) == y);
        for (int row=0; row<y; ++row) {
            const uint8_t* src = converted.data()+size_t(row)*stride;
            if (!rotation) {
                std::memcpy(out+size_t(row)*w*4,src,size_t(w)*4);
                continue;
            }
            for (int col=0; col<x; ++col) {
                int i,j;
                if (rotation == 1) { i=y-1-row; j=col; }
                else if (rotation == 2) { i=x-1-col; j=y-1-row; }
                else { i=row; j=x-1-col; }
                std::memcpy(out+4*(size_t(j)*w+i),src+4*col,4);
            }
        }
    }
    int frame(uint8_t* out,int w,int h) {
        require(out && w>0 && h>0 && w<=4096 && h<=4096);
        if (state == 2 || (state == 0 && shown)) return 0;
        double now = position();
        pump(now);
        if (!shown && !pictures.empty() && state == 1) {
            // Do not count seek/preroll latency as time spent playing the file.
            anchor = Clock::now();
            now = base;
        }
        if (shown || !pictures.empty()) feed(now);
        if (!pictures.empty() && (!shown || pictures.front().pts <= now+.006 ||
                                 (duration > 0 && now >= duration))) {
            while (pictures.size()>1 && pictures[1].pts <= now+.006) pictures.pop_front();
            auto& pic = pictures.front();
            draw(pic.image.get(),out,w,h);
            shown = true;
            last = pic.pts;
            pictures.pop_front();
            return 1;
        }
        if (eof && pictures.empty()) {
            require(shown);
            if (state == 1 && (now >= last+step || (duration > 0 && now >= duration))
                && (!audible || !sink.queued_frames())) {
                state = 2;
                base = duration > 0 ? duration : now;
                if (audible) sink.pause();
            }
        }
        return 0;
    }
};
template<class F> int guard(F action) noexcept {
    try { return action(); }
    catch (int status) { return status; }
    catch (...) { return AVERROR(ENOMEM); }
}
} // namespace

#define API extern "C" __declspec(dllexport)
API int32_t arke_ff_open(const wchar_t* path,void** handle,uint32_t* width,uint32_t* height,
                         double* duration,int32_t* has_audio) noexcept {
    *handle = nullptr;
    return guard([&] {
        av_log_set_level(AV_LOG_QUIET);
        auto p = std::make_unique<Player>();
        p->open(path);
        *width = p->width;
        *height = p->height;
        *duration = p->duration;
        *has_audio = p->audible;
        *handle = p.release();
        return 0;
    });
}
API void arke_ff_close(Player* p) noexcept { delete p; }
API double arke_ff_position(Player* p) noexcept { return p->position(); }
API int32_t arke_ff_state(Player* p) noexcept { return p->state; }
API int32_t arke_ff_control(Player* p,int32_t op,double value) noexcept {
    return guard([&]{ p->control(op,value); return 0; });
}
API int32_t arke_ff_frame(Player* p,uint8_t* bgra,uint32_t w,uint32_t h) noexcept {
    return guard([&]{ return p->frame(bgra,w,h); });
}
